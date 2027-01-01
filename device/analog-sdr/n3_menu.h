/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The in-flight menu: pages, keys and state. No drawing, files, commands or clock. */
#ifndef N3_MENU_H
#define N3_MENU_H
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef enum { MK_UP, MK_DOWN, MK_LEFT, MK_RIGHT, MK_OK, MK_BACK } menu_key_t;
/* MORE holds the groups PICTURE and FILTERS, and what the receiver runs with. */
typedef enum { MP_CLOSED, MP_LOADING, MP_NOSTICK, MP_MAIN, MP_CHANNEL, MP_MORE, MP_PICTURE, MP_FILTERS,
               MP_ASK_SCAN, MP_ASK_LEAVE } menu_page_t;
typedef enum { SET_ASPECT, SET_SATURATION, SET_BW, SET_STANDARD, SET_STATUS_LINE,
               SET_AUTOLEVEL, SET_ANTENNA, SET_VSIGN,
               /* picture tuning: levels neutral, the two filters on by default (MENU_*_DEFAULT) */
               SET_BRIGHTNESS, SET_CONTRAST, SET_SHARPNESS, SET_GAMMA, SET_DESPIKE, SET_MONO_COMB,
               /* Advanced: radio bandwidth for the next start, and the two weak-signal decoder filters */
               SET_RF_BW, SET_CHROMA_SMOOTH, SET_WEAK_ADAPT,
               /* Start in Analog (More, next to Back): after a power-off in Analog, the next boot goes back to it */
               SET_BOOT_ANALOG,
               SET_COUNT } menu_setting_t;
typedef enum { ACT_NONE, ACT_TUNE, ACT_SCAN, ACT_LEAVE, ACT_RECORD, ACT_SET } menu_act_t;
/* Antenna setting, in the order the menu steps through. DUAL combines ANT2+ANT3; QUAD combines all 4 chains and
 * is the default. The receiver runs QUAD as DUAL with radio hooks that lack 4-antenna support, and one antenna at
 * 20 MHz with hooks that combine none there; the setting itself is kept (s2_sdr_daemon_n3.c ant_in_use). */
enum { ANT_AUTO, ANT_2, ANT_3, ANT_DUAL, ANT_QUAD, ANT_MODES, ANT_DEFAULT = ANT_QUAD };
typedef struct { menu_act_t act; menu_setting_t set; int delta, band, ch; } menu_action;
typedef struct {
    menu_page_t page; int row, col;   /* the selected tile on the page */
    int band, ch;                     /* channel page cursor, 0-based, R F E B A */
    int cur_band, cur_ch;             /* tuned channel; cur_band -1: not in the grid */
    int stick, quick;                 /* quick: channel page opened by a joystick push; 2: moved since */
    uint64_t no_stick_since, ok_after, last_key;
} n3_menu;
#define MENU_NO_STICK_US 60000000ULL
#define MENU_OK_GUARD_US 500000ULL
#define MENU_QUICK_US 5000000ULL
#define MENU_BANDS 5
#define MENU_CHANNELS 8
/* Streak filter and Mono comb filter start on, as the receiver's own g_despike / g_mono_comb do
 * (ANALOG_RESEARCH.md section 36). Brightness, contrast, gamma and sharpness start at 0. */
#define MENU_DESPIKE_DEFAULT 1
#define MENU_MONO_COMB_DEFAULT 1
/* Weak-signal adapt starts on (g_weak_adapt=1). Chroma smooth and Auto level start on in the menu, not in the receiver:
 * the renderer sends them at its start. Bandwidth starts at 20 MHz (bw code 5); 10 MHz (4) is
 * picked for the next start, never changed while streaming. */
#define MENU_CHROMA_SMOOTH_DEFAULT 1
#define MENU_AUTO_LEVEL_DEFAULT 1
#define MENU_WEAK_ADAPT_DEFAULT 1
/* Start in Analog (analog.conf boot_analog=; More > Start in Analog). Off: the goggles start in DJI's own picture as
 * before. On: switched off during Analog (not left with Leave Analog or a held BACK), the next boot starts Analog again
 * on the channel in choice.conf (n3_menu_supervisor.sh boot_analog_start, the marker /data/dji/analog/boot_analog). */
