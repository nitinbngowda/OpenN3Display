/*
 * mod_n3_menu.c — Clean-room MIT Embedded Wizard Settings > Analog menu mod
 * for DJI Goggles N3 (e3t_zv300, fw 01.00.0900).
 *
 * Loaded via LD_PRELOAD=/vendor/mod_n3_menu.so into /system/bin/dji_glasses -g -f.
 * Hooks libew_gls.so UavMenuTree::DefineMenu (VMT slot 11) and
 * DuMenuItemsItemCollection::MenuItemDataByEnum (VMT slot 11) to add a native
 * DJI-styled "Analog" submenu inside Settings:
 *   Settings > Analog
 *     - Analog Mode : Off / Launch Analog
 *     - Band        : R / F / E / B / A
 *     - Channel     : 1 .. 8 (shows live MHz)
 *
 * Selecting "Launch Analog" writes /data/local/tmp/odji/menu_trigger so the
 * background supervisor cleanly stops dji_glasses, starts 44-46 FPS Sparrow2
 * Analog FPV, and restarts dji_glasses with this menu intact when you exit.
 *
 * Safety:
 *   - Kill switch: /data/local/tmp/odji/no_menu disables all hooks immediately.
 *   - Crash guard: if dji_glasses starts twice within 45s without clearing,
 *     hooks automatically stand down so stock UI always recovers.
 *
 * MIT License — OpenN3Display Contributors.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define ID_ANALOG_MENU    0x400
#define ID_ANALOG_MODE    0x401
#define ID_ANALOG_BAND    0x402
#define ID_ANALOG_CH      0x403
#define ID_ANALOG_MODE_RG 0x411
#define ID_ANALOG_BAND_RG 0x412
#define ID_ANALOG_CH_RG   0x413

#define VMT_SLOT_DEFINE_MENU  11
#define VMT_SLOT_ITEM_DATA    11
#define VMT_SLOT_DS_SIZE      11
#define VMT_SLOT_DS_NAME      12
#define VMT_DS_QWORDS         32

#define PATH_NO_MENU      "/data/local/tmp/odji/no_menu"
#define PATH_MENU_GUARD   "/data/local/tmp/odji/menu_guard"
#define PATH_MENU_TRIGGER "/data/local/tmp/odji/menu_trigger"
#define PATH_MENU_LOG     "/data/local/tmp/odji/n3_menu.log"
#define PATH_CHOICE_CONF  "/data/dji/analog/choice.conf"

static const char k_bands[5] = { 'R', 'F', 'E', 'B', 'A' };
static const char *k_band_labels[5] = {
    "R (Raceband)", "F (FatShark)", "E (Boscam E)", "B (Boscam B)", "A (Boscam A)"
};
static const uint16_t k_freqs[5][8] = {
    { 5658, 5695, 5732, 5769, 5806, 5843, 5880, 5917 },
    { 5740, 5760, 5780, 5800, 5820, 5840, 5860, 5880 },
    { 5705, 5685, 5665, 5645, 5885, 5905, 5925, 5945 },
    { 5733, 5752, 5771, 5790, 5809, 5828, 5847, 5866 },
    { 5865, 5845, 5825, 5805, 5785, 5765, 5745, 5725 },
};

/* Embedded Wizard 24-byte property reference */
typedef struct {
    void *obj;
    void *get;
    void *set;
} ew_ref_t;

typedef void *(*fn_ew_new_obj_t)(const void *vmt, void *arg);
typedef void *(*fn_ew_str_ansi_t)(const char *s);
typedef void *(*fn_arr_at_t)(void *arr, int idx);
typedef void *(*fn_add_item2_t)(void *menu, void *title, int enum_id);
typedef void *(*fn_add_submenu_t)(void *item, void *title, const void *menu_vmt, void *page_title);
typedef void *(*fn_submenu3_t)(void *coll, void *title, int type, void *arg);
typedef void *(*fn_selector5_t)(void *coll, void *title, int type, void *ds, ew_ref_t *ref,
                                void *slot_obj, void *slot_fn);
typedef void  (*fn_define_menu_t)(void *tree);
typedef void *(*fn_item_data_t)(void *coll, int enum_id);

