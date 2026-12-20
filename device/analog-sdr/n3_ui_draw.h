/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The in-flight menu, the HUD and the cards. No files, commands or clock.
 *
 * Positions are in units of a 640x360 layout, but nothing is drawn at that size: ui_draw()
 * lists boxes and texts, and ui_compose() puts them on the finished 1920x1080 picture row by
 * row, so letters and round corners use every pixel of the display. A 640x360 drawing that is
 * enlarged afterwards shows each pixel as a block of 3x3 (user report, 2026-12-15). */
#ifndef N3_UI_DRAW_H
#define N3_UI_DRAW_H
#include <stdio.h>
#include <string.h>
#include "n3_hud.h"
#include "n3_menu.h"
#include "n3_overlay_yuv.h"
#include "n3_ui_font.h"

#ifndef UI_ON_TEXT
#define UI_ON_TEXT(x, y, w, size, s) ((void)0) /* the PC test looks at every text here */
#endif

enum { UI_SMALL, UI_TEXT, UI_LARGE };                     /* 12, 16, 21 units high */
#define UI_SCALE 3                                        /* display pixels per unit; the font has it built in */
#define UI_PANEL 0xFF10151Bu
#define UI_CARD  0xFF1A222Cu
#define UI_CELL  0xFF1D242Cu
#define UI_LINE  0xFF2C353Fu
#define UI_FG    0xFFE8EDF2u
#define UI_MUTED 0xFF9FB0BFu
#define UI_PICK  0xFFF2C94Cu
#define UI_DARK  0xFF14181Du
#define UI_RED   0xFFFF6B63u

#define UI_PANEL_X 20
#define UI_PANEL_Y 34
#define UI_PANEL_W 272
#define UI_GRID_W 290
#define UI_PAD 14
#define UI_HEAD_H 32
#define UI_ROW_H 27
#define UI_FOOT_H 24
#define UI_WARN_Y 298
#define UI_WARN_H 22
#define UI_HUD_Y 326
#define UI_HUD_H 24
#define UI_RIGHT 620

typedef enum {
    OVIDEO_LIVE, OVIDEO_STARTING, OVIDEO_RADIO_UNKNOWN, OVIDEO_NO_SIGNAL, OVIDEO_NO_VIDEO, OVIDEO_INTERRUPTED,
} openipc_video_state;

typedef struct {
    const n3_menu *menu; const hud_view *hud;
    const char *channel; unsigned mhz; int db;            /* "A1"; mhz 0: unknown */
    unsigned searching;                                   /* MHz the receiver looks at now; 0: no search */
    int rec_s, goggles_mv, status_line;                   /* rec_s -1: not recording; mv 0: unknown */
    const char *notice; int notice_bad;                   /* shown with WARN_NOTICE; bad: something failed */
    const char *clip;                                     /* Play clips row */
    const char *value[SET_COUNT];
    char detail[OPENIPC_DETAIL_ROWS][48];                 /* OpenIPC link details page */
    openipc_video_state openipc_video;
    int openipc_target;                                  /* requested channel; 0 if no retune pending */
    unsigned anim_ms;
} ui_view;

/* ---- the list ---- */

typedef struct {
    short x, y, w, h;             /* display pixels; for text y is the top of the tallest letter */
    uint8_t text, size, r;        /* r: corner radius of a box, in units */
    overlay_px color;
    char s[96];
} ui_item;
#define UI_ITEMS 128
#define UI_AREAS 3
typedef struct {
    overlay_rect area[UI_AREAS];  /* in units, topmost first; every item is inside one */
    unsigned areas, count;
    ui_item item[UI_ITEMS];
} ui_list;

static ui_item *ui_add(ui_list *l, int x, int y, int w, int h, uint32_t color)
{
    static ui_item full;
    ui_item *it = l->count < UI_ITEMS ? &l->item[l->count++] : &full;
    *it = (ui_item){ .x = (short)x, .y = (short)y, .w = (short)w, .h = (short)h, .color = overlay_px_of(color) };
    return it;
}

static void ui_area(ui_list *l, int x, int y, int w, int h)
{
    if (l->areas < UI_AREAS)
        l->area[l->areas++] = (overlay_rect){ (unsigned)y, (unsigned)(y + h), (unsigned)x, (unsigned)(x + w) };
}

static void ui_fill(ui_list *l, int x, int y, int w, int h, uint32_t color)
{
    ui_add(l, x * UI_SCALE, y * UI_SCALE, w * UI_SCALE, h * UI_SCALE, color);
}

#define UI_RADIUS 4
static uint8_t ui_corner[UI_RADIUS + 1][UI_RADIUS * UI_SCALE][UI_RADIUS * UI_SCALE]; /* cover 0..16 of the top left corner */

static void ui_rounded(ui_list *l, int x, int y, int w, int h, int r, uint32_t color)
{
    const int px = r * UI_SCALE;
    /* Made on first use. The recorder's thread may do the same: each value is stored once, finished. */
    for (int j = 0; j < px && !ui_corner[r][px - 1][px - 1]; j++)
        for (int i = 0; i < px; i++) {
            int in = 0;
            for (int s = 0; s < 16; s++) { /* 16 points in each pixel, in 1/8 pixels from the centre */
                const int dx = 8 * (px - i) - 2 * (s & 3) - 1, dy = 8 * (px - j) - 2 * (s >> 2) - 1;
                in += dx * dx + dy * dy <= 64 * px * px;
            }
            ui_corner[r][j][i] = (uint8_t)in;
        }
    ui_fill(l, x, y, w, h, color);
    if (l->count <= UI_ITEMS && l->count) l->item[l->count - 1].r = (uint8_t)r;
}

