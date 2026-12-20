/* SPDX-License-Identifier: GPL-3.0-or-later */
/* PC tests for the goggles menu and HUD. argv[1] names the suite. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int checks, failures;
#define CHECK(x) do { checks++; if (!(x)) { failures++; printf("line %d: %s\n", __LINE__, #x); } } while (0)

#ifdef _WIN32
/* Windows has no replacing rename(), and text mode would add CRs. */
#include <fcntl.h>
#define O_NOFOLLOW 0
#define O_CLOEXEC _O_BINARY
static int test_rename(const char *from, const char *to) { remove(to); return (rename)(from, to); }
#define rename(a, b) test_rename(a, b)
#endif
#include "n3_conf.h"
#include "n3_menu.h"
#include "n3_hud.h"
#include "n3_channel.h"
#include "../video0-rx/openipc_flow.h"
/* Every text that is drawn, with its box: the tests look for overlaps and shortened text. */
static void saw_text(int x, int y, int w, int size, const char *s);
#define UI_ON_TEXT saw_text
#include "n3_ui_draw.h"

static const char CONF[] = "ui_test.conf";
static void conf_put(const char *text)
{
    remove(CONF);
    if (!text) return;
    FILE *f = fopen(CONF, "wb");
    fwrite(text, 1, strlen(text), f);
    fclose(f);
}
static const char *conf_text(void)
{
    static char buf[8192];
    FILE *f = fopen(CONF, "rb");
    size_t n = f ? fread(buf, 1, sizeof buf - 1, f) : 0;
    if (f) fclose(f);
    buf[n] = 0;
    return buf;
}
static void suite_conf(void)
{
    conf_put("conf_v=2\nosd=1\nfuture=9\n");
    CHECK(conf_set_int(CONF, "osd", 0));
    CHECK(!strcmp(conf_text(), "conf_v=2\nosd=0\nfuture=9\n"));
    CHECK(conf_set_int(CONF, "dvr_mode", 2)); /* key absent: added at the end */
    CHECK(!strcmp(conf_text(), "conf_v=2\nosd=0\nfuture=9\ndvr_mode=2\n"));
    conf_put("conf_v=2\nosd=1"); /* last line without a line end */
    CHECK(conf_set_int(CONF, "aspect169", 1));
    CHECK(!strcmp(conf_text(), "conf_v=2\nosd=1\naspect169=1\n"));
    CHECK(conf_set_int(CONF, "osd", 12));
    CHECK(!strcmp(conf_text(), "conf_v=2\nosd=12\naspect169=1\n"));
    conf_put("xosd=5\nosdx=6\n"); /* only the whole key counts */
    CHECK(conf_get_int(CONF, "osd", 7) == 7);
    CHECK(conf_set_int(CONF, "osd", 1));
    CHECK(!strcmp(conf_text(), "xosd=5\nosdx=6\nosd=1\n"));
    conf_put(NULL);
    CHECK(conf_get_int(CONF, "osd", 1) == 1);
    CHECK(conf_set_int(CONF, "osd", 0) && !strcmp(conf_text(), "osd=0\n"));
    conf_put("");
    CHECK(conf_set_int(CONF, "osd", 0) && !strcmp(conf_text(), "osd=0\n"));
    conf_put("osd=abc\nband=R\n");
    CHECK(conf_get_int(CONF, "osd", 1) == 1);
    conf_put("osd=0\n");
    CHECK(conf_get_int(CONF, "osd", 1) == 0);
    /* Too big to be ours: the old file stays. */
    static char big[6000];
    memset(big, 'a', sizeof big - 1);
    conf_put(big);
    CHECK(!conf_set_int(CONF, "osd", 0));
    CHECK(!strcmp(conf_text(), big));
    conf_put(NULL);
}

/* ---- menu ---- */
#define S 1000000ULL
#define MS 1000ULL
static const menu_page_t OPEN_PAGES[] = { MP_MAIN, MP_CHANNEL, MP_PICTURE, MP_RECORDINGS, MP_ADVANCED,
                                          MP_ASK_SCAN, MP_ASK_LEAVE };
enum { N_OPEN = sizeof OPEN_PAGES / sizeof OPEN_PAGES[0] };
/* Row of the main page that opens each of them (main itself: 0). */
static const int OPEN_ROW[N_OPEN] = { 0, 1, 3, 4, 5, 2, 6 };

/* Joystick ready, menu closed, tuned to A1 (band 4), time 10 s. */
static n3_menu ready(void)
{
    n3_menu m;
    menu_init(&m, 4, 0, 0);
    menu_stick(&m, 1, 5 * S);
    return m;
}
/* The same with one page open. */
static n3_menu at_page(menu_page_t page)
{
    n3_menu m = ready();
    menu_key(&m, MK_OK, 10 * S);
    for (int i = 0; i < N_OPEN; i++) {
        if (OPEN_PAGES[i] != page || page == MP_MAIN) continue;
        for (int r = 0; r < OPEN_ROW[i]; r++) menu_key(&m, MK_DOWN, 10 * S);
        menu_key(&m, MK_OK, 10 * S);
    }
    if (m.page != page) { failures++; printf("at_page(%d) reached %d\n", page, m.page); }
    return m;
}
static menu_act_t act(n3_menu *m, menu_key_t k, uint64_t now) { return menu_key(m, k, now).act; }

static void menu_opening(void)
{
    n3_menu m = ready();
    CHECK(m.page == MP_CLOSED);
    CHECK(act(&m, MK_BACK, 10 * S) == ACT_NONE && m.page == MP_CLOSED);
    CHECK(act(&m, MK_OK, 10 * S) == ACT_NONE && m.page == MP_MAIN && m.row == 0);
    CHECK(act(&m, MK_OK, 10 * S) == ACT_RECORD && m.page == MP_MAIN); /* opened by hand: no waiting */

    menu_init(&m, 4, 0, 100 * S);
    menu_key(&m, MK_OK, 101 * S);
    CHECK(m.page == MP_LOADING);
    for (int i = 0; i < 10; i++) CHECK(act(&m, MK_OK, 101 * S) == ACT_NONE && m.page == MP_LOADING);
    CHECK(act(&m, MK_DOWN, 101 * S) == ACT_NONE && m.page == MP_LOADING);
    CHECK(act(&m, MK_BACK, 101 * S) == ACT_NONE && m.page == MP_CLOSED);
    menu_stick(&m, 1, 102 * S);
    CHECK(m.page == MP_CLOSED); /* closed stays closed */

    menu_init(&m, 4, 0, 100 * S);
    menu_key(&m, MK_OK, 101 * S);
    menu_stick(&m, 0, 102 * S);
    CHECK(m.page == MP_LOADING);
    menu_stick(&m, 1, 103 * S);
    CHECK(m.page == MP_MAIN && m.row == 0);
    n3_menu early = m;
    CHECK(act(&early, MK_OK, 103 * S + 499000) == ACT_NONE && early.page == MP_MAIN);
    CHECK(act(&m, MK_OK, 103 * S + 500000) == ACT_RECORD);
    /* Pressing OK over and over never gets through; half a second without a press does. */
    CHECK(act(&early, MK_OK, 103 * S + 998000) == ACT_NONE && act(&early, MK_OK, 104 * S + 497000) == ACT_NONE);
    CHECK(act(&early, MK_OK, 104 * S + 997000) == ACT_RECORD);
}

static void menu_no_stick(void)
{
    n3_menu m;
    menu_init(&m, 4, 0, 100 * S);
    menu_key(&m, MK_OK, 160 * S - 1);
    CHECK(m.page == MP_LOADING);
    menu_tick(&m, 160 * S - 1);
    CHECK(m.page == MP_LOADING);
    menu_tick(&m, 160 * S);
    CHECK(m.page == MP_NOSTICK && menu_row_count(MP_NOSTICK) == 1);
    n3_menu impatient = m;
    for (int i = 1; i < 20; i++) CHECK(act(&impatient, MK_OK, 160 * S + (uint64_t)i * 300 * MS) == ACT_NONE);
    CHECK(act(&m, MK_OK, 161 * S) == ACT_RECORD && m.page == MP_NOSTICK);
    CHECK(act(&m, MK_BACK, 161 * S) == ACT_NONE && m.page == MP_CLOSED);
    menu_key(&m, MK_OK, 162 * S);
    CHECK(m.page == MP_NOSTICK); /* opened late: no loading screen first */
    menu_stick(&m, 1, 163 * S);
    CHECK(m.page == MP_MAIN && act(&m, MK_OK, 163 * S + 100000) == ACT_NONE);

    for (int i = 0; i < N_OPEN; i++) {
        m = at_page(OPEN_PAGES[i]);
        menu_stick(&m, 0, 200 * S);
        CHECK(m.page == MP_LOADING);
        CHECK(act(&m, MK_OK, 200 * S) == ACT_NONE && m.page == MP_LOADING);
        menu_stick(&m, 0, 259 * S);
        menu_tick(&m, 260 * S - 1);
        CHECK(m.page == MP_LOADING);
        menu_tick(&m, 260 * S);
        CHECK(m.page == MP_NOSTICK);
    }
    m = ready();
    menu_stick(&m, 0, 200 * S);
    CHECK(m.page == MP_CLOSED);
    CHECK(act(&m, MK_RIGHT, 201 * S) == ACT_NONE && m.page == MP_CLOSED);
}