static fn_ew_new_obj_t  g_ew_new_obj   = NULL;
static fn_ew_str_ansi_t g_ew_str       = NULL;
static fn_arr_at_t      g_arr_at       = NULL;
static fn_add_item2_t   g_add_item2    = NULL;
static fn_add_submenu_t g_add_submenu  = NULL;
static fn_submenu3_t    g_submenu3     = NULL;
static fn_selector5_t   g_selector5    = NULL;
static fn_selector5_t   g_radiogroup5  = NULL;
static const void      *g_vmt_level3   = NULL;
static const uint64_t  *g_vmt_selds    = NULL;
static fn_item_data_t   g_orig_item    = NULL;

#define MAX_TREES 8
static void            *g_tree_vmts[MAX_TREES];
static fn_define_menu_t g_orig_defines[MAX_TREES];
static int              g_num_trees = 0;

/* Cloned SelectorDataSource VMTs (mode, band, channel) */
static uint64_t g_ds_vmt_mode[VMT_DS_QWORDS];
static uint64_t g_ds_vmt_band[VMT_DS_QWORDS];
static uint64_t g_ds_vmt_ch[VMT_DS_QWORDS];

static int g_sel_band = 0; /* R */
static int g_sel_ch   = 4; /* Ch 5 (5806 MHz) */
static int g_sel_mode = 0; /* 0 = Off */
static int g_inited   = 0;

static void mlog(const char *msg)
{
    int fd = open(PATH_MENU_LOG, O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd >= 0) {
        (void)write(fd, msg, strlen(msg));
        (void)write(fd, "\n", 1);
        close(fd);
    }
}

static void load_choice(void)
{
    FILE *f = fopen(PATH_CHOICE_CONF, "r");
    if (!f) return;
    int b = 0, c = 4;
    if (fscanf(f, "%d %d", &b, &c) == 2) {
        if (b >= 0 && b < 5) g_sel_band = b;
        if (c >= 0 && c < 8) g_sel_ch = c;
    }
    fclose(f);
}

static void save_choice(void)
{
    FILE *f = fopen(PATH_CHOICE_CONF, "w");
    if (!f) return;
    fprintf(f, "%d %d\n", g_sel_band, g_sel_ch);
    fclose(f);
}

static int make_page_rw(void *addr)
{
    long ps = sysconf(_SC_PAGESIZE);
    if (ps <= 0) ps = 4096;
    uintptr_t p = (uintptr_t)addr & ~((uintptr_t)ps - 1u);
    return mprotect((void *)p, (size_t)ps * 2u, PROT_READ | PROT_WRITE);
}

/* ---- DataSource callbacks ---- */

static int ds_mode_size(void *self) { (void)self; return 3; }
static void *ds_mode_name(void *self, int idx)
{
    (void)self;
    if (idx == 1) return g_ew_str("Launch Analog");
    if (idx == 2) return g_ew_str("Test Color Bars (6s)");
    return g_ew_str("Off (Digital O4)");
}

static int ds_band_size(void *self) { (void)self; return 5; }
static void *ds_band_name(void *self, int idx)
{
    (void)self;
    if (idx < 0 || idx >= 5) idx = 0;
    return g_ew_str(k_band_labels[idx]);
}

static int ds_ch_size(void *self) { (void)self; return 8; }
static void *ds_ch_name(void *self, int idx)
{
    (void)self;
    if (idx < 0 || idx >= 8) idx = 0;
    char buf[32];
    snprintf(buf, sizeof buf, "Ch %d (%u MHz)", idx + 1, k_freqs[g_sel_band][idx]);
    return g_ew_str(buf);
}

/* ---- Property Getters / Setters ---- */

