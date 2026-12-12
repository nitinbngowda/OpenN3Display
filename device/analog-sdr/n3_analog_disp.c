/*
 * n3_analog_disp.c — Zero-/vendor-write direct /dev/dji_display (plane 4/5)
 * 1080p ARGB renderer + 5D Joystick/Button Controller for DJI Goggles N3 (e3t_zv300).
 *
 * Reads lock-free double-buffered 640x360 ARGB32 SHM (/data/local/tmp/odji/sdr-shm.bin,
 * magic "2MHS", SYS_futex wakeup), 3x-upscales via L1-cached row buffer (59+ FPS, zero
 * uncached ION reads) into 1920x1080 ION DMA-BUF, draws crisp Band/Ch/RSSI/FPS OSD,
 * and polls /dev/input/event0..3 for untethered field channel/band/exit control.
 *
 * MIT License — OpenN3Display Contributors.
 */
#define _GNU_SOURCE
#include <arm_neon.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <linux/input.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define DISP_W            1920
#define DISP_H            1080
#define DISP_STRIDE       (DISP_W * 4)  /* 7680 bytes (256-byte aligned!) */
#define CANVAS_W          640u
#define CANVAS_H          360u
#define SDR_SHM3_MAGIC    0x53484d33u   /* "3MHS" (AnalG3N v10 SHM v3) */
#define SHM3_MAX_W        640u
#define SHM3_MAX_H        576u
#define SHM3_NSLOTS       3u
#define SHM3_OVL_W        640u
#define SHM3_OVL_H        16u
#define SHM3_FMT_UI       8u
#define PLANE_GFX0        5
#define ACQUIRE_MODE_DISP 1
#define DUSS_FMT_ARGB8888 20015u
#define FRM_DESC_SZ       0xc0u

#define DEFAULT_SHM_PATH  "/data/local/tmp/odji/sdr-shm.bin"
#define DEFAULT_CMD_PATH  "/data/local/tmp/odji/analog.cmd"
#define ANALOG_CONF_PATH  "/data/dji/analog/analog.conf"

#define PUT_U32(p, off, val) (*(uint32_t *)((uint8_t *)(p) + (off)) = (uint32_t)(val))
#define PUT_PTR(p, off, val) (*(void **)((uint8_t *)(p) + (off)) = (void *)(val))

/* Standard 5.8 GHz FPV bands (R, F, E, B, A) x 8 channels */
static const char k_band_names[5] = { 'R', 'F', 'E', 'B', 'A' };
static const uint16_t k_band_freqs[5][8] = {
    { 5658, 5695, 5732, 5769, 5806, 5843, 5880, 5917 }, /* R (Raceband) */
    { 5740, 5760, 5780, 5800, 5820, 5840, 5860, 5880 }, /* F (FatShark) */
    { 5705, 5685, 5665, 5645, 5885, 5905, 5925, 5945 }, /* E (Boscam E) */
    { 5733, 5752, 5771, 5790, 5809, 5828, 5847, 5866 }, /* B (Boscam B) */
    { 5865, 5845, 5825, 5805, 5785, 5765, 5745, 5725 }, /* A (Boscam A) */
};

typedef struct {
    volatile uint32_t gen;
    uint32_t w, h, stride;
    uint32_t frame_h;
    uint32_t fmt;
    volatile uint32_t rows_ready;
    uint32_t reserved0;
    uint64_t ts_us;
    uint32_t reserved[6];
} sdr_shm3_slot_t;

typedef struct {
    uint32_t magic, version, hdr_size, nslots;
    uint32_t max_w, max_h, ovl_w, ovl_h;
    volatile uint32_t pub_seq;
    volatile uint32_t commit_seq;
    volatile uint32_t active_slot;
    volatile uint32_t build_slot;
    uint32_t mode;
    uint32_t freq_mhz;
    int32_t  signal_db;
    uint32_t ant_sel;
    uint32_t hsync_score;
    uint32_t flags;
    uint32_t hud_meta;
    uint32_t present_mode;
    uint32_t scaler_mode;
    volatile uint32_t ovl_gen;
    uint64_t frame_ts_us;
    uint32_t reserved[8];
    sdr_shm3_slot_t slot[SHM3_NSLOTS];
    uint32_t reserved2[48];
    uint32_t ovl[SHM3_OVL_W * SHM3_OVL_H];
    uint32_t pixels[SHM3_NSLOTS][SHM3_MAX_W * SHM3_MAX_H];
} sdr_shm3_t;

_Static_assert(sizeof(sdr_shm3_slot_t) == 64, "sdr_shm3_slot_t != 64 B");
_Static_assert(__builtin_offsetof(sdr_shm3_t, slot) == 0x80, "sdr_shm3_t.slot offset");
_Static_assert(__builtin_offsetof(sdr_shm3_t, ovl) == 0x200, "sdr_shm3_t.ovl offset");
_Static_assert(__builtin_offsetof(sdr_shm3_t, pixels) == 0xa200, "sdr_shm3_t.pixels offset");

typedef struct {
    const char *name;
    void *attach;
    void *detach;
    void *priv;
} duss_hal_dev_desc_t;

typedef struct {
    uint8_t  enable;
    uint8_t  glb_alpha_en;
    uint8_t  pre_blend;
    uint8_t  pad0;
    uint32_t glb_alpha_val;
    uint32_t alg;
    uint32_t order;
    uint32_t pos;
    int32_t  hoffset;
    int32_t  voffset;
    uint32_t pad[4];
} duss_disp_blend_t;

typedef int (*fn_hal_init_t)(duss_hal_dev_desc_t *);
typedef int (*fn_dev_open_t)(const char *, void *, void **);
typedef int (*fn_dev_start_t)(void *, void *);
typedef int (*fn_mem_alloc_t)(void *, void **, size_t, uint32_t, uint32_t, uint32_t);
typedef int (*fn_mem_map_t)(void *, void **);
typedef int (*fn_disp_open_t)(void *, void **, uint32_t);
typedef int (*fn_disp_acquire_t)(void *, uint32_t, int8_t *);
typedef int (*fn_disp_blend_t)(void *, int8_t, duss_disp_blend_t *);
typedef int (*fn_disp_push_t)(void *, int8_t, void *);

static volatile sig_atomic_t g_stop = 0;

static void on_sig(int sig)
{
    (void)sig;
    g_stop = 1;
}

static void *must_sym(void *h, const char *name)
{
    void *p = dlsym(h, name);
    if (!p) fprintf(stderr, "missing symbol: %s\n", name);
    return p;
}

static inline uint64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

