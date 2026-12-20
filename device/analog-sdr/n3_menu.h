/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The in-flight menu: pages, keys and state. No drawing, files, commands or clock. */
#ifndef N3_MENU_H
#define N3_MENU_H
#include <stdint.h>

typedef enum { MK_UP, MK_DOWN, MK_LEFT, MK_RIGHT, MK_OK, MK_BACK } menu_key_t;
typedef enum { MP_CLOSED, MP_LOADING, MP_NOSTICK, MP_MAIN, MP_CHANNEL, MP_PICTURE,
               MP_RECORDINGS, MP_ADVANCED, MP_ASK_SCAN, MP_ASK_LEAVE,
               MP_OPENIPC_DETAILS } menu_page_t;
typedef enum { SET_ASPECT, SET_SATURATION, SET_BW, SET_STANDARD, SET_STATUS_LINE,
               SET_FORMAT, SET_DECODER, SET_AUTOLEVEL, SET_ANTENNA, SET_VSIGN,
               /* picture tuning: levels neutral, the two filters on by default (MENU_*_DEFAULT) */
               SET_BRIGHTNESS, SET_CONTRAST, SET_SHARPNESS, SET_GAMMA, SET_DESPIKE, SET_MONO_COMB,
               /* Advanced: radio bandwidth for the next start, and the two weak-signal decoder filters */
               SET_RF_BW, SET_CHROMA_SMOOTH, SET_WEAK_ADAPT,
               SET_COUNT } menu_setting_t;
typedef enum { ACT_NONE, ACT_TUNE, ACT_SCAN, ACT_LEAVE, ACT_RECORD, ACT_SET,
               ACT_CLIPS_LIST, ACT_CLIP_STEP, ACT_CLIP_PLAY } menu_act_t;
/* Antenna setting, in the order the menu steps through. DUAL combines ANT2+ANT3; QUAD combines all 4 chains and
 * is the default. The receiver runs QUAD as DUAL with radio hooks that lack 4-antenna support, and on one antenna
 * at 20 MHz; the setting itself is kept, so 10 MHz brings QUAD back (s2_sdr_daemon_n3.c ant_in_use). */
enum { ANT_AUTO, ANT_2, ANT_3, ANT_DUAL, ANT_QUAD, ANT_MODES, ANT_DEFAULT = ANT_QUAD };
/* The same state machine drives both receivers. Analog is the default so every
 * existing caller and test keeps its page contents and channel grid. */
typedef enum { MENU_ANALOG, MENU_OPENIPC } menu_profile_t;
typedef struct { menu_act_t act; menu_setting_t set; int delta, band, ch; } menu_action;
typedef struct {
    menu_page_t page; int row;        /* row: selected row on the page */
    int main_row;                     /* where Back returns to on the main page */
    int band, ch;                     /* channel page cursor, 0-based, R F E B A */
    int cur_band, cur_ch;             /* tuned channel; cur_band -1: not in the grid */
    int stick, quick;                 /* quick: channel page opened by a joystick push; 2: moved since */
    uint64_t no_stick_since, ok_after, last_key;
    menu_profile_t profile;           /* appended: an empty n3_menu stays Analog */
} n3_menu;
#define MENU_NO_STICK_US 60000000ULL
#define MENU_OK_GUARD_US 500000ULL
#define MENU_QUICK_US 5000000ULL
#define MENU_BANDS 5
#define MENU_CHANNELS 8
#define MENU_OPENIPC_CHANNELS 5
static const int k_menu_openipc_channels[MENU_OPENIPC_CHANNELS] = { 149, 153, 157, 161, 165 };
static int menu_openipc_index(int channel)
{
    for (int i = 0; i < MENU_OPENIPC_CHANNELS; i++)
        if (k_menu_openipc_channels[i] == channel) return i;
    return -1;
}
static unsigned menu_openipc_mhz(int channel)
{
    switch (channel) {
    case 149: return 5745;
    case 153: return 5765;
    case 157: return 5785;
    case 161: return 5805;
    case 165: return 5825;
    default: return 0;
    }
}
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
/* Rows a settings page shows at once: the panel ends above the HUD (n3_ui_draw.h, UI_ROW_H). Longer pages scroll. */
#define MENU_PAGE_ROWS 8

