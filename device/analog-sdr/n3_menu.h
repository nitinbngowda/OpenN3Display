/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The in-flight menu: pages, keys and state. No drawing, files, commands or clock. */
#ifndef N3_MENU_H
#define N3_MENU_H
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef enum { MK_UP, MK_DOWN, MK_LEFT, MK_RIGHT, MK_OK, MK_BACK } menu_key_t;
/* MORE holds the three groups PICTURE, FILTERS and RECEIVER. */
typedef enum { MP_CLOSED, MP_LOADING, MP_NOSTICK, MP_MAIN, MP_CHANNEL, MP_MORE, MP_PICTURE, MP_FILTERS,
               MP_RECEIVER, MP_CLIPS, MP_ASK_SCAN, MP_ASK_LEAVE } menu_page_t;
typedef enum { SET_ASPECT, SET_SATURATION, SET_BW, SET_STANDARD, SET_STATUS_LINE,
               SET_FORMAT, SET_DECODER, SET_AUTOLEVEL, SET_ANTENNA, SET_VSIGN,
               /* picture tuning: levels neutral, the two filters on by default (MENU_*_DEFAULT) */
               SET_BRIGHTNESS, SET_CONTRAST, SET_SHARPNESS, SET_GAMMA, SET_DESPIKE, SET_MONO_COMB,
               /* Advanced: radio bandwidth for the next start, and the two weak-signal decoder filters */
               SET_RF_BW, SET_CHROMA_SMOOTH, SET_WEAK_ADAPT, SET_LOW_LATENCY,
               SET_COUNT } menu_setting_t;
typedef enum { ACT_NONE, ACT_TUNE, ACT_SCAN, ACT_LEAVE, ACT_RECORD, ACT_SET,
               ACT_CLIPS_LIST, ACT_CLIP_STEP, ACT_CLIP_PLAY } menu_act_t;
/* Antenna setting, in the order the menu steps through. DUAL combines ANT2+ANT3; QUAD combines all 4 chains and
 * is the default. The receiver runs QUAD as DUAL with radio hooks that lack 4-antenna support, and on one antenna
 * at 20 MHz; the setting itself is kept, so 10 MHz brings QUAD back (s2_sdr_daemon_n3.c ant_in_use). */
enum { ANT_AUTO, ANT_2, ANT_3, ANT_DUAL, ANT_QUAD, ANT_MODES, ANT_DEFAULT = ANT_QUAD };
/* Low Latency Mode. Ultra also sends the upper rows of a field before the lower ones are decoded (n3_beam.h). */
enum { LOW_LATENCY_OFF, LOW_LATENCY_STANDARD, LOW_LATENCY_ULTRA, LOW_LATENCY_MODES };
typedef struct { menu_act_t act; menu_setting_t set; int delta, band, ch; } menu_action;
typedef struct {
    menu_page_t page; int row, col;   /* the selected tile on the page */
    int low_latency;                  /* LOW_LATENCY_* */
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
/* Weak-signal adapt starts on (g_weak_adapt=1); Chroma smooth starts off (g_chroma_smooth=0) to preserve CPU
 * headroom at 60 fps and can be toggled on in Advanced. Bandwidth starts at 10 MHz (bw code 4); 20 MHz (5) is
 * picked for the next start, never changed while streaming. */
#define MENU_CHROMA_SMOOTH_DEFAULT 0
#define MENU_WEAK_ADAPT_DEFAULT 1
#define MENU_RF_BW_DEFAULT 4
/* What a tile does: a setting (menu_setting_t), or one of these. */
enum { TILE_CHANNEL = SET_COUNT, TILE_RECORD, TILE_FIND, TILE_CLIPS, TILE_MORE, TILE_LEAVE, TILE_PICTURE,
       TILE_FILTERS, TILE_RECEIVER, TILE_BACK, TILE_STAY, TILE_YES, TILE_NONE = 0xFF };
/* The pages of tiles: rows of one or two. */
#define MENU_MAX_ROWS 5
typedef uint8_t menu_row_t[2];
static const menu_row_t k_page_main[] = { { TILE_CHANNEL, TILE_NONE }, { TILE_RECORD, TILE_FIND },
                                          { SET_ASPECT, TILE_CLIPS },
                                          { TILE_MORE, TILE_LEAVE } };
static const menu_row_t k_page_more[] = { { TILE_PICTURE, TILE_FILTERS }, { TILE_RECEIVER, SET_FORMAT },
                                          { SET_SATURATION, SET_STATUS_LINE }, { TILE_BACK, SET_LOW_LATENCY } };
static const menu_row_t k_page_picture[] = { { SET_BRIGHTNESS, SET_CONTRAST }, { SET_SHARPNESS, SET_GAMMA },
                                             { SET_BW, SET_STANDARD }, { TILE_BACK, TILE_NONE } };
static const menu_row_t k_page_filters[] = { { SET_DESPIKE, SET_MONO_COMB }, { SET_CHROMA_SMOOTH, SET_WEAK_ADAPT },
                                             { TILE_BACK, TILE_NONE } };
static const menu_row_t k_page_receiver[] = { { SET_ANTENNA, SET_DECODER }, { SET_AUTOLEVEL, SET_VSIGN },
                                              { SET_RF_BW, TILE_NONE }, { TILE_BACK, TILE_NONE } };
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
    case MP_RECEIVER: return MENU_PAGE(k_page_receiver);
    case MP_ASK_SCAN: case MP_ASK_LEAVE: return MENU_PAGE(k_page_ask);
    case MP_NOSTICK: return MENU_PAGE(k_page_nostick);
    default: *rows = 0; return NULL;
    }