#define MENU_BOOT_ANALOG_DEFAULT 0
#define MENU_RF_BW_DEFAULT 5
/* What a tile does: a setting (menu_setting_t), or one of these. */
enum { TILE_CHANNEL = SET_COUNT, TILE_RECORD, TILE_FIND, TILE_MORE, TILE_LEAVE, TILE_PICTURE,
       TILE_FILTERS, TILE_BACK, TILE_STAY, TILE_YES, TILE_NONE = 0xFF };
/* The pages of tiles: rows of one or two. */
#define MENU_MAX_ROWS 5
typedef uint8_t menu_row_t[2];
static const menu_row_t k_page_main[] = { { TILE_CHANNEL, TILE_NONE }, { TILE_RECORD, TILE_FIND },
                                          { SET_ASPECT, SET_STATUS_LINE },
                                          { TILE_MORE, TILE_LEAVE } };
/* Bandwidth has a row to itself: its long texts need the width. */
static const menu_row_t k_page_more[] = { { TILE_PICTURE, TILE_FILTERS }, { SET_ANTENNA, TILE_NONE },
                                          { SET_RF_BW, TILE_NONE }, { TILE_BACK, SET_BOOT_ANALOG } };
static const menu_row_t k_page_picture[] = { { SET_BRIGHTNESS, SET_CONTRAST }, { SET_SHARPNESS, SET_GAMMA },
                                             { SET_SATURATION, SET_AUTOLEVEL }, { SET_BW, SET_STANDARD },
                                             { TILE_BACK, SET_VSIGN } };
static const menu_row_t k_page_filters[] = { { SET_DESPIKE, SET_MONO_COMB }, { SET_CHROMA_SMOOTH, SET_WEAK_ADAPT },
                                             { TILE_BACK, TILE_NONE } };
static const menu_row_t k_page_ask[] = { { TILE_STAY, TILE_YES } };
static const menu_row_t k_page_nostick[] = { { TILE_RECORD, TILE_NONE } };

static const menu_row_t *menu_page_rows(menu_page_t page, int *rows)
{
#define MENU_PAGE(t) (*rows = (int)(sizeof t / sizeof t[0]), t)
    switch (page) {
    case MP_MAIN: return MENU_PAGE(k_page_main);
    case MP_MORE: return MENU_PAGE(k_page_more);
    case MP_PICTURE: return MENU_PAGE(k_page_picture);
    case MP_FILTERS: return MENU_PAGE(k_page_filters);
    case MP_ASK_SCAN: case MP_ASK_LEAVE: return MENU_PAGE(k_page_ask);
    case MP_NOSTICK: return MENU_PAGE(k_page_nostick);
    default: *rows = 0; return NULL;
    }
#undef MENU_PAGE
}

/* Rows of tiles on a page; 0 on pages without tiles (channel grid, loading). */
static int menu_rows(menu_page_t page)
{
    int rows;
    menu_page_rows(page, &rows);
    return rows;
}

static int menu_tile(menu_page_t page, int row, int col)
{
    int rows;
    const menu_row_t *t = menu_page_rows(page, &rows);
    return t && row >= 0 && row < rows && col >= 0 && col < 2 ? t[row][col] : TILE_NONE;
}

static int menu_cols(menu_page_t page, int row)
{
    return menu_tile(page, row, 0) == TILE_NONE ? 0 : menu_tile(page, row, 1) == TILE_NONE ? 1 : 2;
}

/* The page above one, and the tile there that opens it. */
static menu_page_t menu_parent(menu_page_t page, int *tile)
{
    switch (page) {
    case MP_CHANNEL: *tile = TILE_CHANNEL; return MP_MAIN;
    case MP_MORE: *tile = TILE_MORE; return MP_MAIN;
    case MP_ASK_SCAN: *tile = TILE_FIND; return MP_MAIN;
    case MP_ASK_LEAVE: *tile = TILE_LEAVE; return MP_MAIN;
    case MP_PICTURE: *tile = TILE_PICTURE; return MP_MORE;
    case MP_FILTERS: *tile = TILE_FILTERS; return MP_MORE;
    default: *tile = TILE_NONE; return MP_CLOSED;
    }
}