/* What each row of a settings page changes; the main page's rows are MAIN_*. */
enum { ROW_CLIPS = SET_COUNT,
       ROW_OPENIPC_RSSI, ROW_OPENIPC_VIDEO, ROW_OPENIPC_WFB, ROW_OPENIPC_LOST,
       ROW_OPENIPC_FEC, ROW_OPENIPC_HEVC, ROW_OPENIPC_DECODER, ROW_OPENIPC_ERRORS };
#define OPENIPC_DETAIL_ROWS 8
/* A page with more than MENU_PAGE_ROWS rows scrolls (menu_first_row). */
static const uint8_t k_menu_picture[] = { SET_ASPECT, SET_SATURATION, SET_BRIGHTNESS, SET_CONTRAST, SET_SHARPNESS,
                                          SET_BW, SET_STANDARD, SET_STATUS_LINE };
static const uint8_t k_menu_recordings[] = { SET_FORMAT, ROW_CLIPS };
static const uint8_t k_menu_advanced[] = { SET_DECODER, SET_AUTOLEVEL, SET_GAMMA, SET_DESPIKE, SET_MONO_COMB,
                                           SET_CHROMA_SMOOTH, SET_WEAK_ADAPT, SET_ANTENNA, SET_RF_BW, SET_VSIGN };
enum { MAIN_RECORD, MAIN_CHANNEL, MAIN_SCAN, MAIN_PICTURE, MAIN_RECORDINGS, MAIN_ADVANCED, MAIN_LEAVE, MAIN_ROWS };
enum { OMAIN_CHANNEL, OMAIN_DETAILS, OMAIN_STATUS, OMAIN_LEAVE, OMAIN_ROWS };

/* Rows Up and Down move through. The channel page has its own cursor; the others have no rows. */
static int menu_row_count(menu_page_t page)
{
    switch (page) {
    case MP_MAIN: return MAIN_ROWS;
    case MP_PICTURE: return (int)sizeof k_menu_picture;
    case MP_RECORDINGS: return (int)sizeof k_menu_recordings;
    case MP_ADVANCED: return (int)sizeof k_menu_advanced;
    case MP_NOSTICK: return 1;
    default: return 0;
    }
}

/* First row on screen of a page with `rows` rows while `row` is selected: the top of the page, or, once the
 * selection is past the first MENU_PAGE_ROWS, the window that ends on the selected row. */
static int menu_first_row(int rows, int row)
{
    return rows <= MENU_PAGE_ROWS || row < MENU_PAGE_ROWS ? 0 : row - MENU_PAGE_ROWS + 1;
}

/* A menu_setting_t or ROW_CLIPS. Settings pages only. */
static int menu_row_kind(menu_page_t page, int row)
{
    return page == MP_PICTURE ? k_menu_picture[row]
         : page == MP_RECORDINGS ? k_menu_recordings[row] : k_menu_advanced[row];
}

static void menu_open(n3_menu *m, menu_page_t page)
{
    if (m->page == MP_MAIN) m->main_row = m->row;
    m->page = page;
    m->row = 0;
    m->quick = 0;
    if (page == MP_CHANNEL) {
        if (m->profile == MENU_OPENIPC) {
            m->band = 0;
            m->ch = m->cur_ch < 0 ? 0 : m->cur_ch % MENU_OPENIPC_CHANNELS;
        } else {
            m->band = m->cur_band < 0 ? 0 : m->cur_band;
            m->ch = m->cur_band < 0 ? 0 : m->cur_ch;
        }
    }
}