static void ui_round(ui_list *l, int x, int y, int w, int h, uint32_t color)
{
    ui_rounded(l, x, y, w, h, 3, color);
}

/* ---- text ---- */

/* The next character that is in the font, or NULL at the end. UTF-8; others are skipped. */
static const ui_glyph *ui_next(const char **s, int size)
{
    for (const unsigned char *p = (const unsigned char *)*s; *p; p++) {
        int at = -1, len = 1;
        if (*p >= 32 && *p < 127) at = *p - 32;
        else if (p[0] == 0xE2 && p[1] == 0x80 && (p[2] == 0xB9 || p[2] == 0xBA)) {
            at = 95 + (p[2] == 0xBA);
            len = 3;
        }
        if (at < 0) continue;
        *s = (const char *)p + len;
        return &ui_font[size][at];
    }
    return NULL;
}

static int ui_text_px(int size, const char *s)
{
    int w = 0;
    for (const ui_glyph *g; (g = ui_next(&s, size)); ) w += g->adv;
    return w;
}

static int ui_text_width(int size, const char *s)
{
    return (ui_text_px(size, s) + UI_SCALE - 1) / UI_SCALE;
}

/* Rows above and below the baseline that any letter of a size reaches, in display pixels. */
static const short ui_up[3] = { 36, 48, 63 }, ui_down[3] = { 12, 16, 21 };

static void ui_text_at(ui_list *l, int px, int y, int size, const char *s, uint32_t color)
{
    ui_item *it = ui_add(l, px, y * UI_SCALE - ui_up[size], ui_text_px(size, s), ui_up[size] + ui_down[size], color);
    it->text = 1;
    it->size = (uint8_t)size;
    snprintf(it->s, sizeof it->s, "%s", s);
    UI_ON_TEXT(px / UI_SCALE, y, ui_text_width(size, s), size, s);
}

/* y is the baseline. */
static void ui_text(ui_list *l, int x, int y, int size, const char *s, uint32_t color)
{
    ui_text_at(l, x * UI_SCALE, y, size, s, color);
}

static void ui_text_right(ui_list *l, int right, int y, int size, const char *s, uint32_t color)
{
    ui_text_at(l, right * UI_SCALE - ui_text_px(size, s), y, size, s, color);
}

/* Copies s, shortened with "..." to at most max units. */
static void ui_fit(char *out, size_t cap, int size, const char *s, int max)
{
    snprintf(out, cap, "%s", s);
    for (size_t n = strlen(out); n && ui_text_width(size, out) > max; ) {
        n--;
        snprintf(out + n, cap - n, "...");
    }
}

/* ---- onto the picture ---- */

static inline uint8_t ui_mix(uint8_t under, uint8_t color, int w) /* w 0..256 */
{
    return (uint8_t)(under + (((color - under) * w + 128) >> 8));
}

/* Cover 0..16 of one pixel of a box; dx and dy from its top left corner. */
static inline int ui_box_cover(const ui_item *it, int dx, int dy)
{
    const int r = it->r * UI_SCALE;
    if (dx < 0 || dy < 0 || dx >= it->w || dy >= it->h) return 0;
    if (dx >= it->w - r) dx = it->w - 1 - dx;
    if (dy >= it->h - r) dy = it->h - 1 - dy;
    return dx < r && dy < r ? ui_corner[it->r][dy][dx] : 16;
}

static void ui_box_y(uint8_t *out, const ui_item *it, int dy)
{
    const int r = it->r * UI_SCALE;
    uint8_t *row = out + it->x;
    for (int i = 0; i < r; i++) {
        const int w = 16 * ui_box_cover(it, i, dy);
        row[i] = ui_mix(row[i], it->color.y, w);
        row[it->w - 1 - i] = ui_mix(row[it->w - 1 - i], it->color.y, w);
    }
    memset(row + r, it->color.y, (size_t)(it->w - 2 * r));
}

/* dy: of the upper of the two rows that share the colour row; -1 when only the lower is inside. */
static void ui_box_uv(uint8_t *out, const ui_item *it, int dy)
{
    const int r = it->r * UI_SCALE, end = it->x + it->w;
    const int inner0 = (it->x + r + 1) & ~1, inner1 = (end - r) & ~1;
    const int solid = 128 * ((dy >= 0) + (dy + 1 < it->h));
    for (int x = it->x & ~1; x < end; x += 2) {
        if (x == inner0 && inner1 > inner0) {
            if (solid == 256)
                for (; x < inner1; x += 2) out[x] = it->color.cb, out[x + 1] = it->color.cr;
            else
                for (; x < inner1; x += 2) {
                    out[x] = ui_mix(out[x], it->color.cb, solid);
                    out[x + 1] = ui_mix(out[x + 1], it->color.cr, solid);
                }
            if (x >= end) break;
        }
        const int dx = x - it->x;
        const int w = 4 * (ui_box_cover(it, dx, dy) + ui_box_cover(it, dx + 1, dy) +
                           ui_box_cover(it, dx, dy + 1) + ui_box_cover(it, dx + 1, dy + 1));
        out[x] = ui_mix(out[x], it->color.cb, w);
        out[x + 1] = ui_mix(out[x + 1], it->color.cr, w);
    }
}