static void menu_back_and_rows(void)
{
    for (int i = 0; i < N_OPEN; i++) {
        menu_page_t page = OPEN_PAGES[i];
        n3_menu m = at_page(page);
        CHECK(act(&m, MK_BACK, 11 * S) == ACT_NONE);
        if (page == MP_MAIN) CHECK(m.page == MP_CLOSED);
        else CHECK(m.page == MP_MAIN && m.row == OPEN_ROW[i]);

        int n = menu_row_count(page);
        if (!n) continue;
        unsigned down = 0, up = 0;
        m = at_page(page);
        CHECK(m.row == 0);
        for (int r = 0; r < n; r++) { down |= 1u << m.row; CHECK(act(&m, MK_DOWN, 11 * S) == ACT_NONE); }
        CHECK(m.row == 0 && down == (1u << n) - 1);
        for (int r = 0; r < n; r++) { CHECK(act(&m, MK_UP, 11 * S) == ACT_NONE); up |= 1u << m.row; }
        CHECK(m.row == 0 && up == (1u << n) - 1);
    }
    CHECK(menu_row_count(MP_MAIN) == 7 && menu_row_count(MP_PICTURE) == 8);
    CHECK(menu_row_count(MP_RECORDINGS) == 2 && menu_row_count(MP_ADVANCED) == 10);
    /* Picture tuning: Brightness, Contrast, Sharpness after Colour; Gamma, Streak and Mono comb filter under Advanced. */
    CHECK(k_menu_picture[2] == SET_BRIGHTNESS && k_menu_picture[3] == SET_CONTRAST && k_menu_picture[4] == SET_SHARPNESS);
    CHECK(k_menu_advanced[2] == SET_GAMMA && k_menu_advanced[3] == SET_DESPIKE && k_menu_advanced[4] == SET_MONO_COMB);
    /* Both filters start on (live A/B bench, ANALOG_RESEARCH.md section 36); the receiver's defaults match. */
    CHECK(MENU_DESPIKE_DEFAULT == 1 && MENU_MONO_COMB_DEFAULT == 1);
    /* Chroma smooth, Weak-signal adapt, Antenna, Bandwidth, NTSC V-sign: every row changes something. */
    CHECK(k_menu_advanced[5] == SET_CHROMA_SMOOTH && k_menu_advanced[6] == SET_WEAK_ADAPT);
    CHECK(k_menu_advanced[7] == SET_ANTENNA && k_menu_advanced[8] == SET_RF_BW && k_menu_advanced[9] == SET_VSIGN);
    CHECK(MENU_CHROMA_SMOOTH_DEFAULT == 0 && MENU_WEAK_ADAPT_DEFAULT == 1 && MENU_RF_BW_DEFAULT == 4);
    CHECK(ANT_DEFAULT == ANT_QUAD);
    /* Longer pages scroll: the selected row is always in the window of MENU_PAGE_ROWS. */
    CHECK(MENU_PAGE_ROWS == 8 && menu_row_count(MP_PICTURE) <= MENU_PAGE_ROWS);
    for (int rows = 1; rows <= 12; rows++)
        for (int row = 0; row < rows; row++) {
            const int first = menu_first_row(rows, row);
            CHECK(first >= 0 && first <= row && row < first + MENU_PAGE_ROWS);
            CHECK(rows > MENU_PAGE_ROWS ? first + MENU_PAGE_ROWS <= rows : first == 0);
        }
    CHECK(menu_first_row(10, 7) == 0 && menu_first_row(10, 8) == 1 && menu_first_row(10, 9) == 2);
    /* Left and right do nothing on the main page: no row there has a value to change. */
    n3_menu m = at_page(MP_MAIN);
    for (int r = 0; r < 7; r++) {
        CHECK(act(&m, MK_LEFT, 11 * S) == ACT_NONE && act(&m, MK_RIGHT, 11 * S) == ACT_NONE && m.page == MP_MAIN);
        menu_key(&m, MK_DOWN, 11 * S);
    }
}

static void menu_channel(void)
{
    static const menu_key_t dirs[4] = { MK_UP, MK_DOWN, MK_LEFT, MK_RIGHT };
    for (int d = 0; d < 4; d++) {
        n3_menu m = ready();
        CHECK(act(&m, dirs[d], 10 * S) == ACT_NONE);
        CHECK(m.page == MP_CHANNEL && m.band == 4 && m.ch == 0);
        n3_menu same = m;
        CHECK(act(&same, MK_OK, 11 * S) == ACT_NONE && same.page == MP_CLOSED);
        same = m;
        CHECK(act(&same, MK_BACK, 11 * S) == ACT_NONE && same.page == MP_CLOSED); /* it came from no page */
        menu_tick(&m, 15 * S - 1);
        CHECK(m.page == MP_CHANNEL);
        menu_key(&m, dirs[d], 15 * S - 1);
        menu_tick(&m, 20 * S - 2);
        CHECK(m.page == MP_CHANNEL);
        menu_tick(&m, 20 * S - 1);
        CHECK(m.page == MP_CLOSED);
    }
    n3_menu m = at_page(MP_CHANNEL);
    CHECK(m.band == 4 && m.ch == 0);
    menu_tick(&m, 900 * S);
    CHECK(m.page == MP_CHANNEL); /* opened from the menu: stays */

    uint64_t seen = 0;
    for (int b = 0; b < 5; b++) {
        for (int c = 0; c < 8; c++) { seen |= 1ULL << (m.band * 8 + m.ch); menu_key(&m, MK_RIGHT, 900 * S); }
        menu_key(&m, MK_DOWN, 900 * S);
    }
    CHECK(seen == (1ULL << 40) - 1 && m.band == 4 && m.ch == 0);
    menu_key(&m, MK_LEFT, 900 * S);
    CHECK(m.ch == 7 && m.band == 4);
    menu_key(&m, MK_DOWN, 900 * S);
    CHECK(m.ch == 7 && m.band == 0);
    menu_key(&m, MK_UP, 900 * S);
    CHECK(m.band == 4);

    menu_action a = menu_key(&m, MK_OK, 900 * S);
    CHECK(a.act == ACT_TUNE && a.band == 4 && a.ch == 7 && m.page == MP_CLOSED);
    menu_tuned(&m, 4, 7);
    menu_key(&m, MK_UP, 901 * S);
    CHECK(m.band == 4 && m.ch == 7);

    /* Tuned to a channel that is not in the grid, such as H3. */
    menu_init(&m, -1, 2, 0);
    menu_stick(&m, 1, 0);
    menu_key(&m, MK_LEFT, 1 * S);
    CHECK(m.page == MP_CHANNEL && m.band == 0 && m.ch == 0);
    /* A stray push and OK changes nothing, also without an outlined cell. After a move OK counts. */
    CHECK(act(&m, MK_OK, 1 * S) == ACT_NONE && m.page == MP_CLOSED);
    menu_key(&m, MK_LEFT, 2 * S);
    menu_key(&m, MK_RIGHT, 2 * S);
    a = menu_key(&m, MK_OK, 2 * S);
    CHECK(a.act == ACT_TUNE && a.band == 0 && a.ch == 1);
    /* The PC app changes the channel between the push and OK. */
    m = ready();
    menu_key(&m, MK_LEFT, 10 * S);
    menu_tuned(&m, 0, 4);
    CHECK(act(&m, MK_OK, 11 * S) == ACT_NONE && m.page == MP_CLOSED);

    /* A change of channel while the page is open does not move the cursor under the thumb. */
    m = at_page(MP_CHANNEL);
    menu_key(&m, MK_RIGHT, 11 * S);
    menu_tuned(&m, 0, 4);
    CHECK(m.band == 4 && m.ch == 1 && m.cur_band == 0 && m.cur_ch == 4);
}

static void menu_actions(void)
{
    n3_menu m = at_page(MP_ASK_SCAN);
    CHECK(act(&m, MK_DOWN, 11 * S) == ACT_NONE && act(&m, MK_RIGHT, 11 * S) == ACT_NONE && m.page == MP_ASK_SCAN);
    CHECK(act(&m, MK_OK, 11 * S) == ACT_SCAN && m.page == MP_CLOSED);
    m = at_page(MP_ASK_LEAVE);
    CHECK(act(&m, MK_OK, 11 * S) == ACT_LEAVE && m.page == MP_CLOSED);

    m = at_page(MP_MAIN);
    for (int i = 0; i < 4; i++) menu_key(&m, MK_DOWN, 11 * S);
    CHECK(act(&m, MK_OK, 11 * S) == ACT_CLIPS_LIST && m.page == MP_RECORDINGS);
    menu_key(&m, MK_DOWN, 11 * S);
    menu_action a = menu_key(&m, MK_LEFT, 11 * S);
    CHECK(a.act == ACT_CLIP_STEP && a.delta == -1);
    a = menu_key(&m, MK_RIGHT, 11 * S);
    CHECK(a.act == ACT_CLIP_STEP && a.delta == 1);
    CHECK(act(&m, MK_OK, 11 * S) == ACT_CLIP_PLAY && m.page == MP_RECORDINGS);

    unsigned settings[SET_COUNT] = { 0 };
    int silent = 0;
    static const menu_page_t pages[3] = { MP_PICTURE, MP_RECORDINGS, MP_ADVANCED };
    for (int p = 0; p < 3; p++) {
        m = at_page(pages[p]);
        for (int r = 0; r < menu_row_count(pages[p]); r++) {
            menu_action l = menu_key(&m, MK_LEFT, 11 * S), rt = menu_key(&m, MK_RIGHT, 11 * S),
                        ok = menu_key(&m, MK_OK, 11 * S);
            CHECK(m.page == pages[p] && m.row == r);
            if (ok.act == ACT_SET) {
                settings[ok.set]++;
                CHECK(l.act == ACT_SET && rt.act == ACT_SET && l.set == ok.set && rt.set == ok.set);
                CHECK(l.delta == -1 && rt.delta == 1 && ok.delta == 1);
            } else if (ok.act == ACT_NONE) {
                silent++;
                CHECK(l.act == ACT_NONE && rt.act == ACT_NONE);
            }
            menu_key(&m, MK_DOWN, 11 * S);
        }
    }
    for (int s = 0; s < SET_COUNT; s++) CHECK(settings[s] == 1);
    CHECK(silent == 0); /* Bandwidth replaced the read-only Radio width row */
}

static n3_menu openipc_ready(void)
{
    n3_menu m;
    menu_init_openipc(&m, 3, 0); /* channel 161 */
    menu_stick(&m, 1, 5 * S);
    return m;
}

