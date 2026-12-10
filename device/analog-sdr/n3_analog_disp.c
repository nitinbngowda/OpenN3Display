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
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <linux/input.h>
#include <poll.h>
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
#define SDR_SHM_MAGIC     0x53484d32u   /* "2MHS" */
#define PLANE_GFX0        5
#define ACQUIRE_MODE_DISP 1
#define DUSS_FMT_ARGB8888 20015u
#define FRM_DESC_SZ       0xc0u

#define DEFAULT_SHM_PATH  "/data/local/tmp/odji/sdr-shm.bin"
#define DEFAULT_CMD_PATH  "/data/local/tmp/odji/analog.cmd"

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

struct sdr_shm_buf {
    uint32_t magic;
    uint32_t w;
    uint32_t h;
    volatile uint32_t seq;
    volatile uint32_t active_idx;
    uint32_t mode;
    uint32_t freq_mhz;
    int32_t  signal_db;
    uint32_t ant_sel;
    uint32_t hsync_score;
    uint64_t frame_ts_us;
    uint32_t dirty_y0;
    uint32_t dirty_y1;
    uint32_t flags;
    uint32_t reserved3;
    uint32_t pixels[2][CANVAS_W * CANVAS_H];
};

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
    case 'K': { static const uint8_t g[7]={0x11,0x12,0x14,0x18,0x14,0x12,0x11}; memcpy(r,g,7); break; }
    case 'L': { static const uint8_t g[7]={0x10,0x10,0x10,0x10,0x10,0x10,0x1F}; memcpy(r,g,7); break; }
    case 'M': { static const uint8_t g[7]={0x11,0x1B,0x15,0x15,0x11,0x11,0x11}; memcpy(r,g,7); break; }
    case 'N': { static const uint8_t g[7]={0x11,0x19,0x15,0x13,0x11,0x11,0x11}; memcpy(r,g,7); break; }
    case 'O': { static const uint8_t g[7]={0x0E,0x11,0x11,0x11,0x11,0x11,0x0E}; memcpy(r,g,7); break; }
    case 'P': { static const uint8_t g[7]={0x1E,0x11,0x11,0x1E,0x10,0x10,0x10}; memcpy(r,g,7); break; }
    case 'R': { static const uint8_t g[7]={0x1E,0x11,0x11,0x1E,0x14,0x12,0x11}; memcpy(r,g,7); break; }
    case 'S': { static const uint8_t g[7]={0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E}; memcpy(r,g,7); break; }
    case 'T': { static const uint8_t g[7]={0x1F,0x04,0x04,0x04,0x04,0x04,0x04}; memcpy(r,g,7); break; }
    case 'U': { static const uint8_t g[7]={0x11,0x11,0x11,0x11,0x11,0x11,0x0E}; memcpy(r,g,7); break; }
    case 'V': { static const uint8_t g[7]={0x11,0x11,0x11,0x11,0x11,0x0A,0x04}; memcpy(r,g,7); break; }
    case 'Z': { static const uint8_t g[7]={0x1F,0x01,0x02,0x04,0x08,0x10,0x1F}; memcpy(r,g,7); break; }
    case '%': { static const uint8_t g[7]={0x18,0x19,0x02,0x04,0x08,0x13,0x03}; memcpy(r,g,7); break; }
    case '.': { static const uint8_t g[7]={0x00,0x00,0x00,0x00,0x00,0x0C,0x0C}; memcpy(r,g,7); break; }
    case '-': { static const uint8_t g[7]={0x00,0x00,0x00,0x1F,0x00,0x00,0x00}; memcpy(r,g,7); break; }
    case ':': { static const uint8_t g[7]={0x00,0x0C,0x0C,0x00,0x0C,0x0C,0x00}; memcpy(r,g,7); break; }
    case '|': { static const uint8_t g[7]={0x04,0x04,0x04,0x04,0x04,0x04,0x04}; memcpy(r,g,7); break; }
    default: break;
    }
}