/* Cover 0..15 of one pixel of a letter. */
static inline int ui_ink(const ui_glyph *g, int gx, int gy)
{
    if (gx < 0 || gy < 0 || gx >= g->w || gy >= g->h) return 0;
    const uint32_t at = g->at + (uint32_t)(gy * g->w + gx);
    return (int)((ui_font_bits[at / 8] >> (4 * (at % 8))) & 15);
}

static void ui_text_row(uint8_t *out, const ui_item *it, int dy, int chroma)
{
    const char *s = it->s;
    const int width = (int)CANVAS_W * UI_SCALE;
    int pen = it->x;
    for (const ui_glyph *g; (g = ui_next(&s, it->size)); pen += g->adv) {
        const int gy = dy - ui_up[it->size] - g->y, x0 = pen + g->x;
        if (gy + chroma < 0 || gy >= g->h) continue;
        if (!chroma) {
            uint32_t at = g->at + (uint32_t)(gy * g->w);
            for (int x = x0; x < x0 + g->w; x++, at++) {
                const int ink = (int)((ui_font_bits[at / 8] >> (4 * (at % 8))) & 15);
                if (!ink || x < 0 || x >= width) continue;
                out[x] = ink == 15 ? it->color.y : ui_mix(out[x], it->color.y, 17 * ink);
            }
            continue;
        }
        for (int x = x0 & ~1; x < x0 + g->w; x += 2) {
            const int gx = x - x0;
            const int ink = ui_ink(g, gx, gy) + ui_ink(g, gx + 1, gy) + ui_ink(g, gx, gy + 1) + ui_ink(g, gx + 1, gy + 1);
            if (!ink || x < 0 || x >= width) continue;
            out[x] = ui_mix(out[x], it->color.cb, ink * 256 / 60);
            out[x + 1] = ui_mix(out[x + 1], it->color.cr, ink * 256 / 60);
        }
    }
}

/* Something is on display row y, or on the colour row of rows y and y + 1. */
static int ui_on_row(const ui_list *l, int y, int chroma)
{
    for (unsigned i = 0; i < l->areas; i++)
        if (y + chroma >= (int)l->area[i].first * UI_SCALE && y < (int)l->area[i].end * UI_SCALE) return 1;
    return 0;
}

/* A cubic_overlay: puts the list on such a row. Only reads the list, so several threads may
 * work on different rows. It reads the row too: give it one in ordinary memory, never the
 * display's own, which is not cached (13 instead of 59 fps, bench 2026-12-10). */
static void ui_compose(uint8_t *out, int y, int chroma, const void *context)
{
    const ui_list *l = context;
    if (!ui_on_row(l, y, chroma)) return;
    for (const ui_item *it = l->item, *end = it + l->count; it < end; it++) {
        const int dy = y - it->y;
        if (dy + chroma < 0 || dy >= it->h) continue;
        if (it->text) ui_text_row(out, it, dy, chroma);
        else if (chroma) ui_box_uv(out, it, dy);
        else ui_box_y(out, it, dy);
    }
}

/* ---- menu panel ---- */

typedef struct { const char *key, *does; } ui_hint;

static void ui_time(char out[16], int s)
{
    snprintf(out, 16, "%02d:%02d", s / 60 % 100, s % 60);
}

static void ui_draw_hints(ui_list *l, int x, int base, const ui_hint *hints)
{
    for (; hints->key; hints++) {
        ui_text(l, x, base, UI_SMALL, hints->key, UI_FG);
        x += ui_text_width(UI_SMALL, hints->key) + 4;
        ui_text(l, x, base, UI_SMALL, hints->does, UI_MUTED);
        x += ui_text_width(UI_SMALL, hints->does) + 12;
    }
}

/* Panel with title, right-hand note and key hints. Returns the y below the title. */
static int ui_panel(ui_list *l, int w, int body_h, const char *title, const char *note, const ui_hint *hints)
{
    const int x = UI_PANEL_X, y = UI_PANEL_Y, h = UI_HEAD_H + body_h + UI_FOOT_H;
    ui_area(l, x, y, w, h);
    ui_round(l, x, y, w, h, UI_PANEL);
    ui_text(l, x + UI_PAD, y + 22, UI_TEXT, title, UI_FG);
    ui_text_right(l, x + w - UI_PAD, y + 22, UI_SMALL, note, UI_MUTED);
    ui_draw_hints(l, x + UI_PAD, y + h - 9, hints);
    return y + UI_HEAD_H;
}

static void ui_row_sized(ui_list *l, int y, int height, const char *label, const char *value, int selected)
{
    const int right = UI_PANEL_X + UI_PANEL_W - UI_PAD;
    const int base = y + (height + 11) / 2;
    if (selected) ui_round(l, UI_PANEL_X + 6, y, UI_PANEL_W - 12, height, UI_PICK);
    ui_text(l, UI_PANEL_X + UI_PAD, base, UI_TEXT, label, selected ? UI_DARK : UI_FG);
    char fit[64];
    ui_fit(fit, sizeof fit, UI_TEXT, value, right - (UI_PANEL_X + UI_PAD + ui_text_width(UI_TEXT, label) + 8));
    ui_text_right(l, right, base, UI_TEXT, fit, selected ? UI_DARK : UI_MUTED);
}