/* What the bottom left corner calls the antennas the receiver runs (status ant_active=), for the
 * Antenna setting. Returns 2 for Quad, 1 for Dual, 0 for one antenna. With Auto set, the antenna Auto
 * picked; anything unknown says the setting itself. */
static int menu_ant_label(int setting, const char *active, char out[8])
{
    static const char *const name[ANT_MODES] = { "Auto", "Ant 2", "Ant 3", "Dual", "Quad" };
    static const int kind[ANT_MODES] = { 0, 0, 0, 1, 2 };
    if (setting < 0 || setting >= ANT_MODES) setting = ANT_DEFAULT;
    int run = -1;
    if (!active) active = "";
    if (!strcmp(active, "QUAD4R")) run = ANT_QUAD;
    else if (!strcmp(active, "DUAL2+3")) run = ANT_DUAL;
    else if (!strcmp(active, "ANT2")) run = ANT_2;
    else if (!strcmp(active, "ANT3")) run = ANT_3;
    else if (!strcmp(active, "RX0") || !strcmp(active, "RX1")) run = ANT_AUTO;
    if (setting == ANT_AUTO) {
        snprintf(out, 8, "%s", run == ANT_2 ? "Auto 2" : run == ANT_3 ? "Auto 3" : "Auto");
        return 0;
    }
    if (run < 0) run = setting;
    snprintf(out, 8, "%s", name[run]);
    return kind[run];
}

/* The antennas lit on the goggles drawing, found by covering one at a time with foil: for the pilot, Ant2 is
 * the one on top at the right, Ant3 the one on top at the left (the numbers printed next to the patches are not
 * these). RX0 is the patch at the left and RX1 the one at the right: likely, not certain yet. */
enum { ANTS_2 = 1, ANTS_3 = 2, ANTS_RX0 = 4, ANTS_RX1 = 8, ANTS_ALL = 15 };
static unsigned menu_ants(int setting, const char *active)
{
    static const struct { const char *active; unsigned ants; } run[] = {
        { "QUAD4R", ANTS_ALL }, { "DUAL2+3", ANTS_2 | ANTS_3 },
        { "ANT2", ANTS_2 }, { "ANT3", ANTS_3 }, { "RX0", ANTS_RX0 }, { "RX1", ANTS_RX1 },
    };
    for (unsigned i = 0; active && i < sizeof run / sizeof run[0]; i++)
        if (!strcmp(active, run[i].active)) return run[i].ants;
    switch (setting) {
    case ANT_AUTO: return 0;
    case ANT_2: return ANTS_2;
    case ANT_3: return ANTS_3;
    case ANT_DUAL: return ANTS_2 | ANTS_3;
    default: return ANTS_ALL;
    }
}

/* The antennas of the picture on screen, as status ant_active= names them, from its ant_sel and hud_meta (Auto: bits
 * 0-1 are its chain, bit 27 says the word is filled in). "": not known. */
static const char *menu_ant_live(uint32_t ant_sel, uint32_t hud_meta)
{
    static const char *const name[] = { "ANT2", "ANT3", "RX0", "RX1", "DUAL2+3", "QUAD4R" };
    if (!ant_sel) return hud_meta & (1u << 27) ? name[hud_meta & 3u] : "";
    return ant_sel <= sizeof name / sizeof name[0] ? name[ant_sel - 1] : "";
}

/* What the receiver's bw_note= says (s2_sdr_daemon_n3.c bw_note). */
typedef enum { RFN_OK, RFN_REFUSED, RFN_NO_HOOK, RFN_ONE, RFN_TWO, RFN_FOUR } menu_rf_note_t;
static menu_rf_note_t menu_rf_note(const char *word)
{
    if (!strcmp(word, "refused")) return RFN_REFUSED;
    if (!strcmp(word, "no_hook")) return RFN_NO_HOOK;
    if (!strcmp(word, "one_antenna") || !strcmp(word, "ant_refused")) return RFN_ONE;
    if (!strcmp(word, "two_antennas")) return RFN_TWO;
    if (!strcmp(word, "four_antennas")) return RFN_FOUR;
    return RFN_OK;   /* also "bench_guarded": the bench flag is no choice of the menu */
}