/* 5x7 crisp bitmap font for on-goggles OSD */
static void glyph_5x7(char ch, uint8_t r[7])
{
    static const uint8_t sp[7] = {0,0,0,0,0,0,0};
    memcpy(r, sp, 7);
    if (ch >= 'a' && ch <= 'z') ch = (char)(ch - 'a' + 'A');
    switch (ch) {
    case '0': { static const uint8_t g[7]={0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}; memcpy(r,g,7); break; }
    case '1': { static const uint8_t g[7]={0x04,0x0C,0x04,0x04,0x04,0x04,0x0E}; memcpy(r,g,7); break; }
    case '2': { static const uint8_t g[7]={0x0E,0x11,0x01,0x02,0x04,0x08,0x1F}; memcpy(r,g,7); break; }
    case '3': { static const uint8_t g[7]={0x1E,0x01,0x01,0x0E,0x01,0x01,0x1E}; memcpy(r,g,7); break; }
    case '4': { static const uint8_t g[7]={0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}; memcpy(r,g,7); break; }
    case '5': { static const uint8_t g[7]={0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E}; memcpy(r,g,7); break; }
    case '6': { static const uint8_t g[7]={0x06,0x08,0x10,0x1E,0x11,0x11,0x0E}; memcpy(r,g,7); break; }
    case '7': { static const uint8_t g[7]={0x1F,0x01,0x02,0x04,0x08,0x08,0x08}; memcpy(r,g,7); break; }
    case '8': { static const uint8_t g[7]={0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}; memcpy(r,g,7); break; }
    case '9': { static const uint8_t g[7]={0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C}; memcpy(r,g,7); break; }
    case 'A': { static const uint8_t g[7]={0x0E,0x11,0x11,0x1F,0x11,0x11,0x11}; memcpy(r,g,7); break; }
    case 'B': { static const uint8_t g[7]={0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E}; memcpy(r,g,7); break; }
    case 'C': { static const uint8_t g[7]={0x0E,0x11,0x10,0x10,0x10,0x11,0x0E}; memcpy(r,g,7); break; }
    case 'D': { static const uint8_t g[7]={0x1C,0x12,0x11,0x11,0x11,0x12,0x1C}; memcpy(r,g,7); break; }
    case 'E': { static const uint8_t g[7]={0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F}; memcpy(r,g,7); break; }
    case 'F': { static const uint8_t g[7]={0x1F,0x10,0x10,0x1E,0x10,0x10,0x10}; memcpy(r,g,7); break; }
    case 'G': { static const uint8_t g[7]={0x0E,0x11,0x10,0x17,0x11,0x11,0x0F}; memcpy(r,g,7); break; }
    case 'H': { static const uint8_t g[7]={0x11,0x11,0x11,0x1F,0x11,0x11,0x11}; memcpy(r,g,7); break; }
    case 'I': { static const uint8_t g[7]={0x0E,0x04,0x04,0x04,0x04,0x04,0x0E}; memcpy(r,g,7); break; }
    case 'J': { static const uint8_t g[7]={0x07,0x02,0x02,0x02,0x12,0x12,0x0C}; memcpy(r,g,7); break; }
    case 'K': { static const uint8_t g[7]={0x11,0x12,0x14,0x18,0x14,0x12,0x11}; memcpy(r,g,7); break; }
    case 'L': { static const uint8_t g[7]={0x10,0x10,0x10,0x10,0x10,0x10,0x1F}; memcpy(r,g,7); break; }
    case 'M': { static const uint8_t g[7]={0x11,0x1B,0x15,0x15,0x11,0x11,0x11}; memcpy(r,g,7); break; }
    case 'N': { static const uint8_t g[7]={0x11,0x19,0x15,0x13,0x11,0x11,0x11}; memcpy(r,g,7); break; }
    case 'O': { static const uint8_t g[7]={0x0E,0x11,0x11,0x11,0x11,0x11,0x0E}; memcpy(r,g,7); break; }
    case 'P': { static const uint8_t g[7]={0x1E,0x11,0x11,0x1E,0x10,0x10,0x10}; memcpy(r,g,7); break; }
    case 'Q': { static const uint8_t g[7]={0x0E,0x11,0x11,0x11,0x15,0x12,0x0D}; memcpy(r,g,7); break; }
    case 'R': { static const uint8_t g[7]={0x1E,0x11,0x11,0x1E,0x14,0x12,0x11}; memcpy(r,g,7); break; }
    case 'S': { static const uint8_t g[7]={0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E}; memcpy(r,g,7); break; }
    case 'T': { static const uint8_t g[7]={0x1F,0x04,0x04,0x04,0x04,0x04,0x04}; memcpy(r,g,7); break; }
    case 'U': { static const uint8_t g[7]={0x11,0x11,0x11,0x11,0x11,0x11,0x0E}; memcpy(r,g,7); break; }
    case 'V': { static const uint8_t g[7]={0x11,0x11,0x11,0x11,0x11,0x0A,0x04}; memcpy(r,g,7); break; }
    case 'W': { static const uint8_t g[7]={0x11,0x11,0x11,0x15,0x15,0x1B,0x11}; memcpy(r,g,7); break; }
    case 'X': { static const uint8_t g[7]={0x11,0x11,0x0A,0x04,0x0A,0x11,0x11}; memcpy(r,g,7); break; }
    case 'Y': { static const uint8_t g[7]={0x11,0x11,0x0A,0x04,0x04,0x04,0x04}; memcpy(r,g,7); break; }
    case 'Z': { static const uint8_t g[7]={0x1F,0x01,0x02,0x04,0x08,0x10,0x1F}; memcpy(r,g,7); break; }
    case '%': { static const uint8_t g[7]={0x18,0x19,0x02,0x04,0x08,0x13,0x03}; memcpy(r,g,7); break; }
    case '.': { static const uint8_t g[7]={0x00,0x00,0x00,0x00,0x00,0x0C,0x0C}; memcpy(r,g,7); break; }
    case '-': { static const uint8_t g[7]={0x00,0x00,0x00,0x1F,0x00,0x00,0x00}; memcpy(r,g,7); break; }
    case ':': { static const uint8_t g[7]={0x00,0x0C,0x0C,0x00,0x0C,0x0C,0x00}; memcpy(r,g,7); break; }
    case '|': { static const uint8_t g[7]={0x04,0x04,0x04,0x04,0x04,0x04,0x04}; memcpy(r,g,7); break; }
    case '/': { static const uint8_t g[7]={0x01,0x02,0x02,0x04,0x08,0x08,0x10}; memcpy(r,g,7); break; }
    case '(': { static const uint8_t g[7]={0x02,0x04,0x08,0x08,0x08,0x04,0x02}; memcpy(r,g,7); break; }
    case ')': { static const uint8_t g[7]={0x08,0x04,0x02,0x02,0x02,0x04,0x08}; memcpy(r,g,7); break; }
    case '<': { static const uint8_t g[7]={0x02,0x04,0x08,0x10,0x08,0x04,0x02}; memcpy(r,g,7); break; }
    case '>': { static const uint8_t g[7]={0x08,0x04,0x02,0x01,0x02,0x04,0x08}; memcpy(r,g,7); break; }
    case '[': { static const uint8_t g[7]={0x0E,0x08,0x08,0x08,0x08,0x08,0x0E}; memcpy(r,g,7); break; }
    case ']': { static const uint8_t g[7]={0x0E,0x02,0x02,0x02,0x02,0x02,0x0E}; memcpy(r,g,7); break; }
    default: break;
    }
}

