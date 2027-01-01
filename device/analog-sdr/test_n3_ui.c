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
/* The settings of every earlier version go once, with the channel; from this version on nothing goes. */
static void suite_fresh(void)
{
    static const char choice[] = "ui_choice.conf";
    static const struct { const char *conf; int resets; } cases[] = {
        { NULL, 1 }, { "", 1 }, { "aspect169=1\nosd=0\n", 1 }, { "conf_v=1\nosd=0\n", 1 }, { "conf_v=2\nosd=0\n", 1 },
        { "conf_v=3\nband=F\nch=4\nosd=0\nrf_bw=4\n", 1 }, { "conf_v=x\nosd=0\n", 1 },
        { "conf_v=4\n", 0 }, { "conf_v=4\nosd=0\nrf_bw=4\n", 0 }, { "conf_v=5\nosd=0\nnew=1\n", 0 } };
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        conf_put(cases[i].conf);
        FILE *f = fopen(choice, "wb");
        fputs("1 3\n", f);
        fclose(f);
        CHECK(conf_start_fresh(CONF, choice, ANALOG_CONF_VERSION) == cases[i].resets);
        CHECK(!strcmp(conf_text(), cases[i].resets ? "conf_v=4\n" : cases[i].conf));
        CHECK((access(choice, F_OK) != 0) == cases[i].resets);
        CHECK(!conf_start_fresh(CONF, choice, ANALOG_CONF_VERSION)); /* once */
        CHECK(conf_set_int(CONF, "osd", 0) && !conf_start_fresh(CONF, choice, ANALOG_CONF_VERSION) && !conf_get_int(CONF, "osd", 1));
    }
    remove(choice);
    /* No saved channel, and a file that can't be read whole: that one stays. */
    conf_put("conf_v=3\n");
    CHECK(conf_start_fresh(CONF, choice, ANALOG_CONF_VERSION) && !strcmp(conf_text(), "conf_v=4\n"));
    static char big[6000];
    memset(big, 'a', sizeof big - 1);
    conf_put(big);
    CHECK(!conf_start_fresh(CONF, choice, ANALOG_CONF_VERSION) && !strcmp(conf_text(), big));
    conf_put(NULL);
}
static void suite_conf(void)
{
    suite_fresh();
    conf_put("conf_v=2\nosd=1\nfuture=9\n");
    CHECK(conf_set_int(CONF, "osd", 0));
    CHECK(!strcmp(conf_text(), "conf_v=2\nosd=0\nfuture=9\n"));
    CHECK(conf_set_int(CONF, "ch", 2)); /* key absent: added at the end */
    CHECK(!strcmp(conf_text(), "conf_v=2\nosd=0\nfuture=9\nch=2\n"));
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
static const menu_page_t OPEN_PAGES[] = { MP_MAIN, MP_CHANNEL, MP_MORE, MP_PICTURE, MP_FILTERS,
                                          MP_ASK_SCAN, MP_ASK_LEAVE };
enum { N_OPEN = sizeof OPEN_PAGES / sizeof OPEN_PAGES[0] };
/* The keys after the first OK that reach each of them: D down, R right, O OK. */
static const char *const OPEN_PATH[N_OPEN] = { "", "O", "DDDO", "DDDOO", "DDDORO", "DRO", "DDDRO" };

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
        if (OPEN_PAGES[i] != page) continue;
        for (const char *k = OPEN_PATH[i]; *k; k++)
            menu_key(&m, *k == 'D' ? MK_DOWN : *k == 'R' ? MK_RIGHT : MK_OK, 10 * S);
    }
    if (m.page != page) { failures++; printf("at_page(%d) reached %d\n", page, m.page); }
    return m;
}
static menu_act_t act(n3_menu *m, menu_key_t k, uint64_t now) { return menu_key(m, k, now).act; }
static int tile(const n3_menu *m) { return menu_tile(m->page, m->row, m->col); }

/* The codes a push sends on the goggles (issue 75), and where the cursor of the channel page must go. */
static void menu_directions(void)
{
    static const struct { unsigned code; int band, ch; } push[] = {
        { 108, -1, 0 }, { 103, 1, 0 }, { 106, 0, -1 }, { 105, 0, 1 }, /* up, down, left, right */
    };
    menu_key_t key = MK_BACK; /* no push gives this one; some compilers warn without it */
    for (unsigned i = 0; i < 4; i++) {
        n3_menu m = at_page(MP_CHANNEL);
        m.band = 2;
        m.ch = 3;
        CHECK(menu_key_of(push[i].code, &key));
        menu_key(&m, key, 11 * S);
        CHECK(m.band == 2 + push[i].band && m.ch == 3 + push[i].ch);
    }
    CHECK(menu_key_of(28, &key) && key == MK_OK);
    CHECK(menu_key_of(158, &key) && key == MK_BACK);
    CHECK(!menu_key_of(116, &key)); /* power */
}

static void menu_opening(void)
{
    n3_menu m = ready();
    CHECK(m.page == MP_CLOSED);
    CHECK(act(&m, MK_BACK, 10 * S) == ACT_NONE && m.page == MP_CLOSED);
    CHECK(act(&m, MK_OK, 10 * S) == ACT_NONE && m.page == MP_MAIN && tile(&m) == TILE_CHANNEL);
    menu_key(&m, MK_DOWN, 10 * S);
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
    CHECK(m.page == MP_MAIN && tile(&m) == TILE_CHANNEL);
    menu_key(&m, MK_DOWN, 103 * S);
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
    CHECK(m.page == MP_NOSTICK && menu_rows(MP_NOSTICK) == 1 && menu_tile(MP_NOSTICK, 0, 0) == TILE_RECORD);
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


/* The pages as tiles, and moving between them. */
static void menu_tiles(void)
{
    static const int main_tiles[4][2] = { { TILE_CHANNEL, TILE_NONE }, { TILE_RECORD, TILE_FIND },
                                          { SET_ASPECT, SET_STATUS_LINE },
                                          { TILE_MORE, TILE_LEAVE } };
    CHECK(menu_rows(MP_MAIN) == 4);
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 2; c++) {
            CHECK(menu_tile(MP_MAIN, r, c) == main_tiles[r][c]);
            CHECK(menu_cols(MP_MAIN, r) == (main_tiles[r][1] == TILE_NONE ? 1 : 2));
        }
    CHECK(menu_tile(MP_MAIN, 4, 0) == TILE_NONE && menu_tile(MP_MAIN, -1, 0) == TILE_NONE);
    CHECK(menu_rows(MP_MORE) == 4 && menu_tile(MP_MORE, 0, 0) == TILE_PICTURE && menu_tile(MP_MORE, 0, 1) == TILE_FILTERS);
    CHECK(menu_tile(MP_MORE, 1, 0) == SET_ANTENNA && menu_cols(MP_MORE, 1) == 1);
    CHECK(menu_tile(MP_MORE, 2, 0) == SET_RF_BW && menu_cols(MP_MORE, 2) == 1);
    CHECK(menu_tile(MP_MORE, 3, 0) == TILE_BACK && menu_tile(MP_MORE, 3, 1) == SET_BOOT_ANALOG && menu_cols(MP_MORE, 3) == 2);
    CHECK(MENU_BOOT_ANALOG_DEFAULT == 0);
    CHECK(menu_rows(MP_PICTURE) == 5 && menu_tile(MP_PICTURE, 0, 0) == SET_BRIGHTNESS && menu_tile(MP_PICTURE, 0, 1) == SET_CONTRAST);
    CHECK(menu_tile(MP_PICTURE, 1, 0) == SET_SHARPNESS && menu_tile(MP_PICTURE, 1, 1) == SET_GAMMA);
    CHECK(menu_tile(MP_PICTURE, 2, 0) == SET_SATURATION && menu_tile(MP_PICTURE, 2, 1) == SET_AUTOLEVEL);
    CHECK(menu_tile(MP_PICTURE, 3, 0) == SET_BW && menu_tile(MP_PICTURE, 3, 1) == SET_STANDARD);
    CHECK(menu_tile(MP_PICTURE, 4, 0) == TILE_BACK && menu_tile(MP_PICTURE, 4, 1) == SET_VSIGN);
    CHECK(menu_rows(MP_FILTERS) == 3 && menu_tile(MP_FILTERS, 0, 0) == SET_DESPIKE && menu_tile(MP_FILTERS, 0, 1) == SET_MONO_COMB);
    CHECK(menu_tile(MP_FILTERS, 1, 0) == SET_CHROMA_SMOOTH && menu_tile(MP_FILTERS, 1, 1) == SET_WEAK_ADAPT);
    CHECK(menu_rows(MP_ASK_SCAN) == 1 && menu_tile(MP_ASK_SCAN, 0, 0) == TILE_STAY && menu_tile(MP_ASK_SCAN, 0, 1) == TILE_YES);
    CHECK(menu_rows(MP_CHANNEL) == 0 && menu_rows(MP_LOADING) == 0);

    /* The menu's defaults (n3_menu.h, read when built); Chroma smooth and Auto level on, 4:3: the owner, 2026-12-27 */
    CHECK(MENU_DESPIKE_DEFAULT == 1 && MENU_MONO_COMB_DEFAULT == 1);
    CHECK(MENU_CHROMA_SMOOTH_DEFAULT == 1 && MENU_AUTO_LEVEL_DEFAULT == 1 && CONF_ASPECT169_DEFAULT == 0 && MENU_WEAK_ADAPT_DEFAULT == 1 && MENU_RF_BW_DEFAULT == 5);
    CHECK(ANT_DEFAULT == ANT_QUAD);

    n3_menu m = at_page(MP_MAIN);
    CHECK(tile(&m) == TILE_CHANNEL);
    menu_key(&m, MK_DOWN, 11 * S);
    CHECK(tile(&m) == TILE_RECORD);
    menu_key(&m, MK_RIGHT, 11 * S);
    CHECK(tile(&m) == TILE_FIND);
    menu_key(&m, MK_DOWN, 11 * S);
    CHECK(tile(&m) == SET_STATUS_LINE && m.col == 1); /* stays in its column */
    for (int i = 0; i < 2; i++) menu_key(&m, MK_UP, 11 * S);
    CHECK(tile(&m) == TILE_CHANNEL && m.col == 0); /* a one-tile row */
    menu_key(&m, MK_UP, 11 * S);
    CHECK(tile(&m) == TILE_MORE); /* wraps */
    menu_key(&m, MK_RIGHT, 11 * S);
    menu_key(&m, MK_RIGHT, 11 * S);
    CHECK(tile(&m) == TILE_MORE); /* wraps in the row */
    menu_key(&m, MK_LEFT, 11 * S);
    CHECK(tile(&m) == TILE_LEAVE);
    menu_key(&m, MK_DOWN, 11 * S);
    CHECK(tile(&m) == TILE_CHANNEL && m.col == 0);
    CHECK(act(&m, MK_LEFT, 11 * S) == ACT_NONE && tile(&m) == TILE_CHANNEL);

    m = at_page(MP_MAIN);
    m.row = 2;
    m.col = 1;
    CHECK(tile(&m) == SET_STATUS_LINE && act(&m, MK_OK, 11 * S) == ACT_SET); /* no setting is ever locked */
    CHECK(act(&m, MK_LEFT, 11 * S) == ACT_NONE && tile(&m) == SET_ASPECT);
    CHECK(act(&m, MK_OK, 11 * S) == ACT_SET);

    /* every setting is a tile somewhere, and OK steps it to its next value */
    unsigned found[SET_COUNT] = { 0 };
    for (int i = 0; i < N_OPEN; i++)
        for (int r = 0; r < menu_rows(OPEN_PAGES[i]); r++)
            for (int c = 0; c < menu_cols(OPEN_PAGES[i], r); c++) {
                const int kind = menu_tile(OPEN_PAGES[i], r, c);
                if (kind >= SET_COUNT) continue;
                found[kind]++;
                m = at_page(OPEN_PAGES[i]);
                while (m.row != r) menu_key(&m, MK_DOWN, 11 * S);
                while (m.col != c) menu_key(&m, MK_RIGHT, 11 * S);
                menu_action a = menu_key(&m, MK_OK, 11 * S);
                CHECK(a.act == ACT_SET && a.set == (menu_setting_t)kind && a.delta == 1 && m.page == OPEN_PAGES[i]);
                CHECK(act(&m, MK_LEFT, 11 * S) == ACT_NONE && act(&m, MK_RIGHT, 11 * S) == ACT_NONE);
            }
    for (int k = 0; k < SET_COUNT; k++) CHECK(found[k] == 1);
}