static void ui_row(ui_list *l, int y, const char *label, const char *value, int selected)
{
    ui_row_sized(l, y, UI_ROW_H, label, value, selected);
}

static const char *ui_record_value(const ui_view *v, char out[32])
{
    char t[16];
    if (v->rec_s < 0) return "Start";
    ui_time(t, v->rec_s);
    snprintf(out, 32, "Stop %s", t);
    return out;
}

static void ui_main_page(ui_list *l, const ui_view *v, const char *note)
{
    if (v->menu->profile == MENU_OPENIPC) {
        static const char *labels[OMAIN_ROWS] = { "Channel", "Link details", "Status line", "Leave OpenIPC" };
        const int status_selected = v->menu->row == OMAIN_STATUS;
        const ui_hint hints[] = {
            { "OK", status_selected ? "toggle" : "select" }, { "Back", "close" }, { "Hold Back", "leave" }, { 0 }
        };
        char ch[32], toggle[32];
        int y = ui_panel(l, UI_PANEL_W, OMAIN_ROWS * UI_ROW_H + 8, "OpenIPC", note, hints);
        if (v->menu->cur_ch >= 0 && v->menu->cur_ch < MENU_OPENIPC_CHANNELS)
            snprintf(ch, sizeof ch, "%d ›", k_menu_openipc_channels[v->menu->cur_ch]);
        else
            snprintf(ch, sizeof ch, "%s", "--");
        const char *status = v->value[SET_STATUS_LINE] ? v->value[SET_STATUS_LINE] : "--";
        snprintf(toggle, sizeof toggle, "‹ %s ›", status);
        for (int i = 0; i < OMAIN_ROWS; i++, y += UI_ROW_H) {
            if (i == OMAIN_LEAVE) {
                ui_fill(l, UI_PANEL_X + UI_PAD, y + 3, UI_PANEL_W - 2 * UI_PAD, 1, UI_LINE);
                y += 8;
            }
            const char *value = i == OMAIN_CHANNEL ? ch
                              : i == OMAIN_DETAILS ? "›"
                              : i == OMAIN_STATUS ? (status_selected ? toggle : status)
                              : "";
            ui_row(l, y, labels[i], value, i == v->menu->row);
        }
        return;
    }
    static const char *labels[MAIN_ROWS] = { "Record", "Channel", "Find my channel", "Picture", "Recordings",
                                             "Advanced", "Leave Analog" };
    static const ui_hint hints[] = { { "OK", "select" }, { "Back", "close" }, { 0 } };
    char rec[32], ch[32];
    int y = ui_panel(l, UI_PANEL_W, MAIN_ROWS * UI_ROW_H + 8, "Analog", note, hints);
    snprintf(ch, sizeof ch, "%s ›", v->channel);
    for (int i = 0; i < MAIN_ROWS; i++, y += UI_ROW_H) {
        if (i == MAIN_LEAVE) {
            ui_fill(l, UI_PANEL_X + UI_PAD, y + 3, UI_PANEL_W - 2 * UI_PAD, 1, UI_LINE);
            y += 8;
        }
        const char *value = i == MAIN_RECORD ? ui_record_value(v, rec) : i == MAIN_CHANNEL ? ch
                          : i == MAIN_SCAN ? "Scan" : i == MAIN_LEAVE ? "" : "›";
        ui_row(l, y, labels[i], value, i == v->menu->row);
    }
}

static void ui_settings_page(ui_list *l, const ui_view *v)
{
    static const char *labels[] = {
        [SET_ASPECT] = "Shape", [SET_SATURATION] = "Colour", [SET_BW] = "Black and white",
        [SET_STANDARD] = "Video system", [SET_STATUS_LINE] = "Status line", [SET_FORMAT] = "Format",
        [SET_DECODER] = "Decoder", [SET_AUTOLEVEL] = "Auto level", [SET_ANTENNA] = "Antenna",
        [SET_VSIGN] = "NTSC V-sign", [ROW_CLIPS] = "Play clips", [SET_RF_BW] = "Bandwidth",
        [SET_BRIGHTNESS] = "Brightness", [SET_CONTRAST] = "Contrast", [SET_SHARPNESS] = "Sharpness",
        [SET_GAMMA] = "Gamma", [SET_DESPIKE] = "Streak filter", [SET_MONO_COMB] = "Mono comb filter",
        [SET_CHROMA_SMOOTH] = "Chroma smooth", [SET_WEAK_ADAPT] = "Weak-signal adapt",
    };
    static const ui_hint change[] = { { "‹ ›", "change" }, { "Back", "menu" }, { 0 } };
    static const ui_hint clips[] = { { "‹ ›", "pick" }, { "OK", "play" }, { "Back", "menu" }, { 0 } };
    const menu_page_t page = v->menu->page;
    const int rows = menu_row_count(page), picked = menu_row_kind(page, v->menu->row);
    /* A page longer than the panel shows MENU_PAGE_ROWS rows round the selection, and where it is: "9/10". */
    const int first = menu_first_row(rows, v->menu->row), shown = rows < MENU_PAGE_ROWS ? rows : MENU_PAGE_ROWS;
    char where[24] = "";
    if (shown < rows) snprintf(where, sizeof where, "%d/%d", v->menu->row + 1, rows);
    int y = ui_panel(l, UI_PANEL_W, shown * UI_ROW_H,
                     page == MP_PICTURE ? "Picture" : page == MP_RECORDINGS ? "Recordings" : "Advanced", where,
                     picked == ROW_CLIPS ? clips : change);
    for (int i = first; i < first + shown; i++, y += UI_ROW_H) {
        const int kind = menu_row_kind(page, i), selected = i == v->menu->row;
        const char *value = kind == ROW_CLIPS ? v->clip : v->value[kind];
        char arrows[64];
        if (selected && kind < SET_COUNT) {
            snprintf(arrows, sizeof arrows, "‹ %s ›", value);
            value = arrows;
        }
        ui_row(l, y, labels[kind], value, selected);
    }
}