static void draw_text(uint32_t *canvas, int x0, int y0, const char *text, uint32_t fg)
{
    int cx = x0;
    for (const char *p = text; *p && cx + 5 < (int)CANVAS_W; p++) {
        uint8_t g[7];
        glyph_5x7(*p, g);
        for (int gy = 0; gy < 7; gy++) {
            int py = y0 + gy;
            if (py < 0 || py >= (int)CANVAS_H) continue;
            uint32_t *row = canvas + (uint32_t)py * CANVAS_W;
            for (int gx = 0; gx < 5; gx++) {
                if (g[gy] & (0x10u >> gx)) {
                    row[cx + gx] = fg;
                }
            }
        }
        cx += 6;
    }
}

static void draw_box(uint32_t *canvas, int x0, int y0, int w, int h, uint32_t fill, uint32_t border)
{
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    int x1 = x0 + w; if (x1 > (int)CANVAS_W) x1 = (int)CANVAS_W;
    int y1 = y0 + h; if (y1 > (int)CANVAS_H) y1 = (int)CANVAS_H;
    for (int y = y0; y < y1; y++) {
        uint32_t *row = canvas + (uint32_t)y * CANVAS_W;
        for (int x = x0; x < x1; x++) {
            int on_edge = (y == y0 || y == y1 - 1 || x == x0 || x == x1 - 1);
            row[x] = on_edge ? border : fill;
        }
    }
}

/* Draw compact bottom-left OSD pill onto cached 640x360 scratch (never overlaps Betaflight top OSD!) */
static void draw_osd_banner(uint32_t *canvas, const char *text)
{
    int len = (int)strlen(text);
    int pad_x = 8, pad_y = 4;
    int bw = len * 6 + pad_x * 2;
    int bh = 7 + pad_y * 2;
    int x0 = 10, y0 = (int)CANVAS_H - bh - 8;
    if (x0 + bw >= (int)CANVAS_W) bw = (int)CANVAS_W - x0 - 4;
    draw_box(canvas, x0, y0, bw, bh, 0xFF0D1117u, 0xFF262C36u);
    draw_text(canvas, x0 + pad_x, y0 + pad_y, text, 0xFFF0F6FCu);
}

static const char *k_band_full[5] = {
    "R (RACEBAND)", "F (FATSHARK)", "E (BOSCAM E)", "B (BOSCAM B)", "A (BOSCAM A)"
};
static const char *k_std_names[3] = { "AUTO", "NTSC", "PAL" };
static const char *k_ant_names[4] = { "AUTO", "ANT2", "ANT3", "DUAL" };
static const char *k_ant_cmds[4]  = { "set-antenna auto\n", "set-antenna ant2\n", "set-antenna ant3\n", "set-antenna dual\n" };

/* Centered DJI-styled Analog Quick Menu (11 rows — works with 5D Center + Back GPIO keys!) */
#define MENU_ROWS 11
static void draw_quick_menu(uint32_t *canvas, int cursor, int band_idx, int ch_idx,
                            int std_mode, int fast_bw, int ant_mode, int vsign_pos,
                            int aspect_16_9, int show_osd)
{
    int mw = 336, mh = 250;
    int mx = ((int)CANVAS_W - mw) / 2;
    int my = ((int)CANVAS_H - mh) / 2;
    draw_box(canvas, mx, my, mw, mh, 0xFF0D1117u, 0xFFF2C94Cu);
    draw_box(canvas, mx + 1, my + 1, mw - 2, 20, 0xFF161B22u, 0xFF262C36u);
    draw_text(canvas, mx + 12, my + 7, "ANALOG SETTINGS  (V10 COMB)", 0xFFF2C94Cu);

    char lines[MENU_ROWS][48];
    snprintf(lines[0],  sizeof lines[0],  "BAND        < %s >", k_band_full[band_idx]);
    snprintf(lines[1],  sizeof lines[1],  "CHANNEL     < CH %d (%u MHZ) >",
             ch_idx + 1, k_band_freqs[band_idx][ch_idx]);
    snprintf(lines[2],  sizeof lines[2],  "STANDARD    < %s >", k_std_names[std_mode]);
    snprintf(lines[3],  sizeof lines[3],  "VIDEO MODE  < %s >", fast_bw ? "FAST B/W (7.68M)" : "QUALITY COLOR");
    snprintf(lines[4],  sizeof lines[4],  "ANTENNA     < %s >", k_ant_names[ant_mode]);
    snprintf(lines[5],  sizeof lines[5],  "NTSC V-SIGN < %s >", vsign_pos ? "+1" : "-1 (SMPTE)");
    snprintf(lines[6],  sizeof lines[6],  "ASPECT      < %s >", aspect_16_9 ? "16:9 FULL" : "4:3 FPV");
    snprintf(lines[7],  sizeof lines[7],  "AUTO SCAN   [PRESS OK]");
    snprintf(lines[8],  sizeof lines[8],  "OSD BANNER  < %s >", show_osd ? "ON" : "OFF");
    snprintf(lines[9],  sizeof lines[9],  "EXIT TO O4  [PRESS OK]");
    snprintf(lines[10], sizeof lines[10], "CLOSE MENU  [PRESS OK]");

    for (int r = 0; r < MENU_ROWS; r++) {
        int ry = my + 27 + r * 18;
        if (r == cursor) {
            draw_box(canvas, mx + 8, ry - 2, mw - 16, 15, 0xFF1F2937u, 0xFFF2C94Cu);
            draw_text(canvas, mx + 14, ry + 2, ">", 0xFFF2C94Cu);
            draw_text(canvas, mx + 24, ry + 2, lines[r], 0xFFFFFFFFu);
        } else {
            draw_text(canvas, mx + 24, ry + 2, lines[r], 0xFF9CA3AFu);
        }
    }
    draw_text(canvas, mx + 12, my + mh - 13, "BACK:NEXT  OK:CHANGE/SELECT  HOLD BACK:EXIT", 0xFF6B7280u);
}

/* Downsample/resample arbitrary native SHM3 frame (640 x src_h, e.g. 480 NTSC / 576 PAL / 240 FIELD / 360 UI)
 * into our 640x360 cached work canvas + blend top 640x16 overlay, so upscale_3x always runs at 59+ FPS! */