/* Draw compact top OSD pill onto cached 640x360 scratch before 3x upscale (zero ION reads!) */
static void draw_osd_banner(uint32_t *canvas, const char *text)
{
    int len = (int)strlen(text);
    int pad_x = 10, pad_y = 6;
    int bw = len * 6 + pad_x * 2;
    int bh = 7 + pad_y * 2;
    int x0 = 12, y0 = 10;
    if (x0 + bw >= (int)CANVAS_W) bw = (int)CANVAS_W - x0 - 4;

    for (int y = y0; y < y0 + bh; y++) {
        uint32_t *row = canvas + (uint32_t)y * CANVAS_W;
        for (int x = x0; x < x0 + bw; x++) {
            uint32_t c = (y == y0 || y == y0 + bh - 1 || x == x0 || x == x0 + bw - 1)
                             ? 0xFF262C36u
                             : 0xFF0D1117u;
            row[x] = c;
        }
    }
    int cx = x0 + pad_x;
    for (int i = 0; i < len && cx + 5 < x0 + bw; i++) {
        uint8_t g[7];
        glyph_5x7(text[i], g);
        for (int gy = 0; gy < 7; gy++) {
            uint32_t *row = canvas + (uint32_t)(y0 + pad_y + gy) * CANVAS_W;
            for (int gx = 0; gx < 5; gx++) {
                if (g[gy] & (0x10u >> gx)) {
                    row[cx + gx] = 0xFFF0F6FCu;
                }
            }
        }
        cx += 6;
    }
}

/* Fast 3x nearest upscale: 640x360 ARGB32 -> 1920x1080 ARGB32 (opaque alpha).
 * Uses a 7.5 KiB L1-cached row buffer so we NEVER read back from uncached ION memory! */