#undef MENU_PAGE
}

/* Rows of tiles on a page; 0 on pages without tiles (channel grid, clips, loading). */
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
    case MP_CLIPS: *tile = TILE_CLIPS; return MP_MAIN;
    case MP_ASK_SCAN: *tile = TILE_FIND; return MP_MAIN;
    case MP_ASK_LEAVE: *tile = TILE_LEAVE; return MP_MAIN;
    case MP_PICTURE: *tile = TILE_PICTURE; return MP_MORE;
    case MP_FILTERS: *tile = TILE_FILTERS; return MP_MORE;
    case MP_RECEIVER: *tile = TILE_RECEIVER; return MP_MORE;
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

static int menu_low_latency_locked(const n3_menu *m, int kind)
{
    return (m->low_latency && (kind == SET_STATUS_LINE || kind == SET_DECODER ||
                               kind == SET_CHROMA_SMOOTH || kind == SET_DESPIKE)) ||
           (m->low_latency == LOW_LATENCY_ULTRA && kind == SET_ANTENNA);
}

/* Ultra always runs on Dual: a change of antenna holds the picture for about 60 ms, and Auto makes one just when the signal is
 * bad. The setting stays for the other modes. Quad needs no change, the receiver runs it as Dual. */
static int menu_antenna(const n3_menu *m, int setting)
{
    return m->low_latency == LOW_LATENCY_ULTRA && setting != ANT_QUAD ? ANT_DUAL : setting;
}

/* Low Latency Mode runs Quad as Dual (s2_sdr_daemon_n3.c). The setting stays, so Quad is back when the mode ends, and OK
 * still steps to the antennas the mode can use: only Quad itself is shown as locked. */
static int menu_quad_locked(const n3_menu *m, int kind, const char *value)
{
    return m->low_latency && kind == SET_ANTENNA && value && !strcmp(value, "Quad");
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
    case MP_CLIPS:
        if (down) {
            a.act = ACT_CLIP_STEP;
            a.delta = down;
        } else if (key == MK_OK) a.act = ACT_CLIP_PLAY;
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
        if (menu_low_latency_locked(m, kind)) return a;
        a.act = ACT_SET;
        a.set = (menu_setting_t)kind;
        a.delta = 1;
        return a;
    }
    switch (kind) {
    case TILE_CHANNEL: menu_open(m, MP_CHANNEL); break;
    case TILE_RECORD: a.act = ACT_RECORD; break;
    case TILE_FIND: menu_open(m, MP_ASK_SCAN); break;
    case TILE_CLIPS: menu_open(m, MP_CLIPS); a.act = ACT_CLIPS_LIST; break;
    case TILE_MORE: menu_open(m, MP_MORE); break;
    case TILE_LEAVE: menu_open(m, MP_ASK_LEAVE); break;
    case TILE_PICTURE: menu_open(m, MP_PICTURE); break;
    case TILE_FILTERS: menu_open(m, MP_FILTERS); break;
    case TILE_RECEIVER: menu_open(m, MP_RECEIVER); break;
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