static void resample_shm3_to_640x360(const uint32_t *src, uint32_t src_w, uint32_t src_h, uint32_t stride,
                                     const uint32_t *ovl, int aspect_16_9, uint32_t is_ui, uint32_t *dst)
{
    if (src_w == 0 || src_h == 0) return;
    if (stride < src_w) stride = src_w;
    if (is_ui || (src_w == CANVAS_W && src_h == CANVAS_H && stride == CANVAS_W)) {
        memcpy(dst, src, CANVAS_W * CANVAS_H * 4);
    } else if (aspect_16_9) {
        for (uint32_t y = 0; y < CANVAS_H; y++) {
            uint32_t sy = (y * src_h) / CANVAS_H;
            const uint32_t *srow = src + sy * stride;
            uint32_t *drow = dst + y * CANVAS_W;
            if (src_w == CANVAS_W) {
                memcpy(drow, srow, CANVAS_W * 4);
            } else {
                for (uint32_t x = 0; x < CANVAS_W; x++) {
                    drow[x] = srow[(x * src_w) / CANVAS_W];
                }
            }
        }
    } else {
        /* 4:3 centered (480x360 inside 640x360 with 80px black pillars) */
        for (uint32_t y = 0; y < CANVAS_H; y++) {
            uint32_t sy = (y * src_h) / CANVAS_H;
            const uint32_t *srow = src + sy * stride;
            uint32_t *drow = dst + y * CANVAS_W;
            memset(drow, 0, 80 * 4);
            for (uint32_t x = 0; x < 480; x++) {
                drow[80 + x] = srow[(x * src_w) / 480u];
            }
            memset(drow + 560, 0, 80 * 4);
        }
    }
    /* Composite daemon's 640x16 top overlay (only non-zero alpha pixels) */
    if (ovl) {
        for (uint32_t y = 0; y < SHM3_OVL_H; y++) {
            const uint32_t *orow = ovl + y * SHM3_OVL_W;
            uint32_t *drow = dst + y * CANVAS_W;
            for (uint32_t x = 0; x < SHM3_OVL_W; x++) {
                uint32_t p = orow[x];
                if (p >> 24) drow[x] = p;
            }
        }
    }
}

/* NEON 3x horizontal expansion: 640 ARGB32 pixels -> 1920 opaque ARGB32 pixels in L1 row_buf.
 * vst3q_u32 interleaves {v, v, v} to emit 12 output pixels (48 B) per single NEON store! */
static inline void expand_640_to_1920_neon(const uint32_t *srow, uint32_t *row_buf)
{
    const uint32x4_t alpha = vdupq_n_u32(0xFF000000u);
    for (uint32_t x = 0; x < CANVAS_W; x += 4) {
        uint32x4_t v = vorrq_u32(vld1q_u32(srow + x), alpha);
        uint32x4x3_t tri = { { v, v, v } };
        vst3q_u32(row_buf + x * 3, tri);
    }
}

/* Fast NEON 3x nearest upscale: 640x360 ARGB32 -> 1920x1080 ARGB32 (opaque alpha).
 * Uses a 7.5 KiB L1-cached row buffer so we NEVER read back from uncached ION memory! */
static void upscale_3x(const uint32_t *src, uint32_t *dst)
{
    uint32_t row_buf[DISP_W] __attribute__((aligned(64)));
    for (uint32_t y = 0; y < CANVAS_H; y++) {
        expand_640_to_1920_neon(src + y * CANVAS_W, row_buf);
        uint32_t *d0 = dst + (y * 3 + 0) * DISP_W;
        memcpy(d0,               row_buf, DISP_STRIDE);
        memcpy(d0 + DISP_W,      row_buf, DISP_STRIDE);
        memcpy(d0 + DISP_W * 2,  row_buf, DISP_STRIDE);
    }
}

/* Zero-copy 1-pass NEON scaler: scales native SHM3 (640 x src_h, e.g. 240/480/576) directly
 * into 1920x1080 ION DMA-BUF without touching work_canvas! Eliminates 1.8 MB/frame of RAM traffic.
 * Bottom-left OSD pill (last 24 canvas rows) is composited only into those 24 rows in L1 cache. */
static void upscale_shm3_direct_1pass_neon(const uint32_t *src, uint32_t src_h, uint32_t stride,
                                           const uint32_t *ovl, const char *osd_text, uint32_t *dst)
{
    uint32_t row_buf[DISP_W] __attribute__((aligned(64)));
    uint32_t tmp_row[CANVAS_W] __attribute__((aligned(64)));
    uint32_t osd_strip[CANVAS_W * 24] __attribute__((aligned(64)));
    const uint32_t osd_y0 = CANVAS_H - 24u;
    int has_osd = (osd_text != NULL && osd_text[0] != '\0');
    if (stride < CANVAS_W) stride = CANVAS_W;

    if (has_osd) {
        for (uint32_t ly = 0; ly < 24u; ly++) {
            uint32_t sy = ((osd_y0 + ly) * src_h) / CANVAS_H;
            memcpy(osd_strip + ly * CANVAS_W, src + sy * stride, CANVAS_W * 4);
        }
        /* Draw bottom-left OSD pill inside the 24-row strip (y offset = 24 - bh - 8 = 1) */
        int len = (int)strlen(osd_text);
        int bw = len * 6 + 16;
        if (10 + bw >= (int)CANVAS_W) bw = (int)CANVAS_W - 14;
        for (int yy = 1; yy < 16; yy++) {
            uint32_t *r = osd_strip + (uint32_t)yy * CANVAS_W;
            for (int xx = 10; xx < 10 + bw; xx++) {
                r[xx] = (yy == 1 || yy == 15 || xx == 10 || xx == 10 + bw - 1) ? 0xFF262C36u : 0xFF0D1117u;
            }
        }
        /* Render 5x7 text directly into osd_strip at (18, 5) */
        int tx = 18;
        for (const char *p = osd_text; *p && tx + 6 < (int)CANVAS_W; p++, tx += 6) {
            uint8_t g[7];
            glyph_5x7(*p, g);
            for (int gy = 0; gy < 7; gy++) {
                uint32_t *r = osd_strip + (uint32_t)(5 + gy) * CANVAS_W;
                for (int gx = 0; gx < 5; gx++) {
                    if (g[gy] & (1u << (4 - gx))) r[tx + gx] = 0xFFF0F6FCu;
                }
            }
        }
    }

    for (uint32_t y = 0; y < CANVAS_H; y++) {
        const uint32_t *srow;
        if (has_osd && y >= osd_y0) {
            srow = osd_strip + (y - osd_y0) * CANVAS_W;
        } else {
            uint32_t sy = (y * src_h) / CANVAS_H;
            srow = src + sy * stride;
            if (ovl && y < SHM3_OVL_H) {
                memcpy(tmp_row, srow, CANVAS_W * 4);
                const uint32_t *orow = ovl + y * SHM3_OVL_W;
                for (uint32_t x = 0; x < SHM3_OVL_W; x++) {
                    uint32_t p = orow[x];
                    if (p >> 24) tmp_row[x] = p;
                }
                srow = tmp_row;
            }
        }
        expand_640_to_1920_neon(srow, row_buf);
        uint32_t *d0 = dst + (y * 3 + 0) * DISP_W;
        memcpy(d0,               row_buf, DISP_STRIDE);
        memcpy(d0 + DISP_W,      row_buf, DISP_STRIDE);
        memcpy(d0 + DISP_W * 2,  row_buf, DISP_STRIDE);
    }
}