static void upscale_3x(const uint32_t *src, uint32_t *dst)
{
    uint32_t row_buf[DISP_W];
    for (uint32_t y = 0; y < CANVAS_H; y++) {
        const uint32_t *srow = src + y * CANVAS_W;
        for (uint32_t x = 0; x < CANVAS_W; x++) {
            uint32_t p = srow[x] | 0xFF000000u;
            uint32_t dx = x * 3;
            row_buf[dx] = p; row_buf[dx + 1] = p; row_buf[dx + 2] = p;
        }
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

static void input_init(input_ctl_t *ic, const char *cmd_path, int band_idx, int ch_idx)
{
    ic->band_idx = band_idx;
    ic->ch_idx = ch_idx;
    ic->back_down_us = 0;
    ic->last_back_tap_us = 0;
    ic->cmd_path = cmd_path;
    for (int i = 0; i < 4; i++) {
        char path[32];
        snprintf(path, sizeof path, "/dev/input/event%d", i);
        ic->fds[i] = open(path, O_RDONLY | O_NONBLOCK);
    }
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
                    if (ic->last_back_tap_us > 0 && (now - ic->last_back_tap_us) < 450000ULL) {
                        fprintf(stderr, "n3_analog_disp: Back double-tap -> exiting Analog to O4\n");
                        g_stop = 1;
                        return;
                    }
                    ic->back_down_us = now;
                    ic->last_back_tap_us = now;
                } else if (ev.value == 0) {
                    ic->back_down_us = 0;
                }
                continue;
            }
            if (ev.value != 1) continue; /* key press only */
            int tuned = 0;
            if (ev.code == KEY_RIGHT) {
                ic->ch_idx = (ic->ch_idx + 1) % 8;
                tuned = 1;
            } else if (ev.code == KEY_LEFT) {
                ic->ch_idx = (ic->ch_idx + 7) % 8;
                tuned = 1;
            } else if (ev.code == KEY_UP) {
                ic->band_idx = (ic->band_idx + 1) % 5;
                tuned = 1;
            } else if (ev.code == KEY_DOWN) {
                ic->band_idx = (ic->band_idx + 4) % 5;
                tuned = 1;
            } else if (ev.code == KEY_ENTER || ev.code == KEY_OK) {
                send_analog_cmd(ic->cmd_path, "search common\n");
                fprintf(stderr, "n3_analog_disp: 5D center -> search common\n");
            }
            if (tuned) {
                char cmd[96];
                uint16_t f = k_band_freqs[ic->band_idx][ic->ch_idx];
                snprintf(cmd, sizeof cmd, "set-mode analog band %c ch %d freq %u\n",
                         k_band_names[ic->band_idx], ic->ch_idx + 1, f);
                send_analog_cmd(ic->cmd_path, cmd);
                fprintf(stderr, "n3_analog_disp: 5D tune -> %c%d (%u MHz)\n",
                        k_band_names[ic->band_idx], ic->ch_idx + 1, f);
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

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--shm") == 0 && i + 1 < argc) {
            shm_path = argv[++i];
        } else if (strcmp(argv[i], "--cmd") == 0 && i + 1 < argc) {
            cmd_path = argv[++i];
        } else if (strcmp(argv[i], "--band") == 0 && i + 1 < argc) {
            char b = argv[++i][0];
            if (b >= 'a' && b <= 'z') b = (char)(b - 'a' + 'A');
            for (int k = 0; k < 5; k++) {
                if (k_band_names[k] == b) { init_band = k; break; }
            }
        } else if (strcmp(argv[i], "--ch") == 0 && i + 1 < argc) {
            int c = atoi(argv[++i]);
            if (c >= 1 && c <= 8) init_ch = c - 1;
        } else if (strcmp(argv[i], "--synth-test") == 0) {
            synth_test = 1;
        } else if (strcmp(argv[i], "--no-osd") == 0) {
            no_osd = 1;
        } else if (strcmp(argv[i], "--duration") == 0 && i + 1 < argc) {
            duration_sec = atoi(argv[++i]);
        }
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
    input_init(&ic, cmd_path, init_band, init_ch);

    uint32_t *work_canvas = malloc(CANVAS_W * CANVAS_H * 4);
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
        if (fstat(fd, &st) == 0 && (size_t)st.st_size >= sizeof(struct sdr_shm_buf)) break;
        if (duration_sec > 0 && (now_us() - t_start) >= (uint64_t)duration_sec * 1000000ULL) {
            fprintf(stderr, "n3_analog_disp: timed out waiting for SHM size\n");
            _exit(0);
        }
        usleep(50000);
    }
    struct sdr_shm_buf *shm = mmap(NULL, sizeof(struct sdr_shm_buf), PROT_READ, MAP_SHARED, fd, 0);
    if (shm == MAP_FAILED) {
        fprintf(stderr, "mmap %s failed: %s\n", shm_path, strerror(errno));
        _exit(1);
    }
    fprintf(stderr, "n3_analog_disp: mapped %s (magic=0x%08x seq=%u)\n", shm_path, shm->magic, shm->seq);

    uint32_t last_seq = 0;
    while (!g_stop) {
        input_poll(&ic);
        uint32_t cur_seq = __atomic_load_n(&shm->seq, __ATOMIC_ACQUIRE);
        if (cur_seq == last_seq) {
            struct timespec ts = { 0, 40000000 }; /* 40 ms */
            syscall(SYS_futex, (uint32_t *)&shm->seq, FUTEX_WAIT, cur_seq, &ts, NULL, 0);
            uint64_t now = now_us();
            if (duration_sec > 0 && (now - t_start) >= (uint64_t)duration_sec * 1000000ULL) break;
            continue;
        }
        last_seq = cur_seq;
        if (shm->magic != SDR_SHM_MAGIC) continue;
        uint32_t idx = __atomic_load_n(&shm->active_idx, __ATOMIC_ACQUIRE) & 1u;
        if (!no_osd) {
            memcpy(work_canvas, shm->pixels[idx], CANVAS_W * CANVAS_H * 4);
            char osd[96];
            snprintf(osd, sizeof osd, "N3 ANALOG %c%d %uMHZ | RSSI %dDB | %.1f FPS",
                     k_band_names[ic.band_idx], ic.ch_idx + 1,
                     shm->freq_mhz, shm->signal_db, cur_fps);
            draw_osd_banner(work_canvas, osd);
            upscale_3x(work_canvas, (uint32_t *)ion_va[slot]);
        } else {
            upscale_3x(shm->pixels[idx], (uint32_t *)ion_va[slot]);
        }
        disp_push(disp_inst, plane, desc[slot]);
        slot ^= 1;
        frames++;

        uint64_t now = now_us();
        if (duration_sec > 0 && (now - t_start) >= (uint64_t)duration_sec * 1000000ULL) break;
        if (now - t_report >= 2000000ULL) {
            cur_fps = (double)frames * 1e6 / (double)(now - t_start);
            fprintf(stderr, "shm: frames=%u fps=%.1f freq=%uMHz rssi=%ddB hsync=%u%% mode=%u\n",
                    frames, cur_fps, shm->freq_mhz, shm->signal_db, shm->hsync_score, shm->mode);
            t_report = now;
        }
    }

    fprintf(stderr, "n3_analog_disp: exiting cleanly after %u frames\n", frames);
    free(work_canvas);
    _exit(0);
}