/* The Bandwidth tile: what runs now, and what the next start does when that differs. After 20 MHz was picked and did
 * not run, it says so: "next start" would promise the same start for ever. */
static const char *menu_bw_value(int wide_now, int wide_next, menu_rf_note_t note)
{
    if (wide_next && note == RFN_REFUSED) return wide_now ? "20 MHz failed" : "10 MHz, 20 failed";
    if (wide_next && !wide_now && note == RFN_NO_HOOK) return "10 MHz only";
    if (wide_next == wide_now) return wide_now ? "20 MHz" : "10 MHz";
    return wide_next ? "20 MHz next start" : "10 MHz next start";
}

/* The Antenna tile: the setting, and at 20 MHz how many antennas run when that is another number. */
static const char *menu_ant_value(int setting, menu_rf_note_t note)
{
    static const char *const name[ANT_MODES] = { "Auto", "2", "3", "Dual", "Quad" };
    if (setting < 0 || setting >= ANT_MODES) setting = ANT_DEFAULT;
    if (setting == ANT_DUAL) return note == RFN_ONE ? "Dual, 1 now" : note == RFN_FOUR ? "Dual, 4 now" : "Dual";
    if (setting == ANT_QUAD) return note == RFN_ONE ? "Quad, 1 now" : note == RFN_TWO ? "Quad, 2 now" : "Quad";
    return name[setting];
}

/* The setting for menu_ant_label(): with no ant_active= yet, the corner names what is going to run. */
static int menu_ant_expected(int setting, const char *active, menu_rf_note_t note)
{
    if ((setting != ANT_DUAL && setting != ANT_QUAD) || (active && active[0])) return setting;
    return note == RFN_ONE ? ANT_AUTO : note == RFN_TWO ? ANT_DUAL : note == RFN_FOUR ? ANT_QUAD : setting;
}

static void menu_open(n3_menu *m, menu_page_t page)
{
    m->page = page;
    m->row = m->col = 0;
    m->quick = 0;
    if (page == MP_CHANNEL) {
        m->band = m->cur_band < 0 ? 0 : m->cur_band;
        m->ch = m->cur_band < 0 ? 0 : m->cur_ch;
    }
}

static void menu_init(n3_menu *m, int band, int ch, uint64_t now)
{
    *m = (n3_menu){ .cur_band = band, .cur_ch = ch, .no_stick_since = now };
}

/* The channel the receiver is on now. An open channel page keeps its cursor. */
static void menu_tuned(n3_menu *m, int band, int ch)
{
    m->cur_band = band;
    m->cur_ch = ch;
}

/* A loading screen that waited long enough becomes the page without a joystick;
 * a channel page opened by a push goes away again. */
static void menu_tick(n3_menu *m, uint64_t now)
{
    if (m->page == MP_LOADING && now - m->no_stick_since >= MENU_NO_STICK_US) {
        menu_open(m, MP_NOSTICK);
        m->ok_after = now + MENU_OK_GUARD_US;
    }
    if (m->page == MP_CHANNEL && m->quick && now - m->last_key >= MENU_QUICK_US) m->page = MP_CLOSED;
}

/* Call on every poll. Only a change does something. */
static void menu_stick(n3_menu *m, int present, uint64_t now)
{
    if (!present == !m->stick) return;
    m->stick = !!present;
    if (!present) m->no_stick_since = now;
    if (m->page == MP_CLOSED) return;
    menu_open(m, present ? MP_MAIN : MP_LOADING);
    /* The thumb may still be pressing OK at the loading screen. */
    if (present) m->ok_after = now + MENU_OK_GUARD_US;
}

/* Up one page, onto the tile that opened this one; the first page, a pushed channel page and the
 * pages without a joystick close. */
static menu_action menu_back(n3_menu *m)
{
    int tile = TILE_NONE;
    const menu_page_t up = m->quick ? MP_CLOSED : menu_parent(m->page, &tile);
    m->page = up;
    m->row = m->col = 0;
    m->quick = 0;
    for (int r = 0; r < menu_rows(up); r++)
        for (int c = 0; c < menu_cols(up, r); c++)
            if (menu_tile(up, r, c) == tile) { m->row = r; m->col = c; }
    return (menu_action){ ACT_NONE, SET_COUNT, 0, 0, 0 };
}

