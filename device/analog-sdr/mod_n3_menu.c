/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * mod_n3_menu.c — Clean-room Embedded Wizard Settings > Analog menu mod
 * for DJI Goggles N3 (e3t_zv300, fw 01.00.0900).
 *
 * Loaded via LD_PRELOAD=/vendor/mod_n3_menu.so into /system/bin/dji_glasses -g -f.
 * Hooks libew_gls.so UavMenuTree::DefineMenu (VMT slot 11) and
 * DuMenuItemsItemCollection::MenuItemDataByEnum (VMT slot 11) to add a native
 * DJI-styled "Analog" submenu inside Settings:
 *   Settings > Analog
 *     - Start Analog  : button, named after the chosen channel; says "Starting Analog..." once pressed
 *     - Band          : R / F / E / B / A
 *     - Channel       : 1 .. 8 (shows live MHz)
 *     - Before you fly: Picture shape, Recording, Status line (analog.conf)
 *     - Test picture  : button, 6 s
 *   Settings > External OpenIPC
 *     - Start External OpenIPC : writes menu_trigger for the external RTL8812AU
 *     - WiFi channel           : 149 / 153 / 157 / 161 / 165 (default 161)
 *
 * "Start Analog" writes /data/local/tmp/odji/menu_trigger so the
 * supervisor requests guarded Analog with legacy stop/start fallback.
 * Button, switch and label rows are called the way DJI's own
 * DuMenuItemsItemCollection_MenuItemDataByEnum calls them. Without one of
 * those symbols the row falls back to the list type used since the first version.
 *
 * Safety:
 *   - Kill switch: /data/local/tmp/odji/no_menu disables all hooks immediately.
 *   - Crash guard (check_crash_guard): a dji_glasses start less than 30 s
 *     after the previous recorded start counts as a quick restart. The third
 *     consecutive quick restart stands the hooks down so the stock UI always
 *     recovers. A start 30 s or more after the previous one resets the count.
 *
 * License: GPL-3.0-or-later, see LICENSE; linking permission in THIRD_PARTY_NOTICES.md 1.1.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define ID_ANALOG_MENU    0x400
#define ID_ANALOG_MODE    0x401   /* fallback for Start Analog and Test picture */
#define ID_ANALOG_BAND    0x402
#define ID_ANALOG_CH      0x403
#define ID_ANALOG_START   0x404
#define ID_ANALOG_LABEL   0x405
#define ID_ANALOG_SHAPE   0x406
#define ID_ANALOG_REC     0x407
#define ID_ANALOG_STATUS  0x408
#define ID_ANALOG_TEST    0x409
#define ID_OPENIPC_MENU   0x420
#define ID_OPENIPC_MODE   0x421
#define ID_OPENIPC_CH     0x422
#define ID_OPENIPC_START  0x423
#define ID_OPENIPC_LABEL  0x424
#define ID_OPTIONS        0x010   /* added to a list row's id: its page of options */

/* Row types, from DuThemedControlsMenuItemProvider_NewItem */
enum { ROW_LABEL = 0x00, ROW_SWITCH = 0x02, ROW_LIST = 0x03, ROW_SUBMENU = 0x04, ROW_OPTIONS = 0x07,
       ROW_ACTION = 0x12 };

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
#define PATH_ANALOG_CONF  "/data/dji/analog/analog.conf"
#define PATH_OPENIPC_CONF "/data/dji/digital/openipc.conf"
#define PATH_ANALOG_MARKER "/data/dji/analog/n3_analog_disp"
#define PATH_DIGITAL_MARKER "/data/dji/digital/n3_openipc_rx"

#include "n3_conf.h"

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
/* Action4: icon may be NULL; the press is called as fn(obj, sender), obj a live EW object. */
typedef void *(*fn_action4_t)(void *coll, void *title, int type, void *icon, void *obj, void *fn);
/* Switch4 and Label4: ref is the value shown; obj and fn may be NULL. */
typedef void *(*fn_ref_row4_t)(void *coll, void *title, int type, ew_ref_t *ref, void *obj, void *fn);
typedef void *(*fn_cast_t)(void *obj, const void *vmt);       /* NULL when obj is not of that class */
typedef void  (*fn_set_caption_t)(void *item, void *title);   /* changes a row on the open page */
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
static fn_action4_t     g_action4      = NULL;  /* these three are optional */
static fn_ref_row4_t    g_switch4      = NULL;
static fn_ref_row4_t    g_label4       = NULL;
static fn_cast_t        g_ew_cast      = NULL;  /* and these three, for the text on a pressed button */
static fn_set_caption_t g_set_caption  = NULL;
static const void      *g_vmt_item     = NULL;
static const void      *g_vmt_level3   = NULL;
static const uint64_t  *g_vmt_selds    = NULL;
static fn_item_data_t   g_orig_item    = NULL;