/* Draw SMPTE color bars + animated moving bar for --synth-test */
static void render_synth_frame(uint32_t *canvas, uint32_t frame)
{
    static const uint32_t bars[7] = {
        0xFFC0C0C0u, 0xFFC0C000u, 0xFF00C0C0u, 0xFF00C000u,
        0xFFC000C0u, 0xFFC00000u, 0xFF0000C0u
    };
    uint32_t sweep_x = (frame * 6) % CANVAS_W;
    for (uint32_t y = 0; y < CANVAS_H; y++) {
        uint32_t *row = canvas + y * CANVAS_W;
        for (uint32_t x = 0; x < CANVAS_W; x++) {
            uint32_t c = bars[(x * 7) / CANVAS_W];
            if (y >= 260 && y < 310) {
                int dist = (int)x - (int)sweep_x;
                if (dist < 0) dist = -dist;
                c = (dist < 18) ? 0xFFFFFFFFu : 0xFF101824u;
            } else if (y >= 310) {
                uint32_t g = (x * 255) / CANVAS_W;
                c = 0xFF000000u | (g << 16) | (g << 8) | g;
            }
            row[x] = c;
        }
    }
}

/* 5D Joystick / Back button control via /dev/input/event0..3 */
typedef struct {
    int fds[4];
    int band_idx;
    int ch_idx;
    int std_mode;     /* 0=AUTO, 1=NTSC, 2=PAL */
    int fast_bw;      /* 0=QUALITY COLOR, 1=FAST B/W */
    int ant_mode;     /* 0=AUTO, 1=ANT2, 2=ANT3, 3=DUAL */
    int vsign_pos;    /* 0=-1 (OpenGoggles SMPTE), 1=+1 */
    int aspect_16_9;  /* 0=4:3, 1=16:9 */
    int menu_open;
    int menu_cursor;
    int show_osd;
    uint64_t back_down_us;
    uint64_t last_back_tap_us;
    const char *cmd_path;
} input_ctl_t;

static void send_analog_cmd(const char *cmd_path, const char *line)
{
    int fd = open(cmd_path, O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd >= 0) {
        size_t n = strlen(line);
        (void)write(fd, line, n);
        close(fd);
    }
}

static void send_tune(const input_ctl_t *ic)
{
    char cmd[96];
    uint16_t f = k_band_freqs[ic->band_idx][ic->ch_idx];
    snprintf(cmd, sizeof cmd, "set-mode analog band %c ch %d freq %u\n",
             k_band_names[ic->band_idx], ic->ch_idx + 1, f);
    send_analog_cmd(ic->cmd_path, cmd);
    fprintf(stderr, "n3_analog_disp: 5D tune -> %c%d (%u MHz)\n",
            k_band_names[ic->band_idx], ic->ch_idx + 1, f);
}

static void input_init(input_ctl_t *ic, const char *cmd_path, int band_idx, int ch_idx, int show_osd)
{
    ic->band_idx = band_idx;
    ic->ch_idx = ch_idx;
    ic->std_mode = 0;     /* AUTO */
    ic->fast_bw = 0;      /* QUALITY COLOR */
    ic->ant_mode = 0;     /* AUTO */
    ic->vsign_pos = 0;    /* -1 (SMPTE) */
    ic->aspect_16_9 = 1;  /* 16:9 FULL */
    ic->menu_open = 0;
    ic->menu_cursor = 0;
    ic->show_osd = show_osd;
    ic->back_down_us = 0;
    ic->last_back_tap_us = 0;
    ic->cmd_path = cmd_path;
    for (int i = 0; i < 4; i++) {
        char path[32];
        snprintf(path, sizeof path, "/dev/input/event%d", i);
        ic->fds[i] = open(path, O_RDONLY | O_NONBLOCK);
    }
}

static void save_analog_conf(const input_ctl_t *ic)
{
    const char *tmp = ANALOG_CONF_PATH ".tmp";
    FILE *fp = fopen(tmp, "w");
    if (!fp) return;
    fprintf(fp,
            "band=%c\nch=%d\nstd=%d\nfast_bw=%d\nant=%d\nvsign=%d\naspect169=%d\nosd=%d\n",
            k_band_names[ic->band_idx], ic->ch_idx + 1, ic->std_mode,
            ic->fast_bw, ic->ant_mode, ic->vsign_pos, ic->aspect_16_9, ic->show_osd);
    fclose(fp);
    (void)rename(tmp, ANALOG_CONF_PATH);
}

static void load_and_apply_analog_conf(input_ctl_t *ic, int cli_band_set, int cli_ch_set)
{
    FILE *fp = fopen(ANALOG_CONF_PATH, "r");
    if (!fp) return;
    char line[64];
    while (fgets(line, sizeof line, fp)) {
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        const char *k = line;
        const char *v = eq + 1;
        if (strcmp(k, "band") == 0 && !cli_band_set) {
            char b = v[0];
            if (b >= 'a' && b <= 'z') b = (char)(b - 'a' + 'A');
            for (int i = 0; i < 5; i++) if (k_band_names[i] == b) { ic->band_idx = i; break; }
        } else if (strcmp(k, "ch") == 0 && !cli_ch_set) {
            int c = atoi(v);
            if (c >= 1 && c <= 8) ic->ch_idx = c - 1;
        } else if (strcmp(k, "std") == 0) {
            int x = atoi(v);
            if (x >= 0 && x <= 2) ic->std_mode = x;
        } else if (strcmp(k, "fast_bw") == 0) {
            ic->fast_bw = atoi(v) ? 1 : 0;
        } else if (strcmp(k, "ant") == 0) {
            int x = atoi(v);
            if (x >= 0 && x <= 3) ic->ant_mode = x;
        } else if (strcmp(k, "vsign") == 0) {
            ic->vsign_pos = atoi(v) ? 1 : 0;
        } else if (strcmp(k, "aspect169") == 0) {
            ic->aspect_16_9 = atoi(v) ? 1 : 0;
        } else if (strcmp(k, "osd") == 0) {
            ic->show_osd = atoi(v) ? 1 : 0;
        }
    }
    fclose(fp);
    /* Push saved decoder preferences straight to analog.cmd so Analog boots locked! */
    char cmd[192];
    snprintf(cmd, sizeof cmd,
             "set-standard %d\n%s%sset-ntsc-vflip %d\n%s",
             ic->std_mode,
             ic->fast_bw ? "set-vmode fast\n" : "set-vmode quality\n",
             k_ant_cmds[ic->ant_mode],
             ic->vsign_pos,
             ic->aspect_16_9 ? "set-aspect 16:9\n" : "set-aspect 4:3\n");
    send_analog_cmd(ic->cmd_path, cmd);
    fprintf(stderr, "n3_analog_disp: loaded %s (std=%d fast=%d ant=%s vsign=%d)\n",
            ANALOG_CONF_PATH, ic->std_mode, ic->fast_bw, k_ant_names[ic->ant_mode], ic->vsign_pos);
}