static void menu_openipc_profile(void)
{
    n3_menu m = openipc_ready();
    CHECK(m.profile == MENU_OPENIPC && m.cur_ch == 3);
    CHECK(menu_row_count(MP_MAIN) == 7 && OMAIN_ROWS == 4);
    CHECK(menu_row_count(MP_OPENIPC_DETAILS) == 0);
    CHECK(menu_openipc_mhz(149) == 5745 && menu_openipc_mhz(161) == 5805 && menu_openipc_mhz(36) == 0);
    CHECK(menu_openipc_index(161) == 3 && menu_openipc_index(164) == -1);

    CHECK(act(&m, MK_OK, 10 * S) == ACT_NONE && m.page == MP_MAIN);
    CHECK(act(&m, MK_DOWN, 10 * S) == ACT_NONE && m.row == OMAIN_DETAILS);
    CHECK(act(&m, MK_OK, 10 * S) == ACT_NONE && m.page == MP_OPENIPC_DETAILS);
    CHECK(act(&m, MK_DOWN, 10 * S) == ACT_NONE && m.row == 0);
    CHECK(act(&m, MK_RIGHT, 10 * S) == ACT_NONE && m.row == 0); /* details are read only */
    CHECK(act(&m, MK_BACK, 10 * S) == ACT_NONE && m.page == MP_MAIN && m.row == OMAIN_DETAILS);
    CHECK(act(&m, MK_BACK, 10 * S) == ACT_NONE && m.page == MP_CLOSED);

    m = openipc_ready();
    menu_key(&m, MK_OK, 10 * S);
    menu_key(&m, MK_OK, 10 * S); /* Channel row */
    CHECK(m.page == MP_CHANNEL && m.ch == 3);
    CHECK(act(&m, MK_OK, 10 * S) == ACT_NONE && m.page == MP_MAIN && m.row == OMAIN_CHANNEL);
    CHECK(act(&m, MK_OK, 10 * S) == ACT_NONE && m.page == MP_CHANNEL);
    menu_key(&m, MK_LEFT, 10 * S);
    CHECK(act(&m, MK_BACK, 10 * S) == ACT_NONE && m.page == MP_MAIN && m.cur_ch == 3);
    menu_key(&m, MK_OK, 10 * S);
    menu_key(&m, MK_LEFT, 10 * S);
    CHECK(m.ch == 2);
    menu_action a = menu_key(&m, MK_OK, 10 * S);
    CHECK(a.act == ACT_TUNE && a.band == 0 && a.ch == 2 && m.page == MP_CLOSED);

    /* The quick page from a direction push behaves like Analog's. */
    m = openipc_ready();
    CHECK(act(&m, MK_RIGHT, 10 * S) == ACT_NONE && m.page == MP_CHANNEL && m.quick == 1);
    CHECK(act(&m, MK_OK, 10 * S) == ACT_NONE && m.page == MP_CLOSED);
    m = openipc_ready();
    menu_key(&m, MK_RIGHT, 10 * S);
    menu_key(&m, MK_RIGHT, 10 * S);
    CHECK(m.ch == 4 && m.quick == 2);
    a = menu_key(&m, MK_OK, 10 * S);
    CHECK(a.act == ACT_TUNE && a.ch == 4 && m.page == MP_CLOSED);
    m = openipc_ready();
    menu_key(&m, MK_DOWN, 10 * S);
    menu_key(&m, MK_DOWN, 10 * S);
    a = menu_key(&m, MK_OK, 10 * S);
    CHECK(a.act == ACT_TUNE && a.ch == 4); /* Up/Down move the single-row WiFi grid too */

    m = openipc_ready();
    menu_key(&m, MK_OK, 10 * S);
    menu_key(&m, MK_DOWN, 10 * S);
    menu_key(&m, MK_DOWN, 10 * S);
    a = menu_key(&m, MK_OK, 10 * S);
    CHECK(a.act == ACT_SET && a.set == SET_STATUS_LINE && a.delta == 0 && m.page == MP_MAIN);
    a = menu_key(&m, MK_LEFT, 10 * S);
    CHECK(a.act == ACT_SET && a.set == SET_STATUS_LINE && a.delta == -1);
    a = menu_key(&m, MK_RIGHT, 10 * S);
    CHECK(a.act == ACT_SET && a.set == SET_STATUS_LINE && a.delta == 1);
    menu_key(&m, MK_DOWN, 10 * S);
    CHECK(m.row == OMAIN_LEAVE);
    CHECK(act(&m, MK_OK, 10 * S) == ACT_NONE && m.page == MP_ASK_LEAVE);
    CHECK(act(&m, MK_OK, 10 * S) == ACT_LEAVE && m.page == MP_CLOSED);

    menu_init_openipc(&m, 3, 100 * S);
    menu_key(&m, MK_OK, 101 * S);
    for (int i = 0; i < 10; i++) CHECK(act(&m, MK_OK, 101 * S) == ACT_NONE && m.page == MP_LOADING);
    menu_stick(&m, 0, 102 * S);
    menu_tick(&m, 162 * S);
    CHECK(m.page == MP_NOSTICK);
    CHECK(act(&m, MK_OK, 163 * S) == ACT_NONE); /* no Analog Record action */
}

static void menu_openipc_flow(void)
{
    const uint64_t hold = 1200000;
    uint64_t down = 0;
    CHECK(openipc_back_event(&down, 0, S, hold) == OB_NONE); /* stray release */
    CHECK(openipc_back_event(&down, 1, S, hold) == OB_NONE);
    CHECK(openipc_back_event(&down, 0, S + hold - 1, hold) == OB_TAP);
    CHECK(!down && !openipc_back_held(down, 5 * S, hold));
    CHECK(openipc_back_event(&down, 1, 2 * S, hold) == OB_NONE);
    CHECK(openipc_back_event(&down, 2, 3 * S, hold) == OB_NONE); /* autorepeat */
    CHECK(!openipc_back_held(down, 2 * S + hold - 1, hold));
    CHECK(openipc_back_held(down, 2 * S + hold, hold));
    CHECK(openipc_back_event(&down, 0, 2 * S + hold, hold) == OB_HOLD);
    CHECK(!down);

    openipc_retune r = { .target = 165, .deadline = S + OPENIPC_RETUNE_US };
    CHECK(openipc_retune_poll(&r, 161, 1, S) == OT_WAIT);
    CHECK(openipc_retune_poll(&r, 165, 2, 2 * S) == OT_WAIT);
    CHECK(openipc_retune_poll(&r, 165, 2, 2 * S + 250000) == OT_WAIT); /* same file */
    CHECK(openipc_retune_poll(&r, 161, 3, 3 * S) == OT_WAIT); /* rollback */
    CHECK(openipc_retune_poll(&r, 165, 4, 4 * S) == OT_WAIT);
    CHECK(openipc_retune_poll(&r, 165, 5, 5 * S) == OT_CONFIRMED);
    r = (openipc_retune){ .target = 153, .deadline = S + OPENIPC_RETUNE_US };
    CHECK(openipc_retune_poll(&r, 153, 1, 2 * S) == OT_WAIT);
    CHECK(openipc_retune_poll(&r, 153, 1, 5 * S) == OT_TIMEOUT);
}

static void suite_menu(void)
{
    menu_opening();
    menu_no_stick();
    menu_back_and_rows();
    menu_channel();
    menu_actions();
    menu_openipc_profile();
    menu_openipc_flow();
}

/* ---- HUD ---- */
static hud_state tuned_at(uint64_t t)
{
    hud_state h = { 0 };
    hud_tuned(&h, t);
    return h;
}
static int bars(uint32_t lock, int db)
{
    hud_state h = tuned_at(10 * S);
    return hud_update(&h, lock, db, 0, 0, 10 * S).bars;
}
static void suite_hud(void)
{
    /* A drone that is on can need 8 s to lock (logs of 2026-12-14, -35 to -30 dB): ask later then. */
    hud_state slow = { 0 };
    hud_tuned(&slow, 10 * S);
    CHECK(!hud_update(&slow, 0, -31, 0, 0, 13 * S).card && !hud_update(&slow, 0, -31, 0, 0, 22 * S - 1).card);
    CHECK(hud_update(&slow, 0, -31, 0, 0, 22 * S).card && hud_update(&slow, 0, -77, 0, 0, 13 * S).card);

    static const int db[][2] = { { -44, 4 }, { -45, 4 }, { -46, 3 }, { -50, 3 }, { -55, 3 }, { -60, 2 }, { -62, 2 },
                                 { -65, 1 }, { -68, 1 }, { -69, 0 }, { -70, 0 } };
    for (unsigned i = 0; i < sizeof db / sizeof db[0]; i++) CHECK(bars(100, db[i][0]) == db[i][1]);
    CHECK(bars(19, -30) == 0 && bars(0, -30) == 0 && bars(20, -30) == 4);

    /* weak: 1 s below 60, until 2 s above 80 */
    hud_state h = tuned_at(10 * S);
    CHECK(hud_update(&h, 100, -50, 0, 0, 10 * S).warn == WARN_NONE);
    CHECK(hud_update(&h, 59, -50, 0, 0, 11 * S).warn == WARN_NONE);
    CHECK(hud_update(&h, 59, -50, 0, 0, 11 * S + 999 * MS).warn == WARN_NONE);
    hud_state dip = h;
    CHECK(hud_update(&dip, 60, -50, 0, 0, 11 * S + 999 * MS).warn == WARN_NONE); /* one good frame starts over */
    CHECK(hud_update(&dip, 59, -50, 0, 0, 12 * S + 500 * MS).warn == WARN_NONE);
    CHECK(hud_update(&h, 59, -50, 0, 0, 12 * S).warn == WARN_WEAK);
    CHECK(hud_update(&h, 70, -50, 0, 0, 13 * S).warn == WARN_WEAK);
    CHECK(hud_update(&h, 70, -50, 0, 0, 19 * S).warn == WARN_WEAK);
    CHECK(hud_update(&h, 81, -50, 0, 0, 20 * S).warn == WARN_WEAK);
    CHECK(hud_update(&h, 81, -50, 0, 0, 21 * S + 999 * MS).warn == WARN_WEAK);
    CHECK(hud_update(&h, 81, -50, 0, 0, 22 * S).warn == WARN_NONE);
    CHECK(hud_update(&h, 70, -50, 0, 0, 30 * S).warn == WARN_NONE);

    /* breaking up: poor picture and static in turn, faster than either warning alone needs */
    for (uint64_t half = 100 * MS; half <= 900 * MS; half += 200 * MS) {
        hud_state b = tuned_at(10 * S);
        hud_update(&b, 100, -50, 0, 0, 10 * S);
        int warned = 0;
        for (uint64_t t = 11 * S; t < 14 * S; t += 20 * MS) {
            hud_warn w = hud_update(&b, (t / half) & 1 ? 40 : 0, -50, 0, 0, t).warn;
            if (t >= 12 * S + 20 * MS) warned += w == WARN_WEAK || w == WARN_NO_SIGNAL;
        }
        CHECK(warned == 99);
    }
    /* a strong picture after static is not called weak */
    hud_state back = tuned_at(10 * S);
    for (uint64_t t = 10 * S; t < 15 * S; t += 20 * MS) hud_update(&back, 0, -50, 0, 0, t);
    CHECK(hud_update(&back, 100, -50, 0, 0, 15 * S).warn == WARN_NONE);
    for (uint64_t t = 16 * S; t < 20 * S; t += 20 * MS) hud_update(&back, 0, -50, 0, 0, t);
    CHECK(hud_update(&back, 100, -50, 0, 0, 20 * S).warn == WARN_NONE);
    /* the picture turns grey after 150 ms: the last bars go with it */
    CHECK(hud_update(&back, 100, -40, 149 * MS, 0, 21 * S).bars == 4);
    CHECK(hud_update(&back, 100, -40, 150 * MS, 0, 21 * S).bars == 0);
    CHECK(hud_update(&back, 100, -40, 1150 * MS, 0, 22 * S).warn == WARN_NO_SIGNAL);

    /* no signal: 1 s without lock; a recording message wins */
    CHECK(hud_update(&h, 0, -80, 0, 0, 31 * S).warn == WARN_NONE);
    CHECK(hud_update(&h, 0, -80, 0, 0, 31 * S + 999 * MS).warn == WARN_NONE);
    hud_view v = hud_update(&h, 0, -80, 0, 0, 32 * S);
    CHECK(v.warn == WARN_NO_SIGNAL && !v.card && v.bars == 0);
    CHECK(hud_update(&h, 0, -80, 0, 1, 32 * S).warn == WARN_NOTICE);
    CHECK(hud_update(&h, 100, -40, 0, 1, 33 * S).warn == WARN_NOTICE);
    /* a minute of static after a lock: the static stays visible */
    h = tuned_at(10 * S);
    hud_update(&h, 100, -40, 0, 0, 10 * S);
    hud_update(&h, 0, -80, 0, 0, 11 * S);
    v = hud_update(&h, 0, -80, 0, 0, 71 * S);
    CHECK(!v.card && v.warn == WARN_NO_SIGNAL);

    /* the card: nothing locked for 3 s since tuning, or no frames for 2 s */
    h = tuned_at(10 * S);
    CHECK(!hud_update(&h, 0, -80, 0, 0, 12 * S + 999 * MS).card);
    CHECK(hud_update(&h, 0, -80, 0, 0, 13 * S).card);
    CHECK(!hud_update(&h, 20, -60, 0, 0, 13 * S + 1).card);
    CHECK(!hud_update(&h, 0, -80, 0, 0, 60 * S).card);
    hud_tuned(&h, 61 * S);
    CHECK(!hud_update(&h, 0, -80, 0, 0, 61 * S).card && hud_update(&h, 0, -80, 0, 0, 64 * S).card);
    h = tuned_at(10 * S);
    hud_update(&h, 100, -40, 0, 0, 10 * S);
    CHECK(!hud_update(&h, 100, -40, 2 * S - 1, 0, 20 * S).card);
    v = hud_update(&h, 100, -40, 2 * S, 0, 20 * S);
    CHECK(v.card && v.bars == 0); /* the last lock score is as old as the last frame */
    /* never two messages about the same thing */
    h = tuned_at(10 * S);
    hud_update(&h, 0, -80, 0, 0, 10 * S);
    v = hud_update(&h, 0, -80, 0, 0, 14 * S);
    CHECK(v.card && v.warn == WARN_NONE);
    CHECK(hud_update(&h, 0, -80, 0, 1, 14 * S).warn == WARN_NOTICE);
}