#define MAX_TREES 8
static void            *g_tree_vmts[MAX_TREES];
static fn_define_menu_t g_orig_defines[MAX_TREES];
static int              g_num_trees = 0;

/* Cloned SelectorDataSource VMTs, one per list; g_ds_vmt_obj backs buttons, switch and label */
static uint64_t g_ds_vmt_mode[VMT_DS_QWORDS];
static uint64_t g_ds_vmt_band[VMT_DS_QWORDS];
static uint64_t g_ds_vmt_ch[VMT_DS_QWORDS];
static uint64_t g_ds_vmt_shape[VMT_DS_QWORDS];
static uint64_t g_ds_vmt_rec[VMT_DS_QWORDS];
static uint64_t g_ds_vmt_status[VMT_DS_QWORDS];
static uint64_t g_ds_vmt_openipc_mode[VMT_DS_QWORDS];
static uint64_t g_ds_vmt_openipc_ch[VMT_DS_QWORDS];
static uint64_t g_ds_vmt_obj[VMT_DS_QWORDS];

static int g_sel_band = 0; /* R */
static int g_sel_ch   = 4; /* Ch 5 (5806 MHz) */
static int g_sel_mode = 0; /* 0 = Off */
static int g_sel_openipc_mode = 0;
static int g_inited   = 0;

static const int k_openipc_channels[5] = { 149, 153, 157, 161, 165 };

static void mlog(const char *msg)
{
    int fd = open(PATH_MENU_LOG, O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd >= 0) {
        (void)write(fd, msg, strlen(msg));
        (void)write(fd, "\n", 1);
        close(fd);
    }
}

/* Reads the file again only when it changed: the renderer also writes it, after a
 * channel change in flight. */