/* Linux key code to menu key, 0 for any other. dji_glasses sends the joystick turned by 180 degrees, and
 * DJI's own menu turns it back with a table for the model (zv300_gui_input.json), so this does too. */
static int menu_key_of(unsigned code, menu_key_t *key)
{
    switch (code) {
    case 103: *key = MK_DOWN; return 1;           /* KEY_UP */
    case 108: *key = MK_UP; return 1;             /* KEY_DOWN */
    case 105: *key = MK_RIGHT; return 1;          /* KEY_LEFT */
    case 106: *key = MK_LEFT; return 1;           /* KEY_RIGHT */
    case 28: case 352: *key = MK_OK; return 1;    /* KEY_ENTER, KEY_OK */
    case 158: case 1: *key = MK_BACK; return 1;   /* KEY_BACK, KEY_ESC */
    default: return 0;
    }
}

static menu_action menu_key(n3_menu *m, menu_key_t key, uint64_t now)
{
    menu_action a = { ACT_NONE, SET_COUNT, 0, 0, 0 };
    const int side = (key == MK_RIGHT) - (key == MK_LEFT), down = (key == MK_DOWN) - (key == MK_UP);
    m->last_key = now;
    if (key == MK_BACK) return menu_back(m);
    if (key == MK_OK && now < m->ok_after) {
        m->ok_after = now + MENU_OK_GUARD_US; /* still hammering OK */
        return a;
    }
    if (key != MK_OK && !m->stick) return a;

    switch (m->page) {
    case MP_CLOSED:
        if (key == MK_OK) {
            menu_open(m, m->stick ? MP_MAIN : MP_LOADING);
            menu_tick(m, now);
        } else {
            menu_open(m, MP_CHANNEL);
            m->quick = 1;
        }
        return a;
    case MP_LOADING:
        return a;
    case MP_NOSTICK:
        if (key == MK_OK) a.act = ACT_RECORD;
        return a;
    case MP_CHANNEL:
        if (key != MK_OK) {
            m->band = (m->band + MENU_BANDS + down) % MENU_BANDS;
            m->ch = (m->ch + MENU_CHANNELS + side) % MENU_CHANNELS;
            if (m->quick) m->quick = 2;
            return a;
        }
        /* A stray push and OK must not change the channel, wherever the cursor started. */
        if (m->quick != 1 && (m->band != m->cur_band || m->ch != m->cur_ch)) {
            a.act = ACT_TUNE;
            a.band = m->band;
            a.ch = m->ch;
        }
        m->page = MP_CLOSED;
        return a;
    default:
        break;
    }

    const int rows = menu_rows(m->page);
    if (!rows) return a;
    if (down) {
        m->row = (m->row + rows + down) % rows;
        if (m->col >= menu_cols(m->page, m->row)) m->col = menu_cols(m->page, m->row) - 1;
        return a;
    }
    if (side) {
        const int cols = menu_cols(m->page, m->row);
        m->col = (m->col + cols + side) % cols;
        return a;
    }
    const int kind = menu_tile(m->page, m->row, m->col);
    if (kind < SET_COUNT) {
        a.act = ACT_SET;
        a.set = (menu_setting_t)kind;
        a.delta = 1;
        return a;
    }
    switch (kind) {
    case TILE_CHANNEL: menu_open(m, MP_CHANNEL); break;
    case TILE_RECORD: a.act = ACT_RECORD; break;
    case TILE_FIND: menu_open(m, MP_ASK_SCAN); break;
    case TILE_MORE: menu_open(m, MP_MORE); break;
    case TILE_LEAVE: menu_open(m, MP_ASK_LEAVE); break;
    case TILE_PICTURE: menu_open(m, MP_PICTURE); break;
    case TILE_FILTERS: menu_open(m, MP_FILTERS); break;
    case TILE_BACK: case TILE_STAY: return menu_back(m);
    case TILE_YES:
        a.act = m->page == MP_ASK_SCAN ? ACT_SCAN : ACT_LEAVE;
        m->page = MP_CLOSED;
        break;
    default: break;
    }
    return a;
}
#endif