/* ---- readings ---- */
#define VOL(stamp, mv) "12-14 23:05:" stamp "   992   992 I DUSS7F  : cur_vol:" mv ",soc_warning:0,capacity:87,bat_charge:2\n"
#define OTHER "12-14 23:05:19.000   992   992 I DUSS7F  : something else\n"
static void feed(batt_state *b, const char *s, uint64_t now) { batt_feed(b, s, strlen(s), now); }
static const char SCAN_A1[] =
    "# ODJI Sparrow2 Live 5 GHz Hardware Channel Scan\n"
    "# band ch freq_mhz nf_hex rms2 rms3 pk2 pk3 est_dbm hit\n"
    "A 1 5865 0x0a77 1815.00 -38 1\nA 2 5845 0x0a63 105.00 -62 0\nB 8 5866 0x0a78 1777.12 -38 1\n"
    "E 5 5885 0x0a8b 317.72 -53 1\nF 7 5860 0x0a72 1021.08 -43 1\nH 1 5653 0x09a3 458.92 -50 1\n";
static void suite_readings(void)
{
    batt_state b = { 0 };
    CHECK(batt_mv(&b, 10 * S) == 0);
    feed(&b, VOL("16.217", "8058") OTHER, 10 * S);
    CHECK(batt_mv(&b, 10 * S) == 0); /* may be hours old: wait for a newer line */
    feed(&b, VOL("16.217", "8058") OTHER, 15 * S);
    CHECK(batt_mv(&b, 15 * S) == 0);
    feed(&b, VOL("16.217", "8058") OTHER VOL("18.256", "7945") OTHER, 20 * S);
    CHECK(batt_mv(&b, 20 * S) == 7945);
    feed(&b, VOL("18.256", "7945"), 100 * S);
    CHECK(batt_mv(&b, 140 * S - 1) == 7945 && batt_mv(&b, 140 * S) == 0); /* the log stopped growing */
    feed(&b, VOL("20.297", "7940"), 150 * S);
    CHECK(batt_mv(&b, 150 * S) == 7940);
    feed(&b, "", 151 * S);
    feed(&b, OTHER, 152 * S);
    CHECK(batt_mv(&b, 152 * S) == 7940 && batt_mv(&b, 270 * S) == 0);

    /* values that can't be a goggles battery, and lines that were cut */
    static const char *const bad[] = { VOL("30.000", "4999"), VOL("30.000", "10001"), VOL("30.000", "0"),
                                       VOL("30.000", "x"), "  I DUSS7F  : cur_vol:7900,soc\n", "cur_vol:7900",
                                       "12-14 23:05:30.000   992 I DUSS7F  : cur_vol:79" };
    for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        b = (batt_state){ 0 };
        feed(&b, VOL("16.217", "8058"), 10 * S);
        feed(&b, bad[i], 15 * S);
        CHECK(batt_mv(&b, 15 * S) == 0);
    }
    b = (batt_state){ 0 };
    feed(&b, VOL("16.217", "8058"), 10 * S);
    feed(&b, VOL("18.256", "7945") "12-14 23:05:20.000   992 I DUSS7F  : cur_vol:79", 15 * S);
    CHECK(batt_mv(&b, 15 * S) == 7945); /* the last line is still being written: use the one before */

    char name[4] = "";
    tuned_channel c = { 9, 9 };
    CHECK(status_tuned("link=1\ntuned_band=0\ntuned_ch=1\nfps=60\n", name, &c));
    CHECK(!strcmp(name, "A1") && c.band == 4 && c.ch == 0);
    CHECK(status_tuned("tuned_band=4\ntuned_ch=5\n", name, &c) && !strcmp(name, "R5") && c.band == 0 && c.ch == 4);
    CHECK(status_tuned("tuned_band=3\ntuned_ch=8\n", name, &c) && !strcmp(name, "F8") && c.band == 1 && c.ch == 7);
    CHECK(status_tuned("tuned_band=9\ntuned_ch=3\n", name, &c) && !strcmp(name, "H3") && c.band == -1 && c.ch == 2);
    static const char *const no[] = { "", "link=1\n", "tuned_band=0\n", "tuned_band=11\ntuned_ch=1\n",
                                      "tuned_band=0\ntuned_ch=0\n", "tuned_band=0\ntuned_ch=9\n", "tuned_band=\ntuned_ch=1\n" };
    for (unsigned i = 0; i < sizeof no / sizeof no[0]; i++) {
        strcpy(name, "B2");
        c = (tuned_channel){ 3, 1 };
        CHECK(!status_tuned(no[i], name, &c) && !strcmp(name, "B2") && c.band == 3 && c.ch == 1);
    }

    /* The report of a bench scan, 2026-12-15, shortened: E5, F7 and H1 are the same transmitter. */
    scan_hit h[SCAN_HITS];
    CHECK(scan_hits(SCAN_A1, h) == 5);
    CHECK(!strcmp(h[0].name, "A1") && h[0].mhz == 5865 && h[0].level == 181500);
    CHECK(!strcmp(h[1].name, "B8") && h[1].mhz == 5866 && h[1].level == 177712);
    CHECK(!strcmp(h[4].name, "H1") && h[4].level == 45892);
    CHECK(scan_hits("A 1 5865 0x1234 3.10 -80 0\nA 2 5845 0x1230 45.10 -40 1", h) == 1 && h[0].mhz == 5845);
    CHECK(scan_hits("A 1 5865 0x1234 3.10 -80 0\nR 1 5658 0x1230 3.11 -81 0\n", h) == 0);
    CHECK(scan_hits("", h) == 0 && scan_hits("A 1 58", h) == 0 && scan_hits("A 9 5865 0x1 3.10 -40 1\n", h) == 0);
    /* more than fit: the strongest stay */
    char many[2048] = "";
    for (int i = 0; i < 40; i++)
        snprintf(many + strlen(many), sizeof many - strlen(many), "%c %d %d 0x0a00 %d.00 -40 1\n",
                 "ABEFR"[i / 8], i % 8 + 1, 5600 + i * 5, 100 + (i * 7) % 40);
    CHECK(scan_hits(many, h) == SCAN_HITS);
    int top = 0;
    for (int i = 0; i < SCAN_HITS; i++) top += h[i].level > 13900 - 100 * SCAN_HITS;
    CHECK(top == SCAN_HITS);

    CHECK(status_sync("fps=60\nhsync_on_time=90\n") == 90 && status_sync("hsync_on_time=0\n") == 0);
    CHECK(status_sync("link=1\n") == 0 && status_sync("hsync_on_time=250\n") == 0);
    int khz = 7;
    CHECK(status_offset("fps=60\ncarrier_khz=-1040\n", &khz) && khz == -1040);
    CHECK(status_offset("carrier_khz=4940\nfps=60\n", &khz) && khz == 4940);
    CHECK(!status_offset("link=1\n", &khz) && !status_offset("carrier_khz=\n", &khz));
    CHECK(!status_offset("carrier_khz=9000\n", &khz) && !status_offset("carrier_khz=-9000\n", &khz) && khz == 4940);
}

/* ---- which channel is on ---- */
static ui_readings on(const char *name, unsigned seq)
{
    ui_readings r = { .seq = seq, .have = 1, .scans = 7 };
    snprintf(r.name, sizeof r.name, "%s", name);
    return r;
}
static chan_event poll_at(chan_state *c, const char *name, unsigned *seq, int live, uint64_t now)
{
    ui_readings r = on(name, ++*seq);
    return chan_poll(c, &r, live, now);
}
static void suite_channel(void)
{
    unsigned seq = 0;
    chan_state c = { .scans = 7 };
    chan_own(&c, "A1", 5865, 100 * S);
    CHECK(!strcmp(c.name, "A1") && c.mhz == 5865);
    /* our own change is on its way: the old channel in the file means nothing yet */
    CHECK(poll_at(&c, "R5", &seq, 1, 101 * S) == CHAN_SAME && poll_at(&c, "R5", &seq, 1, 102 * S) == CHAN_SAME);
    CHECK(poll_at(&c, "A1", &seq, 1, 103 * S) == CHAN_SAME);
    /* arrived: from here on another channel comes from the PC app, after two reads */
    CHECK(poll_at(&c, "R2", &seq, 1, 104 * S) == CHAN_SAME);
    ui_readings same = on("R2", seq);
    CHECK(chan_poll(&c, &same, 1, 104 * S) == CHAN_SAME); /* the same read again is not a second one */
    CHECK(poll_at(&c, "R2", &seq, 1, 105 * S) == CHAN_OTHER);
    /* a single odd read changes nothing */
    chan_own(&c, "R2", 5695, 106 * S);
    poll_at(&c, "R2", &seq, 1, 107 * S);
    CHECK(poll_at(&c, "A2", &seq, 1, 108 * S) == CHAN_SAME && poll_at(&c, "R2", &seq, 1, 109 * S) == CHAN_SAME);
    CHECK(poll_at(&c, "A2", &seq, 1, 110 * S) == CHAN_SAME);
    /* the receiver refused our change: its channel counts after 10 s */
    chan_own(&c, "E4", 5645, 200 * S);
    CHECK(poll_at(&c, "R2", &seq, 1, 209 * S) == CHAN_SAME && poll_at(&c, "R2", &seq, 1, 210 * S) == CHAN_SAME);
    CHECK(poll_at(&c, "R2", &seq, 1, 211 * S) == CHAN_OTHER);
    /* no picture, or no status file: nothing is taken over */
    chan_own(&c, "A1", 5865, 300 * S);
    for (int i = 0; i < 5; i++) CHECK(poll_at(&c, "R5", &seq, 0, (320 + (uint64_t)i) * S) == CHAN_SAME);
    ui_readings none = { .seq = ++seq, .scans = 7 };
    CHECK(chan_poll(&c, &none, 1, 330 * S) == CHAN_SAME);

}