static void ui_channel_page(ui_list *l, const ui_view *v)
{
    const n3_menu *m = v->menu;
    char note[32], name[32], keep[32];
    if (m->profile == MENU_OPENIPC) {
        const int current = m->cur_ch >= 0 && m->cur_ch < MENU_OPENIPC_CHANNELS
                          ? k_menu_openipc_channels[m->cur_ch] : 0;
        const int selected = m->ch >= 0 && m->ch < MENU_OPENIPC_CHANNELS
                           ? k_menu_openipc_channels[m->ch] : 0;
        const int changed = selected != current;
        snprintf(note, sizeof note, "Active: %d", current);
        const ui_hint hints[] = {
            { "‹ ›", "pick" }, { "OK", changed ? "apply" : "done" },
            { "Back", changed ? "cancel" : m->quick ? "close" : "menu" }, { 0 }
        };
        int y = ui_panel(l, UI_PANEL_W, UI_ROW_H + 38, m->quick ? "Quick channel" : "Channel", note, hints);
        const int cell_w = 40, gap = 8;
        const int x0 = UI_PANEL_X + (UI_PANEL_W - (MENU_OPENIPC_CHANNELS * cell_w +
                                                   (MENU_OPENIPC_CHANNELS - 1) * gap)) / 2;
        for (int c = 0; c < MENU_OPENIPC_CHANNELS; c++) {
            const int x = x0 + c * (cell_w + gap);
            const int cursor = c == m->ch, tuned = c == m->cur_ch;
            char ch[8];
            snprintf(ch, sizeof ch, "%d", k_menu_openipc_channels[c]);
            ui_round(l, x, y, cell_w, 26, cursor || tuned ? UI_PICK : UI_CELL);
            if (tuned && !cursor) ui_rounded(l, x + 1, y + 1, cell_w - 2, 24, 2, UI_CELL);
            ui_text(l, x + (cell_w - ui_text_width(UI_TEXT, ch)) / 2, y + 19, UI_TEXT, ch,
                    cursor ? UI_DARK : tuned ? UI_PICK : UI_FG);
        }
        snprintf(name, sizeof name, "%u MHz", menu_openipc_mhz(selected));
        ui_text(l, UI_PANEL_X + UI_PAD, y + 52, UI_LARGE, name, UI_FG);
        if (!changed)
            ui_text_right(l, UI_PANEL_X + UI_PANEL_W - UI_PAD, y + 52, UI_SMALL, "Current channel", UI_MUTED);
        return;
    }
    snprintf(note, sizeof note, "Now on %s", v->channel);
    snprintf(keep, sizeof keep, "keep %s", v->channel);
    const ui_hint hints[] = { { "OK", "switch to it" }, { "Back", keep }, { 0 } };
    int y = ui_panel(l, UI_GRID_W, MENU_BANDS * UI_ROW_H + 28, "Channel", note, hints);
    for (int b = 0; b < MENU_BANDS; b++, y += UI_ROW_H) {
        const char band[2] = { "RFEBA"[b], 0 };
        ui_text(l, UI_PANEL_X + UI_PAD, y + 18, UI_TEXT, band, UI_MUTED);
        for (int ch = 0; ch < MENU_CHANNELS; ch++) {
            const int x = UI_PANEL_X + UI_PAD + 20 + ch * 31, cursor = b == m->band && ch == m->ch;
            const int tuned = b == m->cur_band && ch == m->cur_ch;
            const char digit[2] = { (char)('1' + ch), 0 };
            ui_round(l, x, y, 28, 24, cursor || tuned ? UI_PICK : UI_CELL);
            if (tuned && !cursor) ui_rounded(l, x + 1, y + 1, 26, 22, 2, UI_CELL);
            ui_text(l, x + (28 - ui_text_width(UI_TEXT, digit)) / 2, y + 18, UI_TEXT, digit,
                    cursor ? UI_DARK : tuned ? UI_PICK : UI_FG);
        }
    }
    snprintf(name, sizeof name, "%c%d  %u MHz", "RFEBA"[m->band], m->ch + 1, (unsigned)k_ui_mhz[m->band][m->ch]);
    ui_text(l, UI_PANEL_X + UI_PAD, y + 21, UI_LARGE, name, UI_FG);
}