static void apply_menu_change(input_ctl_t *ic, int delta)
{
    char cmd[64];
    if (ic->menu_cursor == 0) {
        ic->band_idx = (ic->band_idx + 5 + delta) % 5;
        send_tune(ic);
    } else if (ic->menu_cursor == 1) {
        ic->ch_idx = (ic->ch_idx + 8 + delta) % 8;
        send_tune(ic);
    } else if (ic->menu_cursor == 2) {
        ic->std_mode = (ic->std_mode + 3 + delta) % 3;
        snprintf(cmd, sizeof cmd, "set-standard %d\n", ic->std_mode);
        send_analog_cmd(ic->cmd_path, cmd);
    } else if (ic->menu_cursor == 3) {
        ic->fast_bw = !ic->fast_bw;
        send_analog_cmd(ic->cmd_path, ic->fast_bw ? "set-vmode fast\n" : "set-vmode quality\n");
    } else if (ic->menu_cursor == 4) {
        ic->ant_mode = (ic->ant_mode + 4 + delta) % 4;
        send_analog_cmd(ic->cmd_path, k_ant_cmds[ic->ant_mode]);
    } else if (ic->menu_cursor == 5) {
        ic->vsign_pos = !ic->vsign_pos;
        snprintf(cmd, sizeof cmd, "set-ntsc-vflip %d\n", ic->vsign_pos);
        send_analog_cmd(ic->cmd_path, cmd);
    } else if (ic->menu_cursor == 6) {
        ic->aspect_16_9 = !ic->aspect_16_9;
        send_analog_cmd(ic->cmd_path, ic->aspect_16_9 ? "set-aspect 16:9\n" : "set-aspect 4:3\n");
    } else if (ic->menu_cursor == 8) {
        ic->show_osd = !ic->show_osd;
    }
    save_analog_conf(ic);
}

static void input_poll(input_ctl_t *ic)
{
    struct input_event ev;
    uint64_t now = now_us();
    if (ic->back_down_us > 0 && (now - ic->back_down_us) >= 1200000ULL) {
        fprintf(stderr, "n3_analog_disp: Back held >=1.2s -> exiting Analog to O4\n");
        g_stop = 1;
        return;
    }
    for (int i = 0; i < 4; i++) {
        if (ic->fds[i] < 0) continue;
        while (read(ic->fds[i], &ev, sizeof ev) == (ssize_t)sizeof ev) {
            if (ev.type != EV_KEY) continue;
            if (ev.code == KEY_BACK || ev.code == KEY_ESC) {
                if (ev.value == 1) {
                    ic->back_down_us = now;
                    if (ic->menu_open) {
                        /* Short tap Back moves to the next menu row (works with N3's 2 hardware GPIO keys!) */
                        ic->menu_cursor = (ic->menu_cursor + 1) % MENU_ROWS;
                        continue;
                    }
                    if (ic->last_back_tap_us > 0 && (now - ic->last_back_tap_us) < 450000ULL) {
                        fprintf(stderr, "n3_analog_disp: Back double-tap -> exiting Analog to O4\n");
                        g_stop = 1;
                        return;
                    }
                    ic->last_back_tap_us = now;
                } else if (ev.value == 0) {
                    ic->back_down_us = 0;
                }
                continue;
            }
            if (ev.value != 1) continue; /* key press only */

            if (ic->menu_open) {
                if (ev.code == KEY_UP) {
                    ic->menu_cursor = (ic->menu_cursor + MENU_ROWS - 1) % MENU_ROWS;
                } else if (ev.code == KEY_DOWN) {
                    ic->menu_cursor = (ic->menu_cursor + 1) % MENU_ROWS;
                } else if (ev.code == KEY_LEFT || ev.code == KEY_RIGHT) {
                    apply_menu_change(ic, (ev.code == KEY_RIGHT) ? 1 : -1);
                } else if (ev.code == KEY_ENTER || ev.code == KEY_OK) {
                    if (ic->menu_cursor <= 6 || ic->menu_cursor == 8) {
                        apply_menu_change(ic, 1);
                    } else if (ic->menu_cursor == 7) {
                        send_analog_cmd(ic->cmd_path, "search common\n");
                        ic->menu_open = 0;
                    } else if (ic->menu_cursor == 9) {
                        fprintf(stderr, "n3_analog_disp: menu Exit to O4 selected\n");
                        g_stop = 1;
                        return;
                    } else {
                        ic->menu_open = 0;
                    }
                }
                continue;
            }

            /* Direct quick-controls when menu is closed */
            if (ev.code == KEY_ENTER || ev.code == KEY_OK) {
                ic->menu_open = 1;
            } else if (ev.code == KEY_RIGHT) {
                ic->ch_idx = (ic->ch_idx + 1) % 8;
                send_tune(ic);
            } else if (ev.code == KEY_LEFT) {
                ic->ch_idx = (ic->ch_idx + 7) % 8;
                send_tune(ic);
            } else if (ev.code == KEY_UP) {
                ic->band_idx = (ic->band_idx + 1) % 5;
                send_tune(ic);
            } else if (ev.code == KEY_DOWN) {
                ic->band_idx = (ic->band_idx + 4) % 5;
                send_tune(ic);
            }
        }
    }
}