/* ---- which channel a search ends on ---- */
typedef struct {
    unsigned mhz;                 /* the transmitter; 0: none */
    unsigned lock_us;             /* from tuning to the first picture */
    int sync;                     /* its best share of good lines */
    int bias;                     /* kHz that the measured offset is wrong by, for another make of transmitter */
    const char *app;              /* the PC app tunes to this ... */
    uint64_t app_at;              /* ... at this time */
    const char *refuses;          /* the receiver ignores a tune to this */
    int no_frames;                /* no picture comes after the scan */
    int real_khz;                 /* a real transmitter there, received the way the goggles did; 0: receive() */
    int lies;                     /* on its channel and above, the decoder has locked on wrongly */
    uint64_t on_at;               /* the transmitter is switched on then */
    unsigned wild_us;             /* that long after the first picture the readings mean nothing */
    unsigned stall_us;            /* the status file stays as it is that long, so it is read again */
} air;
/* What the receiver makes of it when the transmitter is off MHz above the tuned channel. Its filter
 * passes about 5 MHz to each side and the sync pulses lie 5 MHz below the transmitter's channel, so
 * a channel further down shows a perfect picture, and one MHz up a bad one (bench, 2026-12-15). */
static void receive(const air *a, int off, unsigned n, ui_readings *r)
{
    const int noise = ((int)(n % 5) - 2) * 100;
    r->sync = off < -1 || off > 7 ? 0 : off < 0 ? a->sync / 3 : off ? 100 : a->sync;
    r->sync += r->sync ? noise / 50 : 0;
    if (r->sync > 100) r->sync = 100;
    if (r->sync < 0) r->sync = 0;
    r->has_offset = r->sync > 0;
    r->offset_khz = r->sync ? off * 1000 + a->bias + noise - (off < 0 ? 550 : 0) : 0;
}
/* Goggles, 2026-12-16, one transmitter, tuned to every MHz from 5857 to 5868. From 1 to 7 MHz below
 * it every reading was right. On its channel and above, the sync pulses lie outside the filter: the
 * reading was up to 1.6 MHz off, and B8 changed between two wrong ones by itself. */
static void receive_real(const air *a, unsigned tuned_mhz, unsigned n, ui_readings *r)
{
    const int off = a->real_khz - (int)tuned_mhz * 1000, noise = ((int)(n * 7 % 11) - 5) * 12;
    r->sync = r->has_offset = 0;
    if (off > 7200 || off < -2500) return;
    r->has_offset = 1;
    if (off > 300) { r->sync = off > 700 ? 100 : 97; r->offset_khz = off + noise; }
    else if (a->lies) { r->sync = 93; r->offset_khz = 300 + noise; }
    else if (off > -300) { r->sync = 52; r->offset_khz = off - 480 + 4 * noise; }
    else if (off > -1500) { r->sync = 20; r->offset_khz = off - 1650 + noise; }
    else { r->sync = 20; r->offset_khz = off + 700 + 4 * noise; }
}
typedef struct { chan_event end; char name[4]; unsigned mhz; int tries; uint64_t took; } searched;

/* Runs a search the way the renderer does: reads every 250 ms, polls at 60 Hz. */
static searched search(const char *from, unsigned from_mhz, const char *report, const char *pick, const air *a)
{
    const uint64_t t0 = 1000 * S;
    searched out = { .end = CHAN_SAME };
    chan_state c = { .scans = 7 };
    ui_readings r = on(from, 1);
    char tuned[4];
    unsigned tuned_mhz = 0;
    uint64_t tuned_at = 0, reported = t0 + 10 * S;
    chan_own(&c, from, from_mhz, t0 - 100 * S);
    chan_poll(&c, &r, 1, t0 - 50 * S);
    chan_scan(&c, &r, t0);
    CHECK(chan_busy(&c));
    snprintf(tuned, sizeof tuned, "%s", from);
    for (uint64_t now = t0; now < t0 + 100 * S; now += 16667) {
        if (tuned_at == 0 && now >= reported) {
            snprintf(tuned, sizeof tuned, "%s", pick);
            tuned_mhz = 0;
            for (scan_hit h[SCAN_HITS], *i = h + scan_hits(report, h); i-- > h; )
                if (!strcmp(i->name, pick)) tuned_mhz = i->mhz;
            tuned_at = now;
        }
        if (a->app && now >= a->app_at + t0 && strcmp(tuned, a->app)) {
            snprintf(tuned, sizeof tuned, "%s", a->app);
            tuned_mhz = 0;
        }
        if ((now - t0) / 250000 != (now - 16667 - t0) / 250000) {
            r.seq++;
            /* The daemon writes less often than the file is read (goggles, 2026-12-16). */
            const int again = a->stall_us && tuned_mhz && now - tuned_at > a->lock_us &&
                              (now - tuned_at - a->lock_us) % (a->stall_us + 300000) < a->stall_us && r.has_offset;
            memcpy(r.name, tuned, sizeof r.name);
            if (tuned_at && r.scans == 7) { r.scans = 8; r.n_hits = scan_hits(report, r.hits); }
            if (!again) r.sync = r.has_offset = 0;
            if (again) {
            } else if (tuned_mhz && a->wild_us && now - tuned_at >= a->lock_us && now - tuned_at < a->lock_us + a->wild_us) {
                /* seen on A1 and B8 in the seconds after a scan */
                static const int wild[][2] = { { 37, 4153 }, { 91, 3031 }, { 43, 7557 }, { 56, -2009 }, { 79, -968 } };
                r.sync = wild[r.seq % 5][0]; r.has_offset = 1; r.offset_khz = wild[r.seq % 5][1];
            } else if (tuned_mhz && a->real_khz) {
                if (now - tuned_at >= a->lock_us) receive_real(a, tuned_mhz, r.seq, &r);
            } else if (tuned_mhz && a->mhz && now >= a->on_at + t0 && now - tuned_at >= a->lock_us)
                receive(a, (int)a->mhz - (int)tuned_mhz, r.seq, &r);
        }
        const chan_event e = chan_poll(&c, &r, tuned_at && !a->no_frames, now);
        if (e == CHAN_TRY) {
            out.tries++;
            CHECK(chan_busy(&c));
            if ((strcmp(tuned, c.tried.name) || tuned_mhz != c.tried.mhz) && !(a->refuses && !strcmp(a->refuses, c.tried.name))) {
                memcpy(tuned, c.tried.name, sizeof tuned);
                tuned_mhz = c.tried.mhz;
                tuned_at = now;
            }
        } else if (e != CHAN_SAME) {
            out.end = e;
            out.took = now - reported;
            snprintf(out.name, sizeof out.name, "%s", e == CHAN_FOUND ? c.tried.name : e == CHAN_OTHER ? r.name : c.name);
            out.mhz = e == CHAN_FOUND ? c.tried.mhz : c.mhz;
            CHECK(!chan_busy(&c));
            break;
        }
    }
    return out;
}