static void load_choice(void)
{
    static struct timespec seen;
    struct stat st;
    if (stat(PATH_CHOICE_CONF, &st) != 0) return;
    if (st.st_mtim.tv_sec == seen.tv_sec && st.st_mtim.tv_nsec == seen.tv_nsec) return;
    int fd = open(PATH_CHOICE_CONF, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return;
    char buf[32];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return;
    buf[n] = '\0';
    char *end = NULL;
    long b = strtol(buf, &end, 10);
    if (end == buf || *end != ' ') return;
    const char *ch_str = end + 1;
    long c = strtol(ch_str, &end, 10);
    if (end == ch_str || (*end && *end != '\n' && *end != '\r')) return;
    if (b >= 0 && b < 5) g_sel_band = (int)b;
    if (c >= 0 && c < 8) g_sel_ch = (int)c;
    seen = st.st_mtim;
}

static void save_choice(void)
{
    int fd = open(PATH_CHOICE_CONF, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return;
    const char buf[4] = { (char)('0' + g_sel_band), ' ', (char)('0' + g_sel_ch), '\n' };
    (void)write(fd, buf, sizeof(buf));
    close(fd);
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

static int ds_openipc_mode_size(void *self) { (void)self; return 2; }
static void *ds_openipc_mode_name(void *self, int idx)
{
    (void)self;
    return g_ew_str(idx == 1 ? "Launch External OpenIPC" : "Off (Digital O4)");
}

static int ds_openipc_ch_size(void *self) { (void)self; return 5; }
static void *ds_openipc_ch_name(void *self, int idx)
{
    (void)self;
    if (idx < 0 || idx >= 5) idx = 3;
    char buf[32];
    snprintf(buf, sizeof buf, "Ch %d (20 MHz)", k_openipc_channels[idx]);
    return g_ew_str(buf);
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

static int ds_shape_size(void *self) { (void)self; return 2; }
static void *ds_shape_name(void *self, int idx) { (void)self; return g_ew_str(idx == 1 ? "4:3" : "16:9"); }

/* List order MP4, MP4 + HUD, AVI; dvr_mode is 0, 2, 1. The table is its own inverse. */
static const int k_rec_modes[3] = { 0, 2, 1 };
static int ds_rec_size(void *self) { (void)self; return 3; }
static void *ds_rec_name(void *self, int idx)
{
    (void)self;
    return g_ew_str(idx == 1 ? "MP4 + HUD" : idx == 2 ? "AVI" : "MP4");
}

static int ds_status_size(void *self) { (void)self; return 2; }
static void *ds_status_name(void *self, int idx) { (void)self; return g_ew_str(idx == 1 ? "Off" : "On"); }

/* ---- Property Getters / Setters ---- */

static void write_trigger(const char *cmd)
{
    int fd = open(PATH_MENU_TRIGGER ".tmp", O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) return;
    (void)write(fd, cmd, strlen(cmd));
    close(fd);
    rename(PATH_MENU_TRIGGER ".tmp", PATH_MENU_TRIGGER);
}

/* The menu stays up for another 3 to 12 s after the press (the radio may only be reset once this
 * program has stopped), so the button says that it was pressed. Another press in that time would
 * wait in menu_trigger and start Analog again after the user has left it. The sender of a press
 * is the pressed row. Returns 0 for a press that does not count.
 *
 * The test picture only holds the buttons while it runs: 6 s and the time to start it. With the
 * guarded UI this program and the open page outlive it, so its row keeps its text (text NULL):
 * nothing would change it back. */
#define START_AGAIN_SEC 20
#define TEST_AGAIN_SEC 8
static int press_taken(void *sender, const char *text, int hold_sec)
{
    static time_t held_until;
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) == 0) {
        if (now.tv_sec < held_until) return 0;
        held_until = now.tv_sec + hold_sec;
    }
    if (text && sender && g_ew_cast && g_set_caption && g_vmt_item && g_ew_cast(sender, g_vmt_item))
        g_set_caption(sender, g_ew_str(text));
    return 1;
}

static void start_analog(void *obj, void *sender)
{
    (void)obj;
    if (!press_taken(sender, "Starting Analog...", START_AGAIN_SEC)) return;
    char cmd[96];
    snprintf(cmd, sizeof cmd, "start %c %d %u\n",
             k_bands[g_sel_band], g_sel_ch + 1, k_freqs[g_sel_band][g_sel_ch]);
    mlog("Settings > Analog > Start Analog triggered!");
    write_trigger(cmd);
}

static void start_test(void *obj, void *sender)
{
    (void)obj;
    if (!press_taken(sender, NULL, TEST_AGAIN_SEC)) return;
    mlog("Settings > Analog > Test picture (6s) triggered!");
    write_trigger("synth 6\n");
}

static int openipc_channel_index(void)
{
    int ch = conf_get_int(PATH_OPENIPC_CONF, "channel", 161);
    for (int i = 0; i < 5; i++)
        if (k_openipc_channels[i] == ch) return i;
    return 3;
}

static void start_openipc(void *obj, void *sender)
{
    (void)obj;
    if (!press_taken(sender, "Starting OpenIPC...", START_AGAIN_SEC)) return;
    const int ch = k_openipc_channels[openipc_channel_index()];
    char cmd[48];
    snprintf(cmd, sizeof cmd, "openipc %d\n", ch);
    mlog("Settings > External OpenIPC > Start triggered!");
    write_trigger(cmd);
}

static void *start_openipc_title(void)
{
    char buf[56];
    snprintf(buf, sizeof buf, "Start External OpenIPC (Ch %d)",
             k_openipc_channels[openipc_channel_index()]);
    return g_ew_str(buf);
}

static void *start_title(void)
{
    load_choice();
    char buf[48];
    snprintf(buf, sizeof buf, "Start Analog (%c%d, %u MHz)",
             k_bands[g_sel_band], g_sel_ch + 1, k_freqs[g_sel_band][g_sel_ch]);
    return g_ew_str(buf);
}

static void *get_no_text(void *obj) { (void)obj; return g_ew_str(""); }

static int get_mode(void *obj) { (void)obj; return g_sel_mode; }
static void set_mode(void *obj, int val)
{
    if (val == 1) start_analog(obj, NULL);
    if (val == 2) start_test(obj, NULL);
    g_sel_mode = 0;
}

static int get_openipc_mode(void *obj)
{
    (void)obj;
    return g_sel_openipc_mode;
}
static void set_openipc_mode(void *obj, int val)
{
    if (val == 1) start_openipc(obj, NULL);
    g_sel_openipc_mode = 0;
}

static int get_openipc_ch(void *obj)
{
    (void)obj;
    return openipc_channel_index();
}
static void set_openipc_ch(void *obj, int val)
{
    (void)obj;
    if (val >= 0 && val < 5)
        (void)conf_set_int(PATH_OPENIPC_CONF, "channel", k_openipc_channels[val]);
}

static int get_band(void *obj)
{
    (void)obj;
    load_choice();
    return g_sel_band;
}
static void set_band(void *obj, int val)
{
    (void)obj;
    if (val >= 0 && val < 5) {
        g_sel_band = val;
        save_choice();
    }
}

static int get_ch(void *obj)
{
    (void)obj;
    load_choice();
    return g_sel_ch;
}
static void set_ch(void *obj, int val)
{
    (void)obj;
    if (val >= 0 && val < 8) {
        g_sel_ch = val;
        save_choice();
    }
}

/* analog.conf is the renderer's own settings file; it reads it when Analog starts. */
static int get_shape(void *obj) { (void)obj; return conf_get_int(PATH_ANALOG_CONF, "aspect169", 1) ? 0 : 1; }
static void set_shape(void *obj, int val)
{
    (void)obj;
    if (val == 0 || val == 1) (void)conf_set_int(PATH_ANALOG_CONF, "aspect169", !val);
}

static int get_rec(void *obj)
{
    (void)obj;
    int mode = conf_get_int(PATH_ANALOG_CONF, "dvr_mode", 0);
    return mode >= 0 && mode < 3 ? k_rec_modes[mode] : 0;
}
static void set_rec(void *obj, int val)
{
    (void)obj;
    if (val >= 0 && val < 3) (void)conf_set_int(PATH_ANALOG_CONF, "dvr_mode", k_rec_modes[val]);
}

static int get_status(void *obj) { (void)obj; return conf_get_int(PATH_ANALOG_CONF, "osd", 1) != 0; }
static void set_status(void *obj, int val)
{
    (void)obj;
    (void)conf_set_int(PATH_ANALOG_CONF, "osd", val != 0);
}
/* The same as a list: 0 On, 1 Off */
static int get_status_idx(void *obj) { return !get_status(obj); }
static void set_status_idx(void *obj, int val) { set_status(obj, val == 0); }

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

/* Any live EW object will do as the owner of a button's slot or a value. */
static void *make_obj(void) { return make_ds(g_ds_vmt_obj, (void *)ds_mode_size, (void *)ds_mode_name); }

static const struct {
    int id;
    const char *title;
    uint64_t *vmt;
    void *size, *name, *get, *set;
} k_lists[] = {
    { ID_ANALOG_MODE, "Analog Mode", g_ds_vmt_mode, (void *)ds_mode_size, (void *)ds_mode_name,
      (void *)get_mode, (void *)set_mode },
    { ID_ANALOG_BAND, "Band", g_ds_vmt_band, (void *)ds_band_size, (void *)ds_band_name,
      (void *)get_band, (void *)set_band },
    { ID_ANALOG_CH, "Channel", g_ds_vmt_ch, (void *)ds_ch_size, (void *)ds_ch_name,
      (void *)get_ch, (void *)set_ch },
    { ID_ANALOG_SHAPE, "Picture shape", g_ds_vmt_shape, (void *)ds_shape_size, (void *)ds_shape_name,
      (void *)get_shape, (void *)set_shape },
    { ID_ANALOG_REC, "Recording", g_ds_vmt_rec, (void *)ds_rec_size, (void *)ds_rec_name,
      (void *)get_rec, (void *)set_rec },
    { ID_ANALOG_STATUS, "Status line", g_ds_vmt_status, (void *)ds_status_size, (void *)ds_status_name,
      (void *)get_status_idx, (void *)set_status_idx },
    { ID_OPENIPC_MODE, "OpenIPC Mode", g_ds_vmt_openipc_mode, (void *)ds_openipc_mode_size,
      (void *)ds_openipc_mode_name, (void *)get_openipc_mode, (void *)set_openipc_mode },
    { ID_OPENIPC_CH, "WiFi channel", g_ds_vmt_openipc_ch, (void *)ds_openipc_ch_size,
      (void *)ds_openipc_ch_name, (void *)get_openipc_ch, (void *)set_openipc_ch },
};

/* Each SubMenuSelectorMenuItem (ROW_LIST) MUST have a child submenu containing a
 * RadioGroupMenuItem (ROW_OPTIONS) so clicking it renders the selectable options list. */
static void add_list(void *menu, const char *title, int id)
{
    void *item = g_add_item2(menu, g_ew_str(title), id);
    if (!item) return;
    void *page = g_add_submenu(item, g_ew_str(title), g_vmt_level3, g_ew_str(title));
    if (page) g_add_item2(page, g_ew_str(""), id | ID_OPTIONS);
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

    /* Avoid duplicate injection if DefineMenu runs twice. */
    int have_analog = 0, have_openipc = 0;
    int32_t n_items = *(int32_t *)((uint8_t *)settings_menu + 0x60);
    for (int32_t j = 0; j < n_items && j < 128; j++) {
        void *iw = g_arr_at((uint8_t *)settings_menu + 0x38, j);
        void *it = iw ? *(void **)((uint8_t *)iw + 0x20) : NULL;
        const int32_t id = it ? *(int32_t *)((uint8_t *)it + 0x40) : 0;
        if (id == ID_ANALOG_MENU) have_analog = 1;
        if (id == ID_OPENIPC_MENU) have_openipc = 1;
    }

    const int analog_installed = access(PATH_ANALOG_MARKER, R_OK) == 0;
    const int digital_installed = access(PATH_DIGITAL_MARKER, R_OK) == 0;

    if (analog_installed && !have_analog) {
        void *item_analog = g_add_item2(settings_menu, g_ew_str("Analog"), ID_ANALOG_MENU);
        if (!item_analog) return;
        void *sub_analog = g_add_submenu(item_analog, g_ew_str("Analog"), g_vmt_level3, g_ew_str("Analog FPV"));
        if (!sub_analog) return;

        if (g_action4)
            g_add_item2(sub_analog, g_ew_str("Start Analog"), ID_ANALOG_START);
        else
            add_list(sub_analog, "Analog Mode", ID_ANALOG_MODE);
        add_list(sub_analog, "Band", ID_ANALOG_BAND);
        add_list(sub_analog, "Channel", ID_ANALOG_CH);
        if (g_label4) g_add_item2(sub_analog, g_ew_str("Before you fly"), ID_ANALOG_LABEL);
        add_list(sub_analog, "Picture shape", ID_ANALOG_SHAPE);
        add_list(sub_analog, "Recording", ID_ANALOG_REC);
        if (g_switch4)
            g_add_item2(sub_analog, g_ew_str("Status line"), ID_ANALOG_STATUS);
        else
            add_list(sub_analog, "Status line", ID_ANALOG_STATUS);
        if (g_action4) g_add_item2(sub_analog, g_ew_str("Test picture"), ID_ANALOG_TEST);
        mlog("Appended native Settings > Analog menu with RadioGroup submenus!");
    }

    if (digital_installed && !have_openipc) {
        void *item_openipc = g_add_item2(settings_menu, g_ew_str("External OpenIPC"), ID_OPENIPC_MENU);
        if (!item_openipc) return;
        void *sub_openipc = g_add_submenu(item_openipc, g_ew_str("External OpenIPC"),
                                          g_vmt_level3, g_ew_str("External OpenIPC"));
        if (!sub_openipc) return;
        if (g_action4)
            g_add_item2(sub_openipc, g_ew_str("Start External OpenIPC"), ID_OPENIPC_START);
        else
            add_list(sub_openipc, "OpenIPC Mode", ID_OPENIPC_MODE);
        add_list(sub_openipc, "WiFi channel", ID_OPENIPC_CH);
        if (g_label4) g_add_item2(sub_openipc, g_ew_str("H.265 / RTL8812AU USB"), ID_OPENIPC_LABEL);
        mlog("Appended native Settings > External OpenIPC menu!");
    }
}

static void *hook_menu_item_data(void *coll, int id)
{
    if (id == ID_ANALOG_MENU)
        return g_submenu3(coll, g_ew_str("Analog"), ROW_SUBMENU, NULL);
    if (id == ID_ANALOG_START && g_action4)
        return g_action4(coll, start_title(), ROW_ACTION, NULL, make_obj(), (void *)start_analog);
    if (id == ID_ANALOG_TEST && g_action4)
        return g_action4(coll, g_ew_str("Test picture (6 s)"), ROW_ACTION, NULL, make_obj(), (void *)start_test);
    if (id == ID_OPENIPC_MENU)
        return g_submenu3(coll, g_ew_str("External OpenIPC"), ROW_SUBMENU, NULL);
    if (id == ID_OPENIPC_START && g_action4)
        return g_action4(coll, start_openipc_title(), ROW_ACTION, NULL, make_obj(), (void *)start_openipc);
    if (id == ID_OPENIPC_LABEL && g_label4) {
        ew_ref_t ref = { make_obj(), (void *)get_no_text, NULL };
        return g_label4(coll, g_ew_str("H.265 / RTL8812AU USB"), ROW_LABEL, &ref, NULL, NULL);
    }
    if (id == ID_ANALOG_LABEL && g_label4) {
        ew_ref_t ref = { make_obj(), (void *)get_no_text, NULL };
        return g_label4(coll, g_ew_str("Before you fly"), ROW_LABEL, &ref, NULL, NULL);
    }
    if (id == ID_ANALOG_STATUS && g_switch4) {
        ew_ref_t ref = { make_obj(), (void *)get_status, (void *)set_status };
        return g_switch4(coll, g_ew_str("Status line"), ROW_SWITCH, &ref, NULL, NULL);
    }
    for (size_t i = 0; i < sizeof k_lists / sizeof k_lists[0]; i++) {
        if ((id & ~ID_OPTIONS) != k_lists[i].id) continue;
        void *ds = make_ds(k_lists[i].vmt, k_lists[i].size, k_lists[i].name);
        ew_ref_t ref = { ds, k_lists[i].get, k_lists[i].set };
        return id & ID_OPTIONS ? g_radiogroup5(coll, NULL, ROW_OPTIONS, ds, &ref, NULL, NULL)
                               : g_selector5(coll, g_ew_str(k_lists[i].title), ROW_LIST, ds, &ref, NULL, NULL);
    }
    return g_orig_item(coll, id);
}

/* Satisfy OpenN3Display offline ELF64 validator */
__attribute__((visibility("default")))
int odji_mod_entry(void)
{
    return 0;
}

static char *guard_fmt_u64(char *dst, unsigned long val, char sep)
{
    char digits[24];
    size_t n = 0;
    do {
        digits[n++] = (char)('0' + (val % 10UL));
        val /= 10UL;
    } while (val);
    while (n) *dst++ = digits[--n];
    *dst++ = sep;
    return dst;
}

static int check_crash_guard(void)
{
    if (access(PATH_NO_MENU, F_OK) == 0) {
        mlog("Kill switch active — standing down");
        return 0;
    }
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0 || ts.tv_sec < 0) {
        mlog("clock_gettime failed — standing down");
        return 0;
    }
    unsigned long now = (unsigned long)ts.tv_sec;
    unsigned long my_pid = (unsigned long)getpid();
    int fd = open(PATH_MENU_GUARD, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0666);
    if (fd < 0) return 0;
    if (flock(fd, LOCK_EX) != 0) {
        close(fd);
        return 0;
    }
    char buf[80];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    unsigned long prev = 0, fails = 0, prev_pid = 0;
    if (n > 0) {
        buf[n] = '\0';
        char *end = NULL;
        prev = strtoul(buf, &end, 10);
        if (end && *end == ' ') fails = strtoul(end + 1, &end, 10);
        if (end && *end == ' ') prev_pid = strtoul(end + 1, &end, 10);
    }
    int recent = (prev > 0 && now >= prev && (now - prev) < 30UL);
    /* Ignore duplicate constructor calls within the same PID */
    if (recent && prev_pid == my_pid) {
        close(fd);
        return 1;
    }
    if (recent && fails >= 3UL) {
        close(fd);
        mlog("Crash guard tripped (3 quick restarts) — standing down to stock UI");
        return 0;
    }
    char *end = guard_fmt_u64(buf, now, ' ');
    end = guard_fmt_u64(end, recent ? (fails + 1UL) : 1UL, ' ');
    end = guard_fmt_u64(end, my_pid, '\n');
    size_t out_len = (size_t)(end - buf);
    int ok = (lseek(fd, 0, SEEK_SET) == 0 && write(fd, buf, out_len) == (ssize_t)out_len &&
              ftruncate(fd, (off_t)out_len) == 0);
    close(fd);
    return ok ? 1 : 0;
}

#define N3_GUARD_SUPPRESS_BG_RECORD_POLL 1
#include "n3_guard.h"

__attribute__((constructor))
static void mod_n3_menu_init(void)
{
    if (g_inited) return;
    int resolved = guard_resolve();
    /* Only activate inside dji_glasses */
    char exe[128] = {0};
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n <= 0 || !strstr(exe, "dji_glasses")) return;

    g_inited = 1;
    if (!check_crash_guard()) return;
    if (resolved) guard_arm();
    load_choice();

    g_ew_new_obj  = (fn_ew_new_obj_t)dlsym(RTLD_DEFAULT, "EwNewObjectIndirect");
    g_ew_str      = (fn_ew_str_ansi_t)dlsym(RTLD_DEFAULT, "EwNewStringAnsi");
    g_arr_at      = (fn_arr_at_t)dlsym(RTLD_DEFAULT, "MxContainerDynamicArray_At");
    g_add_item2   = (fn_add_item2_t)dlsym(RTLD_DEFAULT, "MxMenuDefinitionMenu_AddItem2");
    g_add_submenu = (fn_add_submenu_t)dlsym(RTLD_DEFAULT, "MxMenuDefinitionMenuItem_AddSubMenu");
    g_submenu3    = (fn_submenu3_t)dlsym(RTLD_DEFAULT, "MxMenuDefinitionItemCollection_SubMenu3");
    g_selector5   = (fn_selector5_t)dlsym(RTLD_DEFAULT, "MxMenuDefinitionItemCollection_Selector5");
    g_radiogroup5 = (fn_selector5_t)dlsym(RTLD_DEFAULT, "MxMenuDefinitionItemCollection_RadioGroup5");
    g_action4     = (fn_action4_t)dlsym(RTLD_DEFAULT, "MxMenuDefinitionItemCollection_Action4");
    g_switch4     = (fn_ref_row4_t)dlsym(RTLD_DEFAULT, "MxMenuDefinitionItemCollection_Switch4");
    g_label4      = (fn_ref_row4_t)dlsym(RTLD_DEFAULT, "MxMenuDefinitionItemCollection_Label4");
    g_ew_cast     = (fn_cast_t)dlsym(RTLD_DEFAULT, "EwCastObject");
    g_set_caption = (fn_set_caption_t)dlsym(RTLD_DEFAULT, "MxBindableMenuItem__OnSetCaption");
    g_vmt_item    = dlsym(RTLD_DEFAULT, "__vmt_MxBindableMenuItem");
    g_vmt_level3  = dlsym(RTLD_DEFAULT, "__vmt_DuThemedControlsLevel3Menu");
    g_vmt_selds   = (const uint64_t *)dlsym(RTLD_DEFAULT, "__vmt_MxBindableMenuItemSelectorDataSource");
    uint64_t *vmt_coll = (uint64_t *)dlsym(RTLD_DEFAULT, "__vmt_DuMenuItemsItemCollection");

    if (!g_ew_new_obj || !g_ew_str || !g_arr_at || !g_add_item2 || !g_add_submenu ||
        !g_submenu3 || !g_selector5 || !g_radiogroup5 || !g_vmt_level3 || !g_vmt_selds || !vmt_coll) {
        mlog("Missing Embedded Wizard symbol(s) — standing down safely");
        return;
    }

    if (!g_action4) mlog("Action4 missing: Start Analog is the Analog Mode list");
    if (!g_switch4) mlog("Switch4 missing: Status line is a list");
    if (!g_label4) mlog("Label4 missing: no Before you fly label");
    if (!g_ew_cast || !g_set_caption || !g_vmt_item) mlog("OnSetCaption missing: a pressed button keeps its text");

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
