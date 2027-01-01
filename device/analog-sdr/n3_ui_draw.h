/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The in-flight menu, the HUD and the cards. No files, commands or clock.
 *
 * Positions are in units of a 640x360 layout, but nothing is drawn at that size: ui_draw()
 * lists boxes and texts, and ui_compose() puts them on the finished 1920x1080 picture row by
 * row, so letters and round corners use every pixel of the display. A 640x360 drawing that is
 * enlarged afterwards shows each pixel as a block of 3x3 (user report, 2026-12-15). */
#ifndef N3_UI_DRAW_H
#define N3_UI_DRAW_H
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include "n3_hud.h"
#include "n3_menu.h"
#include "n3_overlay_yuv.h"
#include "n3_ui_font.h"
#include "n3_ui_icons.h"

#ifndef UI_ON_TEXT
#define UI_ON_TEXT(x, y, w, size, s) ((void)0) /* the PC test looks at every text here */
#endif

/* Barlow Medium 10, 12, 13 units, Bold 13 and 17 units high (n3_ui_font.h, in this order) */
enum { UI_LABEL, UI_STATUS, UI_BODY, UI_VALUE, UI_TITLE, UI_FONTS };
#define UI_INLINE inline __attribute__((always_inline))   /* one copy that draws, one that records */
#define UI_SCALE 3                                        /* display pixels per unit; the font has it built in */
#define UI_PANEL 0xFF10151Bu
#define UI_LINE  0xFF2C353Fu
#define UI_FG    0xFFE8EDF2u
#define UI_PICK  0xFFF2C94Cu
#define UI_DARK  0xFF14181Du
#define UI_RED   0xFFFF6B63u

/* The panel of tiles at the top left */
#define UI_TILE_X 14
#define UI_TILE_Y 30
#define UI_TILE_W 191
#define UI_TILE_HW 93
#define UI_TILE_H 37
#define UI_TILE_GAP 5
#define UI_HELP_H 19
#define UI_WHITE 0xFFFFFFFFu
#define UI_INK   0xFF0B1016u                              /* text on a white tile */
#define UI_KEY   0xFFB9C4CFu                              /* a tile's label */
#define UI_KEY_ON 0xFF3D4A57u
#define UI_HIT   0xFF69C3FFu                              /* stood out in the last search */
#define UI_HIT_ON 0xFF0B6FC0u
#define UI_AMBER 0xFFFFC14Du
#define UI_SHADE 0xFF05080Bu                              /* the outline under corner texts and icons */
#define UI_BAR_OFF 0xFF59636Eu
#define UI_AMBER_OFF 0xFF6E5A33u
#define UI_RED_DIM 0xFF5A2A28u                            /* the recording dot between blinks */
/* The corners at the bottom: one line in 16:9; in 4:3 each stacks in its black side bar (0: one line there too). */
#ifndef UI_CORNERS_STACK_43
#define UI_CORNERS_STACK_43 1
#endif
#define UI_EDGE 12
#define UI_BASE 351                                       /* the corners' baseline, the lowest in 4:3 */
#define UI_LINE_STEP 18
#define UI_MSG_Y 310                                      /* messages, above the corners */
#define UI_MSG_Y_TALL 278

#define UI_PANEL_X 20
#define UI_WARN_H 22
#define UI_HUD_Y 326
#define UI_HUD_H 24
#define UI_RIGHT 620

typedef struct {
    const n3_menu *menu; const hud_view *hud;
    const char *channel; unsigned mhz; int db;            /* "A1"; mhz 0: unknown */
    unsigned searching;                                   /* MHz the receiver looks at now; 0: no search */
    int rec_s, status_line;                               /* rec_s -1: not recording, -2: starting */
    const char *notice; int notice_bad;                   /* shown with WARN_NOTICE; bad: something failed */
    const char *value[SET_COUNT];
    int tall;                                             /* the picture is 4:3 */
    int picture_adjusted, filters_on;                     /* More: any picture setting changed; filters on, 0..4 */
    uint64_t hits;                                        /* stood out in the last search: bit band * 8 + ch */
    int batt_pct;                                         /* DJI's battery percentage; -1: no reading */
    int trend;                                            /* the signal rose (1) or fell (-1) by 3 dB lately */
    int left_shown;                                       /* smart hide: the bottom left corner's texts */
    const char *ant_label; unsigned ants;                 /* the antennas that run: "Dual", ANTS_2 | ANTS_3 */
    int wide;                                             /* the receiver runs at 20 MHz */
    const char *trying;                                   /* "Trying R5, 5806 MHz" while a search tries channels */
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
    unsigned status;              /* the status line's first item; count when it is off */
    const struct ui_cache *cache; /* n3_ui_cache.h; NULL: draw every item */
    ui_item item[UI_ITEMS];
} ui_list;

static void ui_clear(ui_list *l)
{
    l->areas = l->count = l->status = 0;
    l->cache = NULL;
}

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
    const unsigned before = l->count;
    ui_fill(l, x, y, w, h, color);
    if (l->count > before) l->item[l->count - 1].r = (uint8_t)r; /* a full list drew nothing */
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
static const short ui_up[UI_FONTS] = { 24, 29, 32, 32, 41 }, ui_down[UI_FONTS] = { 7, 8, 9, 9, 11 };