static void suite_search(void)
{
    const air drone = { .mhz = 5865, .lock_us = 600000, .sync = 95 };
    const air off = { 0 };
    searched s = search("R5", 5806, SCAN_A1, "A1", &drone);
    CHECK(s.end == CHAN_FOUND && !strcmp(s.name, "A1") && s.mhz == 5865 && s.tries == 3 && s.took < 8 * S);

    /* The second bench test, 2026-12-15, drone on A1. A1 stayed just below the receiver's limit, and
     * the search ended on B8 in one scan and on F7, with 100 % of lines in sync, in the other. */
    static const char missed[] = "A 1 5865 0x0a77 339.24 -53 0\nB 4 5790 0x0a2c 398.32 -51 1\nB 8 5866 0x0a78 1726.32 -38 1\n"
                                 "E 7 5925 0x0ab3 372.92 -52 1\nF 7 5860 0x0a72 1149.00 -42 1\nR 5 5806 0x0a3c 1063.96 -43 1\n";
    s = search("R5", 5806, missed, "B8", &drone);
    CHECK(s.end == CHAN_FOUND && !strcmp(s.name, "A1") && s.mhz == 5865 && s.tries == 3 && s.took < 8 * S);
    static const char f7[] = "A 5 5785 0x0a27 1200.00 -42 1\nF 7 5860 0x0a72 1149.00 -42 1\n";
    s = search("R5", 5806, f7, "A5", &drone);
    CHECK(s.end == CHAN_FOUND && !strcmp(s.name, "A1") && s.tries == 4 && s.took < 12 * S);

    /* every channel of the grid, from whatever stood out near it, for three makes of transmitter */
    for (int i = 0; i < MENU_BANDS * MENU_CHANNELS; i++)
        for (int near = -1; near <= 5; near++)
            for (int bias = -250; bias <= 250; bias += 250) {
                const unsigned mhz = k_ui_mhz[i / MENU_CHANNELS][i % MENU_CHANNELS];
                const air tx = { .mhz = mhz, .lock_us = 600000, .sync = 95, .bias = bias };
                char report[64];
                snprintf(report, sizeof report, "H 1 %u 0x1 900.00 -43 1\n", mhz - (unsigned)near);
                s = search("R1", 5658, report, "H1", &tx);
                /* one that reads low may end 1 MHz lower, where the picture is perfect */
                const int low = bias < 0 && s.mhz + 1 == mhz;
                CHECK(s.end == CHAN_FOUND && (low || (near ? s.mhz == mhz : strcmp(s.name, "H1") == 0)));
            }

    /* the drone really is on B8 now */
    const air on_b8 = { .mhz = 5866, .lock_us = 600000, .sync = 95 };
    s = search("A1", 5865, SCAN_A1, "A1", &on_b8);
    CHECK(s.end == CHAN_FOUND && !strcmp(s.name, "B8") && s.mhz == 5866);
    /* slow to lock: 2.5 s */
    const air slow = { .mhz = 5865, .lock_us = 2500000, .sync = 95 };
    s = search("R5", 5806, missed, "B8", &slow);
    CHECK(s.end == CHAN_FOUND && !strcmp(s.name, "A1"));
    /* a channel outside the menu's grid, when the scan found the drone right there */
    const air on_h = { .mhz = 5653, .lock_us = 600000, .sync = 95 };
    s = search("R5", 5806, "H 1 5653 0x09a3 900.00 -43 1\n", "H1", &on_h);
    CHECK(s.end == CHAN_FOUND && !strcmp(s.name, "H1") && s.mhz == 5653);

    /* Goggles, 2026-12-16: the VTX, set to A1, read 5864.9 to 5865.7 MHz. Searches ended on B8, 1 MHz
     * above, where the picture is ruined. They may start anywhere, from whatever the scan liked best,
     * with readings that jump about at first, and with a status file that is written slowly. */
    static const char tonight[] = "A 1 5865 0x0a77 1823.12 -38 1\nB 8 5866 0x0a78 1791.20 -38 1\nF 7 5860 0x0a72 1329.48 -41 1\n";
    static const char from_b8[] = "B 8 5866 0x0a78 1791.20 -38 1\n", from_f7[] = "F 7 5860 0x0a72 1329.48 -41 1\n";
    const char *const reports[] = { tonight, from_b8, from_f7 };
    for (int khz = 5864800; khz <= 5866300; khz += 100)
        for (int lies = 0; lies < 2; lies++)
            for (unsigned wild = 0; wild <= 4000000; wild += 1000000)
                for (unsigned stall = 0; stall <= 1000000; stall += 500000)
                    for (int i = 0; i < 6; i++) {
                        const air vtx = { .real_khz = khz, .lies = lies, .lock_us = 600000, .wild_us = wild, .stall_us = stall };
                        s = search(i < 3 ? "A1" : "R1", i < 3 ? 5865 : 5658, reports[i % 3], i % 3 == 2 ? "F7" : i % 3 ? "B8" : "A1", &vtx);
                        CHECK(s.end == CHAN_FOUND && s.took < 40 * S);
                        if (khz <= 5865700) CHECK(!strcmp(s.name, "A1") && s.mhz == 5865);
                        if (khz >= 5865900) CHECK(!strcmp(s.name, "B8") && s.mhz == 5866);
                        if (!wild && !stall) CHECK(s.took < 12 * S);
                    }

    /* drone off: interference on A6 is no picture, so back to the old channel */
    static const char noise[] = "A 6 5765 0x0a13 190.44 -52 1\nF 2 5760 0x0a0e 160.00 -54 1\n"
                                "R 4 5769 0x0a17 150.00 -55 1\nB 3 5771 0x0a19 140.00 -55 1\n";
    s = search("A1", 5865, noise, "A6", &off);
    CHECK(s.end == CHAN_BACK && !strcmp(s.name, "A1") && s.mhz == 5865 && s.tries == 5 && s.took < 22 * S);
    /* it is switched on during the search: its channel is tried again, third (goggles, 2026-12-16) */
    const air late = { .mhz = 5865, .lock_us = 600000, .sync = 95, .on_at = 15 * S };
    s = search("A1", 5865, noise, "A6", &late);
    CHECK(s.end == CHAN_FOUND && !strcmp(s.name, "A1") && s.tries == 5 && s.took < 16 * S);
    s = search("H3", 5753, "A 1 5865 0x1 3.10 -80 0\n", "A1", &off);
    CHECK(s.end == CHAN_BACK && !strcmp(s.name, "H3") && s.tries == 0);

    /* interference stronger than the drone: the drone is found after it */
    static const char mixed[] = "A 6 5765 0x0a13 990.44 -42 1\nA 1 5865 0x0a77 700.00 -45 1\nB 8 5866 0x0a78 690.00 -45 1\n";
    s = search("R5", 5806, mixed, "A6", &drone);
    CHECK(s.end == CHAN_FOUND && !strcmp(s.name, "A1"));
    /* a weak drone: a poor picture is better than none */
    const air weak = { .mhz = 5865, .lock_us = 600000, .sync = 45 };
    s = search("R5", 5806, SCAN_A1, "A1", &weak);
    CHECK(s.end == CHAN_FOUND && !strcmp(s.name, "A1") && s.tries == 3);
    /* the right channel can't be tuned to: the picture that was there is better than none */
    const air no_a1 = { .mhz = 5865, .lock_us = 600000, .sync = 95, .refuses = "A1" };
    s = search("R5", 5806, "F 7 5860 0x0a72 1149.00 -42 1\n", "F7", &no_a1);
    CHECK(s.end == CHAN_FOUND && !strcmp(s.name, "F7") && s.tries == 3);

    /* two names for one frequency: tried once, with the name in use before */
    static const char twins[] = "F 8 5880 0x0a86 900.00 -43 1\nR 7 5880 0x0a86 905.00 -43 1\n";
    const air r7 = { .mhz = 5880, .lock_us = 600000, .sync = 95 };
    s = search("F8", 5880, twins, "R7", &r7);
    CHECK(s.end == CHAN_FOUND && !strcmp(s.name, "F8") && s.tries == 3);
    s = search("F8", 5880, "A 1 5875 0x0a86 905.00 -43 1\n", "A1", &r7);
    CHECK(s.end == CHAN_FOUND && !strcmp(s.name, "F8"));
    s = search("F8", 5880, twins, "R7", &off);
    CHECK(s.end == CHAN_BACK && s.tries == 1);

    /* never more than CHAN_TRIES, however much stands out */
    static const char much[] = "A 1 5865 0x1 900.00 -43 1\nA 2 5845 0x1 890.00 -43 1\nA 3 5825 0x1 880.00 -43 1\n"
                               "A 4 5805 0x1 870.00 -43 1\nA 5 5785 0x1 860.00 -43 1\nA 6 5765 0x1 850.00 -43 1\n"
                               "A 7 5745 0x1 840.00 -43 1\nA 8 5725 0x1 830.00 -43 1\n";
    s = search("R5", 5806, much, "A1", &off);
    CHECK(s.end == CHAN_BACK && s.tries == CHAN_TRIES + 1 && s.took < 30 * S);

    /* the PC app picks a channel meanwhile: it wins */
    const air app = { .app = "E4", .app_at = 13 * S };
    s = search("A1", 5865, noise, "A6", &app);
    CHECK(s.end == CHAN_OTHER && !strcmp(s.name, "E4"));
    /* the receiver ignores one of the tunes: the next one gets its turn */
    const air deaf = { .mhz = 5865, .lock_us = 600000, .sync = 95, .refuses = "B8" };
    s = search("R5", 5806, "B 8 5866 0x1 990.00 -42 1\nA 6 5765 0x1 980.00 -42 1\nA 1 5865 0x1 970.00 -42 1\n", "A6", &deaf);
    CHECK(s.end == CHAN_FOUND && !strcmp(s.name, "A1"));
    /* no picture at all after the scan: keys must work again */
    const air dead = { .no_frames = 1 };
    s = search("A1", 5865, SCAN_A1, "A1", &dead);
    CHECK(s.end == CHAN_SCAN_FAILED && !strcmp(s.name, "A1"));

    /* a scan that never reports: give up after a minute */
    unsigned seq = 900;
    chan_state c = { .scans = 7 };
    ui_readings r = on("H3", ++seq);
    chan_own(&c, "H3", 5753, 500 * S);
    chan_poll(&c, &r, 1, 501 * S);
    chan_scan(&c, &r, 600 * S);
    r.seq = ++seq;
    CHECK(chan_poll(&c, &r, 1, 659 * S) == CHAN_SAME && chan_poll(&c, &r, 1, 660 * S) == CHAN_SCAN_FAILED);
    CHECK(chan_poll(&c, &r, 1, 661 * S) == CHAN_SAME && !chan_busy(&c));
    /* its report comes after all, without a result: its channel is not taken over either */
    r = on("B7", ++seq); r.scans = 8;
    CHECK(chan_poll(&c, &r, 0, 670 * S) == CHAN_SAME && chan_poll(&c, &r, 1, 671 * S) == CHAN_BACK);
    for (uint64_t t = 672; t < 680; t++) { r.seq = ++seq; CHECK(chan_poll(&c, &r, 1, t * S) == CHAN_SAME); }
    CHECK(!strcmp(c.name, "H3"));
    /* a search from the PC app is checked the same way */
    r = on("A1", ++seq); r.scans = 9; r.n_hits = scan_hits(SCAN_A1, r.hits);
    CHECK(chan_poll(&c, &r, 1, 700 * S) == CHAN_TRY && !strcmp(c.tried.name, "A1") && chan_busy(&c));
    /* the user picks a channel: the search is over */
    chan_own(&c, "R1", 5658, 701 * S);
    CHECK(!chan_busy(&c));
}

/* ---- drawing ---- */
static struct { int x, y, w, size; char s[64]; } texts[64];
static int n_texts;
static void saw_text(int x, int y, int w, int size, const char *s)
{
    if (n_texts == 64) return;
    texts[n_texts].x = x; texts[n_texts].y = y; texts[n_texts].w = w; texts[n_texts].size = size;
    snprintf(texts[n_texts++].s, sizeof texts[0].s, "%s", s);
}
static int drew(const char *s)
{
    for (int i = 0; i < n_texts; i++) if (!strcmp(texts[i].s, s)) return 1;
    return 0;
}
static int drew_part(const char *s)
{
    for (int i = 0; i < n_texts; i++) if (strstr(texts[i].s, s)) return 1;
    return 0;
}

/* What the goggles show, at their 1920x1080, over a picture of one grey. */
typedef struct { uint8_t y[1080][1920], uv[540][1920]; } shown;
#define PICTURE 90
static shown screen, second, third;
static ui_list list;
static void show(shown *s, const ui_list *l)
{
    memset(s, PICTURE, sizeof *s);
    for (int y = 0; y < 1080; y++) {
        ui_compose(s->y[y], y, 0, l);
        if (!(y & 1)) ui_compose(s->uv[y / 2], y, 1, l);
    }
}
/* Anything drawn there; in layout units. */
static int touched(const shown *s, int x0, int y0, int x1, int y1)
{
    for (int y = 3 * y0; y < 3 * y1; y++)
        for (int x = 3 * x0; x < 3 * x1; x++)
            if (s->y[y][x] != PICTURE || s->uv[y / 2][x] != PICTURE) return 1;
    return 0;
}

#define NOTICE40 "MP4 could not start, recording AVI now.."
static n3_menu g_m;
static hud_view g_hud;
static ui_view view(menu_page_t page)
{
    g_m = ready();
    if (page == MP_LOADING || page == MP_NOSTICK) {
        menu_stick(&g_m, 0, 10 * S);
        menu_key(&g_m, MK_OK, page == MP_LOADING ? 11 * S : 71 * S);
    } else if (page != MP_CLOSED) {
        g_m = at_page(page);
    }
    g_hud = (hud_view){ 3, WARN_NONE, 0 };
    return (ui_view){ .menu = &g_m, .hud = &g_hud, .channel = "A1", .mhz = 5865, .db = -44, .rec_s = -1,
                      .goggles_mv = 7945, .status_line = 1, .clip = "DJI_0005.MP4",
                      .value = { "16:9", "120 %", "Off", "NTSC", "Off", "MP4 + HUD", "Quality", "Off", "Quad", "+1",
                                 "-20", "+20", "Medium", "-20", "Off", "Off", "20 MHz next start", "Off", "Off" } };
}

static unsigned draw_checked(const ui_view *v, overlay_rect r[3])
{
    /* The list still holds the last frame: nothing of it may show. */
    n_texts = 0;
    ui_draw(&list, v);
    const int drawn = n_texts;
    const unsigned n = list.areas;
    CHECK(n <= 3 && list.count < UI_ITEMS);
    memcpy(r, list.area, sizeof list.area);
    show(&screen, &list);
    int outside = 0;
    for (int y = 0; y < 1080; y++)
        for (int x = 0; x < 1920; x++) {
            int in = 0, in_uv = 0;
            for (unsigned i = 0; i < n; i++) {
                const int cols = x >= 3 * (int)r[i].left && x < 3 * (int)r[i].right;
                in |= cols && y >= 3 * (int)r[i].first && y < 3 * (int)r[i].end;
                in_uv |= (x | 1) >= 3 * (int)r[i].left && (x & ~1) < 3 * (int)r[i].right &&
                         (y | 1) >= 3 * (int)r[i].first && (y & ~1) < 3 * (int)r[i].end;
            }
            outside += !in && screen.y[y][x] != PICTURE;
            outside += !in_uv && screen.uv[y / 2][x] != PICTURE;
        }
    CHECK(!outside);
    for (unsigned i = 0; i < n; i++) {
        CHECK(r[i].first < r[i].end && r[i].left < r[i].right && r[i].end <= 360 && r[i].right <= 640);
        if (i) CHECK(r[i].first >= r[i - 1].first);
        for (unsigned j = 0; j < i; j++) /* areas never overlap: each is blended on its own */
            CHECK(r[i].first >= r[j].end || r[j].first >= r[i].end || r[i].left >= r[j].right || r[j].left >= r[i].right);
    }
    for (int i = 0; i < drawn; i++) {
        static const int above[3] = { 10, 13, 17 }, below[3] = { 3, 4, 5 };
        int top = texts[i].y - above[texts[i].size], end = texts[i].y + below[texts[i].size], in = 0;
        for (unsigned k = 0; k < n; k++)
            in |= top >= (int)r[k].first && end <= (int)r[k].end && texts[i].x >= (int)r[k].left &&
                  texts[i].x + texts[i].w <= (int)r[k].right;
        if (!in) { failures++; printf("text outside: %s\n", texts[i].s); }
        for (int j = 0; j < i; j++) {
            int jt = texts[j].y - above[texts[j].size], je = texts[j].y + below[texts[j].size];
            if (texts[i].x < texts[j].x + texts[j].w && texts[j].x < texts[i].x + texts[i].w && top < je && jt < end) {
                failures++;
                printf("texts overlap: '%s' and '%s'\n", texts[i].s, texts[j].s);
            }
        }
    }
    return n;
}