/* Back goes up one page and selects the tile it came from; the first page then closes. */
static void menu_groups(void)
{
    static const struct { menu_page_t page, parent; int tile; } up[] = {
        { MP_CHANNEL, MP_MAIN, TILE_CHANNEL }, { MP_MORE, MP_MAIN, TILE_MORE },
        { MP_ASK_SCAN, MP_MAIN, TILE_FIND }, { MP_ASK_LEAVE, MP_MAIN, TILE_LEAVE },
        { MP_PICTURE, MP_MORE, TILE_PICTURE }, { MP_FILTERS, MP_MORE, TILE_FILTERS },
    };
    for (unsigned i = 0; i < sizeof up / sizeof up[0]; i++) {
        n3_menu m = at_page(up[i].page);
        CHECK(act(&m, MK_BACK, 11 * S) == ACT_NONE && m.page == up[i].parent && tile(&m) == up[i].tile);
    }
    n3_menu m = at_page(MP_PICTURE);
    menu_key(&m, MK_BACK, 11 * S);
    menu_key(&m, MK_BACK, 11 * S);
    CHECK(m.page == MP_MAIN && tile(&m) == TILE_MORE);
    menu_key(&m, MK_BACK, 11 * S);
    CHECK(m.page == MP_CLOSED);
    menu_key(&m, MK_OK, 12 * S);
    CHECK(m.page == MP_MAIN && tile(&m) == TILE_CHANNEL); /* opens on Channel again */

    /* the Back tile does what the Back key does */
    static const menu_page_t with_back[] = { MP_MORE, MP_PICTURE, MP_FILTERS };
    for (unsigned i = 0; i < sizeof with_back / sizeof with_back[0]; i++) {
        n3_menu key = at_page(with_back[i]), by_tile = key;
        menu_key(&key, MK_BACK, 11 * S);
        menu_key(&by_tile, MK_UP, 11 * S);
        CHECK(tile(&by_tile) == TILE_BACK);
        CHECK(act(&by_tile, MK_OK, 11 * S) == ACT_NONE && by_tile.page == key.page && tile(&by_tile) == tile(&key));
    }
    /* More: the Bandwidth row holds one tile, its long texts need the width */
    m = at_page(MP_MORE);
    menu_key(&m, MK_RIGHT, 11 * S);
    CHECK(tile(&m) == TILE_FILTERS);
    menu_key(&m, MK_DOWN, 11 * S);
    CHECK(tile(&m) == SET_ANTENNA && m.col == 0);
    menu_key(&m, MK_DOWN, 11 * S);
    CHECK(tile(&m) == SET_RF_BW && m.col == 0);
    menu_key(&m, MK_LEFT, 11 * S);
    menu_key(&m, MK_RIGHT, 11 * S);
    CHECK(tile(&m) == SET_RF_BW);
    /* the group's own page opens on its first tile */
    m = at_page(MP_FILTERS);
    CHECK(m.row == 0 && m.col == 0);
}

/* Questions open on Stay; Stay goes back, the other tile says yes. */
static void menu_questions(void)
{
    n3_menu m = at_page(MP_ASK_SCAN);
    CHECK(tile(&m) == TILE_STAY);
    CHECK(act(&m, MK_DOWN, 11 * S) == ACT_NONE && act(&m, MK_UP, 11 * S) == ACT_NONE && tile(&m) == TILE_STAY);
    CHECK(act(&m, MK_OK, 11 * S) == ACT_NONE && m.page == MP_MAIN && tile(&m) == TILE_FIND);
    m = at_page(MP_ASK_SCAN);
    menu_key(&m, MK_RIGHT, 11 * S);
    CHECK(tile(&m) == TILE_YES && act(&m, MK_OK, 11 * S) == ACT_SCAN && m.page == MP_CLOSED);
    m = at_page(MP_ASK_LEAVE);
    CHECK(act(&m, MK_OK, 11 * S) == ACT_NONE && m.page == MP_MAIN && tile(&m) == TILE_LEAVE);
    m = at_page(MP_ASK_LEAVE);
    menu_key(&m, MK_LEFT, 11 * S); /* wraps to the other tile */
    CHECK(tile(&m) == TILE_YES && act(&m, MK_OK, 11 * S) == ACT_LEAVE && m.page == MP_CLOSED);
}