/* Loading, no joystick and the two questions: a title and a few lines. */
static void ui_text_page(ui_list *l, const ui_view *v, const char *note)
{
    static const ui_hint close[] = { { "Back", "close" }, { 0 } };
    static const ui_hint pick[] = { { "OK", "select" }, { "Back", "close" }, { 0 } };
    static const ui_hint scan[] = { { "OK", "search" }, { "Back", "no" }, { 0 } };
    static const ui_hint leave[] = { { "OK", "leave" }, { "Back", "no" }, { 0 } };
    const menu_page_t page = v->menu->page;
    const int openipc = v->menu->profile == MENU_OPENIPC;
    const int x = UI_PANEL_X + UI_PAD, w = UI_PANEL_W - 2 * UI_PAD;
    if (page == MP_LOADING) {
        const int y = ui_panel(l, UI_PANEL_W, 70, openipc ? "OpenIPC" : "Analog", note, close), part = 80, way = w - part;
        int at = (int)(v->anim_ms / 8 % (unsigned)(2 * way));
        if (at > way) at = 2 * way - at;
        ui_text(l, x, y + 19, UI_TEXT, "Loading menu", UI_FG);
        ui_fill(l, x, y + 34, w, 5, UI_LINE);
        ui_fill(l, x + at, y + 34, part, 5, UI_PICK);
        ui_text(l, x, y + 60, UI_SMALL, "Your video keeps running", UI_MUTED);
        return;
    }
    const int nostick = page == MP_NOSTICK, row = nostick && !openipc ? UI_ROW_H + 4 : 0;
    const ui_hint *hints = nostick ? (openipc ? close : pick)
                         : page == MP_ASK_SCAN ? scan : leave;
    const int y = ui_panel(l, UI_PANEL_W, row + 52,
                           nostick ? (openipc ? "OpenIPC" : "Analog")
                                   : page == MP_ASK_SCAN ? "Find my channel?"
                                   : openipc ? "Leave OpenIPC?" : "Leave Analog?",
                           nostick ? note : "", hints);
    char rec[32];
    if (nostick && !openipc) ui_row(l, y, "Record", ui_record_value(v, rec), 1);
    static const char *text[3][2] = {
        { "The joystick is not available.", "Change channels in the PC app." },
        { "The picture goes away while", "the goggles search." },
        { "The picture goes away and the", "normal DJI screen returns." },
    };
    const char **lines = text[nostick ? 0 : page == MP_ASK_SCAN ? 1 : 2];
    const char *second = nostick && openipc ? "Hold Back for 1.2 s to leave." : lines[1];
    ui_text(l, x, y + row + 18, UI_TEXT, lines[0], UI_MUTED);
    ui_text(l, x, y + row + 38, UI_TEXT, second, UI_MUTED);
}

/* Link telemetry is read-only. Split radio and decoder readings into two groups. */
static void ui_openipc_details_page(ui_list *l, const ui_view *v)
{
    static const struct { int kind; const char *label; } rows[] = {
        { ROW_OPENIPC_RSSI, "Antenna RSSI" },
        { ROW_OPENIPC_WFB, "RTP packets" },
        { ROW_OPENIPC_LOST, "Lost packets" },
        { ROW_OPENIPC_FEC, "FEC recovered" },
        { ROW_OPENIPC_VIDEO, "Incoming video" },
        { ROW_OPENIPC_HEVC, "Dropped / gaps" },
        { ROW_OPENIPC_DECODER, "Decoded frames" },
        { ROW_OPENIPC_ERRORS, "Decoder errors" },
    };
    static const ui_hint hints[] = { { "Back", "menu" }, { 0 } };
    const int h = 22, section_h = 19;
    int y = ui_panel(l, UI_PANEL_W, OPENIPC_DETAIL_ROWS * h + 2 * section_h + 4,
                     "Link details", v->channel, hints);
    for (unsigned i = 0; i < sizeof rows / sizeof rows[0]; i++, y += h) {
        if (i == 0 || i == 4) {
            const int x = UI_PANEL_X + UI_PAD;
            ui_fill(l, x, y, UI_PANEL_W - 2 * UI_PAD, 1, UI_LINE);
            ui_text(l, x, y + 14, UI_SMALL, i == 0 ? "RADIO LINK" : "VIDEO DECODER", UI_MUTED);
            y += section_h;
        }
        const char *value = v->detail[rows[i].kind - ROW_OPENIPC_RSSI];
        ui_row_sized(l, y, h, rows[i].label, *value ? value : "--", 0);
    }
}

/* ---- HUD ---- */

static void ui_card(ui_list *l, const ui_view *v)
{
    const int w = 300, h = 124, x = ((int)CANVAS_W - w) / 2, y = ((int)CANVAS_H - h) / 2, tx = x + 18;
    char line[64];
    ui_area(l, x, y, w, h);
    ui_round(l, x, y, w, h, UI_CARD);
    snprintf(line, sizeof line, "No signal on %s", v->channel);
    ui_text(l, tx, y + 34, UI_LARGE, line, UI_FG);
    ui_text(l, tx, y + 60, UI_TEXT, v->mhz ? "Is your drone on, and set to" : "Is your drone on?", UI_MUTED);
    if (v->mhz) {
        snprintf(line, sizeof line, "%s, %u MHz?", v->channel, v->mhz);
        ui_text(l, tx, y + 80, UI_TEXT, line, UI_MUTED);
    }
    ui_text(l, tx, y + 108, UI_TEXT, "OK", UI_FG);
    ui_text(l, tx + ui_text_width(UI_TEXT, "OK") + 8, y + 108, UI_TEXT, "menu or scan", UI_MUTED);
}