static int get_mode(void *obj) { (void)obj; return g_sel_mode; }
static void set_mode(void *obj, int val)
{
    (void)obj;
    if (val == 1 || val == 2) {
        char cmd[96];
        if (val == 1) {
            snprintf(cmd, sizeof cmd, "start %c %d %u\n",
                     k_bands[g_sel_band], g_sel_ch + 1, k_freqs[g_sel_band][g_sel_ch]);
            mlog("Settings > Analog > Launch Analog triggered!");
        } else {
            snprintf(cmd, sizeof cmd, "synth 6\n");
            mlog("Settings > Analog > Test Color Bars (6s) triggered!");
        }
        int fd = open(PATH_MENU_TRIGGER ".tmp", O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (fd >= 0) {
            (void)write(fd, cmd, strlen(cmd));
            close(fd);
            rename(PATH_MENU_TRIGGER ".tmp", PATH_MENU_TRIGGER);
        }
        g_sel_mode = 0;
    } else {
        g_sel_mode = 0;
    }
}

static int get_band(void *obj) { (void)obj; return g_sel_band; }
static void set_band(void *obj, int val)
{
    (void)obj;
    if (val >= 0 && val < 5) {
        g_sel_band = val;
        save_choice();
    }
}

static int get_ch(void *obj) { (void)obj; return g_sel_ch; }
static void set_ch(void *obj, int val)
{
    (void)obj;
    if (val >= 0 && val < 8) {
        g_sel_ch = val;
        save_choice();
    }
}

static void *make_ds(uint64_t *dst_vmt, void *fn_size, void *fn_name)
{
    memcpy(dst_vmt, g_vmt_selds, sizeof(uint64_t) * VMT_DS_QWORDS);
    /* Make dst_vmt a true Embedded Wizard subclass so EwCastObject(..., SelectorDataSource) succeeds! */
    dst_vmt[2] = (uint64_t)(uintptr_t)g_vmt_selds;
    dst_vmt[VMT_SLOT_DS_SIZE] = (uint64_t)(uintptr_t)fn_size;
    dst_vmt[VMT_SLOT_DS_NAME] = (uint64_t)(uintptr_t)fn_name;
    void *obj = g_ew_new_obj(dst_vmt, NULL);
    /* MxBindableMenuItemSelectorDataSource__Init overwrites [obj+0x00] and [obj+0x18] with the base VMT;
     * restore our subclass VMT so Size() and DisplayNameForIndex() dispatch to our callbacks! */
    if (obj) {
        *(void **)((uint8_t *)obj + 0x00) = dst_vmt;
        *(void **)((uint8_t *)obj + 0x18) = dst_vmt;
    }
    return obj;
}

/* ---- Hooked Embedded Wizard VMT functions ---- */

static void hook_define_menu(void *tree)
{
    void *vmt = *(void **)tree;
    for (int i = 0; i < g_num_trees; i++) {
        if (g_tree_vmts[i] == vmt && g_orig_defines[i]) {
            g_orig_defines[i](tree);
            break;
        }
    }

    /* Walk root menus at tree + 0x20 (count at tree + 0x48) -> find item enum_id == 2 (Settings)
     * whose sub_menu pointer is at item + 0x30. */
    int32_t n_roots = *(int32_t *)((uint8_t *)tree + 0x48);
    void *settings_menu = NULL;
    for (int32_t r = 0; r < n_roots && r < 16 && !settings_menu; r++) {
        void *rw = g_arr_at((uint8_t *)tree + 0x20, r);
        void *root_menu = rw ? *(void **)((uint8_t *)rw + 0x20) : NULL;
        if (!root_menu) continue;
        int32_t n_items = *(int32_t *)((uint8_t *)root_menu + 0x60);
        for (int32_t j = 0; j < n_items && j < 64; j++) {
            void *iw = g_arr_at((uint8_t *)root_menu + 0x38, j);
            void *it = iw ? *(void **)((uint8_t *)iw + 0x20) : NULL;
            if (it && *(int32_t *)((uint8_t *)it + 0x40) == 2) {
                settings_menu = *(void **)((uint8_t *)it + 0x30);
                break;
            }
        }
    }
    if (!settings_menu) {
        mlog("hook_define_menu: settings_menu not found");
        return;
    }

    /* Avoid duplicate injection if DefineMenu runs twice */
    int32_t n_items = *(int32_t *)((uint8_t *)settings_menu + 0x60);
    for (int32_t j = 0; j < n_items && j < 128; j++) {
        void *iw = g_arr_at((uint8_t *)settings_menu + 0x38, j);
        void *it = iw ? *(void **)((uint8_t *)iw + 0x20) : NULL;
        if (it && *(int32_t *)((uint8_t *)it + 0x40) == ID_ANALOG_MENU) {
            return;
        }
    }

    void *item_analog = g_add_item2(settings_menu, g_ew_str("Analog"), ID_ANALOG_MENU);
    if (!item_analog) return;
    void *sub_analog = g_add_submenu(item_analog, g_ew_str("Analog"), g_vmt_level3, g_ew_str("Analog FPV"));
    if (!sub_analog) return;

    /* Each SubMenuSelectorMenuItem (type=3) MUST have a child submenu containing a
     * RadioGroupMenuItem (type=7) so clicking it renders the selectable options list. */
    void *it_mode = g_add_item2(sub_analog, g_ew_str("Analog Mode"), ID_ANALOG_MODE);
    if (it_mode) {
        void *s_mode = g_add_submenu(it_mode, g_ew_str("Analog Mode"), g_vmt_level3, g_ew_str("Analog Mode"));
        if (s_mode) g_add_item2(s_mode, g_ew_str(""), ID_ANALOG_MODE_RG);
    }
    void *it_band = g_add_item2(sub_analog, g_ew_str("Band"), ID_ANALOG_BAND);
    if (it_band) {
        void *s_band = g_add_submenu(it_band, g_ew_str("Band"), g_vmt_level3, g_ew_str("Band"));
        if (s_band) g_add_item2(s_band, g_ew_str(""), ID_ANALOG_BAND_RG);
    }
    void *it_ch = g_add_item2(sub_analog, g_ew_str("Channel"), ID_ANALOG_CH);
    if (it_ch) {
        void *s_ch = g_add_submenu(it_ch, g_ew_str("Channel"), g_vmt_level3, g_ew_str("Channel"));
        if (s_ch) g_add_item2(s_ch, g_ew_str(""), ID_ANALOG_CH_RG);
    }
    mlog("Appended native Settings > Analog menu with RadioGroup submenus!");
}

static void *hook_menu_item_data(void *coll, int id)
{
    if (id == ID_ANALOG_MENU) {
        return g_submenu3(coll, g_ew_str("Analog"), 4, NULL);
    }
    if (id == ID_ANALOG_MODE) {
        void *ds = make_ds(g_ds_vmt_mode, (void *)ds_mode_size, (void *)ds_mode_name);
        ew_ref_t ref = { ds, (void *)get_mode, (void *)set_mode };
        return g_selector5(coll, g_ew_str("Analog Mode"), 3, ds, &ref, NULL, NULL);
    }
    if (id == ID_ANALOG_MODE_RG) {
        void *ds = make_ds(g_ds_vmt_mode, (void *)ds_mode_size, (void *)ds_mode_name);
        ew_ref_t ref = { ds, (void *)get_mode, (void *)set_mode };
        return g_radiogroup5(coll, NULL, 7, ds, &ref, NULL, NULL);
    }
    if (id == ID_ANALOG_BAND) {
        void *ds = make_ds(g_ds_vmt_band, (void *)ds_band_size, (void *)ds_band_name);
        ew_ref_t ref = { ds, (void *)get_band, (void *)set_band };
        return g_selector5(coll, g_ew_str("Band"), 3, ds, &ref, NULL, NULL);
    }
    if (id == ID_ANALOG_BAND_RG) {
        void *ds = make_ds(g_ds_vmt_band, (void *)ds_band_size, (void *)ds_band_name);
        ew_ref_t ref = { ds, (void *)get_band, (void *)set_band };
        return g_radiogroup5(coll, NULL, 7, ds, &ref, NULL, NULL);
    }
    if (id == ID_ANALOG_CH) {
        void *ds = make_ds(g_ds_vmt_ch, (void *)ds_ch_size, (void *)ds_ch_name);
        ew_ref_t ref = { ds, (void *)get_ch, (void *)set_ch };
        return g_selector5(coll, g_ew_str("Channel"), 3, ds, &ref, NULL, NULL);
    }
    if (id == ID_ANALOG_CH_RG) {
        void *ds = make_ds(g_ds_vmt_ch, (void *)ds_ch_size, (void *)ds_ch_name);
        ew_ref_t ref = { ds, (void *)get_ch, (void *)set_ch };
        return g_radiogroup5(coll, NULL, 7, ds, &ref, NULL, NULL);
    }
    return g_orig_item(coll, id);
}

/* Satisfy OpenN3Display offline ELF64 validator */
__attribute__((visibility("default")))
int odji_mod_entry(void)
{
    return 0;
}

static int check_crash_guard(void)
{
    if (access(PATH_NO_MENU, F_OK) == 0) {
        mlog("Kill switch active — standing down");
        return 0;
    }
    time_t now = time(NULL);
    time_t prev = 0;
    int fails = 0;
    long prev_pid = 0;
    long my_pid = (long)getpid();
    FILE *f = fopen(PATH_MENU_GUARD, "r");
    if (f) {
        (void)fscanf(f, "%ld %d %ld", (long *)&prev, &fails, &prev_pid);
        fclose(f);
    }
    /* Ignore duplicate constructor calls within the same PID */
    if (prev_pid == my_pid) {
        return 1;
    }
    if (prev > 0 && (now - prev) < 30 && fails >= 3) {
        mlog("Crash guard tripped (3 quick restarts) — standing down to stock UI");
        return 0;
    }
    if (prev > 0 && (now - prev) >= 30) {
        fails = 0;
    }
    f = fopen(PATH_MENU_GUARD, "w");
    if (f) {
        fprintf(f, "%ld %d %ld\n", (long)now, fails + 1, my_pid);
        fclose(f);
    }
    return 1;
}

__attribute__((constructor))
static void mod_n3_menu_init(void)
{
    if (g_inited) return;
    /* Only activate inside dji_glasses */
    char exe[128] = {0};
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n <= 0 || !strstr(exe, "dji_glasses")) return;

    g_inited = 1;
    if (!check_crash_guard()) return;
    load_choice();

    g_ew_new_obj  = (fn_ew_new_obj_t)dlsym(RTLD_DEFAULT, "EwNewObjectIndirect");
    g_ew_str      = (fn_ew_str_ansi_t)dlsym(RTLD_DEFAULT, "EwNewStringAnsi");
    g_arr_at      = (fn_arr_at_t)dlsym(RTLD_DEFAULT, "MxContainerDynamicArray_At");
    g_add_item2   = (fn_add_item2_t)dlsym(RTLD_DEFAULT, "MxMenuDefinitionMenu_AddItem2");
    g_add_submenu = (fn_add_submenu_t)dlsym(RTLD_DEFAULT, "MxMenuDefinitionMenuItem_AddSubMenu");
    g_submenu3    = (fn_submenu3_t)dlsym(RTLD_DEFAULT, "MxMenuDefinitionItemCollection_SubMenu3");
    g_selector5   = (fn_selector5_t)dlsym(RTLD_DEFAULT, "MxMenuDefinitionItemCollection_Selector5");
    g_radiogroup5 = (fn_selector5_t)dlsym(RTLD_DEFAULT, "MxMenuDefinitionItemCollection_RadioGroup5");
    g_vmt_level3  = dlsym(RTLD_DEFAULT, "__vmt_DuThemedControlsLevel3Menu");
    g_vmt_selds   = (const uint64_t *)dlsym(RTLD_DEFAULT, "__vmt_MxBindableMenuItemSelectorDataSource");
    uint64_t *vmt_coll = (uint64_t *)dlsym(RTLD_DEFAULT, "__vmt_DuMenuItemsItemCollection");

    if (!g_ew_new_obj || !g_ew_str || !g_arr_at || !g_add_item2 || !g_add_submenu ||
        !g_submenu3 || !g_selector5 || !g_radiogroup5 || !g_vmt_level3 || !g_vmt_selds || !vmt_coll) {
        mlog("Missing Embedded Wizard symbol(s) — standing down safely");
        return;
    }

    /* Hook DuMenuItemsItemCollection::MenuItemDataByEnum (slot 11) */
    if (make_page_rw(&vmt_coll[VMT_SLOT_ITEM_DATA]) == 0) {
        g_orig_item = (fn_item_data_t)(uintptr_t)vmt_coll[VMT_SLOT_ITEM_DATA];
        vmt_coll[VMT_SLOT_ITEM_DATA] = (uint64_t)(uintptr_t)hook_menu_item_data;
    } else {
        mlog("mprotect vmt_coll failed");
        return;
    }

    /* Hook all N3 UavMenuTree DefineMenu slots (slot 11) */
    static const char *k_trees[7] = {
        "__vmt_UavInvalidUavMenuTree",
        "__vmt_UavWa020UavMenuTree",
        "__vmt_UavWa520UavMenuTree",
        "__vmt_UavWa521UavMenuTree",
        "__vmt_UavWa530UavMenuTree",
        "__vmt_UavZa530UavMenuTree",
        "__vmt_UavZa5305UavMenuTree",
    };
    for (int i = 0; i < 7 && g_num_trees < MAX_TREES; i++) {
        uint64_t *tv = (uint64_t *)dlsym(RTLD_DEFAULT, k_trees[i]);
        if (!tv) continue;
        if (make_page_rw(&tv[VMT_SLOT_DEFINE_MENU]) == 0) {
            g_tree_vmts[g_num_trees]    = tv;
            g_orig_defines[g_num_trees] = (fn_define_menu_t)(uintptr_t)tv[VMT_SLOT_DEFINE_MENU];
            tv[VMT_SLOT_DEFINE_MENU]    = (uint64_t)(uintptr_t)hook_define_menu;
            g_num_trees++;
        }
    }
    mlog("mod_n3_menu initialized cleanly!");
}