static void menu_record(void)
{
    n3_menu m = at_page(MP_MAIN);
    menu_key(&m, MK_DOWN, 11 * S);
    CHECK(act(&m, MK_OK, 11 * S) == ACT_RECORD && m.page == MP_MAIN && tile(&m) == TILE_RECORD);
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

static void suite_menu(void)
{
    menu_directions();
    menu_opening();
    menu_no_stick();
    menu_tiles();
    menu_groups();
    menu_questions();
    menu_record();
    menu_channel();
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
    /* the trend after the dB: 3 dB or more over about 2 s */
    hud_trend t = { 0 };
    CHECK(hud_trend_step(&t, -50, 0) == 0);
    for (uint64_t at = 0; at <= 3 * S; at += S / 10) CHECK(hud_trend_step(&t, -50, at) == 0);
    t = (hud_trend){ 0 };
    for (uint64_t at = 0; at < 2 * S; at += S / 10) hud_trend_step(&t, -50, at);
    CHECK(hud_trend_step(&t, -47, 2 * S + S / 10) == 1);
    t = (hud_trend){ 0 };
    for (uint64_t at = 0; at < 2 * S; at += S / 10) hud_trend_step(&t, -50, at);
    CHECK(hud_trend_step(&t, -53, 2 * S + S / 10) == -1);
    t = (hud_trend){ 0 };
    for (uint64_t at = 0; at < 2 * S; at += S / 10) hud_trend_step(&t, -50, at);
    CHECK(hud_trend_step(&t, -48, 2 * S + S / 10) == 0);
    /* decided once a sample (250 ms): a reading wobbling around 3 dB between samples does not blink it */
    t = (hud_trend){ 0 };
    for (uint64_t at = 0; at < 2 * S; at += S / 10) hud_trend_step(&t, -50, at);
    CHECK(hud_trend_step(&t, -47, 2 * S + S / 10) == 1);
    int blinks = 0;
    for (uint64_t at = 2 * S + S / 10 + 16000; at < 2 * S + S / 10 + 240000; at += 16000)
        blinks += hud_trend_step(&t, (at / 16000) % 2 ? -48 : -47, at) != 1;
    CHECK(blinks == 0);
    t = (hud_trend){ 0 };
    hud_trend_step(&t, -50, 0);
    CHECK(hud_trend_step(&t, -40, S) == 0); /* too soon to call it */
    t = (hud_trend){ 0 };  /* a rise long ago is no trend now */
    for (uint64_t at = 0; at < 2 * S; at += S / 10) hud_trend_step(&t, -50, at);
    for (uint64_t at = 2 * S; at < 6 * S; at += S / 10) hud_trend_step(&t, -40, at);
    CHECK(hud_trend_step(&t, -40, 6 * S) == 0);

    /* the left corner: 6 s after anything it shows changes, and while it matters */
    hud_left left = { 0 };
    CHECK(hud_left_shown(&left, "R5|4|0|2", 0, 0, 1 * S));
    CHECK(hud_left_shown(&left, "R5|4|0|2", 0, 0, 1 * S + 5900000ULL));
    CHECK(!hud_left_shown(&left, "R5|4|0|2", 0, 0, 1 * S + 6100000ULL));
    CHECK(hud_left_shown(&left, "R5|4|0|2", 1, 0, 9 * S) && hud_left_shown(&left, "R5|4|0|2", 0, 1, 9 * S));
    CHECK(!hud_left_shown(&left, "R5|4|0|2", 0, 0, 9 * S));
    CHECK(hud_left_shown(&left, "R6|4|0|2", 0, 0, 10 * S) && hud_left_shown(&left, "R6|4|0|2", 0, 0, 15900000ULL));
    CHECK(!hud_left_shown(&left, "R6|4|0|2", 0, 0, 16100000ULL));
    /* Auto hopping between antennas changes the label, never the key: no coming back every second */
    left = (hud_left){ 0 };
    for (uint64_t at = 0; at <= 8 * S; at += S) {
        char key[32], label[8];
        const int kind = menu_ant_label(ANT_AUTO, (at / S) & 1 ? "ANT3" : "ANT2", label);
        snprintf(key, sizeof key, "%s|%d|%d|%d", "R5", ANT_AUTO, 0, kind);
        CHECK(hud_left_shown(&left, key, 0, 0, at) == (at < 6 * S));
    }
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
    CHECK(v.warn == WARN_NO_SIGNAL && !v.card && v.bars == 0 && v.gone && !v.weak);
    CHECK(!hud_update(&h, 0, -80, 0, 0, 31 * S + 999 * MS).gone);
    /* a message covers the label; the corner still knows the picture is gone */
    v = hud_update(&h, 0, -80, 0, 1, 32 * S);
    CHECK(v.warn == WARN_NOTICE && v.gone);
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

    /* DJI's own percentage, from the same line */
#define VOLC(stamp, cap) "12-14 23:05:" stamp "  1036  1036 I DUSS7F : cur_vol:8314,soc_warning:0,capacity:" cap ",bat_charge:2\n"
    b = (batt_state){ 0 };
    CHECK(batt_pct(&b, 10 * S) == -1);
    feed(&b, VOLC("10.000", "96"), 10 * S);
    CHECK(batt_pct(&b, 10 * S) == -1); /* may be old */
    feed(&b, VOLC("12.000", "96"), 12 * S);
    CHECK(batt_pct(&b, 12 * S) == 96 && batt_mv(&b, 12 * S) == 8314);
    CHECK(batt_pct(&b, 132 * S - 1) == 96 && batt_pct(&b, 132 * S) == -1); /* stale like the voltage */
    feed(&b, VOLC("14.000", "0"), 140 * S);
    CHECK(batt_pct(&b, 140 * S) == 0);
    feed(&b, VOLC("16.000", "101"), 141 * S);
    CHECK(batt_pct(&b, 141 * S) == -1 && batt_mv(&b, 141 * S) == 8314);
    feed(&b, VOLC("18.000", "-3"), 142 * S);
    CHECK(batt_pct(&b, 142 * S) == -1);
    feed(&b, VOLC("19.000", "x"), 142 * S);
    CHECK(batt_pct(&b, 142 * S) == -1);
    feed(&b, "12-14 23:05:20.000  1036  1036 I DUSS7F : cur_vol:8000,soc_warning:0\n", 143 * S);
    CHECK(batt_pct(&b, 143 * S) == -1 && batt_mv(&b, 143 * S) == 8000); /* no capacity: no number */
    /* the voltage backup: DJI's number stuck in a long session (HUD_BATT_FROM_MV) */
    CHECK(batt_pct_from_mv(8400) == 100 && batt_pct_from_mv(8000) == 85 && batt_pct_from_mv(7800) == 73);
    CHECK(batt_pct_from_mv(7000) == 15 && batt_pct_from_mv(6600) == 0 && batt_pct_from_mv(9000) == 100);
    CHECK(batt_pct_from_mv(6000) == 0 && batt_pct_from_mv(0) == -1 && batt_pct_from_mv(7600) == 60);
    /* the low-battery beep: DJI's percentage or the voltage curve, whichever is lower, and only a fresh reading */
    static const struct { int pct, mv; unsigned at, every; } beep[] = {
        { 10, 7500, 51, 0 }, { 9, 7500, 51, 30 }, { 6, 7500, 51, 30 }, { 5, 7500, 51, 10 }, { 5, 7500, 62, 0 },
        { 80, 6800, 51, 30 }, { 80, 6700, 51, 10 }, { 80, 0, 51, 0 },
    };
    for (unsigned i = 0; i < sizeof beep / sizeof beep[0]; i++) {
        const batt_state b = { .mv = beep[i].mv, .pct = beep[i].pct, .changed_at = 50 * S };
        CHECK(batt_alarm_interval_us(&b, beep[i].at * S) == beep[i].every * S);
    }
    CHECK(batt_pct_step(80, 70) == 79 && batt_pct_step(80, 80) == 80 && batt_pct_step(70, 80) == 71);
    CHECK(batt_pct_step(-1, 70) == 70 && batt_pct_step(70, -1) == -1);
    /* the backup moves 1 % a new log line, from the first reading on */
    b = (batt_state){ 0 };
    feed(&b, VOLC("10.000", "50"), 10 * S);
    feed(&b, "12-14 23:05:12.000  1036  1036 I DUSS7F : cur_vol:8000,capacity:50,\n", 12 * S);
    CHECK(b.vpct == 85);
    feed(&b, "12-14 23:05:14.000  1036  1036 I DUSS7F : cur_vol:7600,capacity:50,\n", 14 * S);
    CHECK(b.vpct == 84);
    feed(&b, "12-14 23:05:14.000  1036  1036 I DUSS7F : cur_vol:7600,capacity:50,\n", 15 * S);
    CHECK(b.vpct == 84); /* the same line again is no new reading */
    feed(&b, "12-14 23:05:16.000  1036  1036 I DUSS7F : cur_vol:7600,capacity:50,\n", 16 * S);
    CHECK(b.vpct == 83 && batt_pct(&b, 16 * S) == (HUD_BATT_FROM_MV ? 83 : 50));

    /* the antenna the receiver runs, and what the corner calls it */
    char ant[12] = "";
    CHECK(status_ant("fps=60\nant_active=QUAD4R\nlink=1\n", ant) && !strcmp(ant, "QUAD4R"));
    CHECK(status_ant("ant_active=DUAL2+3", ant) && !strcmp(ant, "DUAL2+3"));
    CHECK(!status_ant("fps=60\n", ant) && !status_ant("ant_active=\n", ant));
    CHECK(!status_ant("ant_active=AN_EXTREMELY_LONG_NAME\n", ant));
    static const struct { int set; const char *active, *label; int kind; } map[] = {
        { ANT_AUTO, "ANT2", "Auto 2", 0 }, { ANT_AUTO, "ANT3", "Auto 3", 0 }, { ANT_AUTO, "RX0", "Auto", 0 },
        { ANT_AUTO, "QUAD4R", "Auto", 0 }, { ANT_AUTO, "", "Auto", 0 },
        { ANT_QUAD, "QUAD4R", "Quad", 2 }, { ANT_DUAL, "DUAL2+3", "Dual", 1 }, { ANT_2, "ANT2", "Ant 2", 0 },
        { ANT_3, "ANT3", "Ant 3", 0 }, { ANT_QUAD, "RX1", "Auto", 0 }, { ANT_QUAD, "DUAL2+3", "Dual", 1 },
        { ANT_QUAD, "", "Quad", 2 }, { ANT_DUAL, "", "Dual", 1 }, { ANT_2, "", "Ant 2", 0 }, { ANT_3, "", "Ant 3", 0 },
        { ANT_QUAD, "GARBLED", "Quad", 2 },
    };
    for (unsigned i = 0; i < sizeof map / sizeof map[0]; i++) {
        char label[8] = "x";
        CHECK(menu_ant_label(map[i].set, map[i].active, label) == map[i].kind && !strcmp(label, map[i].label));
    }
    /* the antennas lit on the drawing: what runs, else the setting; Auto without a reading lights none */
    static const struct { int set; const char *active; unsigned ants; } lit[] = {
        { ANT_QUAD, "QUAD4R", 15 }, { ANT_QUAD, "DUAL2+3", 3 }, { ANT_QUAD, "ANT2", 1 }, { ANT_AUTO, "ANT3", 2 },
        { ANT_AUTO, "RX0", 4 }, { ANT_QUAD, "RX1", 8 }, { ANT_AUTO, "", 0 }, { ANT_2, "", 1 }, { ANT_3, "", 2 },
        { ANT_DUAL, "", 3 }, { ANT_QUAD, "GARBLED", 15 }, { ANT_QUAD, NULL, 15 },
    };
    for (unsigned i = 0; i < sizeof lit / sizeof lit[0]; i++) CHECK(menu_ants(lit[i].set, lit[i].active) == lit[i].ants);
    /* named from the picture itself: ant_sel 1..6, or Auto's chain when the word that holds it is valid */
    static const char *const live[] = { "ANT2", "ANT3", "RX0", "RX1", "DUAL2+3", "QUAD4R" };
    for (unsigned i = 0; i < 6; i++) CHECK(!strcmp(menu_ant_live(i + 1, i & 3), live[i]));
    for (unsigned i = 0; i < 4; i++) CHECK(!strcmp(menu_ant_live(0, 1u << 27 | 0xf0 | i), live[i]) && !*menu_ant_live(0, i));
    CHECK(!*menu_ant_live(7, 1u << 27) && !*menu_ant_live(0xffffffffu, 0));

    /* bw= and bw_note= of the status: what runs, and why it is not what was picked */
    static const struct { const char *status; int ok, wide; const char *note; } rf[] = {
        { "version=1\nbw=20\nbw_note=ok\nfps=60\n", 1, 1, "ok" },
        { "version=1\nbw=10\nbw_note=refused\n", 1, 0, "refused" },
        { "version=1\nbw=20\nbw_note=four_antennas\n", 1, 1, "four_antennas" },
        { "version=1\nbw=20\n", 1, 1, "" },
        { "version=1\nbw=10\nbw_note=a_word_that_is_too_long\n", 1, 0, "" },   /* not cut, dropped */
        { "version=1\nbw=10\nbw_note=refus", 1, 0, "" },                       /* half a line */
        { "version=1\nfps=60\n", 0, 7, "" }, { "version=1\nbw=2\n", 0, 7, "" }, { "rf_bw=20\n", 0, 7, "" }, { "", 0, 7, "" },
    };
    for (unsigned i = 0; i < sizeof rf / sizeof rf[0]; i++) {
        char note[16] = "x";
        int wide = 7;
        CHECK(status_bw(rf[i].status, &wide, note) == rf[i].ok && wide == rf[i].wide && !strcmp(note, rf[i].note));
    }
    /* The Bandwidth tile, for (runs, picked, note). Only a choice that is still open is called "next start". */
    static const struct { int now, next; const char *note, *value; } bw[] = {
        { 0, 0, "ok", "10 MHz" }, { 1, 1, "ok", "20 MHz" }, { 0, 1, "ok", "20 MHz next start" }, { 1, 0, "ok", "10 MHz next start" },
        { 0, 1, "refused", "10 MHz, 20 failed" }, { 1, 1, "refused", "20 MHz failed" }, { 0, 0, "refused", "10 MHz" },
        { 1, 0, "refused", "10 MHz next start" }, { 0, 1, "no_hook", "10 MHz only" }, { 0, 0, "no_hook", "10 MHz" },
        { 0, 0, "bench_guarded", "10 MHz" }, { 1, 1, "one_antenna", "20 MHz" }, { 1, 1, "two_antennas", "20 MHz" }, { 0, 0, "", "10 MHz" },
    };
    for (unsigned i = 0; i < sizeof bw / sizeof bw[0]; i++)
        CHECK(!strcmp(menu_bw_value(bw[i].now, bw[i].next, menu_rf_note(bw[i].note)), bw[i].value));
    /* The Antenna tile: the setting, and how many run when that is another number. */
    static const struct { int set; const char *note, *value; int corner; } an[] = {
        { ANT_QUAD, "ok", "Quad", ANT_QUAD }, { ANT_QUAD, "one_antenna", "Quad, 1 now", ANT_AUTO },
        { ANT_QUAD, "ant_refused", "Quad, 1 now", ANT_AUTO }, { ANT_QUAD, "two_antennas", "Quad, 2 now", ANT_DUAL },
        { ANT_QUAD, "refused", "Quad", ANT_QUAD }, { ANT_DUAL, "ok", "Dual", ANT_DUAL },
        { ANT_DUAL, "one_antenna", "Dual, 1 now", ANT_AUTO }, { ANT_DUAL, "four_antennas", "Dual, 4 now", ANT_QUAD },
        { ANT_DUAL, "two_antennas", "Dual", ANT_DUAL },         /* the status of a moment ago, when Quad was set */
        { ANT_AUTO, "one_antenna", "Auto", ANT_AUTO }, { ANT_2, "one_antenna", "2", ANT_2 }, { ANT_3, "two_antennas", "3", ANT_3 },
    };
    for (unsigned i = 0; i < sizeof an / sizeof an[0]; i++) {
        const menu_rf_note_t note = menu_rf_note(an[i].note);
        CHECK(!strcmp(menu_ant_value(an[i].set, note), an[i].value));
        CHECK(menu_ant_expected(an[i].set, "", note) == an[i].corner);      /* before the first ant_active= */
        CHECK(menu_ant_expected(an[i].set, "ANT2", note) == an[i].set);     /* then ant_active= decides */
    }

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

    /* the channel page's dots: grid channels only, bit band * 8 + ch */
    CHECK(scan_hits(SCAN_A1, h) == 5);
    uint64_t bits = scan_hit_bits(h, 5);
    CHECK(bits & 1ULL << (4 * 8 + 0)); /* A1 */
    CHECK(bits & 1ULL << (3 * 8 + 7)); /* B8 */
    CHECK(!(bits >> 40) && scan_hit_bits(h, 0) == 0);
    scan_hit odd[] = { { "H1", 5000, 9 }, { "R9", 5000, 9 }, { "X1", 5000, 9 }, { "R", 5000, 9 }, { "R1", 5658, 9 } };
    CHECK(scan_hit_bits(odd, 5) == 1ULL);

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
static struct { int x, y, w, size; char s[96]; } texts[64];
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

#define NOTICE40 "Recording failed: storage full or slow.."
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
    g_hud = (hud_view){ .bars = 3, .warn = WARN_NONE, .card = 0 };
    return (ui_view){ .menu = &g_m, .hud = &g_hud, .channel = "A1", .mhz = 5865, .db = -44, .rec_s = -1,
                      .status_line = 1, .filters_on = 4,
                      .batt_pct = 82, .ant_label = "Quad", .ants = 7, .left_shown = 1,
                      .value = { "16:9", "120 %", "Off", "NTSC", "Off", "Off", "Quad", "+1",
                                 "-20", "+20", "Medium", "-20", "Off", "Off", "20 MHz next start", "Off", "Off", "Off" } };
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
    /* Drawing clips to the areas, so the screen alone can't show what was cut off: every item lies whole
       inside one area. */
    for (unsigned k = 0; k < list.count; k++) {
        const ui_item *it = &list.item[k];
        int inside = 0;
        for (unsigned i = 0; i < n; i++)
            inside |= it->x >= 3 * (int)r[i].left && it->x + it->w <= 3 * (int)r[i].right &&
                      it->y >= 3 * (int)r[i].first && it->y + it->h <= 3 * (int)r[i].end;
        if (!inside) { failures++; printf("item %u cut off: text %d at %d,%d %dx%d\n", k, it->text, it->x, it->y, it->w, it->h); }
    }
    for (unsigned i = 0; i < n; i++) {
        CHECK(r[i].first < r[i].end && r[i].left < r[i].right && r[i].end <= 360 && r[i].right <= 640);
        if (i) CHECK(r[i].first >= r[i - 1].first);
        for (unsigned j = 0; j < i; j++) /* areas never overlap: each is blended on its own */
            CHECK(r[i].first >= r[j].end || r[j].first >= r[i].end || r[i].left >= r[j].right || r[j].left >= r[i].right);
    }
    for (int i = 0; i < drawn; i++) {
#define above(size) ((ui_up[size] + UI_SCALE - 1) / UI_SCALE)   /* the line box, in units */
#define below(size) ((ui_down[size] + UI_SCALE - 1) / UI_SCALE)
        int top = texts[i].y - above(texts[i].size), end = texts[i].y + below(texts[i].size), in = 0;
        for (unsigned k = 0; k < n; k++)
            in |= top >= (int)r[k].first && end <= (int)r[k].end && texts[i].x >= (int)r[k].left &&
                  texts[i].x + texts[i].w <= (int)r[k].right;
        if (!in) { failures++; printf("text outside: %s\n", texts[i].s); }
        for (int j = 0; j < i; j++) {
            int jt = texts[j].y - above(texts[j].size), je = texts[j].y + below(texts[j].size);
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
    static const int pages[] = { MP_LOADING, MP_NOSTICK, MP_MAIN, MP_CHANNEL, MP_MORE, MP_PICTURE, MP_FILTERS,
                                 MP_ASK_SCAN, MP_ASK_LEAVE };
    /* every tile selected in turn: inside the panel, nothing shortened */
    for (unsigned p = 0; p < sizeof pages / sizeof pages[0]; p++) {
        ui_view v = view((menu_page_t)pages[p]);
        const int rows = menu_rows(g_m.page);
        for (int row = 0; row < (rows ? rows : 1); row++)
            for (int col = 0; col < (rows ? menu_cols(g_m.page, row) : 1); col++) {
                g_m.row = row;
                g_m.col = col;
                v.rec_s = (row + col) & 1 ? 5999 : -1;
                unsigned n = draw_checked(&v, r);
                CHECK(n == 2);
                CHECK(r[0].left == UI_TILE_X && r[0].right <= UI_TILE_X + UI_TILE_W && r[0].first >= UI_TILE_Y &&
                      r[0].end < UI_MSG_Y_TALL); /* five rows and the helper line end above the messages */
                CHECK(!drew_part("...")); /* nothing of ours needs shortening */
            }
    }

    ui_view v = view(MP_MAIN);
    draw_checked(&v, r);
    CHECK(drew("Channel") && drew("A1") && drew("5865 MHz") && drew("Record") && drew("Off"));
    CHECK(drew("Find channel") && drew("Search") && drew("Shape") && drew("16:9"));
    CHECK(drew("Status") && !drew("Colour") && !drew("Clips") && drew("Settings") && drew("More") && drew("Analog") &&
          drew("Leave"));
    CHECK(!drew("Pick another channel") && !drew("Back to the first page")); /* the first page has no helper line */
    v.rec_s = 134;
    draw_checked(&v, r);
    CHECK(drew("2 min"));
    v.value[SET_STATUS_LINE] = "On"; /* the only "Off" left would be Record's */
    v.rec_s = -2; /* DJI's recorder needs a second or more */
    draw_checked(&v, r);
    CHECK(drew("Starting") && !drew("Off") && !drew_part("..."));
    v.rec_s = 134;
    draw_checked(&v, r);
    second = screen;
    menu_key(&g_m, MK_DOWN, 11 * S);
    draw_checked(&v, r);
    CHECK(memcmp(&second, &screen, sizeof screen)); /* the selected tile can be seen */
    second = screen;
    menu_key(&g_m, MK_RIGHT, 11 * S);
    draw_checked(&v, r);
    CHECK(memcmp(&second, &screen, sizeof screen));

    v = view(MP_MORE);
    draw_checked(&v, r);
    CHECK(drew("Picture") && drew("As it comes") && drew("Filters") && drew("All on") && !drew("Receiver") &&
          drew("Antenna") && drew("Quad") && drew("Bandwidth") && drew("20 MHz next start") && !drew("Recording") && drew("Settings") && drew("Back") && drew("Start in Analog") && !drew("Low Latency Mode"));
    CHECK(drew("Brightness, contrast and more"));
    v = view(MP_MORE);
    v.picture_adjusted = 1;
    v.filters_on = 3;
    draw_checked(&v, r);
    CHECK(drew("Adjusted") && drew("3 of 4 on") && !drew("All on"));
    g_m.row = 3;
    draw_checked(&v, r);
    CHECK(drew("Back to the first page"));
    g_m.col = 1;   /* the tile next to Back */
    draw_checked(&v, r);
    CHECK(drew("Always start in DJI's picture"));
    g_m.col = 0;
    g_m.row = 1;
    draw_checked(&v, r);
    CHECK(drew("Joins all 4 antenna inputs"));
    v = view(MP_PICTURE);
    g_m.row = 4;
    draw_checked(&v, r);
    CHECK(drew("More") && drew("Back") && drew("Back to More") && drew("Brightness") && drew("Black and white") &&
          drew("Colour") && drew("Auto level") && drew("NTSC V-sign"));
    v = view(MP_FILTERS);
    draw_checked(&v, r);
    CHECK(drew("Streak filter") && drew("Mono comb") && drew("Chroma smooth") && drew("Weak-signal adapt"));

    v = view(MP_LOADING);
    v.batt_pct = -1; /* the bar moves; it shows no made-up progress */
    draw_checked(&v, r);
    CHECK(drew("Loading menu") && !drew_part("%"));
    v.batt_pct = 82;
    third = screen;
    v.anim_ms = 400;
    draw_checked(&v, r);
    CHECK(memcmp(&third, &screen, sizeof screen)); /* the bar moves */
    for (v.anim_ms = 0; v.anim_ms < 6000; v.anim_ms += 370) draw_checked(&v, r); /* and stays in the panel */
    v.anim_ms = 0xFFFFFFFFu;
    draw_checked(&v, r);

    v = view(MP_NOSTICK);
    draw_checked(&v, r);
    CHECK(drew("Record") && drew("Change channels in the PC app") && !drew("Channel"));

    v = view(MP_CHANNEL);
    for (int c = 0; c < 40; c++) {
        g_m.band = c / 8; g_m.ch = c % 8;
        draw_checked(&v, r);
    }
    g_m.band = 0; g_m.ch = 4;
    draw_checked(&v, r);
    CHECK(drew("R5") && drew("5806 MHz") && drew("A8") && drew("R1"));
    /* Band H: no cell outlined */
    second = screen;
    g_m.cur_band = -1;
    v.channel = "H3";
    draw_checked(&v, r);
    CHECK(memcmp(&second, &screen, sizeof screen));
    /* channels that stood out in the last search get a dot */
    second = screen;
    v.hits = 1ULL << (1 * 8 + 3);
    draw_checked(&v, r);
    CHECK(memcmp(&second, &screen, sizeof screen));

    v = view(MP_ASK_SCAN);
    draw_checked(&v, r);
    CHECK(drew("Find your channel?") && drew("Stay") && drew("Search"));
    v = view(MP_ASK_LEAVE);
    draw_checked(&v, r);
    CHECK(drew("Leave Analog?") && drew("Stay") && drew("Leave"));
}

/* The helper line under More and its groups follows the selected tile and its value. */
static void draw_help(void)
{
    overlay_rect r[3] = { { 0 } };
    static const char *const onoff[] = { "On", "Off", NULL };
    static const char *const values[SET_COUNT][10] = {
        [SET_ANTENNA] = { "Auto", "2", "3", "Dual", "Quad", "Dual, 1 now", "Dual, 4 now", "Quad, 1 now", "Quad, 2 now" }, [SET_SHARPNESS] = { "Off", "Low", "Medium", "High" },
        [SET_STANDARD] = { "Auto", "NTSC", "PAL" },
        [SET_VSIGN] = { "+1", "-1" },
        [SET_RF_BW] = { "10 MHz", "20 MHz", "10 MHz next start", "20 MHz next start", "10 MHz, 20 failed", "20 MHz failed",
                        "10 MHz only" },
        [SET_BRIGHTNESS] = { "-20", "0", "+20" }, [SET_CONTRAST] = { "-20", "0", "+20" }, [SET_GAMMA] = { "-5", "0" },
    };
    static const menu_page_t pages[] = { MP_MORE, MP_PICTURE, MP_FILTERS };
    for (unsigned p = 0; p < sizeof pages / sizeof pages[0]; p++)
        for (int row = 0; row < menu_rows(pages[p]); row++)
            for (int col = 0; col < menu_cols(pages[p], row); col++) {
                ui_view v = view(pages[p]);
                g_m.row = row;
                g_m.col = col;
                const int kind = menu_tile(pages[p], row, col);
                const char *const *list_of = kind < SET_COUNT && values[kind][0] ? values[kind] : onoff;
                for (int i = 0; i < 10 && list_of[i]; i++) {
                    if (kind < SET_COUNT) v.value[kind] = list_of[i];
                    const char *help = pages[p] == MP_MORE && kind == TILE_BACK ? "Back to the first page"
                                     : ui_help(kind, kind < SET_COUNT ? v.value[kind] : "");
                    CHECK(help != NULL);
                    draw_checked(&v, r);
                    if (help && !drew(help)) { failures++; printf("help not drawn: %d %s\n", kind, help); }
                    CHECK(!drew_part("..."));
                }
            }
    CHECK(!strcmp(ui_help(SET_ANTENNA, "Quad"), "Joins all 4 antenna inputs"));
    CHECK(!strcmp(ui_help(SET_ANTENNA, "Dual"), "Joins antennas 2 and 3"));
    CHECK(!strcmp(ui_help(SET_ANTENNA, "Auto"), "Uses the best single antenna"));
    CHECK(!strcmp(ui_help(SET_ANTENNA, "2"), "Antenna 2 only"));
    /* true with one, two or four antennas at 20 MHz */
    CHECK(!strcmp(ui_help(SET_RF_BW, "20 MHz next start"), "The normal setting"));
    CHECK(!strcmp(ui_help(SET_RF_BW, "10 MHz, 20 failed"), "20 MHz did not work this time"));
    CHECK(!strcmp(ui_help(SET_RF_BW, "10 MHz only"), "20 MHz is not available here"));
    CHECK(!strcmp(ui_help(SET_ANTENNA, "Quad, 1 now"), "At 20 MHz one antenna runs"));
    CHECK(!strcmp(ui_help(SET_ANTENNA, "Quad, 2 now"), "At 20 MHz antennas 2 and 3"));
    CHECK(!strcmp(ui_help(SET_ANTENNA, "Dual, 4 now"), "At 20 MHz all 4 antennas run"));
    CHECK(!strcmp(ui_help(SET_RF_BW, "10 MHz"), "Worth a try on a weak signal"));
    CHECK(!strcmp(ui_help(SET_BW, "On"), "Can be easier to see when weak"));
    CHECK(!strcmp(ui_help(SET_SHARPNESS, "Low"), "Crisper edges, more grain"));
    CHECK(!strcmp(ui_help(TILE_BACK, ""), "Back to More"));
    CHECK(ui_help(TILE_CHANNEL, "") == NULL && ui_help(SET_ASPECT, "16:9") == NULL);
    /* the first page and the questions draw no helper line */
    ui_view v = view(MP_MAIN);
    draw_checked(&v, r);
    CHECK(!drew("Back to the first page") && !drew("Back to More"));
}

/* Amber or red anywhere there: their Cr is about 160 and more. White, grey or the dark outline blended
   over the picture (Cr PICTURE) never gets above 128. */
static int coloured(const shown *s, int x0, int y0, int x1, int y1)
{
    for (int y = 3 * y0; y < 3 * y1; y += 2)
        for (int x = 3 * x0 & ~1; x < 3 * x1; x += 2)
            if (s->uv[y / 2][x + 1] > 145) return 1;
    return 0;
}

static void draw_hud(void)
{
    overlay_rect r[3] = { { 0 } };
    ui_view v = view(MP_CLOSED);
    CHECK(draw_checked(&v, r) == 1 && r[0].first >= 336 && r[0].end <= 360);
    CHECK(drew("-44 dB") && drew("82 %") && drew("Quad") && drew("5865") && drew("10 MHz") && !drew_part(":"));
    CHECK(!touched(&screen, 0, 0, 640, 336) && !coloured(&screen, 0, 300, 640, 360));
    /* 12 units from the edges */
    CHECK(touched(&screen, 600, 336, 628, 360) && touched(&screen, 12, 336, 40, 360));
    CHECK(!touched(&screen, 630, 0, 640, 360) && !touched(&screen, 0, 0, 11, 360));

    /* battery: DJI's percent; none without a reading; amber below 20 */
    v.batt_pct = -1;
    draw_checked(&v, r);
    CHECK(!drew_part("%") && drew("-44 dB"));
    v.batt_pct = 100;
    draw_checked(&v, r);
    CHECK(drew("100 %") && !coloured(&screen, 300, 330, 640, 360));
    v.batt_pct = 19;
    draw_checked(&v, r);
    CHECK(drew("19 %") && coloured(&screen, 300, 330, 640, 360));
    v.batt_pct = 20;
    draw_checked(&v, r);
    CHECK(!coloured(&screen, 300, 330, 640, 360));
    v.batt_pct = 0;
    draw_checked(&v, r);
    CHECK(drew("0 %"));

    /* recording: minutes and seconds, a red dot that blinks once a second */
    static const struct { int s; const char *text; } times[] = { { 0, "0:00" }, { 59, "0:59" }, { 60, "1:00" },
                                                                  { 135, "2:15" }, { 3600, "60:00" } };
    v = view(MP_CLOSED);
    for (unsigned i = 0; i < sizeof times / sizeof times[0]; i++) {
        v.rec_s = times[i].s;
        draw_checked(&v, r);
        CHECK(drew(times[i].text) && coloured(&screen, 300, 330, 640, 360));
    }
    v.anim_ms = 0;
    draw_checked(&v, r);
    second = screen;
    v.anim_ms = 1000;
    draw_checked(&v, r);
    CHECK(memcmp(&second, &screen, sizeof screen));
    v.anim_ms = 2000;
    draw_checked(&v, r);
    CHECK(!memcmp(&second, &screen, sizeof screen));

    /* the trend: an arrow after the dB, the falling one amber */
    v = view(MP_CLOSED);
    draw_checked(&v, r);
    const unsigned steady = list.count;
    v.trend = 1;
    draw_checked(&v, r);
    CHECK(list.count > steady && !coloured(&screen, 300, 330, 640, 360));
    v.trend = -1;
    draw_checked(&v, r);
    CHECK(list.count > steady && coloured(&screen, 300, 330, 640, 360));

    /* every number of bars looks different; one bar is amber */
    v = view(MP_CLOSED);
    for (int b = 0; b <= 4; b++) {
        static shown seen[5];
        g_hud.bars = b;
        draw_checked(&v, r);
        seen[b] = screen;
        for (int o = 0; o < b; o++) CHECK(memcmp(&seen[o], &seen[b], sizeof screen));
        CHECK(coloured(&screen, 300, 330, 640, 360) == (b <= 1));
    }
    g_hud.bars = 3;
    g_hud.weak = 1;
    draw_checked(&v, r);
    CHECK(coloured(&screen, 300, 330, 640, 360) && drew("-44 dB"));
    /* no picture for a second: crossed out, "No signal" in place of the dB */
    g_hud = (hud_view){ .bars = 0, .warn = WARN_NONE, .card = 0 };
    g_hud.gone = 1;
    draw_checked(&v, r);
    CHECK(drew("No signal") && !drew("-44 dB") && coloured(&screen, 300, 330, 640, 360));
    g_hud = (hud_view){ .bars = 0, .warn = WARN_NO_SIGNAL, .card = 0 };
    CHECK(draw_checked(&v, r) == 1 && drew("No signal")); /* the label above went: the corner says it */
    g_hud = (hud_view){ .bars = 3, .warn = WARN_WEAK, .card = 0 };
    CHECK(draw_checked(&v, r) == 1 && !drew("Weak signal"));

    /* the left corner: what runs, and the drawing of the goggles with those antennas lit */
    v = view(MP_CLOSED);
    v.ant_label = "Auto 2";
    v.wide = 1;
    draw_checked(&v, r);
    CHECK(drew("Auto 2") && drew("20 MHz") && !drew("10 MHz"));
    for (int tall = 0; tall < 2; tall++) {
        static shown ants[8];
        v.tall = tall;
        /* smart hide takes the texts; the drawing stays, on the same pixels */
        const int right = UI_EDGE + ui_icon_w(UI_IC_N3) + 1, top = UI_BASE - 12;
        for (unsigned a = 0; a < 8; a++) {
            v.ants = a;
            v.left_shown = 1;
            draw_checked(&v, r);
            second = screen;
            v.left_shown = 0;
            draw_checked(&v, r);
            ants[a] = screen;
            CHECK(!drew("Auto 2") && !drew("5865") && drew("-44 dB"));
            CHECK(touched(&screen, UI_EDGE, top, right, 360) && !touched(&screen, right, 0, 300, 360));
            for (int y = 3 * top; y < 1080; y++)
                CHECK(!memcmp(&screen.y[y][3 * UI_EDGE], &second.y[y][3 * UI_EDGE], (size_t)(3 * right - 3 * UI_EDGE)));
            for (unsigned o = 0; o < a; o++) CHECK(memcmp(&ants[o], &ants[a], sizeof screen));
        }
    }

    /* Status off: no corners, messages still */
    v = view(MP_CLOSED);
    v.status_line = 0;
    v.rec_s = 10;
    CHECK(draw_checked(&v, r) == 0);
    g_hud.warn = WARN_NOTICE;
    v.notice = "Saved DJI_0005";
    CHECK(draw_checked(&v, r) == 1 && drew("Saved DJI_0005") && r[0].left + r[0].right == 640 && r[0].end <= 336);

    /* messages: centred above the corners */
    v = view(MP_CLOSED);
    g_hud.warn = WARN_NOTICE;
    v.notice = "Saved DJI_0005";
    CHECK(draw_checked(&v, r) == 2 && drew("Saved DJI_0005") && r[0].end <= r[1].first);
    CHECK(r[0].left + r[0].right == 640); /* centred */
    v.notice_bad = 1;
    draw_checked(&v, r);
    CHECK(coloured(&screen, 200, 290, 440, 336));

    /* with the menu open: to the right of the panel, and short enough */
    static const menu_page_t pages[] = { MP_MAIN, MP_CHANNEL, MP_LOADING };
    for (int i = 0; i < 3; i++) {
        v = view(pages[i]);
        g_hud.warn = WARN_NOTICE;
        v.notice = NOTICE40;
        CHECK(sizeof NOTICE40 == 41);
        CHECK(draw_checked(&v, r) == 3 && drew(NOTICE40));
        CHECK(r[1].left > r[0].right && r[1].right <= 628 && r[1].end <= r[2].first);
    }
    v = view(MP_CHANNEL);
    g_hud.warn = WARN_NOTICE;
    v.notice = "A notice so long that it can not fit next to the open menu in any way at all, not even in Barlow, now that the panel of tiles is narrower than the list was";
    draw_checked(&v, r);
    CHECK(drew_part("...") && drew_part("A notice so"));
    /* the picture went while the panel is open: the corner says so, in full, beside the panel */
    v = view(MP_MAIN);
    g_hud = (hud_view){ .bars = 0, .warn = WARN_NO_SIGNAL, .card = 0 };
    g_hud.gone = 1;
    CHECK(draw_checked(&v, r) == 2 && drew("No signal") && !drew_part("..."));

    /* 4:3: each corner stacks in its black side bar */
    static const menu_page_t tall_pages[] = { MP_CLOSED, MP_MAIN, MP_CHANNEL, MP_PICTURE, MP_ASK_LEAVE };
    for (unsigned i = 0; i < sizeof tall_pages / sizeof tall_pages[0]; i++) {
        v = view(tall_pages[i]);
        v.tall = 1;
        v.rec_s = 3599;
        v.trend = -1;
        v.ant_label = "Auto 3";
        v.wide = 1;
        draw_checked(&v, r);
        CHECK(drew("Auto 3") && drew("5865") && drew("20 MHz") && drew("-44 dB") && drew("82 %") && drew("59:59"));
#if UI_CORNERS_STACK_43
        /* the 4:3 picture is 80..560; the bars either side are black */
        CHECK(!touched(&screen, 80, 260, 560, 360) && touched(&screen, 8, 290, 80, 360) && touched(&screen, 560, 290, 632, 360));
#else
        CHECK(!touched(&screen, 0, 260, 640, 336)); /* the one line of 16:9 */
#endif
        g_hud.warn = WARN_NOTICE;
        v.notice = "Saved DJI_0005";
        draw_checked(&v, r);
        CHECK(drew("Saved DJI_0005"));
    }
}

/* No picture at all: a tile at the top left instead of the card in the middle. */
static void draw_card(void)
{
    overlay_rect r[3] = { { 0 } };
    ui_view v = view(MP_CLOSED);
    g_hud.card = 1;
    g_hud.bars = 0;
    CHECK(draw_checked(&v, r) == 2);
    CHECK(drew("No signal on A1") && drew("Is your drone on, and set to 5865 MHz?"));
    CHECK(r[0].left == UI_TILE_X && r[0].first == UI_TILE_Y && r[0].end <= 240 && !touched(&screen, 210, 0, 640, 300));
    v.channel = "H3";
    v.mhz = 0;
    draw_checked(&v, r);
    CHECK(drew("No signal on H3") && drew("Is your drone on?") && !drew_part("MHz?"));
    /* the panel is more important: the tile is hidden */
    v = view(MP_MAIN);
    g_hud.card = 1;
    CHECK(draw_checked(&v, r) == 2 && !drew("No signal on A1"));
}

/* A search: a tile at the top left says what happens; the corners are off then (status_line 0). */
static void draw_search(void)
{
    overlay_rect r[3] = { { 0 } };
    ui_view v = view(MP_CLOSED);
    v.searching = 5771;
    v.status_line = 0;
    CHECK(draw_checked(&v, r) == 1 && drew("Searching") && drew("5771 MHz"));
    CHECK(r[0].left == UI_TILE_X && r[0].first == UI_TILE_Y);
    g_hud.warn = WARN_NOTICE;
    v.notice = "Still searching";
    CHECK(draw_checked(&v, r) == 2 && drew("Still searching"));
    v = view(MP_CLOSED);
    v.status_line = 0;
    v.trying = "Trying R5, 5806 MHz";
    CHECK(draw_checked(&v, r) == 1 && drew("Trying R5, 5806 MHz") && r[0].left == UI_TILE_X);
}

/* The most there can be at once: 4:3, the channel page, both corners full, recording, a red message. */
static void draw_busiest(void)
{
    overlay_rect r[3] = { { 0 } };
    for (int tall = 0; tall < 2; tall++) {
        ui_view v = view(MP_CHANNEL);
        v.tall = tall;
        v.rec_s = 3599;
        v.trend = -1;
        v.wide = 1;
        v.ant_label = "Auto 3";
        v.hits = 0xFFFULL << 8;
        g_m.cur_band = 1;
        g_m.cur_ch = 2;
        g_hud.warn = WARN_NOTICE;
        g_hud.weak = 1;
        v.notice = NOTICE40;
        v.notice_bad = 1;
        CHECK(draw_checked(&v, r) == 3 && list.count < UI_ITEMS);
        CHECK(drew(NOTICE40) && drew("59:59") && drew("Auto 3"));
    }
}

/* A rounded box that no longer fits must not round the box drawn before it. */
static void draw_full_list(void)
{
    ui_list l = { 0 };
    for (int i = 0; i < UI_ITEMS; i++) ui_fill(&l, 0, 0, 1, 1, UI_WHITE);
    ui_rounded(&l, 10, 10, 20, 20, 4, UI_RED);
    CHECK(l.count == UI_ITEMS && l.item[UI_ITEMS - 1].r == 0);
    l.count = UI_ITEMS - 1;
    ui_rounded(&l, 10, 10, 20, 20, 4, UI_RED);
    CHECK(l.count == UI_ITEMS && l.item[UI_ITEMS - 1].r == 4);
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
    CHECK(ui_text_width(UI_BODY, "") == 0 && ui_text_width(UI_BODY, "AB") > ui_text_width(UI_BODY, "A"));
    CHECK(ui_text_width(UI_TITLE, "A1") > ui_text_width(UI_BODY, "A1"));
    CHECK(ui_text_width(UI_BODY, "‹") > 0);
    /* characters that are not in the font are skipped, not drawn as something else */
    CHECK(ui_text_width(UI_BODY, "Aé\x01") == ui_text_width(UI_BODY, "A"));
    list = (ui_list){ 0 };
    ui_area(&list, 0, 0, 640, 360);
    ui_text(&list, 630, 5, UI_TITLE, "WWW", UI_FG); /* over two edges: no crash */
    ui_text(&list, -8, 362, UI_TITLE, "WWW", UI_FG);
    show(&screen, &list);
    CHECK(!touched(&screen, 100, 0, 600, 360) && touched(&screen, 630, 0, 640, 10));
    for (int i = 0; i < 2 * UI_ITEMS; i++) ui_text(&list, 10, 10, UI_BODY, "x", UI_FG);
    CHECK(list.count == UI_ITEMS); /* full: the rest is left out */
    /* Barlow: five sizes, each drawn; Bold is wider than Medium at the same height; every glyph fits its line box */
    for (int size = 0; size < UI_FONTS; size++) {
        list = (ui_list){ 0 };
        ui_area(&list, 0, 0, 640, 360);
        ui_text(&list, 100, 100, size, "Hg", UI_FG);
        show(&screen, &list);
        CHECK(touched(&screen, 100, 100 - ui_up[size] / UI_SCALE, 140, 100) && touched(&screen, 100, 100, 140, 108));
        for (int c = 0; c < UI_GLYPHS; c++) {
            const ui_glyph *g = &ui_font[size][c];
            if (g->h) CHECK(-g->y <= ui_up[size] && g->y + g->h <= ui_down[size]);
        }
        if (size) CHECK(ui_text_width(size, "Search") >= ui_text_width(size - 1, "Search"));
    }
    CHECK(ui_text_width(UI_VALUE, "Search") > ui_text_width(UI_BODY, "Search"));
}
/* Coverage of an icon, in total and as the span of columns with ink. */
static int icon_ink(int icon, int *first, int *last)
{
    const ui_glyph *g = &ui_icon[icon];
    int sum = 0;
    *first = g->w; *last = -1;
    for (int y = 0; y < g->h; y++)
        for (int x = 0; x < g->w; x++) {
            const uint32_t at = g->at + (uint32_t)(y * g->w + x);
            const int v = (int)((ui_icon_bits[at / 8] >> (4 * (at % 8))) & 15);
            if (!v) continue;
            sum += v;
            if (x < *first) *first = x;
            if (x > *last) *last = x;
        }
    return sum;
}
static void draw_icons(void)
{
    /* in display pixels; the goggles are the tallest thing on a corner line */
    static const int height[UI_ICONS] = { 42, 42, 42, 42, 42, 42, 42, 42, 43, 43, 43, 43, 43, 24, 24, 24, 27, 18, 18, 36 };
    for (int i = 0; i < UI_ICONS; i++) {
        list = (ui_list){ 0 };
        ui_area(&list, 0, 0, 640, 360);
        ui_icon_at(&list, 100, 100, i, UI_FG);
        CHECK(list.count == 1 && list.item[0].text == 2);
        CHECK(ui_icon[i].h == height[i] && ui_icon_w(i) == (ui_icon[i].w + 2) / 3);
        const int top = 100 - (2 - ui_icon[i].y) / 3, end = 100 + (ui_icon[i].h + ui_icon[i].y + 2) / 3 + 1; /* a colour row is 2 high */
        show(&screen, &list);
        CHECK(touched(&screen, 100, top, 100 + ui_icon_w(i), end));
        CHECK(!touched(&screen, 0, 0, 640, top) && !touched(&screen, 0, end, 640, 360) &&
              !touched(&screen, 0, 0, 100, 360) && !touched(&screen, 100 + ui_icon_w(i), 0, 640, 360));
    }
    /* the goggles: one frame for the outline and the lit parts; as the pilot wears them: Ant2 on top at the right,
     * Ant3 on top at the left, equal in size, and the two patches between them, RX0 at the left */
    int f2, l2, f3, l3, f0, l0, f1, l1;
    const int n3 = ui_icon[UI_IC_N3].w;
    const int a2 = icon_ink(UI_IC_N3_ANT2, &f2, &l2), a3 = icon_ink(UI_IC_N3_ANT3, &f3, &l3);
    CHECK(icon_ink(UI_IC_N3_RX0, &f0, &l0) > 0 && icon_ink(UI_IC_N3_RX1, &f1, &l1) > 0);
    CHECK(f3 < f0 && l3 < n3 / 2 && l0 < n3 / 2 && f1 > n3 / 2 && f2 > n3 / 2 && l2 > l1);
    CHECK(a2 > 0 && a2 - a3 < a2 / 10 && a3 - a2 < a2 / 10);
    for (int i = UI_IC_N3_ANT2; i <= UI_IC_N3_RX1; i++) CHECK(ui_icon[i].w == n3 && ui_icon[i].h == ui_icon[UI_IC_N3].h);
    int sf, sl, lf, ll;
    icon_ink(UI_IC_BW_SHORT, &sf, &sl);
    icon_ink(UI_IC_BW_LONG, &lf, &ll);
    CHECK(ll - lf > sl - sf + 10);
    /* placed by the centre line: an icon centred on a text's middle sits on the same rows */
    list = (ui_list){ 0 };
    ui_icon_at(&list, 0, 50, UI_IC_UP, UI_FG);
    CHECK(list.item[0].y == 150 - 9 && list.item[0].h == 18);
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
static void suite_draw(void)
{
    draw_font();
    draw_icons();
    draw_banner();
    draw_pages();
    draw_help();
    draw_hud();
    draw_card();
    draw_search();
    draw_busiest();
    draw_full_list();
    draw_sharp();
    draw_rows_alone();
}

/* ---- the status line's cache (n3_ui_cache.h) ---- */

static unsigned dice_state = 1;
static int dice(int n)
{
    dice_state = dice_state * 1103515245u + 12345u;
    return (int)((dice_state >> 16) % (unsigned)n);
}

/* The list over a picture of noise: with the cache and without must give the same bytes. */
static void cache_same(ui_list *l)
{
    const struct ui_cache *const cache = l->cache;
    static uint8_t noise[1920 + 1080];
    int differ = 0;
    for (size_t i = 0; i < sizeof noise; i++) noise[i] = (uint8_t)dice(256);
    for (int y = 0; y < 1080; y++)
        for (int chroma = 0; chroma <= !(y & 1); chroma++) {
            uint8_t a[1920], b[1920];
            if (!ui_on_row(l, y, chroma)) continue;
            memcpy(a, noise + (y * 7 + chroma) % 1080, sizeof a);
            memcpy(b, a, sizeof b);
            ui_compose(a, y, chroma, l);
            l->cache = NULL;
            ui_compose(b, y, chroma, l);
            l->cache = cache;
            differ += !!memcmp(a, b, sizeof a);
        }
    CHECK(!differ);
}

/* Parts of the list that are drawn from their items; -1 when one can never be recorded. */
static int cache_missing(const struct ui_cache *c)
{
    int n = 0;
    for (unsigned k = 0; k < c->parts; k++) {
        if (c->on[k].part->state < 0) return -1;
        n += !c->on[k].part->state;
    }
    return n;
}

/* Every value a blend can meet, also for blends on top of each other. */
static void cache_blends(void)
{
    static struct ui_cache c;
    static ui_list l;
    ui_clear(&l);
    ui_area(&l, 0, 100, 640, 12);
    for (int i = 0; i < 8; i++) {
        ui_text(&l, 10 + i, 110, UI_STATUS, "8 %", i & 1 ? UI_WHITE : UI_SHADE);
        ui_rounded(&l, 300 + 9 * i, 101, 8, 9, 3, UI_AMBER);
    }
    l.cache = NULL;
    for (int round = 0; round < 6; round++) {
        ui_cache_find(&c, &l);
        for (int y = 300; y < 336; y++)
            for (int under = 0; under < 256; under++) {
                uint8_t a[1920], b[1920];
                memset(a, under, sizeof a);
                memset(b, under, sizeof b);
                ui_compose(a, y, !(under & 1) && !(y & 1), &l);
                l.cache = NULL;
                ui_compose(b, y, !(under & 1) && !(y & 1), &l);
                l.cache = &c;
                if (memcmp(a, b, sizeof a)) { CHECK(!"a blend differs"); return; }
            }
        ui_cache_build(&c);
    }
}

static void suite_cache(void)
{
    static struct ui_cache cache;
    static const int pages[] = { MP_CLOSED, MP_CLOSED, MP_CLOSED, MP_MAIN, MP_PICTURE, MP_CHANNEL, MP_LOADING, MP_ASK_LEAVE };
    static const char *const ants[] = { "2", "3", "Dual", "Quad", "Auto", "Auto 2", "Auto 3" };
    static const char *const notices[] = { "Saved DJI_0005.MP4", "SD card full", NOTICE40 };
    cache_blends();
    long parts = 0, ready = 0;
    unsigned blocks_most = 0;
    for (int seq = 0; seq < 60; seq++) {
        ui_view v = view((menu_page_t)pages[dice(8)]);
        ui_draw(&list, &v);
        CHECK(!list.cache);
        for (int step = 0; step < 40; step++) {
            /* mostly the same picture again, or one thing that changed */
            switch (dice(24)) {
            case 0: v = view((menu_page_t)pages[dice(8)]); break;
            case 1: case 2: case 3: v.db = -20 - dice(95); break;
            case 4: v.batt_pct = dice(102) - 1; break;
            case 5: v.rec_s = v.rec_s < 0 ? dice(6000) : -1; break;
            case 6: case 7: if (v.rec_s >= 0) v.rec_s++; v.anim_ms += 1000; break;
            case 8: v.trend = dice(3) - 1; break;
            case 9: v.tall = !v.tall; break;
            case 10: v.left_shown = !v.left_shown; break;
            case 11: v.ant_label = ants[dice(7)]; v.ants = (unsigned)dice(8); break;
            case 12: v.mhz = dice(4) ? 5300u + (unsigned)dice(700) : 0; break;
            case 13: v.wide = !v.wide; break;
            case 14: g_hud.bars = dice(5); g_hud.weak = dice(2); break;
            case 15: g_hud.gone = !g_hud.gone; break;
            case 16: g_hud.card = !g_hud.card; break;
            case 17: g_hud.warn = dice(2) ? WARN_NO_SIGNAL : dice(2) ? WARN_WEAK : WARN_NONE; break;
            case 18: g_hud.warn = WARN_NOTICE; v.notice = notices[dice(3)]; v.notice_bad = dice(2); break;
            case 19: v.status_line = !v.status_line; break;
            case 20: v.searching = v.searching ? 0 : 5771; v.status_line = !v.searching; break;
            }
            ui_draw(&list, &v);
            CHECK(!list.cache && list.status <= list.count && (v.status_line || list.status == list.count));
            if (v.status_line) ui_cache_find(&cache, &list);
            cache_same(&list);
            if (!v.status_line) continue;
            CHECK(cache.on[0].first == list.status && cache.on[cache.parts - 1].end == list.count);
            const int before = cache_missing(&cache);
            CHECK(before >= 0);
            parts += cache.parts;
            ready += (long)cache.parts - before;
            ui_cache_build(&cache);
            CHECK(cache_missing(&cache) == (before > UI_PART_BUILDS ? before - UI_PART_BUILDS : 0));
        }
        /* a banner (start-up) after a cached picture shows nothing of it */
        ui_banner(&list, "Starting the picture | Please wait");
        CHECK(!list.cache);
        show(&screen, &list);
        static ui_list fresh;
        ui_banner(&fresh, "Starting the picture | Please wait");
        show(&second, &fresh);
        CHECK(!memcmp(&screen, &second, sizeof screen));
    }
    for (int i = 0; i < UI_SLOTS; i++)
        if (cache.slot[i].state == 1 && cache.slot[i].first[UI_PART_ROWS / 2 * 3] > blocks_most)
            blocks_most = cache.slot[i].first[UI_PART_ROWS / 2 * 3];
    CHECK(ready * 10 > parts * 7);
    printf("cache: %ld of %ld parts were ready, at most %u blocks in one\n", ready, parts, blocks_most);

    /* a value that moves between two neighbours is recorded once */
    ui_view v = view(MP_CLOSED);
    for (int i = 0; i < 40; i++) {
        v.db = -61 - (i & 1);
        ui_draw(&list, &v);
        ui_cache_find(&cache, &list);
        if (i >= 20) CHECK(!cache_missing(&cache));
        ui_cache_build(&cache);
    }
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
    if (!strcmp(suite, "cache")) suite_cache();
    printf("%s: %d checks, %d failed\n", suite, checks, failures);
    return !checks || failures;
}