static const char *ui_openipc_state_title(const ui_view *v)
{
    if (v->openipc_target) return "Switching channel";
    switch (v->openipc_video) {
    case OVIDEO_STARTING: return "Starting receiver";
    case OVIDEO_RADIO_UNKNOWN: return "Radio status unavailable";
    case OVIDEO_NO_SIGNAL: return "Waiting for signal";
    case OVIDEO_NO_VIDEO: return "Waiting for video";
    case OVIDEO_INTERRUPTED: return "Video interrupted";
    default: return NULL;
    }
}

static void ui_openipc_card(ui_list *l, const ui_view *v, const char *title)
{
    const int w = 332, h = 111, x = ((int)CANVAS_W - w) / 2, y = ((int)CANVAS_H - h) / 2;
    const int tx = x + UI_PAD;
    static const ui_hint hints[] = { { "OK", "menu" }, { "Move 5D", "channel" }, { "Hold Back", "leave" }, { 0 } };
    ui_area(l, x, y, w, h);
    ui_round(l, x, y, w, h, UI_CARD);
    ui_text(l, tx, y + 29, UI_LARGE, title, UI_FG);
    char frequency[48];
    if (v->openipc_target)
        snprintf(frequency, sizeof frequency, "CH %d  /  %u MHz", v->openipc_target, menu_openipc_mhz(v->openipc_target));
    else
        snprintf(frequency, sizeof frequency, "%s  /  %u MHz", v->channel, v->mhz);
    ui_text(l, tx, y + 51, UI_TEXT, frequency, UI_MUTED);
    const char *tip = v->openipc_target ? "Waiting for the receiver to confirm."
                    : v->openipc_video == OVIDEO_STARTING ? "Opening the USB receiver."
                    : v->openipc_video == OVIDEO_RADIO_UNKNOWN ? "Check the USB adapter and reopen OpenIPC."
                    : v->openipc_video == OVIDEO_NO_VIDEO ? "Radio signal detected. Check the video feed."
                    : v->openipc_video == OVIDEO_INTERRUPTED ? "Check the transmitter and radio link."
                    : "Check that the transmitter is on this channel.";
    ui_text(l, tx, y + 72, UI_SMALL, tip, UI_MUTED);
    ui_fill(l, tx, y + 82, w - 2 * UI_PAD, 1, UI_LINE);
    ui_draw_hints(l, tx, y + 101, hints);
}

/* Centred in what the panel leaves free. */
static void ui_warning(ui_list *l, const char *s, uint32_t fg, uint32_t bg, int panel_right)
{
    const int lo = panel_right ? panel_right + 10 : 20, pad = 12, max = UI_RIGHT - lo - 2 * pad;
    const int size = ui_text_width(UI_TEXT, s) <= max ? UI_TEXT : UI_SMALL;
    char fit[96];
    ui_fit(fit, sizeof fit, size, s, max);
    int w = ui_text_width(size, fit) + 2 * pad;
    w += w & 1;
    const int x = (lo + UI_RIGHT - w) / 2;
    ui_area(l, x, UI_WARN_Y, w, UI_WARN_H);
    ui_round(l, x, UI_WARN_Y, w, UI_WARN_H, bg);
    ui_text(l, x + pad, UI_WARN_Y + (size == UI_TEXT ? 17 : 15), size, fit, fg);
}

static void ui_corners(ui_list *l, const ui_view *v)
{
    const int y = UI_HUD_Y, base = y + 18, gap = 10;
    char mhz[16] = "", rec[16] = "", volts[16] = "";
    int chan_w = 0, rec_w = 0, volt_w = 0;
    const int show_volts = v->status_line && v->goggles_mv > 0;
    if (v->status_line) {
        if (v->mhz) snprintf(mhz, sizeof mhz, "%u", v->mhz);
        chan_w = 9 + 19 + 8 + ui_text_width(UI_TEXT, v->channel) + (v->mhz ? 7 : 0) + ui_text_width(UI_SMALL, mhz) + 10;
    }
    if (v->rec_s >= 0) {
        ui_time(rec, v->rec_s);
        rec_w = 10 + 8 + 6 + ui_text_width(UI_TEXT, rec) + 10;
    }
    if (show_volts) {
        snprintf(volts, sizeof volts, "%d.%d V", v->goggles_mv / 1000, v->goggles_mv / 100 % 10);
        volt_w = 10 + ui_text_width(UI_SMALL, "Goggles") + 7 + ui_text_width(UI_TEXT, volts) + 10;
    }
    if (!chan_w && !rec_w && !volt_w) return;
    const int rec_x = UI_PANEL_X + (chan_w ? chan_w + gap : 0);
    const int right = volt_w ? UI_RIGHT : rec_w ? rec_x + rec_w : UI_PANEL_X + chan_w;
    ui_area(l, UI_PANEL_X, y, right - UI_PANEL_X, UI_HUD_H);
    if (chan_w) {
        int x = UI_PANEL_X;
        ui_round(l, x, y, chan_w, UI_HUD_H, UI_PANEL);
        x += 9;
        for (int i = 0; i < 4; i++)
            ui_fill(l, x + i * 5, base - 4 - 3 * i, 4, 4 + 3 * i,
                    i >= v->hud->bars ? 0xFF3A444Fu : v->hud->bars == 1 ? UI_PICK : UI_FG);
        x += 19 + 8;
        ui_text(l, x, base, UI_TEXT, v->channel, UI_FG);
        if (v->mhz) ui_text(l, x + ui_text_width(UI_TEXT, v->channel) + 7, base, UI_SMALL, mhz, UI_MUTED);
    }
    if (rec_w) {
        ui_round(l, rec_x, y, rec_w, UI_HUD_H, UI_PANEL);
        ui_rounded(l, rec_x + 10, y + 8, 8, 8, 4, UI_RED);
        ui_text(l, rec_x + 24, base, UI_TEXT, rec, UI_FG);
    }
    if (volt_w) {
        const int x = UI_RIGHT - volt_w;
        ui_round(l, x, y, volt_w, UI_HUD_H, UI_PANEL);
        ui_text(l, x + 10, base, UI_SMALL, "Goggles", UI_MUTED);
        ui_text_right(l, UI_RIGHT - 10, base, UI_TEXT, volts, UI_FG);
    }
}