static void ui_text_at(ui_list *l, int px, int y, int size, const char *s, uint32_t color)
{
    ui_item *it = ui_add(l, px, y * UI_SCALE - ui_up[size], ui_text_px(size, s), ui_up[size] + ui_down[size], color);
    it->text = 1;
    it->size = (uint8_t)size;
    snprintf(it->s, sizeof it->s, "%s", s);
    UI_ON_TEXT(px / UI_SCALE, y, ui_text_width(size, s), size, s);
}

/* Width of an icon, in units. */
static int ui_icon_w(int icon)
{
    return icon >= 0 && icon < UI_ICONS ? (ui_icon[icon].w + UI_SCALE - 1) / UI_SCALE : 0;
}

/* An icon, its left edge at x and its middle on row cy (units). One item. */
static void ui_icon_at(ui_list *l, int x, int cy, int icon, uint32_t color)
{
    if (icon < 0 || icon >= UI_ICONS) return;
    const ui_glyph *g = &ui_icon[icon];
    ui_item *it = ui_add(l, x * UI_SCALE, cy * UI_SCALE + g->y, g->w, g->h, color);
    it->text = 2;
    it->s[0] = (char)icon;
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
    /* Text longer than out is shortened too, with the dots that say so. */
    const int cut = snprintf(out, cap, "%s", s) >= (int)cap;
    size_t n = strlen(out);
    if (cut && n >= 3) {
        n -= 3;
        snprintf(out + n, cap - n, "...");
    }
    while (n && ui_text_width(size, out) > max) {
        n--;
        snprintf(out + n, cap - n, "...");
    }
}

/* ---- onto the picture ---- */

static inline uint8_t ui_mix(uint8_t under, uint8_t color, int w) /* w 0..256 */
{
    return (uint8_t)(under + (((color - under) * w + 128) >> 8));
}

#include "n3_ui_cache.h"