static void draw_pages(void)
{
    overlay_rect r[3] = { { 0 } };
    static const int widest[] = { MP_LOADING, MP_NOSTICK, MP_MAIN, MP_CHANNEL, MP_PICTURE, MP_RECORDINGS,
                                  MP_ADVANCED, MP_ASK_SCAN, MP_ASK_LEAVE };
    for (unsigned p = 0; p < sizeof widest / sizeof widest[0]; p++) {
        ui_view v = view((menu_page_t)widest[p]);
        int rows = menu_row_count(g_m.page);
        for (int row = 0; row < (rows ? rows : 1); row++) {
            g_m.row = row;
            v.rec_s = row & 1 ? 5999 : -1;
            unsigned n = draw_checked(&v, r);
            CHECK(n == 2);
            CHECK(r[0].left == 20 && r[0].right <= 310 && r[0].first >= 34 && r[0].end <= 322);
            CHECK(r[1].first == 326 && r[1].end == 350);
            CHECK(!drew_part("...")); /* nothing of ours needs shortening */
        }
        CHECK(drew("Back"));
    }

    ui_view v = view(MP_MAIN);
    draw_checked(&v, r);
    CHECK(drew("Analog") && drew("A1  -44 dB") && drew("Record") && drew("Start") && drew("Leave Analog"));
    v.rec_s = 134;
    draw_checked(&v, r);
    CHECK(drew("Stop 02:14") && drew("02:14"));
    second = screen;
    g_m.row = 1;
    draw_checked(&v, r);
    CHECK(memcmp(&second, &screen, sizeof screen)); /* the selected row can be seen */

    v = view(MP_LOADING);
    draw_checked(&v, r);
    CHECK(drew("Loading menu") && !drew_part("%"));
    third = screen;
    v.anim_ms = 400;
    draw_checked(&v, r);
    CHECK(memcmp(&third, &screen, sizeof screen)); /* the bar moves */
    for (v.anim_ms = 0; v.anim_ms < 6000; v.anim_ms += 370) draw_checked(&v, r); /* and stays in the panel */
    v.anim_ms = 0xFFFFFFFFu;
    draw_checked(&v, r);

    v = view(MP_NOSTICK);
    draw_checked(&v, r);
    CHECK(drew("Record") && drew("The joystick is not available.") && drew("Change channels in the PC app."));
    CHECK(!drew("Channel"));

    v = view(MP_CHANNEL);
    for (int c = 0; c < 40; c++) {
        g_m.band = c / 8; g_m.ch = c % 8;
        draw_checked(&v, r);
    }
    g_m.band = 0; g_m.ch = 4;
    draw_checked(&v, r);
    CHECK(drew("R5  5806 MHz") && drew("Now on A1"));
    /* Band H: shown by name, no cell outlined. */
    second = screen;
    g_m.cur_band = -1;
    v.channel = "H3";
    draw_checked(&v, r);
    CHECK(drew("Now on H3") && memcmp(&second, &screen, sizeof screen));

    v = view(MP_RECORDINGS);
    g_m.row = 1;
    v.clip = "Stop recording first";
    draw_checked(&v, r);
    CHECK(drew_part("Stop recording first") && !drew_part("..."));

    /* Advanced has 10 rows and shows 8: the top, then the window that ends on the selection, and where it is. */
    v = view(MP_ADVANCED);
    draw_checked(&v, r);
    CHECK(drew("1/10") && drew("Decoder") && drew("Antenna") && !drew("Bandwidth") && !drew("NTSC V-sign"));
    g_m.row = 8;
    draw_checked(&v, r);
    CHECK(drew("9/10") && !drew("Decoder") && drew("Auto level") && drew("Bandwidth") && !drew("NTSC V-sign"));
    CHECK(drew("‹ 20 MHz next start ›"));
    g_m.row = 9;
    draw_checked(&v, r);
    CHECK(drew("10/10") && !drew("Auto level") && drew("Gamma") && drew("NTSC V-sign"));
    CHECK(drew("Chroma smooth") && drew("Weak-signal adapt") && !drew_part("..."));
    v = view(MP_PICTURE);
    g_m.row = 7;
    draw_checked(&v, r);
    CHECK(drew("Shape") && drew("Status line") && !drew_part("/8")); /* fits: no position shown */
}

static void draw_hud(void)
{
    overlay_rect r[3] = { { 0 } };
    ui_view v = view(MP_CLOSED);
    CHECK(draw_checked(&v, r) == 1 && r[0].first == 326);
    CHECK(drew("A1") && drew("5865") && drew("Goggles") && drew("7.9 V") && !drew_part(":"));
    CHECK(!touched(&screen, 0, 0, 640, 326));
    v.goggles_mv = 7950;
    draw_checked(&v, r);
    CHECK(drew("7.9 V")); /* never shown higher than it is */
    v.goggles_mv = 8058;
    draw_checked(&v, r);
    CHECK(drew("8.0 V"));
    v.goggles_mv = 0;
    draw_checked(&v, r);
    CHECK(!drew("Goggles") && !touched(&screen, 320, 0, 640, 360));

    for (int b = 0; b <= 4; b++) { /* every number of bars looks different */
        static shown seen[5];
        g_hud.bars = b;
        draw_checked(&v, r);
        seen[b] = screen;
        for (int o = 0; o < b; o++) CHECK(memcmp(&seen[o], &seen[b], sizeof screen));
    }

    v = view(MP_CLOSED);
    v.status_line = 0;
    CHECK(draw_checked(&v, r) == 0);
    v.rec_s = 0;
    CHECK(draw_checked(&v, r) == 1 && drew("00:00") && !drew("A1") && !drew("Goggles"));
    g_hud.warn = WARN_WEAK;
    CHECK(draw_checked(&v, r) == 2 && drew("Weak signal") && drew("00:00"));

    v = view(MP_CLOSED);
    g_hud.warn = WARN_NO_SIGNAL;
    CHECK(draw_checked(&v, r) == 2 && drew("No signal") && r[0].first == 298 && r[0].end == 320);
    CHECK(r[0].left + r[0].right == 640); /* centred */
    g_hud.warn = WARN_NOTICE;
    v.notice = "Saved DJI_0005";
    CHECK(draw_checked(&v, r) == 2 && drew("Saved DJI_0005") && !drew("No signal"));

    /* with the menu open: to the right of the panel, and short enough */
    static const menu_page_t pages[] = { MP_MAIN, MP_CHANNEL, MP_LOADING };
    for (int i = 0; i < 3; i++) {
        v = view(pages[i]);
        g_hud.warn = WARN_NOTICE;
        v.notice = NOTICE40;
        CHECK(sizeof NOTICE40 == 41);
        CHECK(draw_checked(&v, r) == 3 && drew(NOTICE40));
        CHECK(r[1].first == 298 && r[1].left > r[0].right && r[1].right <= 620);
    }
    v = view(MP_CHANNEL);
    g_hud.warn = WARN_NOTICE;
    v.notice = "A notice so long that it can not fit next to the open menu in any way at all";
    draw_checked(&v, r);
    CHECK(drew_part("...") && drew_part("A notice so"));
}

static void draw_card(void)
{
    overlay_rect r[3] = { { 0 } };
    ui_view v = view(MP_CLOSED);
    g_hud.card = 1;
    g_hud.bars = 0;
    CHECK(draw_checked(&v, r) == 2);
    CHECK(drew("No signal on A1") && drew("A1, 5865 MHz?") && touched(&screen, 300, 170, 340, 190));
    CHECK(r[0].left + r[0].right == 640 && r[0].end <= 298);
    v.channel = "H3";
    v.mhz = 0;
    draw_checked(&v, r);
    CHECK(drew("No signal on H3") && !drew_part("MHz"));
    /* The menu is more important than the card; the label takes over. */
    v = view(MP_MAIN);
    g_hud.card = 1;
    CHECK(draw_checked(&v, r) == 3 && drew("No signal") && !drew("No signal on A1"));
}

/* A search: the receiver's own page is replaced, then each channel is tried with the picture on. */
static void draw_search(void)
{
    overlay_rect r[3] = { { 0 } };
    ui_view v = view(MP_CLOSED);
    v.searching = 5771;
    v.status_line = 0;
    CHECK(draw_checked(&v, r) == 1 && drew("Finding your channel") && drew("Checking 5771 MHz"));
    CHECK(r[0].left + r[0].right == 640 && r[0].end <= 298);
    g_hud.warn = WARN_NOTICE;
    v.notice = "Still searching";
    CHECK(draw_checked(&v, r) == 2 && drew("Still searching"));
}

static int blocks(const shown *s, int x0, int y0, int x1, int y1)
{
    int other = 0;
    for (int y = 3 * y0; y < 3 * y1; y += 3)
        for (int x = 3 * x0; x < 3 * x1; x += 3)
            for (int i = 1; i < 9; i++) other += s->y[y + i / 3][x + i % 3] != s->y[y][x];
    return !other;
}

/* User, 2026-12-15: "The text looks a bit pixelated". Text drawn at 640x360 became blocks of
 * 3x3 equal pixels; it must use every pixel of the display, like the rounded corners. */
static void draw_sharp(void)
{
    overlay_rect r[3] = { { 0 } };
    ui_view v = view(MP_MAIN);
    draw_checked(&v, r);
    for (int i = 0; i < n_texts; i++)
        if (texts[i].w) CHECK(!blocks(&screen, texts[i].x, texts[i].y - 8, texts[i].x + texts[i].w, texts[i].y));
    CHECK(!blocks(&screen, (int)r[0].left, (int)r[0].first, (int)r[0].left + 4, (int)r[0].first + 4));
    /* the picture shows in the corner, and the corner is round: more panel in every row down */
    CHECK(screen.y[3 * r[0].first][3 * r[0].left] == PICTURE);
    int last = 1920;
    for (int y = 3 * (int)r[0].first; y < 3 * (int)r[0].first + 9; y++) {
        int x = 3 * (int)r[0].left;
        while (screen.y[y][x] == PICTURE) x++;
        CHECK(x <= last);
        last = x;
    }
    CHECK(last == 3 * (int)r[0].left);
    /* grey levels at the edges of letters, not only on and off */
    int levels[256] = { 0 }, n = 0;
    for (int y = 3 * 48; y < 3 * 60; y++) for (int x = 3 * 34; x < 3 * 90; x++) n += !levels[screen.y[y][x]]++;
    CHECK(n >= 8);
    /* dark text on the yellow row takes the yellow away in the colour planes too */
    g_m.row = 0;
    draw_checked(&v, r);
    int most = 0;
    for (int y = 3 * 72 / 2; y < 3 * 84 / 2; y++)
        for (int x = 3 * 34; x < 3 * 80; x += 2) if (screen.uv[y][x] > most) most = screen.uv[y][x];
    CHECK(most > 110);
}