/* While the receiver searches. */
static void ui_search_card(ui_list *l, const ui_view *v)
{
    const int w = 300, h = 88, x = ((int)CANVAS_W - w) / 2, y = ((int)CANVAS_H - h) / 2;
    char line[32];
    ui_area(l, x, y, w, h);
    ui_round(l, x, y, w, h, UI_CARD);
    ui_text(l, x + 18, y + 36, UI_LARGE, "Finding your channel", UI_FG);
    snprintf(line, sizeof line, "Checking %u MHz", v->searching);
    ui_text(l, x + 18, y + 64, UI_TEXT, line, UI_MUTED);
}

static void ui_draw(ui_list *l, const ui_view *v)
{
    const menu_page_t page = v->menu->page;
    const int openipc = v->menu->profile == MENU_OPENIPC;
    const char *state_title = openipc ? ui_openipc_state_title(v) : NULL;
    char note[32];
    l->areas = l->count = 0;
    if (openipc) {
        if (v->db > -120) snprintf(note, sizeof note, "%s  %d dBm", v->channel, v->db);
        else snprintf(note, sizeof note, "%s", v->channel);
    } else {
        snprintf(note, sizeof note, "%s  %d dB", v->channel, v->db);
    }
    switch (page) {
    case MP_CLOSED:
        if (v->searching) ui_search_card(l, v);
        else if (openipc && state_title && v->openipc_video != OVIDEO_LIVE) ui_openipc_card(l, v, state_title);
        else if (!openipc && v->hud->card) ui_card(l, v);
        break;
    case MP_MAIN: ui_main_page(l, v, note); break;
    case MP_CHANNEL: ui_channel_page(l, v); break;
    case MP_PICTURE: case MP_RECORDINGS: case MP_ADVANCED: ui_settings_page(l, v); break;
    case MP_OPENIPC_DETAILS: ui_openipc_details_page(l, v); break;
    default: ui_text_page(l, v, note); break;
    }
    const int panel_right = page == MP_CLOSED ? 0 : (int)l->area[0].right;
    hud_warn warn = v->hud->warn;
    if (!openipc && warn == WARN_NONE && v->hud->card && page != MP_CLOSED) warn = WARN_NO_SIGNAL;
    if (warn == WARN_NOTICE && v->notice)
        ui_warning(l, v->notice, v->notice_bad ? UI_DARK : UI_FG, v->notice_bad ? UI_RED : UI_PANEL, panel_right);
    else if (state_title && (page != MP_CLOSED || v->openipc_video == OVIDEO_LIVE)) {
        char switching[32];
        if (v->openipc_target) {
            snprintf(switching, sizeof switching, "Switching to CH %d", v->openipc_target);
            state_title = switching;
        }
        const int bad = !v->openipc_target &&
                        (v->openipc_video == OVIDEO_INTERRUPTED || v->openipc_video == OVIDEO_RADIO_UNKNOWN);
        ui_warning(l, state_title, bad ? UI_DARK : UI_FG, bad ? UI_RED : UI_PANEL, panel_right);
    }
    else if (warn == WARN_NO_SIGNAL) ui_warning(l, "No signal", UI_DARK, UI_RED, panel_right);
    else if (warn == WARN_WEAK) ui_warning(l, "Weak signal", UI_DARK, UI_PICK, panel_right);
    ui_corners(l, v);
}

static void ui_banner_at(ui_list *l, int y, const char *s, uint32_t color)
{
    char fit[96];
    ui_fit(fit, sizeof fit, UI_SMALL, s, UI_RIGHT - UI_PANEL_X - 24);
    const int w = ui_text_width(UI_SMALL, fit) + 24;
    ui_area(l, UI_PANEL_X, y, w, UI_HUD_H);
    ui_round(l, UI_PANEL_X, y, w, UI_HUD_H, UI_PANEL);
    ui_text(l, UI_PANEL_X + 12, y + 16, UI_SMALL, fit, color);
}

/* One line at the bottom left, for the start-up and test pictures and for playback. */
static void ui_banner(ui_list *l, const char *s)
{
    l->areas = l->count = 0;
    ui_banner_at(l, UI_HUD_Y, s, UI_FG);
}

/* One more line on top of a banner; at most UI_AREAS lines in all. The areas stay topmost first. */
static void ui_banner_above(ui_list *l, const char *s, uint32_t color)
{
    if (!l->areas || l->areas >= UI_AREAS) return;
    ui_banner_at(l, (int)l->area[0].first - UI_HUD_H - 4, s, color);
    const overlay_rect top = l->area[l->areas - 1];
    memmove(l->area + 1, l->area, (l->areas - 1) * sizeof *l->area);
    l->area[0] = top;
}
#endif