/* The one way an item changes a pixel; with a rec it is recorded instead. w 0..256. */
static UI_INLINE void ui_put(uint8_t *out, int x, uint8_t color, int w, struct ui_rec *rec)
{
    if (rec) ui_rec_put(rec, x, w);
    else out[x] = w == 256 ? color : ui_mix(out[x], color, w);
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

static UI_INLINE void ui_box_y(uint8_t *out, const ui_item *it, int dy, struct ui_rec *rec)
{
    const int r = it->r * UI_SCALE, end = it->x + it->w;
    for (int i = 0; i < r; i++) {
        const int w = 16 * ui_box_cover(it, i, dy);
        ui_put(out, it->x + i, it->color.y, w, rec);
        ui_put(out, end - 1 - i, it->color.y, w, rec);
    }
    if (!rec) memset(out + it->x + r, it->color.y, (size_t)(it->w - 2 * r));
    else for (int x = it->x + r; x < end - r; x++) ui_put(out, x, it->color.y, 256, rec);
}

/* dy: of the upper of the two rows that share the colour row; -1 when only the lower is inside. */
static UI_INLINE void ui_box_uv(uint8_t *out, const ui_item *it, int dy, struct ui_rec *rec)
{
    const int r = it->r * UI_SCALE, end = it->x + it->w;
    const int inner0 = (it->x + r + 1) & ~1, inner1 = (end - r) & ~1;
    const int solid = 128 * ((dy >= 0) + (dy + 1 < it->h));
    for (int x = it->x & ~1; x < end; x += 2) {
        if (x == inner0 && inner1 > inner0) {
            for (; x < inner1; x += 2) {
                ui_put(out, x, it->color.cb, solid, rec);
                ui_put(out, x + 1, it->color.cr, solid, rec);
            }
            if (x >= end) break;
        }
        const int dx = x - it->x;
        const int w = 4 * (ui_box_cover(it, dx, dy) + ui_box_cover(it, dx + 1, dy) +
                           ui_box_cover(it, dx, dy + 1) + ui_box_cover(it, dx + 1, dy + 1));
        ui_put(out, x, it->color.cb, w, rec);
        ui_put(out, x + 1, it->color.cr, w, rec);
    }
}

/* Cover 0..15 of one pixel of a letter or an icon. */
static inline int ui_ink(const ui_glyph *g, const uint32_t *bits, int gx, int gy)
{
    if (gx < 0 || gy < 0 || gx >= g->w || gy >= g->h) return 0;
    const uint32_t at = g->at + (uint32_t)(gy * g->w + gx);
    return (int)((bits[at / 8] >> (4 * (at % 8))) & 15);
}

/* Row gy of one glyph, its left edge at display pixel x0. */
static UI_INLINE void ui_glyph_row(uint8_t *out, const ui_glyph *g, const uint32_t *bits, int x0, int gy,
                                   int chroma, overlay_px color, struct ui_rec *rec)
{
    const int width = (int)CANVAS_W * UI_SCALE;
    if (gy + chroma < 0 || gy >= g->h) return;
    if (!chroma) {
        uint32_t at = g->at + (uint32_t)(gy * g->w);
        for (int x = x0; x < x0 + g->w; x++, at++) {
            const int ink = (int)((bits[at / 8] >> (4 * (at % 8))) & 15);
            if (!ink || x < 0 || x >= width) continue;
            ui_put(out, x, color.y, ink == 15 ? 256 : 17 * ink, rec);
        }
        return;
    }
    for (int x = x0 & ~1; x < x0 + g->w; x += 2) {
        const int gx = x - x0;
        const int ink = ui_ink(g, bits, gx, gy) + ui_ink(g, bits, gx + 1, gy) + ui_ink(g, bits, gx, gy + 1) +
                        ui_ink(g, bits, gx + 1, gy + 1);
        if (!ink || x < 0 || x >= width) continue;
        ui_put(out, x, color.cb, ink * 256 / 60, rec);
        ui_put(out, x + 1, color.cr, ink * 256 / 60, rec);
    }
}

/* A text item (text 1) or an icon (text 2: its number in s[0], y the icon's top row). */
static UI_INLINE void ui_text_row(uint8_t *out, const ui_item *it, int dy, int chroma, struct ui_rec *rec)
{
    if (it->text == 2) {
        if ((uint8_t)it->s[0] < UI_ICONS)
            ui_glyph_row(out, &ui_icon[(uint8_t)it->s[0]], ui_icon_bits, it->x, dy, chroma, it->color, rec);
        return;
    }
    const char *s = it->s;
    int pen = it->x;
    for (const ui_glyph *g; (g = ui_next(&s, it->size)); pen += g->adv)
        ui_glyph_row(out, g, ui_font_bits, pen + g->x, dy - ui_up[it->size] - g->y, chroma, it->color, rec);
}

/* What one item puts on display row y, or on the colour row of rows y and y + 1. */
static UI_INLINE void ui_item_row(uint8_t *out, const ui_item *it, int y, int chroma, struct ui_rec *rec)
{
    const int dy = y - it->y;
    if (dy + chroma < 0 || dy >= it->h) return;
    if (it->text) ui_text_row(out, it, dy, chroma, rec);
    else if (chroma) ui_box_uv(out, it, dy, rec);
    else ui_box_y(out, it, dy, rec);
}

static void ui_record_row(const ui_item *it, int y, int chroma, struct ui_rec *rec)
{
    ui_item_row(NULL, it, y, chroma, rec);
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
    unsigned i = 0;
    for (unsigned k = 0; l->cache && k < l->cache->parts; k++) {
        if (!l->cache->on[k].ready) continue; /* drawn with the items before the next recorded part */
        const unsigned dy = (unsigned)(y - l->cache->on[k].top);
        for (; i < l->cache->on[k].first; i++) ui_item_row(out, &l->item[i], y, chroma, NULL);
        if (dy < UI_PART_ROWS) ui_part_row(out, l->cache->on[k].part, dy, chroma);
        i = l->cache->on[k].end;
    }
    for (; i < l->count; i++) ui_item_row(out, &l->item[i], y, chroma, NULL);
}

/* ---- menu panel ---- */

/* The helper line of More and its groups: what the selected tile does, for the value it has now. */
static const char *ui_help(int tile, const char *value)
{
    const char *v = value ? value : "";
#define UI_IS(s) (!strcmp(v, s))
    switch (tile) {
    case TILE_PICTURE: return "Brightness, contrast and more";
    case TILE_FILTERS: return "Clean up a noisy picture";
    case TILE_BACK: return "Back to More";
    case SET_BRIGHTNESS: return "Lifts or darkens everything";
    case SET_CONTRAST: return "Gap between dark and light";
    case SET_SHARPNESS:
        return UI_IS("Off") ? "Soft, with the least grain" : UI_IS("High") ? "Crispest edges, most grain"
             : "Crisper edges, more grain";
    case SET_GAMMA: return "Lifts or darkens the mid-tones";
    case SET_BW: return UI_IS("On") ? "Can be easier to see when weak" : "Full colour";
    case SET_STANDARD:
        return UI_IS("NTSC") ? "Always NTSC" : UI_IS("PAL") ? "Always PAL" : "Finds NTSC or PAL by itself";
    case SET_SATURATION: return "Adjusts colour saturation";
    case SET_STATUS_LINE: return "Shows signal and battery readings";
    case SET_DESPIKE: return "Removes white noise streaks";
    case SET_MONO_COMB: return "Finer detail when colour is off";
    case SET_CHROMA_SMOOTH: return "Calmer colours when weak";
    case SET_WEAK_ADAPT: return "Less flicker on a weak signal";
    case SET_BOOT_ANALOG: return UI_IS("On") ? "Hold BACK while starting to skip" : "Always start in DJI's picture";
    case SET_ANTENNA:
        if (strstr(v, "1 now")) return "At 20 MHz one antenna runs";
        if (strstr(v, "2 now")) return "At 20 MHz antennas 2 and 3";
        if (strstr(v, "4 now")) return "At 20 MHz all 4 antennas run";
        return UI_IS("Quad") ? "Joins all 4 antenna inputs" : UI_IS("Dual") ? "Joins antennas 2 and 3"
             : UI_IS("2") ? "Antenna 2 only" : UI_IS("3") ? "Antenna 3 only" : "Uses the best single antenna";
    case SET_AUTOLEVEL: return UI_IS("On") ? "Evens out dark or bright scenes" : "The picture as the camera sends it";
    case SET_VSIGN: return "Try -1 if NTSC colours look wrong";
    case SET_RF_BW:
        if (strstr(v, "failed")) return "20 MHz did not work this time";
        if (UI_IS("10 MHz only")) return "20 MHz is not available here";
        return !strncmp(v, "20", 2) ? "The normal setting" : "Worth a try on a weak signal";
    default: return NULL;
    }
#undef UI_IS
}

/* The Record tile's mark: a red dot while it records, a ring when not. */
#define UI_REC_OFF UI_ICONS
#define UI_REC_ON (UI_ICONS + 1)

/* One tile: a solid box, an icon (-1: none), a small label and its value. White when selected. */
static void ui_tile(ui_list *l, int x, int y, int w, int icon, const char *label, const char *value, int selected)
{
    const uint32_t bg = selected ? UI_WHITE : UI_PANEL, fg = selected ? UI_INK : UI_WHITE;
    ui_rounded(l, x, y, w, UI_TILE_H, 4, bg);
    const int tx = x + (icon >= 0 ? 30 : 10), cy = y + UI_TILE_H / 2;
    if (icon == UI_REC_ON) {
        ui_rounded(l, x + 13, cy - 4, 8, 8, 4, UI_RED);
    } else if (icon == UI_REC_OFF) {
        ui_rounded(l, x + 13, cy - 4, 8, 8, 4, fg);
        ui_rounded(l, x + 14, cy - 3, 6, 6, 3, bg);
    } else if (icon >= 0) {
        ui_icon_at(l, x + 10, cy, icon, fg);
    }
    ui_text(l, tx, y + 14, UI_LABEL, label, selected ? UI_KEY_ON : UI_KEY);
    char fit[64];
    ui_fit(fit, sizeof fit, UI_VALUE, value ? value : "", x + w - 8 - tx);
    ui_text(l, tx, y + 29, UI_VALUE, fit, fg);
}

static const char *const ui_tile_labels[] = {
    [SET_ASPECT] = "Shape", [SET_SATURATION] = "Colour", [SET_BW] = "Black and white",
    [SET_STANDARD] = "Video system", [SET_STATUS_LINE] = "Status",
    [SET_AUTOLEVEL] = "Auto level", [SET_ANTENNA] = "Antenna",
    [SET_VSIGN] = "NTSC V-sign", [SET_RF_BW] = "Bandwidth", [SET_BRIGHTNESS] = "Brightness",
    [SET_CONTRAST] = "Contrast", [SET_SHARPNESS] = "Sharpness", [SET_GAMMA] = "Gamma",
    [SET_DESPIKE] = "Streak filter", [SET_MONO_COMB] = "Mono comb", [SET_CHROMA_SMOOTH] = "Chroma smooth",
    [SET_WEAK_ADAPT] = "Weak-signal adapt", [SET_BOOT_ANALOG] = "Start in Analog",
    [TILE_CHANNEL] = "Channel", [TILE_RECORD] = "Record",
    [TILE_FIND] = "Find channel", [TILE_MORE] = "Settings", [TILE_LEAVE] = "Analog",
    [TILE_PICTURE] = "Picture", [TILE_FILTERS] = "Filters",
};

/* A tile of a page by what it does. Icons on the first page only. */
static void ui_tile_of(ui_list *l, const ui_view *v, int kind, int x, int y, int w, int selected)
{
    static const signed char icons[] = {   /* 0: none (CHANNEL, number 0, is set below) */ [SET_ASPECT] = UI_IC_SHAPE, [SET_SATURATION] = UI_IC_COLOUR,
                                         [SET_STATUS_LINE] = UI_IC_STATUS, [TILE_CHANNEL] = UI_IC_CHANNEL,
                                         [TILE_FIND] = UI_IC_FIND,
                                         [TILE_MORE] = UI_IC_MORE, [TILE_LEAVE] = UI_IC_LEAVE };
    const int first = v->menu->page == MP_MAIN;
    int icon = first && kind < (int)sizeof icons && icons[kind] ? icons[kind] : -1;
    char text[24];
    const char *label = kind < (int)(sizeof ui_tile_labels / sizeof ui_tile_labels[0]) ? ui_tile_labels[kind] : "";
    const char *value = kind < SET_COUNT ? v->value[kind] : "";
    switch (kind) {
    case TILE_CHANNEL: value = v->channel; icon = first ? UI_IC_CHANNEL : -1; break;
    case TILE_RECORD:
        icon = v->rec_s >= 0 ? UI_REC_ON : UI_REC_OFF;
        if (v->rec_s >= 0) snprintf(text, sizeof text, "%d min", v->rec_s / 60);
        value = v->rec_s >= 0 ? text : v->rec_s == -1 ? "Off" : "Starting";
        break;
    case TILE_FIND: value = "Search"; break;
    case TILE_MORE: value = "More"; break;
    case TILE_LEAVE: value = "Leave"; break;
    case TILE_PICTURE: value = v->picture_adjusted ? "Adjusted" : "As it comes"; break;
    case TILE_FILTERS:
        snprintf(text, sizeof text, "%d of 4 on", v->filters_on);
        value = v->filters_on >= 4 ? "All on" : text;
        break;
    case TILE_BACK: label = v->menu->page == MP_MORE ? "Settings" : "More"; value = "Back"; break;
    default: break;
    }
    ui_tile(l, x, y, w, icon, label, value, selected);
    if (kind == TILE_CHANNEL && v->mhz) {
        char mhz[16];
        snprintf(mhz, sizeof mhz, "%u MHz", v->mhz);
        ui_text_right(l, x + w - 10, y + 29, UI_BODY, mhz, selected ? UI_INK : UI_WHITE);
    }
}

/* A line of text in its own low tile under the others. */
static void ui_help_tile(ui_list *l, int y, const char *s)
{
    ui_rounded(l, UI_TILE_X, y, UI_TILE_W, UI_HELP_H, 4, UI_PANEL);
    if (!s) return;
    char fit[64];
    ui_fit(fit, sizeof fit, UI_LABEL, s, UI_TILE_W - 12);
    ui_text(l, UI_TILE_X + (UI_TILE_W - ui_text_width(UI_LABEL, fit)) / 2, y + 13, UI_LABEL, fit, UI_KEY);
}

/* The first page, More and its two groups. */
static void ui_tile_page(ui_list *l, const ui_view *v)
{
    const n3_menu *m = v->menu;
    const int rows = menu_rows(m->page), help = m->page != MP_MAIN;
    const int step = UI_TILE_H + UI_TILE_GAP, h = rows * step - UI_TILE_GAP + (help ? UI_TILE_GAP + UI_HELP_H : 0);
    ui_area(l, UI_TILE_X, UI_TILE_Y, UI_TILE_W, h);
    for (int r = 0; r < rows; r++)
        for (int c = 0, cols = menu_cols(m->page, r); c < cols; c++)
            ui_tile_of(l, v, menu_tile(m->page, r, c), UI_TILE_X + c * (UI_TILE_HW + UI_TILE_GAP),
                       UI_TILE_Y + r * step, cols == 2 ? UI_TILE_HW : UI_TILE_W, r == m->row && c == m->col);
    if (!help) return;
    const int kind = menu_tile(m->page, m->row, m->col);
    ui_help_tile(l, UI_TILE_Y + rows * step,
                 m->page == MP_MORE && kind == TILE_BACK ? "Back to the first page"
                 : ui_help(kind, kind < SET_COUNT ? v->value[kind] : ""));
}

/* The channel the cursor is on, then the 40 channels: the cursor white, the tuned one outlined. */
static void ui_channel_page(ui_list *l, const ui_view *v)
{
    const n3_menu *m = v->menu;
    const int grid_y = UI_TILE_Y + UI_TILE_H + UI_TILE_GAP, grid_h = 139;
    ui_area(l, UI_TILE_X, UI_TILE_Y, UI_TILE_W, grid_y + grid_h - UI_TILE_Y);
    ui_rounded(l, UI_TILE_X, UI_TILE_Y, UI_TILE_W, UI_TILE_H, 4, UI_PANEL);
    char name[16], mhz[16];
    snprintf(name, sizeof name, "%c%d", "RFEBA"[m->band], m->ch + 1);
    snprintf(mhz, sizeof mhz, "%u MHz", (unsigned)k_ui_mhz[m->band][m->ch]);
    ui_text(l, UI_TILE_X + 10, UI_TILE_Y + 26, UI_TITLE, name, UI_WHITE);
    ui_text_right(l, UI_TILE_X + UI_TILE_W - 10, UI_TILE_Y + 26, UI_BODY, mhz, UI_WHITE);
    ui_rounded(l, UI_TILE_X, grid_y, UI_TILE_W, grid_h, 4, UI_PANEL);
    for (int b = 0; b < MENU_BANDS; b++)
        for (int ch = 0; ch < MENU_CHANNELS; ch++) {
            const int x = UI_TILE_X + 6 + ch * 22, y = grid_y + 5 + b * 26;
            const int cursor = b == m->band && ch == m->ch, tuned = b == m->cur_band && ch == m->cur_ch;
            if (cursor || tuned) ui_rounded(l, x, y, 21, 24, 4, UI_WHITE);
            if (tuned && !cursor) ui_rounded(l, x + 1, y + 1, 19, 22, 3, UI_PANEL);
            const char cell[3] = { "RFEBA"[b], (char)('1' + ch), 0 };
            const int size = cursor || tuned ? UI_VALUE : UI_BODY;
            ui_text(l, x + (21 - ui_text_width(size, cell)) / 2, y + 17, size, cell, cursor ? UI_INK : UI_WHITE);
            if (v->hits >> (b * MENU_CHANNELS + ch) & 1) ui_rounded(l, x + 9, y + 20, 3, 3, 1, cursor ? UI_HIT_ON : UI_HIT);
        }
}

/* "Find your channel?" or "Leave Analog?", then Stay and the other answer. */
static void ui_ask_page(ui_list *l, const ui_view *v)
{
    const int find = v->menu->page == MP_ASK_SCAN, ay = UI_TILE_Y + 42 + UI_TILE_GAP, ah = 29;
    ui_area(l, UI_TILE_X, UI_TILE_Y, UI_TILE_W, ay + ah - UI_TILE_Y);
    ui_rounded(l, UI_TILE_X, UI_TILE_Y, UI_TILE_W, 42, 4, UI_PANEL);
    ui_text(l, UI_TILE_X + 10, UI_TILE_Y + 17, UI_VALUE, find ? "Find your channel?" : "Leave Analog?", UI_WHITE);
    ui_text(l, UI_TILE_X + 10, UI_TILE_Y + 33, UI_LABEL,
            find ? "The picture stops while it searches" : "The DJI screen comes back", UI_KEY);
    for (int c = 0; c < 2; c++) {
        const int x = UI_TILE_X + c * (UI_TILE_HW + UI_TILE_GAP), selected = c == v->menu->col;
        const char *s = c ? (find ? "Search" : "Leave") : "Stay";
        ui_rounded(l, x, ay, UI_TILE_HW, ah, 4, selected ? UI_WHITE : UI_PANEL);
        ui_text(l, x + (UI_TILE_HW - ui_text_width(UI_VALUE, s)) / 2, ay + 19, UI_VALUE, s, selected ? UI_INK : UI_WHITE);
    }
}

/* Before the joystick works: a moving bar; without one after 60 s: Record and where to change channels. */
static void ui_wait_page(ui_list *l, const ui_view *v)
{
    if (v->menu->page == MP_LOADING) {
        const int w = UI_TILE_W - 20, part = 50, way = w - part;
        int at = (int)(v->anim_ms / 8 % (unsigned)(2 * way));
        if (at > way) at = 2 * way - at;
        ui_area(l, UI_TILE_X, UI_TILE_Y, UI_TILE_W, UI_TILE_H);
        ui_rounded(l, UI_TILE_X, UI_TILE_Y, UI_TILE_W, UI_TILE_H, 4, UI_PANEL);
        ui_text(l, UI_TILE_X + 10, UI_TILE_Y + 18, UI_VALUE, "Loading menu", UI_WHITE);
        ui_fill(l, UI_TILE_X + 10, UI_TILE_Y + 27, w, 3, UI_LINE);
        ui_fill(l, UI_TILE_X + 10 + at, UI_TILE_Y + 27, part, 3, UI_WHITE);
        return;
    }
    ui_area(l, UI_TILE_X, UI_TILE_Y, UI_TILE_W, UI_TILE_H + UI_TILE_GAP + UI_HELP_H);
    ui_tile_of(l, v, TILE_RECORD, UI_TILE_X, UI_TILE_Y, UI_TILE_W, 1);
    ui_help_tile(l, UI_TILE_Y + UI_TILE_H + UI_TILE_GAP, "Change channels in the PC app");
}

/* A tile at the top left while the panel is closed: a title, a line under it and a note on the right. */
static void ui_info_tile(ui_list *l, const char *title, const char *line, const char *note)
{
    const int h = line ? 42 : UI_TILE_H;
    ui_area(l, UI_TILE_X, UI_TILE_Y, UI_TILE_W, h);
    ui_rounded(l, UI_TILE_X, UI_TILE_Y, UI_TILE_W, h, 4, UI_PANEL);
    char fit[64];
    ui_fit(fit, sizeof fit, UI_VALUE, title, UI_TILE_W - 20 - (note ? ui_text_width(UI_BODY, note) + 8 : 0));
    ui_text(l, UI_TILE_X + 10, UI_TILE_Y + (line ? 17 : 23), UI_VALUE, fit, UI_WHITE);
    if (note) ui_text_right(l, UI_TILE_X + UI_TILE_W - 10, UI_TILE_Y + (line ? 17 : 23), UI_BODY, note, UI_KEY);
    if (!line) return;
    ui_fit(fit, sizeof fit, UI_LABEL, line, UI_TILE_W - 20);
    ui_text(l, UI_TILE_X + 10, UI_TILE_Y + 33, UI_LABEL, fit, UI_KEY);
}

/* Centred in what the panel leaves free, above the corners. */
static void ui_warning(ui_list *l, const char *s, uint32_t fg, uint32_t bg, int panel_right, int y)
{
    const int lo = panel_right ? panel_right + 10 : UI_EDGE, hi = (int)CANVAS_W - UI_EDGE, pad = 12;
    const int max = hi - lo - 2 * pad;
    const int size = ui_text_width(UI_BODY, s) <= max ? UI_BODY : UI_LABEL;
    char fit[96];
    ui_fit(fit, sizeof fit, size, s, max);
    int w = ui_text_width(size, fit) + 2 * pad;
    w += w & 1;
    const int x = (lo + hi - w) / 2;
    ui_area(l, x, y, w, UI_WARN_H);
    ui_round(l, x, y, w, UI_WARN_H, bg);
    ui_text(l, x + pad, y + (size == UI_BODY ? 17 : 15), size, fit, fg);
}

/* ---- the corners ---- */

/* The last item again, 2 display pixels right and down in the dark and under it: its outline. */
static void ui_shade_last(ui_list *l)
{
    if (!l->count || l->count >= UI_ITEMS) return;
    ui_item *it = &l->item[l->count - 1];
    l->item[l->count++] = *it;
    it->x = (short)(it->x + 2);
    it->y = (short)(it->y + 2);
    it->color = overlay_px_of(UI_SHADE);
}

/* One thing on a corner line. */
typedef enum { UB_TEXT, UB_ICON, UB_BARS, UB_BATT, UB_DOT, UB_N3 } ui_bit_kind;
typedef struct { ui_bit_kind kind; int icon, gap; uint32_t color; const char *s; } ui_bit;
#define UI_LINE_BITS 4

static int ui_bit_w(const ui_bit *b)
{
    switch (b->kind) {
    case UB_TEXT: return ui_text_width(UI_STATUS, b->s);
    case UB_ICON: return ui_icon_w(b->icon);
    case UB_BARS: return 15;
    case UB_BATT: return ui_icon_w(UI_IC_BATTERY);
    case UB_DOT: return 6;
    case UB_N3: return ui_icon_w(UI_IC_N3);
    }
    return 0;
}

static int ui_line_w(const ui_bit *b, int n)
{
    int w = 0;
    for (int i = 0; i < n; i++) w += b[i].gap + ui_bit_w(&b[i]);
    return w;
}

/* A line of bits from x on the baseline; returns where it ends. */
static int ui_line_at(ui_list *l, const ui_bit *b, int n, int x, int base, const ui_view *v)
{
    const int cy = base - 4;   /* the middle of a capital */
    for (int i = 0; i < n; i++) {
        x += b[i].gap;
        switch (b[i].kind) {
        case UB_TEXT:
            ui_text(l, x, base, UI_STATUS, b[i].s, b[i].color);
            ui_shade_last(l);
            break;
        case UB_ICON:
            ui_icon_at(l, x, cy, b[i].icon, b[i].color);
            ui_shade_last(l);
            break;
        case UB_BARS: {
            const hud_view *h = v->hud;
            const int none = h->gone || h->card || h->warn == WARN_NO_SIGNAL;
            const int amber = !none && (h->bars <= 1 || h->weak || h->warn == WARN_WEAK);
            for (int k = 0; k < 4; k++) {
                const int lit = !none && k < h->bars, bh = 3 + 3 * k;
                ui_rounded(l, x + 4 * k, base - bh, 3, bh, 1, lit ? (amber ? UI_AMBER : UI_WHITE)
                                                         : amber || none ? UI_AMBER_OFF : UI_BAR_OFF);
                if (lit) ui_shade_last(l);
            }
            if (none) {
                ui_icon_at(l, x, base - 6, UI_IC_SLASH, UI_AMBER);
                ui_shade_last(l);
            }
            break;
        }
        case UB_BATT: {
            const uint32_t color = v->batt_pct < 20 ? UI_AMBER : UI_WHITE;
            ui_icon_at(l, x, cy, UI_IC_BATTERY, color);
            ui_shade_last(l);
            /* the level, inside the outline: 34 display pixels for 100 % */
            const int fill = (34 * v->batt_pct + 99) / 100;
            if (fill > 0) ui_add(l, x * UI_SCALE + 7, cy * UI_SCALE + ui_icon[UI_IC_BATTERY].y + 7, fill, 13, color);
            break;
        }
        case UB_DOT:
            ui_rounded(l, x, cy - 3, 6, 6, 3, b[i].color);
            break;
        case UB_N3:
            /* the goggles with every antenna dim, then the ones that run over it */
            ui_icon_at(l, x, cy, UI_IC_N3, UI_WHITE);
            ui_shade_last(l);
            for (int k = 0; k < 4; k++) {
                static const struct { unsigned ant; int icon; } part[4] = {
                    { ANTS_2, UI_IC_N3_ANT2 }, { ANTS_3, UI_IC_N3_ANT3 }, { ANTS_RX0, UI_IC_N3_RX0 }, { ANTS_RX1, UI_IC_N3_RX1 } };
                if (!(v->ants & part[k].ant)) continue;
                ui_icon_at(l, x, cy, part[k].icon, UI_WHITE);
                ui_shade_last(l);
            }
            break;
        }
        x += ui_bit_w(&b[i]);
    }
    return x;
}

/* Bottom right: signal, trend; battery; recording. Bottom left: antennas; MHz; bandwidth.
 * The antenna drawing always shows and never moves, so in 4:3 its line is the lowest. */
static void ui_corners(ui_list *l, const ui_view *v)
{
    l->status = l->count;
    if (!v->status_line) return;
    const hud_view *h = v->hud;
    const int none = h->gone || h->card || h->warn == WARN_NO_SIGNAL;
    const int amber = !none && (h->bars <= 1 || h->weak || h->warn == WARN_WEAK);
    char db[16], pct[16], rec[16], mhz[16];
    ui_bit right[3][UI_LINE_BITS], left[3][UI_LINE_BITS];
    int rn[3] = { 0 }, ln[3] = { 0 }, rl = 0, ll = 0;

    snprintf(db, sizeof db, "%d dB", v->db);
    right[rl][rn[rl]++] = (ui_bit){ UB_BARS, 0, 0, 0, NULL };
    right[rl][rn[rl]++] = (ui_bit){ UB_TEXT, 0, 4, none || amber ? UI_AMBER : UI_WHITE, none ? "No signal" : db };
    if (v->trend && !none)
        right[rl][rn[rl]++] = (ui_bit){ UB_ICON, v->trend > 0 ? UI_IC_UP : UI_IC_DOWN, 3,
                                        v->trend > 0 ? UI_WHITE : UI_AMBER, NULL };
    rl++;
    if (v->batt_pct >= 0) {
        snprintf(pct, sizeof pct, "%d %%", v->batt_pct);
        right[rl][rn[rl]++] = (ui_bit){ UB_BATT, 0, 0, 0, NULL };
        right[rl][rn[rl]++] = (ui_bit){ UB_TEXT, 0, 3, v->batt_pct < 20 ? UI_AMBER : UI_WHITE, pct };
        rl++;
    }
    if (v->rec_s >= 0) {
        snprintf(rec, sizeof rec, "%d:%02d", v->rec_s / 60, v->rec_s % 60);
        right[rl][rn[rl]++] = (ui_bit){ UB_DOT, 0, 0, v->anim_ms / 1000 % 2 ? UI_RED_DIM : UI_RED, NULL };
        right[rl][rn[rl]++] = (ui_bit){ UB_TEXT, 0, 3, UI_WHITE, rec };
        rl++;
    }
    const int stack = v->tall && UI_CORNERS_STACK_43, ant = stack && v->left_shown ? 1 + !!v->mhz : 0;
    left[ant][ln[ant]++] = (ui_bit){ UB_N3, 0, 0, 0, NULL };
    if (v->left_shown) {
        left[ant][ln[ant]++] = (ui_bit){ UB_TEXT, 0, 3, UI_WHITE, v->ant_label ? v->ant_label : "" };
        if (!stack) ll++;
        if (v->mhz) {
            snprintf(mhz, sizeof mhz, "%u", v->mhz);
            left[ll][ln[ll]++] = (ui_bit){ UB_ICON, UI_IC_WAVE, 0, UI_WHITE, NULL };
            left[ll][ln[ll]++] = (ui_bit){ UB_TEXT, 0, 3, UI_WHITE, mhz };
            ll++;
        }
        left[ll][ln[ll]++] = (ui_bit){ UB_ICON, v->wide ? UI_IC_BW_LONG : UI_IC_BW_SHORT, 0, UI_WHITE, NULL };
        left[ll][ln[ll]++] = (ui_bit){ UB_TEXT, 0, 3, UI_WHITE, v->wide ? "20 MHz" : "10 MHz" };
        ll++;
    }
    if (stack || !v->left_shown) ll++;

    const int lines = stack ? (rl > ll ? rl : ll) : 1;
    /* The tallest bar and the No-signal slash reach 12 units above their baseline. */
    const int top = UI_BASE - (lines - 1) * UI_LINE_STEP - 12, right_edge = (int)CANVAS_W - UI_EDGE;
    int lo = right_edge, hi = UI_EDGE;
    /* the widths first, for the area */
    if (stack) {
        for (int i = 0; i < rl; i++) {
            const int w = ui_line_w(right[i], rn[i]);
            if (right_edge - w < lo) lo = right_edge - w;
            hi = right_edge;
        }
        for (int i = 0; i < ll; i++) {
            const int w = ui_line_w(left[i], ln[i]);
            lo = UI_EDGE;
            if (UI_EDGE + w > hi) hi = UI_EDGE + w;
        }
    } else {
        hi = right_edge;
        lo = UI_EDGE;
        int lw = 0;
        for (int i = 0; i < ll; i++) lw += ui_line_w(left[i], ln[i]) + (i ? 10 : 0);
        if (UI_EDGE + lw > hi) hi = UI_EDGE + lw;
    }
    ui_area(l, lo, top, hi + 1 - lo, UI_BASE + 4 - top);
    if (stack) {
        for (int i = 0; i < rl; i++)
            ui_line_at(l, right[i], rn[i], right_edge - ui_line_w(right[i], rn[i]), UI_BASE - (rl - 1 - i) * UI_LINE_STEP, v);
        for (int i = 0; i < ll; i++)
            ui_line_at(l, left[i], ln[i], UI_EDGE, UI_BASE - (ll - 1 - i) * UI_LINE_STEP, v);
        return;
    }
    int rx = right_edge;
    for (int i = 0; i < rl; i++) rx -= ui_line_w(right[i], rn[i]) + (i ? 10 : 0);
    for (int i = 0; i < rl; i++) rx = ui_line_at(l, right[i], rn[i], rx + (i ? 10 : 0), UI_BASE, v);
    int lx = UI_EDGE;
    for (int i = 0; i < ll; i++) lx = ui_line_at(l, left[i], ln[i], lx + (i ? 10 : 0), UI_BASE, v);
}

static void ui_draw(ui_list *l, const ui_view *v)
{
    const menu_page_t page = v->menu->page;
    char line[64], note[16];
    ui_clear(l);
    switch (page) {
    case MP_CLOSED:
        if (v->searching) {
            snprintf(note, sizeof note, "%u MHz", v->searching);
            ui_info_tile(l, "Searching", NULL, note);
        } else if (v->trying) {
            ui_info_tile(l, v->trying, NULL, NULL);
        } else if (v->hud->card) {
            char title[32];
            snprintf(title, sizeof title, "No signal on %s", v->channel);
            if (v->mhz) snprintf(line, sizeof line, "Is your drone on, and set to %u MHz?", v->mhz);
            ui_info_tile(l, title, v->mhz ? line : "Is your drone on?", NULL);
        }
        break;
    case MP_MAIN: case MP_MORE: case MP_PICTURE: case MP_FILTERS: ui_tile_page(l, v); break;
    case MP_CHANNEL: ui_channel_page(l, v); break;
    case MP_ASK_SCAN: case MP_ASK_LEAVE: ui_ask_page(l, v); break;
    case MP_LOADING: case MP_NOSTICK: ui_wait_page(l, v); break;
    }
    /* The panel's right edge; the tiles of a closed page leave the whole width to messages. */
    const int panel_right = page == MP_CLOSED || !l->areas ? 0 : (int)l->area[0].right;
    const int stack = v->tall && UI_CORNERS_STACK_43 && v->status_line;
    if (v->hud->warn == WARN_NOTICE && v->notice)
        ui_warning(l, v->notice, v->notice_bad ? UI_DARK : UI_FG, v->notice_bad ? UI_RED : UI_PANEL, panel_right,
                   stack ? UI_MSG_Y_TALL : UI_MSG_Y);
    ui_corners(l, v);
}

static void ui_banner_at(ui_list *l, int y, const char *s, uint32_t color)
{
    char fit[96];
    ui_fit(fit, sizeof fit, UI_LABEL, s, UI_RIGHT - UI_PANEL_X - 24);
    const int w = ui_text_width(UI_LABEL, fit) + 24;
    ui_area(l, UI_PANEL_X, y, w, UI_HUD_H);
    ui_round(l, UI_PANEL_X, y, w, UI_HUD_H, UI_PANEL);
    ui_text(l, UI_PANEL_X + 12, y + 16, UI_LABEL, fit, color);
}

/* One line at the bottom left, for the start-up and test pictures. */
static void ui_banner(ui_list *l, const char *s)
{
    ui_clear(l);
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