int main(int argc, char **argv)
{
    const char *shm_path = DEFAULT_SHM_PATH;
    const char *cmd_path = DEFAULT_CMD_PATH;
    int synth_test = 0;
    int duration_sec = 0;
    int no_osd = 0;
    int init_band = 0; /* R */
    int init_ch = 4;   /* ch 5 (0-based) */
    int cli_band_set = 0;
    int cli_ch_set = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--shm") == 0 && i + 1 < argc) {
            shm_path = argv[++i];
        } else if (strcmp(argv[i], "--cmd") == 0 && i + 1 < argc) {
            cmd_path = argv[++i];
        } else if (strcmp(argv[i], "--band") == 0 && i + 1 < argc) {
            char b = argv[++i][0];
            if (b >= 'a' && b <= 'z') b = (char)(b - 'a' + 'A');
            for (int k = 0; k < 5; k++) {
                if (k_band_names[k] == b) { init_band = k; cli_band_set = 1; break; }
            }
        } else if (strcmp(argv[i], "--ch") == 0 && i + 1 < argc) {
            int c = atoi(argv[++i]);
            if (c >= 1 && c <= 8) { init_ch = c - 1; cli_ch_set = 1; }
        } else if (strcmp(argv[i], "--synth-test") == 0) {
            synth_test = 1;
        } else if (strcmp(argv[i], "--no-osd") == 0) {
            no_osd = 1;
        } else if (strcmp(argv[i], "--duration") == 0 && i + 1 < argc) {
            duration_sec = atoi(argv[++i]);
        }
    }

    /* Pin display thread to Core 3 (isolated from USB Core 0 & CVBS decode Cores 1-2) + SCHED_FIFO prio 20 */
    {
        cpu_set_t cpuset;
        CPU_ZERO(&cpuset);
        CPU_SET(3, &cpuset);
        int aff_rc = sched_setaffinity(0, sizeof cpuset, &cpuset);
        struct sched_param sp = { .sched_priority = 20 };
        int rt_rc = sched_setscheduler(0, SCHED_FIFO, &sp);
        fprintf(stderr, "n3_analog_disp: RT pin core=3 (aff=%d fifo20=%d)\n", aff_rc, rt_rc);
    }

    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);

    void *h_hal = dlopen("libduml_hal.so", RTLD_NOW | RTLD_GLOBAL);
    if (!h_hal) {
        fprintf(stderr, "dlopen libduml_hal.so failed: %s\n", dlerror());
        return 1;
    }

    fn_hal_init_t     hal_init     = (fn_hal_init_t)must_sym(h_hal, "duss_hal_initialize");
    fn_dev_open_t     dev_open     = (fn_dev_open_t)must_sym(h_hal, "duss_hal_device_open");
    fn_dev_start_t    dev_start    = (fn_dev_start_t)must_sym(h_hal, "duss_hal_device_start");
    fn_mem_alloc_t    mem_alloc    = (fn_mem_alloc_t)must_sym(h_hal, "duss_hal_mem_alloc");
    fn_mem_map_t      mem_map      = (fn_mem_map_t)must_sym(h_hal, "duss_hal_mem_map");
    fn_disp_open_t    disp_open    = (fn_disp_open_t)must_sym(h_hal, "duss_hal_display_open");
    fn_disp_acquire_t disp_acquire = (fn_disp_acquire_t)must_sym(h_hal, "duss_hal_display_aquire_plane");
    fn_disp_blend_t   disp_blend   = (fn_disp_blend_t)must_sym(h_hal, "duss_hal_display_plane_blending_set");
    fn_disp_push_t    disp_push    = (fn_disp_push_t)must_sym(h_hal, "duss_hal_display_push_frame");
    void *attach_ion  = must_sym(h_hal, "duss_hal_attach_ion_mem");
    void *detach_ion  = must_sym(h_hal, "duss_hal_detach_ion_mem");
    void *attach_disp = must_sym(h_hal, "duss_hal_attach_disp");
    void *detach_disp = must_sym(h_hal, "duss_hal_detach_disp");
    if (!hal_init || !dev_open || !dev_start || !mem_alloc || !mem_map ||
        !disp_open || !disp_acquire || !disp_blend || !disp_push) {
        return 1;
    }

    static duss_hal_dev_desc_t devs[3];
    devs[0] = (duss_hal_dev_desc_t){ "/dev/ion0", attach_ion, detach_ion, NULL };
    devs[1] = (duss_hal_dev_desc_t){ "/dev/dji_display", attach_disp, detach_disp, NULL };
    devs[2] = (duss_hal_dev_desc_t){ NULL, NULL, NULL, NULL };

    int rc = hal_init(devs);
    if (rc != 0) { fprintf(stderr, "hal_init ret=%d\n", rc); return 1; }

    uint32_t zero = 0;
    void *ion = NULL, *disp_dev = NULL, *disp_inst = NULL;
    if (dev_open("/dev/ion0", &zero, &ion) != 0 || dev_start(ion, &zero) != 0) {
        fprintf(stderr, "ion open/start failed\n");
        return 1;
    }
    if (dev_open("/dev/dji_display", &zero, &disp_dev) != 0 || disp_open(disp_dev, &disp_inst, 0) != 0) {
        fprintf(stderr, "disp open failed\n");
        return 1;
    }

    int8_t plane = PLANE_GFX0;
    rc = disp_acquire(disp_inst, ACQUIRE_MODE_DISP, &plane);
    if (rc != 0) { fprintf(stderr, "disp_acquire plane 5 ret=%d\n", rc); return 1; }

    duss_disp_blend_t bl;
    memset(&bl, 0, sizeof bl);
    bl.enable = 1;
    bl.glb_alpha_en = 1;
    bl.glb_alpha_val = 255;
    bl.order = 0;
    rc = disp_blend(disp_inst, plane, &bl);
    if (rc != 0) { fprintf(stderr, "disp_blend ret=%d\n", rc); return 1; }

    void *ion_mem[2] = {0};
    void *ion_va[2]  = {0};
    void *desc[2]    = {0};
    size_t buf_bytes = (size_t)DISP_STRIDE * DISP_H + 4096u;
    for (int i = 0; i < 2; i++) {
        if (mem_alloc(ion, &ion_mem[i], buf_bytes, 0x80, 0, 0) != 0 ||
            mem_map(ion_mem[i], &ion_va[i]) != 0) {
            fprintf(stderr, "ION alloc/map [%d] failed\n", i);
            return 1;
        }
        desc[i] = calloc(1, FRM_DESC_SZ);
        if (!desc[i]) {
            fprintf(stderr, "calloc(FRM_DESC_SZ) [%d] failed\n", i);
            return 1;
        }
        PUT_PTR(desc[i], 0x20, ion_mem[i]);
        PUT_U32(desc[i], 0x28, DUSS_FMT_ARGB8888);
        PUT_U32(desc[i], 0x38, DISP_W);
        PUT_U32(desc[i], 0x3c, DISP_H);
        PUT_U32(desc[i], 0x40, DISP_STRIDE);
        PUT_U32(desc[i], 0x4c, DISP_H);
        PUT_U32(desc[i], 0x50, (uint32_t)(DISP_STRIDE * DISP_H));
        PUT_U32(desc[i], 0xb0, 1);
    }

    fprintf(stderr, "n3_analog_disp: plane=%d 1920x1080 ARGB ready (mode=%s)\n",
            plane, synth_test ? "synth-test" : shm_path);

    input_ctl_t ic;
    input_init(&ic, cmd_path, init_band, init_ch, !no_osd);
    if (!synth_test) {
        load_and_apply_analog_conf(&ic, cli_band_set, cli_ch_set);
    }

    uint32_t *work_canvas = malloc(CANVAS_W * CANVAS_H * 4);
    if (!work_canvas) {
        fprintf(stderr, "malloc(work_canvas) failed\n");
        return 1;
    }
    uint64_t t_start = now_us();
    uint64_t t_report = t_start;
    uint32_t frames = 0;
    double cur_fps = 0.0;
    int slot = 0;

    if (synth_test) {
        while (!g_stop) {
            input_poll(&ic);
            render_synth_frame(work_canvas, frames);
            if (!no_osd) {
                char osd[96];
                snprintf(osd, sizeof osd, "N3 ANALOG SYNTH TEST | %.1f FPS | HOLD BACK TO EXIT", cur_fps);
                draw_osd_banner(work_canvas, osd);
            }
            upscale_3x(work_canvas, (uint32_t *)ion_va[slot]);
            disp_push(disp_inst, plane, desc[slot]);
            slot ^= 1;
            frames++;
            uint64_t now = now_us();
            if (duration_sec > 0 && (now - t_start) >= (uint64_t)duration_sec * 1000000ULL) break;
            if (now - t_report >= 1000000ULL) {
                cur_fps = (double)frames * 1e6 / (double)(now - t_start);
                fprintf(stderr, "synth: frames=%u fps=%.1f\n", frames, cur_fps);
                t_report = now;
            }
            usleep(14000);
        }
        free(work_canvas);
        _exit(0);
    }

    /* Live SHM mode */
    int fd = -1;
    while (!g_stop && fd < 0) {
        input_poll(&ic);
        fd = open(shm_path, O_RDONLY);
        if (fd < 0) {
            if (duration_sec > 0 && (now_us() - t_start) >= (uint64_t)duration_sec * 1000000ULL) {
                fprintf(stderr, "n3_analog_disp: timed out waiting for %s\n", shm_path);
                _exit(0);
            }
            usleep(50000);
        }
    }
    if (fd < 0) _exit(0);

    struct stat st;
    while (!g_stop) {
        input_poll(&ic);
        if (fstat(fd, &st) == 0 && (size_t)st.st_size >= sizeof(sdr_shm3_t)) break;
        if (duration_sec > 0 && (now_us() - t_start) >= (uint64_t)duration_sec * 1000000ULL) {
            fprintf(stderr, "n3_analog_disp: timed out waiting for SHM3 size\n");
            _exit(0);
        }
        usleep(50000);
    }
    sdr_shm3_t *shm = mmap(NULL, sizeof(sdr_shm3_t), PROT_READ, MAP_SHARED, fd, 0);
    if (shm == MAP_FAILED) {
        fprintf(stderr, "mmap %s failed: %s\n", shm_path, strerror(errno));
        _exit(1);
    }
    fprintf(stderr, "n3_analog_disp: mapped SHM3 %s (magic=0x%08x commit=%u)\n",
            shm_path, shm->magic, shm->commit_seq);

    uint32_t last_commit = 0;
    uint32_t last_report_frames = 0;
    while (!g_stop) {
        input_poll(&ic);
        uint32_t cur_commit = __atomic_load_n(&shm->commit_seq, __ATOMIC_ACQUIRE);
        if (cur_commit == last_commit) {
            uint32_t cur_pub = __atomic_load_n(&shm->pub_seq, __ATOMIC_ACQUIRE);
            struct timespec ts = { 0, 40000000 }; /* 40 ms */
            syscall(SYS_futex, (uint32_t *)&shm->pub_seq, FUTEX_WAIT, cur_pub, &ts, NULL, 0);
            uint64_t now = now_us();
            if (duration_sec > 0 && (now - t_start) >= (uint64_t)duration_sec * 1000000ULL) break;
            continue;
        }
        last_commit = cur_commit;
        if (shm->magic != SDR_SHM3_MAGIC) continue;
        uint32_t sidx = __atomic_load_n(&shm->active_slot, __ATOMIC_ACQUIRE) % SHM3_NSLOTS;
        const sdr_shm3_slot_t *sl = &shm->slot[sidx];
        uint32_t sw = sl->w, sh = sl->h, sstride = sl->stride, sfmt = sl->fmt;
        if (sw == 0 || sh == 0 || sw > SHM3_MAX_W || sh > SHM3_MAX_H) continue;
        if (sstride < sw || sstride > SHM3_MAX_W) continue;
        if ((uint64_t)sh * (uint64_t)sstride > (uint64_t)SHM3_MAX_W * (uint64_t)SHM3_MAX_H) continue;

        char osd[96];
        osd[0] = '\0';
        if (ic.show_osd) {
            snprintf(osd, sizeof osd, "N3 %c%d %uMHZ | RSSI %dDB | %.1f FPS | %s %s | OK:MENU",
                     k_band_names[ic.band_idx], ic.ch_idx + 1,
                     shm->freq_mhz, shm->signal_db, cur_fps,
                     ic.fast_bw ? "BW" : "CLR", k_ant_names[ic.ant_mode]);
        }

        if (!ic.menu_open && !(sfmt & SHM3_FMT_UI) && sw == CANVAS_W && ic.aspect_16_9) {
            /* Fast 1-pass NEON path: SHM3 -> ION directly (zero work_canvas round-trip!) */
            upscale_shm3_direct_1pass_neon(shm->pixels[sidx], sh, sstride, shm->ovl,
                                           ic.show_osd ? osd : NULL, (uint32_t *)ion_va[slot]);
        } else {
            resample_shm3_to_640x360(shm->pixels[sidx], sw, sh, sstride, shm->ovl,
                                     ic.aspect_16_9, (sfmt & SHM3_FMT_UI), work_canvas);
            if (ic.show_osd) {
                draw_osd_banner(work_canvas, osd);
            }
            if (ic.menu_open) {
                draw_quick_menu(work_canvas, ic.menu_cursor, ic.band_idx, ic.ch_idx,
                                ic.std_mode, ic.fast_bw, ic.ant_mode, ic.vsign_pos,
                                ic.aspect_16_9, ic.show_osd);
            }
            upscale_3x(work_canvas, (uint32_t *)ion_va[slot]);
        }
        disp_push(disp_inst, plane, desc[slot]);
        slot ^= 1;
        frames++;

        uint64_t now = now_us();
        if (duration_sec > 0 && (now - t_start) >= (uint64_t)duration_sec * 1000000ULL) break;
        if (now - t_report >= 2000000ULL) {
            cur_fps = (double)(frames - last_report_frames) * 1e6 / (double)(now - t_report);
            last_report_frames = frames;
            fprintf(stderr, "shm3: frames=%u fps=%.1f %ux%u freq=%uMHz rssi=%ddB hsync=%u%% mode=%u\n",
                    frames, cur_fps, sw, sh, shm->freq_mhz, shm->signal_db, shm->hsync_score, shm->mode);
            t_report = now;
        }
    }

    fprintf(stderr, "n3_analog_disp: exiting cleanly after %u frames\n", frames);
    free(work_canvas);
    _exit(0);
}