static void menu_init(n3_menu *m, int band, int ch, uint64_t now)
{
    *m = (n3_menu){ .cur_band = band, .cur_ch = ch, .no_stick_since = now };
}

/* The OpenIPC profile reuses the same pages, quick channel entry and key
 * timing as Analog. band stays 0 and ch is an index into the five WiFi channels. */
static void menu_init_openipc(n3_menu *m, int ch, uint64_t now)
{
    *m = (n3_menu){ .cur_band = 0, .cur_ch = ch, .no_stick_since = now, .profile = MENU_OPENIPC };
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

static menu_action menu_back(n3_menu *m)
{
    int up = m->page > MP_MAIN && !m->quick;
    m->page = up ? MP_MAIN : MP_CLOSED;
    if (up) m->row = m->main_row;
    return (menu_action){ ACT_NONE, SET_COUNT, 0, 0, 0 };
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
        if (key == MK_OK && m->profile == MENU_ANALOG) a.act = ACT_RECORD;
        return a;
    case MP_CHANNEL:
        if (m->profile == MENU_OPENIPC) {
            if (key != MK_OK) {
                const int step = side ? side : down;
                if (step) {
                    m->ch = (m->ch + MENU_OPENIPC_CHANNELS + step) % MENU_OPENIPC_CHANNELS;
                    if (m->quick) m->quick = 2;
                }
                return a;
            }
            if (m->quick != 1 && m->ch != m->cur_ch) {
                a.act = ACT_TUNE;
                a.band = 0;
                a.ch = m->ch;
                m->page = MP_CLOSED;
                return a;
            }
            return menu_back(m);
        }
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
    case MP_ASK_SCAN:
    case MP_ASK_LEAVE:
        if (key != MK_OK) return a;
        a.act = m->page == MP_ASK_SCAN ? ACT_SCAN : ACT_LEAVE;
        m->page = MP_CLOSED;
        return a;
    default:
        break;
    }

    if (m->profile == MENU_OPENIPC) {
        if (m->page != MP_MAIN) return a;
        if (down) {
            m->row = (m->row + OMAIN_ROWS + down) % OMAIN_ROWS;
            return a;
        }
        if (m->row == OMAIN_STATUS && (side || key == MK_OK)) {
            a.act = ACT_SET;
            a.set = SET_STATUS_LINE;
            a.delta = side; /* left off, right on, OK toggles */
            return a;
        }
        if (key != MK_OK) return a;
        switch (m->row) {
        case OMAIN_CHANNEL: menu_open(m, MP_CHANNEL); break;
        case OMAIN_DETAILS: menu_open(m, MP_OPENIPC_DETAILS); break;
        case OMAIN_LEAVE: menu_open(m, MP_ASK_LEAVE); break;
        default: break;
        }
        return a;
    }
    const int rows = menu_row_count(m->page);
    if (down) {
        m->row = (m->row + rows + down) % rows;
        return a;
    }
    if (m->page == MP_MAIN) {
        static const uint8_t pages[MAIN_ROWS] = { MP_MAIN, MP_CHANNEL, MP_ASK_SCAN, MP_PICTURE, MP_RECORDINGS,
                                                  MP_ADVANCED, MP_ASK_LEAVE };
        if (key != MK_OK) return a;
        if (m->row == MAIN_RECORD) {
            a.act = ACT_RECORD;
            return a;
        }
        menu_open(m, (menu_page_t)pages[m->row]);
        if (m->page == MP_RECORDINGS) a.act = ACT_CLIPS_LIST;
        return a;
    }
    const int kind = menu_row_kind(m->page, m->row);
    a.delta = side ? side : 1;
    if (kind == ROW_CLIPS) a.act = side ? ACT_CLIP_STEP : ACT_CLIP_PLAY;
    if (kind < SET_COUNT) {
        a.act = ACT_SET;
        a.set = (menu_setting_t)kind;
    }
    return a;
}
#endif