/* The picture is prepared by three threads: each row must come out the same on its own. */
static void draw_rows_alone(void)
{
    ui_view v = view(MP_CHANNEL);
    ui_draw(&list, &v);
    show(&second, &list);
    memset(&screen, PICTURE, sizeof screen);
    for (int y = 1079; y >= 0; y--) {
        if (y & 1) ui_compose(screen.uv[y / 2], y - 1, 1, &list);
        ui_compose(screen.y[y], y, 0, &list);
    }
    CHECK(!memcmp(&screen, &second, sizeof screen));
}

static void draw_font(void)
{
    CHECK(ui_text_width(UI_TEXT, "") == 0 && ui_text_width(UI_TEXT, "AB") > ui_text_width(UI_TEXT, "A"));
    CHECK(ui_text_width(UI_LARGE, "A1") > ui_text_width(UI_TEXT, "A1"));
    CHECK(ui_text_width(UI_TEXT, "‹") > 0);
    /* characters that are not in the font are skipped, not drawn as something else */
    CHECK(ui_text_width(UI_TEXT, "Aé\x01") == ui_text_width(UI_TEXT, "A"));
    list = (ui_list){ 0 };
    ui_area(&list, 0, 0, 640, 360);
    ui_text(&list, 630, 5, UI_LARGE, "WWW", UI_FG); /* over two edges: no crash */
    ui_text(&list, -8, 362, UI_LARGE, "WWW", UI_FG);
    show(&screen, &list);
    CHECK(!touched(&screen, 100, 0, 600, 360) && touched(&screen, 630, 0, 640, 10));
    for (int i = 0; i < 2 * UI_ITEMS; i++) ui_text(&list, 10, 10, UI_TEXT, "x", UI_FG);
    CHECK(list.count == UI_ITEMS); /* full: the rest is left out */
}
static void draw_banner(void)
{
    ui_banner(&list, "DVR PLAYBACK | ANY KEY: LIVE");
    CHECK(list.areas == 1 && list.area[0].end <= 352 && list.area[0].left == 20);
    show(&screen, &list);
    CHECK(touched(&screen, 20, 320, 200, 352) && !touched(&screen, 0, 0, 640, 320));
    ui_banner(&list, "N3 ANALOG A1 (5865 MHZ) | STARTING SDR STREAM... (HOLD BACK 1.2s TO EXIT) and far more than fits here");
    CHECK(list.area[0].right <= UI_RIGHT);
    /* the wait screen: up to two more lines on top, none of the messages shortened */
    ui_banner(&list, "Analog R5, 5806 MHz | Hold Back to leave");
    ui_banner_above(&list, "Radio did not start after 3 tries - returning to O4", UI_FG);
    CHECK(!strstr(list.item[list.count - 1].s, "..."));
    ui_banner_above(&list, "Menu files out of date - run Update in PC app", UI_PICK);
    CHECK(!strstr(list.item[list.count - 1].s, "..."));
    CHECK(list.areas == 3 && list.area[0].end <= list.area[1].first && list.area[1].end <= list.area[2].first);
    show(&screen, &list);
    for (int i = 0; i < 3; i++)
        CHECK(touched(&screen, 20, (int)list.area[i].first, 200, (int)list.area[i].end));
    ui_banner_above(&list, "one too many", UI_FG);
    CHECK(list.areas == 3);
}

static ui_view openipc_view(menu_page_t page)
{
    g_m = openipc_ready();
    if (page == MP_LOADING || page == MP_NOSTICK) {
        menu_stick(&g_m, 0, 10 * S);
        menu_key(&g_m, MK_OK, page == MP_LOADING ? 11 * S : 71 * S);
    } else if (page != MP_CLOSED) {
        g_m.page = page;
        g_m.row = 0;
    }
    g_hud = (hud_view){ 3, WARN_NONE, 0 };
    return (ui_view){
        .menu = &g_m, .hud = &g_hud, .channel = "CH 161", .mhz = 5805, .db = -38, .rec_s = -1,
        .goggles_mv = 7945, .status_line = 1,
        .value = { [SET_STATUS_LINE] = "On" },
        .detail = { "-38 / -42 dBm", "59.9 fps  H.265", "54248", "7", "877", "28 / 3", "4080", "0" },
    };
}

static void draw_openipc(void)
{
    overlay_rect r[3] = { { 0 } };
    ui_view v = openipc_view(MP_MAIN);
    CHECK(draw_checked(&v, r) == 2);
    CHECK(drew("OpenIPC") && drew("CH 161  -38 dBm") && drew("Channel") && drew("Link details") &&
          drew("Status line") && drew("Leave OpenIPC") && drew("On") && drew("Hold Back"));
    g_m.row = OMAIN_STATUS;
    draw_checked(&v, r);
    CHECK(drew("‹ On ›") && drew("toggle"));

    v = openipc_view(MP_CHANNEL);
    g_m.ch = 1; /* channel 153 */
    CHECK(draw_checked(&v, r) == 2);
    CHECK(drew("Channel") && drew("Active: 161") && drew("cancel") && drew("apply") &&
          drew("149") && drew("153") && drew("165") && drew("5765 MHz") && !drew("Current channel"));
    g_m.ch = g_m.cur_ch;
    g_m.quick = 1;
    draw_checked(&v, r);
    CHECK(drew("Quick channel") && drew("Current channel") && drew("done") && !drew("apply"));

    v = openipc_view(MP_OPENIPC_DETAILS);
    CHECK(draw_checked(&v, r) == 2);
    CHECK(drew("Link details") && drew("RADIO LINK") && drew("VIDEO DECODER") &&
          drew("Antenna RSSI") && drew("-38 / -42 dBm") && drew("59.9 fps  H.265") && drew("Decoder errors"));
    const overlay_px pick = overlay_px_of(UI_PICK);
    for (unsigned i = 0; i < list.count; i++)
        CHECK(list.item[i].color.y != pick.y || list.item[i].color.cb != pick.cb || list.item[i].color.cr != pick.cr);

    v = openipc_view(MP_NOSTICK);
    CHECK(draw_checked(&v, r) == 2);
    CHECK(drew("The joystick is not available.") && drew("Hold Back for 1.2 s to leave.") && !drew("Record"));

    v = openipc_view(MP_ASK_LEAVE);
    CHECK(draw_checked(&v, r) == 2);
    CHECK(drew("Leave OpenIPC?") && drew("normal DJI screen returns."));

    v = openipc_view(MP_CLOSED);
    CHECK(draw_checked(&v, r) == 1 && !drew("OpenIPC")); /* Live view only has the status line. */
    v.status_line = 0;
    CHECK(draw_checked(&v, r) == 0); /* Clean picture. */
    v.openipc_target = 165;
    CHECK(draw_checked(&v, r) == 1 && drew("Switching to CH 165") && r[0].first == UI_WARN_Y);
    v.openipc_video = OVIDEO_NO_SIGNAL;
    CHECK(draw_checked(&v, r) == 1 && drew("Switching channel") && drew("CH 165  /  5825 MHz"));
    v.openipc_target = 0;
    v.status_line = 1;
    g_hud.bars = 0;
    static const struct { openipc_video_state state; const char *title; } cards[] = {
        { OVIDEO_STARTING, "Starting receiver" },
        { OVIDEO_RADIO_UNKNOWN, "Radio status unavailable" },
        { OVIDEO_NO_SIGNAL, "Waiting for signal" },
        { OVIDEO_NO_VIDEO, "Waiting for video" },
        { OVIDEO_INTERRUPTED, "Video interrupted" },
    };
    for (unsigned i = 0; i < sizeof cards / sizeof cards[0]; i++) {
        v.openipc_video = cards[i].state;
        CHECK(draw_checked(&v, r) == 2);
        CHECK(drew(cards[i].title) && drew("CH 161  /  5805 MHz") && drew("Move 5D") && drew("Hold Back"));
    }
    g_m.page = MP_OPENIPC_DETAILS;
    memset(v.detail, 0, sizeof v.detail);
    CHECK(draw_checked(&v, r) == 3);
    CHECK(drew("--") && drew("Video interrupted") && r[1].left > r[0].right);
    g_m.page = MP_CLOSED;
    g_hud.warn = WARN_NOTICE;
    v.notice = "Could not confirm CH 165";
    v.notice_bad = 1;
    CHECK(draw_checked(&v, r) == 3);
    CHECK(drew(v.notice) && drew("Video interrupted"));
}

static void draw_stride(void)
{
    /* The N3 decoder writes NV12 at 2048-byte stride. The menu compositor must
     * use display columns 0..1919 and leave the padding untouched. */
    static uint8_t frame_y[1080][2048], frame_uv[540][2048];
    ui_view v = openipc_view(MP_MAIN);
    ui_draw(&list, &v);
    memset(frame_y, 90, sizeof frame_y);
    memset(frame_uv, 90, sizeof frame_uv);
    for (int y = 0; y < 1080; y++) ui_compose(frame_y[y], y, 0, &list);
    for (int y = 0; y < 1080; y += 2) ui_compose(frame_uv[y / 2], y, 1, &list);
    CHECK(frame_y[3 * (UI_PANEL_Y + 40)][3 * (UI_PANEL_X + 40)] != 90);
    CHECK(frame_uv[3 * UI_PANEL_Y / 2][3 * UI_PANEL_X + 40] != 90);
    int padding_changed = 0;
    for (int y = 0; y < 1080; y++)
        for (int x = 1920; x < 2048; x++) padding_changed += frame_y[y][x] != 90;
    for (int y = 0; y < 540; y++)
        for (int x = 1920; x < 2048; x++) padding_changed += frame_uv[y][x] != 90;
    CHECK(!padding_changed);
}

static void suite_draw(void)
{
    draw_font();
    draw_banner();
    draw_pages();
    draw_hud();
    draw_card();
    draw_search();
    draw_sharp();
    draw_rows_alone();
    draw_openipc();
    draw_stride();
}

int main(int argc, char **argv)
{
    const char *suite = argc > 1 ? argv[1] : "";
    if (!strcmp(suite, "conf")) suite_conf();
    if (!strcmp(suite, "menu")) suite_menu();
    if (!strcmp(suite, "hud")) suite_hud();
    if (!strcmp(suite, "draw")) suite_draw();
    if (!strcmp(suite, "readings")) suite_readings();
    if (!strcmp(suite, "channel")) suite_channel();
    if (!strcmp(suite, "search")) suite_search();
    printf("%s: %d checks, %d failed\n", suite, checks, failures);
    return !checks || failures;
}
