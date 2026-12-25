/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * n3_analog_disp.c ? zero-/vendor-write VIDEO0 NV12 renderer + 5D controls.
 * Scale native ARGB SHM3 directly into 1080p ION, including OSD and menu.
 *
 * License: GPL-3.0-or-later, see LICENSE; linking permission in THIRD_PARTY_NOTICES.md 1.1.
 */
#define _GNU_SOURCE
#include <arm_neon.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <linux/input.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define DISP_W            1920
#define DISP_H            1080
#define DISP_STRIDE       ((DISP_W + 255) & ~255)
#define CANVAS_W          640u
#define CANVAS_H          360u
#define SDR_SHM3_MAGIC    0x53484d33u   /* "3MHS" (AnalG3N v10 SHM v3) */
#define SHM3_MAX_W        640u
#define SHM3_MAX_H        576u
#define SHM3_NSLOTS       3u
#define SHM3_OVL_W        640u
#define SHM3_OVL_H        16u
#define SHM3_FMT_UI       8u
#define SHM3_FMT_YUV     16u
#define SHM3_FLAG_TAIL   (1u << 21) /* the last strip's rows come while it is drawn (sdr/sdr_shm3.h) */
#define SHM3_FMT_FIELD    1u
#define SHM3_FMT_PARITY   2u
#define PLANE_VIDEO0      4
#define ACQUIRE_MODE_DISP 6
#define DUSS_FMT_NV12     2u
#define FRM_DESC_SZ       0x330u

#define DEFAULT_SHM_PATH  "/data/local/tmp/odji/sdr-shm.bin"
#define DEFAULT_CMD_PATH  "/data/local/tmp/odji/analog.cmd"
#define PATH_DISP_STOP    "/data/local/tmp/odji/disp_stop"
#define RF_POPUP_PATH     "/data/local/tmp/odji/rf-popup.txt" /* STATE|PCT|LINE1|LINE2 */
#define DAEMON_PID_PATH   "/data/local/tmp/odji/sdr_daemon.pid"
#define VENDOR_STAMP_PATH "/vendor/odji_analog.stamp"
#define DATA_STAMP_PATH "/data/dji/analog/analog.stamp"
#define WAIT_DAEMON_GRACE_US 3000000ULL /* the receiver may still be starting */
#define WAIT_LAST_WORD_US 2000000ULL    /* how long the reason for leaving stays on screen */
#define ANALOG_CONF_PATH  "/data/dji/analog/analog.conf"
#define CHOICE_CONF_PATH "/data/dji/analog/choice.conf" /* Settings > Analog: channel of the next start */
/* 2: HYBRID default + rf_bw choice. 3: chroma_smooth is a choice (v0.6.0 saved its old default, 1, under conf_v=2). */
#define ANALOG_CONF_VERSION 3
#define BW5_ACTIVE_PATH "/data/local/tmp/odji/bw5_active" /* written by the daemon */
#define STATUS_PATH "/data/local/tmp/odji/analog.status"
#define SCAN_RESULTS_PATH "/data/local/tmp/odji/scan-results.txt"
#define SYSTEM_LOG_PATH "/blackbox/system/system.log"

#define PUT_U32(p, off, val) (*(uint32_t *)((uint8_t *)(p) + (off)) = (uint32_t)(val))
#define PUT_PTR(p, off, val) (*(void **)((uint8_t *)(p) + (off)) = (void *)(val))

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

/* A transmitter's picture. Noise alone gets hsync_score 100: only flag bit 20 tells it apart. */
static int video_locked(const sdr_shm3_t *shm)
{
    return shm->mode == 1u && shm->hsync_score >= 90u && (shm->flags & (1u << 20));
}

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
    uint8_t alg, order, pad1[2];
    uint32_t pos;
    int32_t  hoffset;
    int32_t  voffset;
} duss_disp_blend_t;
_Static_assert(sizeof(duss_disp_blend_t) == 0x18, "VIDEO0 blend ABI");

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
static volatile sig_atomic_t g_signal = 0; /* g_stop came from a signal: end at once */

static void on_sig(int sig)
{
    (void)sig;
    g_signal = 1;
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

static const char k_band_names[5] = { 'R', 'F', 'E', 'B', 'A' }; /* frequencies: k_ui_mhz */
static int dvr_mode; /* 0: MP4, 1: AVI, 2: MP4 + HUD */
#define SATURATION_MIN 30
#define SATURATION_MAX 120
#define SATURATION_STEP 10
/* Picture tuning sent to the receiver (analog.cmd set-brightness / set-contrast / set-gamma / set-sharpness /
 * set-despike / set-mono-comb / set-chroma-smooth / set-weak-adapt). The receiver documents and clamps the ranges;
 * its headers are not included here (linking permission, THIRD_PARTY_NOTICES.md 1.1), so they are repeated. 0 is
 * neutral for the four levels; the Streak, Mono comb, Chroma smooth and Weak-signal adapt filters start on
 * (MENU_*_DEFAULT in n3_menu.h). */
#define PICTURE_ADJ_MAX 20   /* brightness, contrast, gamma: -20..20 */
#define PICTURE_ADJ_STEP 5
#define SHARPNESS_MAX 3      /* 0 = the receiver's soft filter, 1..3 = sharper */

/* Downsample/resample arbitrary native SHM3 frame (640 x src_h, e.g. 480 NTSC / 576 PAL / 240 FIELD / 360 UI)
 * into our 640x360 cached work canvas + blend top 640x16 overlay, for the menu, UI and pillarboxed paths. */
static void resample_shm3_to_640x360(const uint32_t *src, uint32_t src_w, uint32_t src_h, uint32_t stride,
                                     const uint32_t *ovl, int aspect_16_9, uint32_t is_ui, uint32_t *dst)
{
    if (src_w == 0 || src_h == 0) return;
    if (stride < src_w) stride = src_w;
    if (src_w == CANVAS_W && src_h == CANVAS_H && stride == CANVAS_W) {
        memcpy(dst, src, CANVAS_W * CANVAS_H * 4);
    } else if (is_ui || aspect_16_9) {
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

/* BT.601 studio range. SHM3 ARGB words are B,G,R,A in memory.
 * Negative chroma wraps in unsigned lanes until the bias is added. */
static inline uint8x16_t matrix_row(uint8x16_t a, uint8x16_t b, uint8x16_t c,
                                    int ca, int cb, int cc, unsigned offset)
{
    uint8x16_t wa = vdupq_n_u8(ca), wb = vdupq_n_u8(__builtin_abs(cb)), wc = vdupq_n_u8(__builtin_abs(cc));
    uint16x8_t lo = vmull_u8(vget_low_u8(a), vget_low_u8(wa));
    uint16x8_t hi = vmull_high_u8(a, wa);
    if (cb < 0) {
        lo = vmlsl_u8(lo, vget_low_u8(b), vget_low_u8(wb));
        hi = vmlsl_high_u8(hi, b, wb);
        lo = vmlsl_u8(lo, vget_low_u8(c), vget_low_u8(wc));
        hi = vmlsl_high_u8(hi, c, wc);
    } else {
        lo = vmlal_u8(lo, vget_low_u8(b), vget_low_u8(wb));
        hi = vmlal_high_u8(hi, b, wb);
        lo = vmlal_u8(lo, vget_low_u8(c), vget_low_u8(wc));
        hi = vmlal_high_u8(hi, c, wc);
    }
    return vaddq_u8(vrshrn_high_n_u16(vrshrn_n_u16(lo, 8), hi, 8), vdupq_n_u8(offset));
}

#include "n3_shm.h"
#include "n3_overlay_yuv.h"
#include "n3_ui_draw.h"
#include "n3_channel.h"
#include "n3_lat_stats.h"
#include "n3_disp_policy.h"
#include "n3_vsync.h"

typedef struct {
    uint8_t y[DISP_W], uv[DISP_W];
} nv_row;

/* Two source pixels expand to six Y samples and three UV pairs.
 * Average across the middle pair, then vertically between display rows. */
static void expand_nv12(const uint32_t *src, nv_row *out)
{
    for (unsigned x = 0; x < CANVAS_W; x += 16) {
        uint8x16x4_t p = vld4q_u8((const uint8_t *)(src + x));
        uint8x16_t b = p.val[0], g = p.val[1], r = p.val[2];
        uint8x16_t luma = matrix_row(r,g,b, 66,129,25,16);
        uint8x16_t u = matrix_row(b,r,g, 112,-38,-74,128);
        uint8x16_t v = matrix_row(r,g,b, 112,-94,-18,128);
        vst3q_u8(out->y + 3*x, ((uint8x16x3_t){{luma, luma, luma}}));
        uint8x16_t left = vzip1q_u8(vuzp1q_u8(u,u), vuzp1q_u8(v,v));
        uint8x16_t right = vzip1q_u8(vuzp2q_u8(u,u), vuzp2q_u8(v,v));
        uint8x16_t mid = vrhaddq_u8(left, right);
        vst3q_u16((uint16_t *)(out->uv + 3*x), ((uint16x8x3_t){{
            vreinterpretq_u16_u8(left), vreinterpretq_u16_u8(mid), vreinterpretq_u16_u8(right)}}));
    }
}

static void render_rows(const uint32_t *src, unsigned height, unsigned stride,
                        const uint32_t *overlay, const ui_list *ui, uint8_t *dst, unsigned first, unsigned end)
{
    nv_row rows[2] __attribute__((aligned(64))), out __attribute__((aligned(64)));
    uint32_t tmp[CANVAS_W];
    uint8_t *uv = dst + DISP_STRIDE * (DISP_H + first / 2);
    unsigned last = UINT32_MAX, last_layer = UINT32_MAX, idx = 0;
    for (unsigned y = first; y < end; ++y) {
        unsigned sy = y * height / DISP_H, cy = y / 3;
        int top = overlay && cy < SHM3_OVL_H;
        unsigned layer = top ? cy : CANVAS_H;
        int changed = sy != last || layer != last_layer;
        if (changed) {
            idx ^= 1;
            const uint32_t *row = src + sy * stride;
            if (top) {
                memcpy(tmp, row, sizeof tmp);
                const uint32_t *o = overlay + cy * CANVAS_W;
                for (unsigned x = 0; x < CANVAS_W; x++) if (o[x] >> 24) tmp[x] = o[x];
                row = tmp;
            }
            expand_nv12(row, &rows[idx]);
            last = sy;
            last_layer = layer;
        }
        const uint8_t *luma = rows[idx].y;
        if (ui && ui_on_row(ui, (int)y, 0)) {
            memcpy(out.y, luma, DISP_W);
            ui_compose(out.y, (int)y, 0, ui);
            luma = out.y;
        }
        memcpy(dst + y * DISP_STRIDE, luma, DISP_W);
        if (y & 1) {
            const int on_top = ui && ui_on_row(ui, (int)y - 1, 1);
            uint8_t *to = on_top ? out.uv : uv;
            if (changed) {
                #pragma clang loop unroll_count(4)
                for (unsigned x = 0; x < DISP_W; x += 16)
                    vst1q_u8(to+x, vrhaddq_u8(vld1q_u8(rows[0].uv+x), vld1q_u8(rows[1].uv+x)));
            } else memcpy(to, rows[idx].uv, DISP_W);
            if (on_top) {
                ui_compose(out.uv, (int)y - 1, 1, ui);
                memcpy(uv, out.uv, DISP_W);
            }
            uv += DISP_STRIDE;
        }
    }
}

#include "n3_scale_yuv.h"

static cubic_geometry yuv_geom[2];
static cubic_rows yuv_cache, yuv_cache_bot[2];

typedef struct {
    uint32_t gen, slot, w, h, stride, fmt;
    int aspect, done_y;
} yuv_stage_t;

/* What goes on top of the picture: the receiver's own strip, then the menu and the HUD. */
typedef struct {
    yuv_overlay strip;
    const ui_list *ui;
} live_overlay;

static void compose_live_row(uint8_t *out, int y, int chroma, const void *context)
{
    const live_overlay *overlay = context;
    if (overlay->strip.count) compose_yuv_row(out, y, chroma, &overlay->strip);
    ui_compose(out, y, chroma, overlay->ui);
}

/* Dispatch half the rows to a persistent helper below the decoder's RT
 * priority. Each half starts on a UV boundary and writes disjoint bytes. */
typedef struct {
    const uint32_t *src;
    unsigned height, stride;
    uint8_t *dst;
    int busy; /* 1 = posted, 2 = the helper runs it */
    int yuv;  /* 2 = the rows come from tail_rows */
    int par;
    int y0, y1;
    const live_overlay *overlay;
    const ui_list *ui;            /* for render_rows; overlay has its own */
    pthread_mutex_t lock;
    pthread_cond_t changed;
} render_job_t;
#define RENDER_HELPER_NICE (-10)
static render_job_t jobs[2] = {
    { .lock = PTHREAD_MUTEX_INITIALIZER, .changed = PTHREAD_COND_INITIALIZER },
    { .lock = PTHREAD_MUTEX_INITIALIZER, .changed = PTHREAD_COND_INITIALIZER }
};
static int parallel_count;

/* Live picture: output rows that nobody has taken yet, first | end << 16. The renderer takes them
 * from the top, next to the rows in its cache, and the helpers from the bottom, a third of the
 * rest at a time. They leave it the last rows, because the decoder's FIFO threads can preempt a
 * helper and the renderer would have to wait. Blocks are even: they start on a UV row. */
#define TAIL_LAST 32
static uint32_t tail_rows;

static int tail_take(int from_top, int *y0, int *y1)
{
    uint32_t v = __atomic_load_n(&tail_rows, __ATOMIC_RELAXED), left;
    do {
        const int first = (int)(v & 0xffffu), end = (int)(v >> 16);
        int n = end - first, block = from_top ? 4 : (n / 3) & ~1;
        if (n <= (from_top ? 0 : TAIL_LAST)) return 0;
        if (block > 48) block = 48;
        if (n > block) n = block;
        *y0 = from_top ? first : end - n;
        *y1 = *y0 + n;
        left = from_top ? (uint32_t)*y1 | (v & 0xffff0000u) : (uint32_t)first | (uint32_t)*y0 << 16;
    } while (!__atomic_compare_exchange_n(&tail_rows, &v, left, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED));
    return 1;
}

/* Set in the MP4 worker process (n3_avc.h) before it starts its helpers: they keep
 * the priority and cores they inherit from it instead of the live renderer's. */
static int render_background;
/* Cores of the two NV12 helpers: 2 and 1 (the display thread has core 3). exp_helper_cores, "<core> <core>"
 * (0..3 each), moves them for a bench A/B; read once, before they start. */
#define N3_HELPER_CORES_FLAG "/data/local/tmp/odji/exp_helper_cores"
static int g_helper_core[2] = { 2, 1 };

static void helper_cores_read(void)
{
    char buf[32];
    const int fd = open(N3_HELPER_CORES_FLAG, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return;
    const ssize_t n = read(fd, buf, sizeof buf);
    close(fd);
    size_t i = 0;
    uint32_t a, b;
    if (n > 0 && n3_vs_next_uint(buf, (size_t)n, &i, &a) && n3_vs_next_uint(buf, (size_t)n, &i, &b) && a <= 3u &&
        b <= 3u) {
        g_helper_core[0] = (int)a;
        g_helper_core[1] = (int)b;
    }
    fprintf(stderr, "n3_analog_disp: exp_helper_cores %d %d\n", g_helper_core[0], g_helper_core[1]);
}

/* exp_prestage_par: pre-staging (try_prestage_yuv) uses the 3-core split of render_yuv_finish for chunks of
 * PRESTAGE_PAR_CHUNK rows instead of scaling every row on the display thread. Opt-in until benched: pre-staging runs
 * while the daemon decodes, and the helpers (SCHED_OTHER) can only take the rows its FIFO 30 threads leave on
 * Cores 1-2, so the display thread may wait at the barrier (ANALOG_RESEARCH §40.3). Read once, at start. */
#define N3_PRESTAGE_PAR_FLAG "/data/local/tmp/odji/exp_prestage_par"
static int g_prestage_par;

static void prestage_par_read(void)
{
    const int fd = open(N3_PRESTAGE_PAR_FLAG, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return;
    close(fd);
    g_prestage_par = 1;
    fprintf(stderr, "n3_analog_disp: exp_prestage_par: pre-staging on all three cores\n");
}

static void *render_lower(void *arg)
{
    int idx = (int)(intptr_t)arg;
    render_job_t *j = &jobs[idx];
    cpu_set_t cores;
    if (render_background)
        goto ready;
    CPU_ZERO(&cores);
    CPU_SET(g_helper_core[idx], &cores);
    if (sched_setaffinity(0, sizeof cores, &cores))
        fprintf(stderr, "NV12 helper %d using inherited CPU affinity\n", idx);
    {
        /* Not SCHED_FIFO. Cores 1-2 carry s2_sdr_daemon's FIFO 30 CVBS threads
         * (USB reaper FIFO 45 on core 0), and RT throttling (950 ms per 1000 ms)
         * counts every RT task on a core: with the quick menu open this helper
         * (FIFO 20, inherited from the core-3 display thread) took 610 ms/s of
         * CPU 2 next to the demod's 331 ms and tripped it, which pauses the demod
         * as well (kmsg, 2026-12-14). A strongly favoured CFS task still runs ahead
         * of ordinary work, stays outside the RT budget, and the FIFO demod
         * preempts it exactly as before. */
        struct sched_param sp = { .sched_priority = 0 };
        int rc = sched_setscheduler(0, SCHED_OTHER, &sp);
        if (rc == 0) rc = setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), RENDER_HELPER_NICE);
        fprintf(stderr, "NV12 helper %d: core %d SCHED_OTHER nice %d (rc=%d)\n",
                idx, g_helper_core[idx], RENDER_HELPER_NICE, rc);
    }
ready:
    pthread_mutex_lock(&j->lock);
    for (;;) {
        while (!j->busy) pthread_cond_wait(&j->changed, &j->lock);
        j->busy = 2;
        pthread_mutex_unlock(&j->lock);
        if (j->yuv) {
            int y0 = j->y0, y1 = j->y1;
            cubic_cache_reset(&yuv_cache_bot[idx]);
            for (int more = j->yuv == 1 || tail_take(0, &y0, &y1); more; more = j->yuv == 2 && tail_take(0, &y0, &y1))
                cubic_render_rows(&yuv_geom[j->par], &yuv_cache_bot[idx], (const uint8_t *)j->src,
                                  (int)j->stride, j->dst, DISP_STRIDE, y0, y1,
                                  j->overlay ? compose_live_row : NULL, j->overlay);
        } else {
            render_rows(j->src, j->height, j->stride, NULL, j->ui, j->dst, DISP_H/2, DISP_H);
        }
        pthread_mutex_lock(&j->lock);
        j->busy = 0;
        pthread_cond_signal(&j->changed);
    }
}

static int render_helpers_start(void)
{
    pthread_t t;
    parallel_count = 0;
    for (int i = 0; i < 2; ++i) {
        if (pthread_create(&t, NULL, render_lower, (void *)(intptr_t)i)) break;
        pthread_detach(t);
        parallel_count++;
    }
    return parallel_count;
}

static void render_nv12(const uint32_t *src, unsigned height, unsigned stride,
                        const uint32_t *overlay, const ui_list *ui, uint8_t *dst)
{
    if (parallel_count < 1) {
        render_rows(src, height, stride, overlay, ui, dst, 0, DISP_H);
        return;
    }
    render_job_t *j = &jobs[0];
    pthread_mutex_lock(&j->lock);
    j->src = src;
    j->height = height;
    j->ui = ui;
    j->stride = stride;
    j->dst = dst;
    j->yuv = 0;
    j->busy = 1;
    pthread_cond_signal(&j->changed);
    pthread_mutex_unlock(&j->lock);
    render_rows(src, height, stride, overlay, ui, dst, 0, DISP_H/2);
    pthread_mutex_lock(&j->lock);
    while (j->busy) pthread_cond_wait(&j->changed, &j->lock);
    pthread_mutex_unlock(&j->lock);
}

/* Output rows that may be pre-staged: everything above the topmost area of the menu or
 * HUD in the last frame (ui_rows), and never below this. Rows staged under the menu had to
 * be scaled a second time with it, on one thread: scale_us 12.1 ms against 1.4 ms with it
 * closed, 16.0 of the 16.7 ms frame in all (bench, 2026-12-14). */
#define PRESTAGE_ROWS 1010
/* More rows than this under an area that is new in this frame: scale the whole picture
 * again on all threads instead of the second pass on one. */
#define RESTAGE_MAX (DISP_H / 4)

/* Rows staged between looks at commit_seq: a field that is already whole is finished on all three cores
 * (render_yuv_finish) instead of waiting for the rest of a band here on one. Every row is scaled on its own
 * (cubic_render_rows), so the chunks change no pixel. */
#define PRESTAGE_CHUNK 64
/* exp_prestage_par: rows a pre-stage chunk may take when they are ready, split over three cores like the finish
 * (render_yuv_split: three threads from 180 rows, two from 120). */
#define PRESTAGE_PAR_CHUNK (3 * PRESTAGE_CHUNK)

static void render_yuv_split(const cubic_geometry *g, int par, const uint32_t *src, int pitch, uint8_t *dst,
                             int y0, int y1, cubic_overlay ov_fn, const live_overlay *overlay, int share);

/* Pre-stage ready YUV rows of shm->build_slot onto pending ION buffer while s2_sdr_daemon decodes.
 * only_gen != 0 (exp_race, the surface is already on VIDEO0): rows of that field only (gen, slot). */
static uint64_t try_prestage_yuv(const sdr_shm3_t *shm, int aspect_16_9, int max_rows,
                                 uint8_t *dst, yuv_stage_t *st, uint32_t only_gen, uint32_t only_slot)
{
    if (!shm || shm->magic != SDR_SHM3_MAGIC || !dst) return 0;
    uint32_t b = __atomic_load_n(&shm->build_slot, __ATOMIC_ACQUIRE) % SHM3_NSLOTS;
    uint32_t a = __atomic_load_n(&shm->active_slot, __ATOMIC_ACQUIRE) % SHM3_NSLOTS;
    if (b == a) return 0;
    const sdr_shm3_slot_t *sl = &shm->slot[b];
    uint32_t gen = __atomic_load_n(&sl->gen, __ATOMIC_ACQUIRE);
    if (gen == 0u || !(sl->fmt & SHM3_FMT_YUV) || (sl->fmt & SHM3_FMT_UI)) return 0;
    if (only_gen && (gen != only_gen || b != only_slot)) return 0;
    if (sl->w != CANVAS_W || sl->h < 2u || sl->h > SHM3_MAX_H || sl->stride < sl->w || sl->stride > SHM3_MAX_W)
        return 0;

    int par = !!(sl->fmt & SHM3_FMT_PARITY);
    cubic_geometry *g = &yuv_geom[par];
    cubic_setup(g, (int)sl->h, aspect_16_9, !!(sl->fmt & SHM3_FMT_FIELD), par);

    if (st->gen != gen || st->slot != b || st->w != sl->w || st->h != sl->h ||
        st->stride != sl->stride || st->fmt != sl->fmt || st->aspect != aspect_16_9) {
        cubic_cache_reset(&yuv_cache);
        st->gen = gen; st->slot = b; st->w = sl->w; st->h = sl->h;
        st->stride = sl->stride; st->fmt = sl->fmt; st->aspect = aspect_16_9;
        st->done_y = 0;
    }

    int rr = (int)__atomic_load_n(&sl->rows_ready, __ATOMIC_ACQUIRE);
    int upto = cubic_out_rows_ready(g, rr);
    if (upto > max_rows) upto = max_rows;
    if (upto <= st->done_y) return 0;

    uint64_t t0 = now_us();
    const uint32_t commit0 = __atomic_load_n(&shm->commit_seq, __ATOMIC_ACQUIRE);
    int y = st->done_y;
    const int chunk = g_prestage_par && parallel_count == 2 ? PRESTAGE_PAR_CHUNK : PRESTAGE_CHUNK;
    while (y < upto) {
        const int y1 = upto - y > chunk ? y + chunk : upto;
        if (chunk > PRESTAGE_CHUNK)
            render_yuv_split(g, par, shm->pixels[b], (int)(2u * sl->stride), dst, y, y1, NULL, NULL, 0);
        else
            cubic_render_rows(g, &yuv_cache, (const uint8_t *)shm->pixels[b], (int)(2u * sl->stride),
                              dst, DISP_STRIDE, y, y1, NULL, NULL);
        y = y1;
        if (__atomic_load_n(&shm->commit_seq, __ATOMIC_ACQUIRE) != commit0) break;   /* finish it on all cores */
    }
    uint64_t dt = now_us() - t0;
    if (__atomic_load_n(&sl->gen, __ATOMIC_ACQUIRE) != gen) {
        cubic_cache_reset(&yuv_cache);
        st->gen = 0; st->done_y = 0;
        return dt;
    }
    st->done_y = y;
    return dt;
}

/* Lowest output row that may be pre-staged when nothing is drawn over the picture. */
static int prestage_rows(const sdr_shm3_t *shm)
{
    return shm->flags & SHM3_FLAG_TAIL ? DISP_H : PRESTAGE_ROWS;
}

/* SHM3_FLAG_TAIL: from the last quarter of a field on, stay here and scale each row as it comes, until the commit.
 * A turn of the main loop for every few rows would take longer than the rows. Returns the time spent scaling. */
#define TAIL_WAIT_US 6000u
static uint64_t tail_follow(const sdr_shm3_t *shm, uint32_t commit, int aspect_16_9, int max_rows, uint8_t *dst, yuv_stage_t *st)
{
    uint64_t work = 0;
    if (!st->gen || !(shm->flags & SHM3_FLAG_TAIL)) return 0;
    const uint32_t gen = st->gen, slot = st->slot;
    const sdr_shm3_slot_t *sl = &shm->slot[slot];
    if (__atomic_load_n(&sl->rows_ready, __ATOMIC_ACQUIRE) * 4u < sl->h * 3u) return 0;
    const uint64_t end = now_us() + TAIL_WAIT_US;
    while (!g_stop) {
        const uint32_t pub = __atomic_load_n(&shm->pub_seq, __ATOMIC_ACQUIRE);
        if (__atomic_load_n(&shm->commit_seq, __ATOMIC_ACQUIRE) != commit) break;
        const int before = st->done_y;
        work += try_prestage_yuv(shm, aspect_16_9, max_rows, dst, st, gen, slot);
        if (!st->gen) break;
        if (st->done_y != before) continue;
        const uint64_t now = now_us();
        if (now >= end) break;
        struct timespec ts = { 0, (long)(end - now) * 1000 };
        syscall(SYS_futex, (uint32_t *)&shm->pub_seq, FUTEX_WAIT, pub, &ts, NULL, 0);
    }
    return work;
}

/* Output rows [y0, y1) of the YUV picture on the display thread and the NV12 helpers: three threads from 180
 * rows (Core 3 ~42 %, hot cache; Cores 2 and 1 ~29 % each), two from 120 (Core 3 ~62 %), else Core 3 alone.
 * Returns once every row is written. Every row is scaled on its own (cubic_render_rows), so the split changes
 * no pixel. share: the threads take the rows from tail_rows (live picture); 0: a fixed split. Display thread only:
 * render_yuv_finish and try_prestage_yuv (exp_prestage_par), never both at once. */
static void render_yuv_split(const cubic_geometry *g, int par, const uint32_t *src, int pitch, uint8_t *dst,
                             int y0, int y1, cubic_overlay ov_fn, const live_overlay *overlay, int share)
{
    const int rem = y1 - y0;
    if (rem <= 0) return;
    if (parallel_count == 2 && rem >= 180) {
        const int yuv = share ? 2 : 1;
        int mid1 = (y0 + (rem * 42) / 100) & ~1;
        int mid2 = (y0 + (rem * 71) / 100) & ~1;
        if (mid1 <= y0) mid1 = (y0 + 2) & ~1;
        if (mid2 <= mid1) mid2 = (mid1 + 2) & ~1;
        if (mid2 >= y1) mid2 = y1 - 2;
        const live_overlay *ovp = ov_fn ? overlay : NULL;
        __atomic_store_n(&tail_rows, (uint32_t)y0 | (uint32_t)y1 << 16, __ATOMIC_RELAXED);
        pthread_mutex_lock(&jobs[0].lock);
        jobs[0].src = src; jobs[0].stride = (unsigned)pitch; jobs[0].dst = dst;
        jobs[0].par = par; jobs[0].y0 = mid1; jobs[0].y1 = mid2;
        jobs[0].overlay = ovp; jobs[0].yuv = yuv; jobs[0].busy = 1;
        pthread_cond_signal(&jobs[0].changed);
        pthread_mutex_unlock(&jobs[0].lock);
        pthread_mutex_lock(&jobs[1].lock);
        jobs[1].src = src; jobs[1].stride = (unsigned)pitch; jobs[1].dst = dst;
        jobs[1].par = par; jobs[1].y0 = mid2; jobs[1].y1 = y1;
        jobs[1].overlay = ovp; jobs[1].yuv = yuv; jobs[1].busy = 1;
        pthread_cond_signal(&jobs[1].changed);
        pthread_mutex_unlock(&jobs[1].lock);
        int from = y0, to = mid1;
        for (int more = yuv == 1 || tail_take(1, &from, &to); more; more = yuv == 2 && tail_take(1, &from, &to))
            cubic_render_rows(g, &yuv_cache, (const uint8_t *)src, pitch, dst, DISP_STRIDE, from, to, ov_fn, overlay);
        for (int i = 0; i < 2; ++i) {
            pthread_mutex_lock(&jobs[i].lock);
            if (yuv == 2 && jobs[i].busy == 1) jobs[i].busy = 0; /* not awake yet, and no rows left */
            while (jobs[i].busy) pthread_cond_wait(&jobs[i].changed, &jobs[i].lock);
            pthread_mutex_unlock(&jobs[i].lock);
        }
    } else if (parallel_count >= 1 && rem >= 120) {
        /* Core 3 keeps a hot L1 cache and skips bottom OSD composition; give it ~62% of the rows. */
        int mid = (y0 + (rem * 62) / 100) & ~1;
        if (mid <= y0) mid = (y0 + 2) & ~1;
        if (mid >= y1) mid = y1 - 2;
        render_job_t *j = &jobs[0];
        pthread_mutex_lock(&j->lock);
        j->src = src; j->stride = (unsigned)pitch; j->dst = dst;
        j->par = par; j->y0 = mid; j->y1 = y1;
        j->overlay = ov_fn ? overlay : NULL; j->yuv = 1; j->busy = 1;
        pthread_cond_signal(&j->changed);
        pthread_mutex_unlock(&j->lock);
        cubic_render_rows(g, &yuv_cache, (const uint8_t *)src, pitch, dst, DISP_STRIDE, y0, mid, ov_fn, overlay);
        pthread_mutex_lock(&j->lock);
        while (j->busy) pthread_cond_wait(&j->changed, &j->lock);
        pthread_mutex_unlock(&j->lock);
    } else {
        cubic_render_rows(g, &yuv_cache, (const uint8_t *)src, pitch, dst, DISP_STRIDE, y0, y1, ov_fn, overlay);
    }
}

static void render_yuv_finish(const uint32_t *src, unsigned height, unsigned stride, unsigned fmt,
                              int aspect, uint8_t *dst, const live_overlay *overlay,
                              int y_from, int fresh_cache, int share)
{
    int par = !!(fmt & SHM3_FMT_PARITY);
    cubic_geometry *g = &yuv_geom[par];
    cubic_setup(g, (int)height, aspect, !!(fmt & SHM3_FMT_FIELD), par);
    if (fresh_cache) cubic_cache_reset(&yuv_cache);
    const int pitch = (int)(2u * stride);
    cubic_overlay ov_fn = overlay->strip.count || overlay->ui->areas ? compose_live_row : NULL;
    /* Convert the changed canvas pixels once, here, before any helper reads them. */
    if (overlay->strip.count) overlay_yuv_prepare(&overlay->strip);

    if (y_from < DISP_H) render_yuv_split(g, par, src, pitch, dst, y_from, DISP_H, ov_fn, overlay, share);

    if (ov_fn && y_from > 0) {
        for (unsigned ri = 0; ri < overlay->strip.count + overlay->ui->areas; ++ri) {
            const overlay_rect *area = ri < overlay->strip.count ? &overlay->strip.rect[ri]
                                                                 : &overlay->ui->area[ri - overlay->strip.count];
            int oy0 = ((int)area->first * 3) & ~1;
            int oy1 = ((int)area->end * 3 + 1) & ~1;
            if (oy0 < 0) oy0 = 0;
            if (oy1 > y_from) oy1 = y_from;
            if (oy0 < oy1) {
                cubic_render_rows(g, &yuv_cache, (const uint8_t *)src, pitch, dst, DISP_STRIDE,
                                  oy0, oy1, ov_fn, overlay);
            }
        }
    }
}

#define NBUFS 4
#include "n3_lcd_phase.h"

static void *desc[NBUFS];
static uint32_t submitted[NBUFS], recycled;

/* Phase 0 timing (shm3: line). push_us: when each surface was pushed (0: not in flight), cleared by its recycle.
 * Recycle callbacks (DJI's thread) add to recyc_*; the pushes (main thread) to inflight_*, the frames VIDEO0
 * still holds right after each push. */
static uint64_t push_us[NBUFS];
static uint64_t recyc_us_sum;
static uint32_t recyc_n;
/* Shortest push-to-recycle of the window (recyc_min_us=). A FIFO VOP recycles a frame only after it has been
 * scanned out for a whole refresh (>= ~16.9 ms); a shorter one means VOP dropped a queued frame for a newer one
 * (latest-wins), which decides whether exp_disp_latest can help (tools/overnight/sim_display_latency.py). */
static uint64_t recyc_min_us = UINT64_MAX;
static uint32_t pushed_seq;          /* main thread: newest submitted[] sequence pushed */
static uint64_t inflight_sum;        /* main thread */
static uint32_t inflight_n;          /* main thread */
static fn_disp_push_t real_disp_push;
/* lat_us= on the shm3: line: push - slot ts_us (the field's last samples in at the receiver), main thread */
static n3_lat_stats g_lat;

/* exp_disp_latest (n3_disp_policy.h): bounded VOP queue, latest field only. Off (cap 0) unless the flag file
 * exists; read at start and at every 2 s report, so a bench can switch it without a restart. Main thread. */
static n3_dp_cfg g_dl;
static uint32_t g_dl_drops, g_dl_consec;
static uint64_t g_dl_wait_us;

static n3_dp_cfg exp_disp_latest_read(void)
{
    char buf[64];
    const int fd = open(N3_DP_FLAG_PATH, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return n3_dp_parse(0, NULL, 0);
    const ssize_t n = read(fd, buf, sizeof buf);
    close(fd);
    return n3_dp_parse(1, buf, n > 0 ? (size_t)n : 0);
}

static void exp_disp_latest_update(void)
{
    const n3_dp_cfg c = exp_disp_latest_read();
    if (c.cap != g_dl.cap || c.wait_us != g_dl.wait_us)
        fprintf(stderr, "n3_analog_disp: exp_disp_latest %s cap=%u wait_us=%u\n", c.cap ? "on" : "off",
                (unsigned)c.cap, (unsigned)c.wait_us);
    g_dl = c;
}

/* VIDEO0 may discard queued frames. A returned descriptor also retires
 * earlier submissions. Never overwrite an ION surface still in scanout. */
static int recycle_frame(void *inst, int8_t plane, void *fb, void *user)
{
    (void)inst; (void)plane; (void)user;
    for (int i = 0; i < NBUFS; ++i) {
        if (fb != desc[i]) continue;
        uint32_t seq = __atomic_load_n(&submitted[i], __ATOMIC_ACQUIRE);
        uint32_t old = __atomic_load_n(&recycled, __ATOMIC_RELAXED);
        while ((int32_t)(seq - old) > 0 &&
               !__atomic_compare_exchange_n(&recycled, &old, seq, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {}
        const uint64_t pushed = __atomic_exchange_n(&push_us[i], 0, __ATOMIC_RELAXED);
        if (pushed) {
            const uint64_t now = now_us();
            const uint64_t d = now > pushed ? now - pushed : 0;
            __atomic_fetch_add(&recyc_us_sum, d, __ATOMIC_RELAXED);
            __atomic_fetch_add(&recyc_n, 1u, __ATOMIC_RELAXED);
            uint64_t m = __atomic_load_n(&recyc_min_us, __ATOMIC_RELAXED);
            while (d < m && !__atomic_compare_exchange_n(&recyc_min_us, &m, d, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
        }
        break;
    }
    return 0;
}

/* duss_hal_display_push_frame with the timing above; the result is the HAL's. */
static int disp_push_counted(void *inst, int8_t plane, void *fb)
{
    int i = 0;
    while (i < NBUFS && fb != desc[i]) i++;
    if (i < NBUFS) {
        const uint32_t seq = __atomic_load_n(&submitted[i], __ATOMIC_RELAXED);
        if ((int32_t)(seq - pushed_seq) > 0) pushed_seq = seq;
        __atomic_store_n(&push_us[i], now_us(), __ATOMIC_RELAXED);   /* before the push: it may recycle at once */
    }
    const int rc = real_disp_push(inst, plane, fb);
    if (rc && i < NBUFS) {
        __atomic_store_n(&push_us[i], 0, __ATOMIC_RELAXED);
    } else if (!rc) {
        const int32_t depth = (int32_t)(pushed_seq - __atomic_load_n(&recycled, __ATOMIC_ACQUIRE));
        inflight_sum += depth > 0 ? (uint64_t)depth : 0u;
        inflight_n++;
    }
    return rc;
}

static int next_surface(uint32_t frames)
{
    int slot = frames % NBUFS;
    uint32_t seq = __atomic_load_n(&submitted[slot], __ATOMIC_RELAXED);
    for (int i = 0; i < 250 && !g_stop; ++i) {
        if ((int32_t)(seq - __atomic_load_n(&recycled, __ATOMIC_ACQUIRE)) <= 0) {
            __atomic_store_n(&submitted[slot], frames+1, __ATOMIC_RELEASE);
            return slot;
        }
        usleep(1000);
    }
    if (g_stop) _exit(0);
    fprintf(stderr, "VIDEO0 frame recycle timeout at frame %u\n", frames);
    _exit(1);
}

#include "n3_beam.h"
static beam_state beam;

/* beam_decide: on unless this file exists; read at start and with every report. */
#define NO_BEAM_REPLACE_PATH "/data/local/tmp/odji/no_beam_replace"
static void beam_replace_update(void)
{
    const int on = access(NO_BEAM_REPLACE_PATH, F_OK) != 0;
    if (on != beam.replace) fprintf(stderr, "n3_analog_disp: beam replace %s\n", on ? "on" : "off");
    beam.replace = on;
}

/* 1 while the newest surface is on the LCD and none waits behind it: every other one came back. */
static int beam_queue_free(void)
{
    int held = 0;
    for (int i = 0; i < NBUFS; ++i) held += __atomic_load_n(&push_us[i], __ATOMIC_ACQUIRE) != 0;
    return held == 1;
}

/* The rows to draw before the push: those of the first strip. ui_rows for a picture that never goes early (PAL). */
static int beam_first_rows(const sdr_shm3_t *shm, int aspect, int ui_rows)
{
    const sdr_shm3_slot_t *sl = &shm->slot[__atomic_load_n(&shm->build_slot, __ATOMIC_ACQUIRE) % SHM3_NSLOTS];
    if (sl->h != 240u || !(sl->fmt & SHM3_FMT_FIELD)) return ui_rows;
    const int par = !!(sl->fmt & SHM3_FMT_PARITY);
    cubic_setup(&yuv_geom[par], 240, aspect, 1, par);
    return cubic_out_rows_ready(&yuv_geom[par], BEAM_LINES);
}

typedef struct { uint64_t seen, finished, work; } beam_times; /* the end of the field seen, its rows drawn, drawing time */
static beam_pacer beam_pacing;
static int beam_slack_min;     /* since the last report, with the fields and strips that came too late */
static uint32_t beam_slack_n, beam_behind;

/* Rows from y on begin to be drawn at `at` for the surface shown at the VSYNC vs. */
static void beam_strip(int *slack, uint64_t vs, int y, uint64_t at)
{
    const int left = (int)((int64_t)(vs + beam_scan_us(y)) - (int64_t)(at + BEAM_CHUNK_US));
    if (left < *slack) *slack = left;
    beam_behind += left < 0;
}

static void beam_slack(int slack)
{
    if (!beam_slack_n++ || slack < beam_slack_min) beam_slack_min = slack;
    n3_lcd_move(beam_pace(&beam_pacing, slack));
}

/* Send the surface with only the rows of the first strip, then draw the others ahead of the LCD's scan. commit: the last
 * complete field. 0: not sent; 1: sent and complete; -1: sent, but the field did not come in time. */
static int beam_send(const sdr_shm3_t *shm, uint32_t commit, yuv_stage_t *st, void *inst, int8_t plane,
                     int slot, uint8_t *dst, beam_times *t)
{
    uint64_t deadline, now = now_us();
    const beam_reason why = beam_decide(&beam, st->gen, now, n3_lcd_last_vsync(now), beam_queue_free(), &deadline);
    if (why == BEAM_PHASE) beam_slack(-(int)BEAM_CHUNK_US); /* too close to the VSYNC for a push */
    if (why != BEAM_GO ||
        __atomic_load_n(&shm->commit_seq, __ATOMIC_ACQUIRE) != commit) return 0;
    const uint64_t sent = now;
    if (disp_push_counted(inst, plane, desc[slot])) _exit(1);
    beam_sent(&beam, st->gen);

    const uint64_t vs = deadline - BEAM_LAST_US;
    int complete = 0, slack = (int)((int64_t)vs - (int64_t)sent) - (int)BEAM_LATCH_US;
    for (;;) {
        const uint32_t pub = __atomic_load_n(&shm->pub_seq, __ATOMIC_ACQUIRE);
        complete = __atomic_load_n(&shm->commit_seq, __ATOMIC_ACQUIRE) != commit;
        now = now_us();
        if (complete || now >= deadline) break;
        yuv_stage_t next = *st;
        t->work += try_prestage_yuv(shm, st->aspect, prestage_rows(shm), dst, &next, 0u, 0u);
        if (next.gen == st->gen && next.slot == st->slot) { /* else the commit came just now */
            if (next.done_y > st->done_y) beam_strip(&slack, vs, st->done_y, now);
            *st = next;
        }
        now = now_us();
        if (now >= deadline) continue;
        struct timespec ts = { 0, (long)(deadline - now) * 1000 };
        syscall(SYS_futex, (uint32_t *)&shm->pub_seq, FUTEX_WAIT, pub, &ts, NULL, 0);
    }
    const sdr_shm3_slot_t *sl = &shm->slot[st->slot];
    const int draw = complete && now < deadline && __atomic_load_n(&push_us[slot], __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&shm->active_slot, __ATOMIC_ACQUIRE) % SHM3_NSLOTS == st->slot &&
        __atomic_load_n(&sl->gen, __ATOMIC_ACQUIRE) == st->gen && sl->h == st->h && sl->fmt == st->fmt;
    if (draw && st->done_y < DISP_H) beam_strip(&slack, vs, st->done_y, now);
    beam_slack(slack);
    if (draw) { /* on this core alone: the helpers can be held up */
        const int par = !!(st->fmt & SHM3_FMT_PARITY);
        cubic_setup(&yuv_geom[par], (int)st->h, st->aspect, 1, par);
        cubic_render_rows(&yuv_geom[par], &yuv_cache, (const uint8_t *)shm->pixels[st->slot], (int)(2u * st->stride),
                          dst, DISP_STRIDE, st->done_y, DISP_H, NULL, NULL);
    }
    cubic_cache_reset(&yuv_cache);
    t->seen = now;
    t->finished = now_us();
    beam_done(&beam, sent, t->finished, deadline, draw);
    return draw ? 1 : -1;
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

static const char *k_ant_names[ANT_MODES] = { "AUTO", "ANT2", "ANT3", "DUAL", "QUAD" };
static const char *k_ant_cmds[ANT_MODES]  = { "set-antenna auto\n", "set-antenna ant2\n", "set-antenna ant3\n", "set-antenna dual\n", "set-antenna quad\n" };

/* 5D Joystick / Back button control via /dev/input/event0..3 */
typedef struct {
    int fds[4];
    int band_idx;     /* channel remembered for the next start, R F E B A */
    int ch_idx;
    int std_mode;     /* 0=AUTO, 1=NTSC, 2=PAL */
    int fast_bw;      /* 0=QUALITY COLOR, 1=FAST B/W */
    int preset;       /* 0=QUALITY, 1=HYBRID */
    int auto_level;   /* 0=OFF, 1=OpenGoggles p2/p98 */
    int ant_mode;     /* ANT_* (n3_menu.h) */
    int vsign_pos;    /* 1=+1 (SMPTE 170M default), 0=-1 */
    int aspect_16_9;  /* 0=4:3, 1=16:9 */
    int show_osd;
    int saturation;
    int brightness, contrast, gamma; /* -PICTURE_ADJ_MAX..PICTURE_ADJ_MAX, 0 = neutral */
    int sharpness;                   /* 0..SHARPNESS_MAX, 0 = default */
    int despike, mono_comb;          /* 0 = off */
    int chroma_smooth, weak_adapt;   /* 0 = off */
    int rf_bw;                       /* bw code for the next start: 4 = 10 MHz, 5 = 20 MHz */
    uint64_t back_down_us;
    uint64_t reopen_at;   /* next retry for missing input devices */
    const char *cmd_path;
    int live;             /* the picture is on, so menu keys count */
    int scanning;         /* the receiver is scanning and throws away commands */
    n3_menu menu;
    chan_state chan;      /* channel on now; may be one outside the grid, such as H3 */
    hud_state hud;
    hud_trend trend;      /* the signal's last 2 s, for the arrow after the dB */
    hud_left left;        /* smart hide of the bottom left corner */
    ui_readings read;
} input_ctl_t;

/* event0 is gpio_keys (OK/Back). event1..3 (ext_touch, ext_key, omc_keys:
 * the 5D joystick) are uinput devices that dji_glasses recreates on every
 * start, so a guarded session gains them only after the UI attaches.
 * Open whatever is missing; input_poll retries once a second. */
static void input_open_missing(input_ctl_t *ic, int log)
{
    for (int i = 0; i < 4; i++) {
        if (ic->fds[i] >= 0)
            continue;
        char path[32];
        snprintf(path, sizeof path, "/dev/input/event%d", i);
        ic->fds[i] = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (log && ic->fds[i] >= 0)
            fprintf(stderr, "n3_analog_disp: input event%d opened\n", i);
    }
}

static void send_analog_cmd(const char *cmd_path, const char *line)
{
    int fd = open(cmd_path, O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd >= 0) {
        size_t n = strlen(line);
        (void)write(fd, line, n);
        close(fd);
    }
}

#include "n3_dvr.h"

/* ---- exp_vsync / exp_race (n3_vsync.h) ----
 * Off unless /data/local/tmp/odji/exp_vsync or exp_race exists (read at start and at every 2 s report). The
 * first time either is there, a probe thread starts: it blocks in the HAL's vsync wait (one argument, the
 * display instance) and publishes the edge grid; it stops itself if the wait returns without blocking or
 * keeps failing. Without a flag nothing here runs and the shm3: line is unchanged. */
typedef int (*fn_disp_wait_sync_t)(void *);
typedef int (*fn_disp_timing_get_t)(void *, void *);
static fn_disp_wait_sync_t g_vs_wait;
static fn_disp_timing_get_t g_vs_timing_get;
static void *g_vs_inst;
static int g_vs_want, g_vs_started, g_vs_missing_logged;   /* main thread */
static uint64_t g_vs_last;                                 /* published by the probe */
static uint32_t g_vs_period_q8, g_vs_n, g_vs_short, g_vs_stopped, g_vs_bad, g_vs_err, g_vs_jit;
static n3_race_cfg g_race;                                 /* main thread */
static n3_lat_stats g_vsq;                                 /* push to the edge that first shows it (q_us=) */

static void *vsync_probe_main(void *arg)
{
    (void)arg;
    cpu_set_t cores;
    CPU_ZERO(&cores);
    CPU_SET(3, &cores);
    (void)sched_setaffinity(0, sizeof cores, &cores);
    /* One step above the display thread on its core, so the stamp is taken as the wait returns. */
    struct sched_param sp = { .sched_priority = DISPLAY_FIFO_PRIO + 1 };
    const int prc = sched_setscheduler(0, SCHED_FIFO, &sp);
    if (g_vs_timing_get) {
        uint32_t td[64];   /* the HAL copies 56 bytes */
        memset(td, 0, sizeof td);
        const int trc = g_vs_timing_get(g_vs_inst, td);
        fprintf(stderr, "n3_analog_disp: exp_vsync timing rc=%d words=%u %u %u %u %u %u %u %u %u %u %u %u %u %u\n",
                trc, td[0], td[1], td[2], td[3], td[4], td[5], td[6], td[7], td[8], td[9], td[10], td[11], td[12],
                td[13]);
    }
    fprintf(stderr, "n3_analog_disp: exp_vsync probe on (core 3, FIFO %d, rc=%d)\n", DISPLAY_FIFO_PRIO + 1, prc);
    n3_vs vs;
    n3_vs_init(&vs);
    uint32_t errs = 0;
    while (!g_stop) {
        const int rc = g_vs_wait(g_vs_inst);
        const uint64_t t = now_us();
        if (rc != 0) {
            __atomic_fetch_add(&g_vs_err, 1u, __ATOMIC_RELAXED);
            if (++errs >= 32u) break;
            usleep(2000);
            continue;
        }
        errs = 0;
        if (n3_vs_add(&vs, t)) {
            uint32_t m = __atomic_load_n(&g_vs_jit, __ATOMIC_RELAXED);
            while (vs.jit_max_us > m &&
                   !__atomic_compare_exchange_n(&g_vs_jit, &m, vs.jit_max_us, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
            vs.jit_max_us = 0;
        }
        __atomic_store_n(&g_vs_period_q8, vs.period_q8, __ATOMIC_RELAXED);
        __atomic_store_n(&g_vs_n, vs.n, __ATOMIC_RELAXED);
        __atomic_store_n(&g_vs_short, vs.short_run, __ATOMIC_RELAXED);
        __atomic_store_n(&g_vs_bad, vs.bad, __ATOMIC_RELAXED);
        __atomic_store_n(&g_vs_last, vs.last_us, __ATOMIC_RELEASE);
        if (n3_vs_dead(&vs)) break;
    }
    fprintf(stderr, "n3_analog_disp: exp_vsync probe stopped (errors=%u short=%u)\n",
            (unsigned)__atomic_load_n(&g_vs_err, __ATOMIC_RELAXED), (unsigned)vs.short_run);
    __atomic_store_n(&g_vs_stopped, 1u, __ATOMIC_RELEASE);
    return NULL;
}

/* The published grid; 1 if it is good enough to time a push against at now. */
static int vsync_grid(uint64_t now, uint64_t *last, uint32_t *period)
{
    if (!g_vs_started || __atomic_load_n(&g_vs_stopped, __ATOMIC_ACQUIRE)) return 0;
    n3_vs s;
    n3_vs_init(&s);
    s.last_us = __atomic_load_n(&g_vs_last, __ATOMIC_ACQUIRE);
    s.period_q8 = __atomic_load_n(&g_vs_period_q8, __ATOMIC_RELAXED);
    s.n = __atomic_load_n(&g_vs_n, __ATOMIC_RELAXED);
    s.short_run = __atomic_load_n(&g_vs_short, __ATOMIC_RELAXED);
    *last = s.last_us;
    *period = n3_vs_period(&s);
    return n3_vs_healthy(&s, now);
}

static int exp_flag_read(const char *path, char *buf, size_t cap, size_t *n)
{
    *n = 0;
    const int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return 0;
    const ssize_t r = read(fd, buf, cap);
    close(fd);
    *n = r > 0 ? (size_t)r : 0u;
    return 1;
}

static void exp_vsync_update(void)
{
    char buf[64];
    size_t n = 0;
    const int race = exp_flag_read(N3_RACE_FLAG_PATH, buf, sizeof buf, &n);
    const n3_race_cfg c = n3_race_parse(race, buf, n);
    const int want = race || exp_flag_read(N3_VS_FLAG_PATH, buf, sizeof buf, &n);
    if (c.on != g_race.on || c.margin_us != g_race.margin_us || c.latch_us != g_race.latch_us ||
        c.scan_lines != g_race.scan_lines)
        fprintf(stderr, "n3_analog_disp: exp_race %s margin_us=%u latch_us=%u scan_lines=%u\n", c.on ? "on" : "off",
                (unsigned)c.margin_us, (unsigned)c.latch_us, (unsigned)c.scan_lines);
    g_race = c;
    g_vs_want = want;
    if (!want || g_vs_started) return;
    if (!g_vs_wait || !g_vs_inst) {
        if (!g_vs_missing_logged) fprintf(stderr, "n3_analog_disp: exp_vsync: no duss_hal_display_wait_sync_signal\n");
        g_vs_missing_logged = 1;
        return;
    }
    pthread_t t;
    if (pthread_create(&t, NULL, vsync_probe_main, NULL) == 0) {
        pthread_detach(t);
        g_vs_started = 1;
    } else {
        fprintf(stderr, "n3_analog_disp: exp_vsync probe thread failed\n");
    }
}

/* exp_vsync q_us=: push to the edge that first shows it (latch_us before it at the latest). */
static void vsync_note_push(uint64_t t)
{
    uint64_t last;
    uint32_t per;
    if (vsync_grid(t, &last, &per)) n3_lat_add(&g_vsq, t, n3_vs_next_at(last, per, t + g_race.latch_us));
}

/* exp_race state, main thread. A field's record starts with its first staged rows (gen, slot of the build
 * slot); surf >= 0 while that field's surface is on VIDEO0 ahead of its commit. */
static struct {
    n3_race_field prev, cur;   /* the last whole field; this one so far */
    uint32_t gen, slot;
    uint32_t field_us;         /* field period from the receiver's stamps */
    uint64_t last_sts;
    int surf;
    uint64_t v_us;             /* the edge it was pushed for */
    uint32_t rows;             /* rows in it at that push */
    uint32_t period_us;        /* grid period at that push */
    int strip_on;              /* the receiver's overlay strip was drawn last frame (its rows come at commit) */
    uint64_t wake_us;          /* next decision point (0: none) */
    uint32_t n, late, aborts;  /* this window */
} g_rc = { .surf = -1 };

/* Rows now in the surface for the build slot's field. */
static void race_track(const yuv_stage_t *st, uint64_t now)
{
    if (st->gen == 0u) return;
    if (st->gen != g_rc.gen || st->slot != g_rc.slot) {
        n3_race_field_reset(&g_rc.cur);
        g_rc.gen = st->gen;
        g_rc.slot = st->slot;
    }
    if (st->done_y > 0) n3_race_note(&g_rc.cur, now, (uint32_t)st->done_y);
}

/* The raced field was replaced in its build slot before any commit (the receiver dropped it). */
static int race_replaced(const sdr_shm3_t *shm, uint32_t last_commit)
{
    if (g_rc.surf < 0 || __atomic_load_n(&shm->commit_seq, __ATOMIC_ACQUIRE) != last_commit) return 0;
    const uint32_t b = __atomic_load_n(&shm->build_slot, __ATOMIC_ACQUIRE) % SHM3_NSLOTS;
    return b != g_rc.slot || __atomic_load_n(&shm->slot[b].gen, __ATOMIC_ACQUIRE) != g_rc.gen;
}

static int race_held;   /* Low Latency Mode times its own pushes: exp_race waits until it is off */

/* Push surf now if the race rule allows it for the next edge that can still show it; decided at the last
 * moment for each edge (its decide point), so the newest rows count. Sets g_rc.wake_us to the next point. */
static void race_decide(void *inst, int8_t plane, int surf, uint64_t now)
{
    uint64_t last;
    uint32_t per;
    g_rc.wake_us = 0;
    if (!g_race.on || race_held || n3_lcd_quiet() || g_dl.cap || surf < 0 || g_rc.surf >= 0 || g_rc.strip_on || g_rc.gen == 0u ||
        g_rc.cur.n == 0u || g_rc.field_us == 0u || !vsync_grid(now, &last, &per))
        return;
    const uint64_t lead = (uint64_t)g_race.latch_us + N3_RACE_DECIDE_US;
    const uint64_t v = n3_vs_next_at(last, per, now + g_race.latch_us);
    if (now + lead < v) {          /* too early to commit to this edge */
        g_rc.wake_us = v - lead;
        return;
    }
    if (!n3_race_ok(&g_rc.prev, g_rc.field_us, &g_rc.cur, now, v, per, &g_race)) {
        g_rc.wake_us = v + per - lead;
        return;
    }
    const int rc = disp_push_counted(inst, plane, desc[surf]);
    if (rc) {
        fprintf(stderr, "VIDEO0 NV12 push failed ret=%d (exp_race)\n", rc);
        _exit(1);
    }
    if (g_vs_want) vsync_note_push(now_us());
    g_rc.surf = surf;
    g_rc.v_us = v;
    g_rc.rows = g_rc.cur.rows[g_rc.cur.n - 1u];
    g_rc.period_us = per;
    g_rc.n++;
}

/* A field was drawn whole at t_done (yuv: from its staged rows when same_field). Closes its record. */
static void race_field_end(int yuv, int same_field, int raced, uint64_t sts, uint64_t t_done)
{
    if (g_rc.last_sts && sts > g_rc.last_sts) g_rc.field_us = n3_race_field_period(g_rc.field_us, sts - g_rc.last_sts);
    g_rc.last_sts = sts;
    if (!same_field) n3_race_field_reset(&g_rc.cur);
    if (yuv) {
        n3_race_note(&g_rc.cur, t_done, N3_VS_ACTIVE_LINES);
        if (raced && n3_race_late(&g_rc.cur, g_rc.rows, g_rc.v_us, g_rc.period_us, g_race.scan_lines)) g_rc.late++;
        g_rc.prev = g_rc.cur;
    } else {
        n3_race_field_reset(&g_rc.prev);
    }
    n3_race_field_reset(&g_rc.cur);
    g_rc.gen = 0;
    g_rc.surf = -1;
    g_rc.wake_us = 0;
}

/* play_overlay (n3_play.h) for the menu and HUD list. */
static int play_ui_on_row(const void *ui, int y, int chroma)
{
    return ui_on_row(ui, y, chroma);
}

/* ---- Readings for the HUD ----
 * The status file, the scan report and DJI's log are read on a background thread. */
static struct {
    pthread_mutex_t lock;
    ui_readings r;
} reader = { .lock = PTHREAD_MUTEX_INITIALIZER, .r.goggles_pct = -1 }; /* no battery reading yet */
#define LOG_TAIL (256u << 10) /* holds a voltage line in 97 % of reads of a saved log; 64 KiB in 85 % */

/* The last cap - 1 bytes of a file, ended with a 0 byte. Returns the length. */
static size_t read_tail(const char *path, char *buf, size_t cap)
{
    size_t n = 0;
    struct stat st;
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd >= 0) {
        if (!fstat(fd, &st) && st.st_size >= (off_t)cap) (void)lseek(fd, st.st_size - (off_t)(cap - 1), SEEK_SET);
        for (ssize_t got; n < cap - 1 && (got = read(fd, buf + n, cap - 1 - n)) > 0; ) n += (size_t)got;
        close(fd);
    }
    buf[n] = 0;
    return n;
}

/* ---- Until the first picture ----
 * The wait screen is all the pilot sees, so it says what the radio setup is doing, or why
 * there will be no picture. */

/* What s2_rf_switch.sh or the receiver says about the radio setup; out is empty if nothing.
 * Returns 1 if it is an error. Text without any '|' is taken as it is. */
static int wait_status(const char *path, char *out, size_t cap)
{
    char text[256];
    const char *part[4] = { text, "", "", "" };
    out[0] = 0;
    size_t n = read_tail(path, text, sizeof text);
    while (n && strchr(" \t\r\n", text[n - 1])) text[--n] = 0;
    for (int i = 1; i < 4; i++) {
        char *bar = strchr(part[i - 1], '|');
        if (!bar) break;
        *bar = 0;
        part[i] = bar + 1;
    }
    if (!part[1][0]) {
        snprintf(out, cap, "%s", text);
        return 0;
    }
    if (!strcmp(text, "DONE")) return 0;
    const int error = !strcmp(text, "ERROR"), pct = atoi(part[1]);
    const char *line = error || !part[3][0] ? part[2] : part[3];
    if (!error && pct > 0 && pct < 100) snprintf(out, cap, "%s (%d %%)", line, pct);
    else snprintf(out, cap, "%s", line);
    return error;
}

/* The menu's copies in /vendor are from another build than the files in /data. */
static int wait_menu_outdated(const char *vendor, const char *data)
{
    char v[2048], d[2048];
    return read_tail(vendor, v, sizeof v) && read_tail(data, d, sizeof d) && strcmp(v, d) != 0;
}

/* Only ESRCH means that the receiver is gone. After a power-on it runs in another SELinux
 * domain, and kill() fails with EPERM or EACCES although it is alive. No pid: unknown. */
static int wait_daemon_gone(const char *pid_path)
{
    char text[16];
    read_tail(pid_path, text, sizeof text);
    const int pid = atoi(text);
    return pid > 0 && kill(pid, 0) != 0 && errno == ESRCH;
}

#include "n3_buzzer.h"

static void *ui_reader_main(void *arg)
{
    (void)arg;
    background_thread();
    static char text[LOG_TAIL];
    ui_readings r = {0};
    batt_state batt = {0};
    struct stat st, scan = {0};
    (void)stat(SCAN_RESULTS_PATH, &scan); /* an earlier session's report is no news */
    uint64_t log_at = 0;
    buzzer_state buzzer = {0};
    for (;; usleep(250000)) {
        read_tail(STATUS_PATH, text, sizeof text);
        r.have = status_tuned(text, r.name, &r.tuned);
        r.sync = status_sync(text);
        r.has_offset = status_offset(text, &r.offset_khz);
        if (!status_ant(text, r.ant_active)) r.ant_active[0] = 0;
        r.seq++;
        if (!stat(SCAN_RESULTS_PATH, &st) && (st.st_ino != scan.st_ino || st.st_mtim.tv_sec != scan.st_mtim.tv_sec ||
                                              st.st_mtim.tv_nsec != scan.st_mtim.tv_nsec)) {
            scan = st;
            read_tail(SCAN_RESULTS_PATH, text, sizeof text);
            r.n_hits = scan_hits(text, r.hits);
            r.scans++;
        }
        r.wide_radio = access(BW5_ACTIVE_PATH, F_OK) == 0;
        const uint64_t now = now_us();
        if (now >= log_at) {
            size_t n = read_tail(SYSTEM_LOG_PATH, text, sizeof text);
            batt_feed(&batt, text, n, now);
            log_at = now + 5000000ULL;
        }
        r.goggles_mv = batt_mv(&batt, now);
        r.goggles_pct = batt_pct(&batt, now);
        buzzer_step(&buzzer, batt_alarm_interval_us(&batt, now), now);
        pthread_mutex_lock(&reader.lock);
        reader.r = r;
        pthread_mutex_unlock(&reader.lock);
    }
    return NULL;
}

static void ui_reader_start(void)
{
    pthread_t t;
    if (pthread_create(&t, NULL, ui_reader_main, NULL)) fprintf(stderr, "HUD reader thread failed\n");
    else pthread_detach(t);
}

/* Never waits: while the reader is storing, out keeps the values of the last call. */
static void ui_readings_get(ui_readings *out)
{
    if (pthread_mutex_trylock(&reader.lock)) return;
    *out = reader.r;
    pthread_mutex_unlock(&reader.lock);
}

static void send_tune(const input_ctl_t *ic, const char *name, unsigned mhz)
{
    char cmd[96];
    snprintf(cmd, sizeof cmd, "set-mode analog band %c ch %c freq %u\n", name[0], name[1], mhz);
    send_analog_cmd(ic->cmd_path, cmd);
    fprintf(stderr, "n3_analog_disp: tune -> %s (%u MHz)\n", name, mhz);
}

static void input_init(input_ctl_t *ic, const char *cmd_path, int band_idx, int ch_idx, int show_osd)
{
    ic->band_idx = band_idx;
    ic->ch_idx = ch_idx;
    ic->std_mode = 0;     /* AUTO */
    ic->fast_bw = 0;      /* QUALITY COLOR */
    ic->preset = 1;       /* HYBRID (YUV) default: full-height live picture and MP4 (audit P1-2) */
    ic->auto_level = 0;   /* OFF default */
    ic->ant_mode = ANT_DEFAULT; /* Ignore legacy ant= entries. Manual selection lasts one session. */
    ic->vsign_pos = 1;    /* +1 (SMPTE 170M) */
    ic->aspect_16_9 = 1;  /* 16:9 FULL */
    ic->show_osd = show_osd;
    ic->saturation = 100; /* standard level: 60 looked dull indoors on the live picture */
    ic->brightness = ic->contrast = ic->gamma = 0;   /* picture tuning: levels neutral */
    ic->sharpness = 0;
    ic->despike = MENU_DESPIKE_DEFAULT;               /* the filters on, as in the receiver */
    ic->mono_comb = MENU_MONO_COMB_DEFAULT;
    ic->chroma_smooth = MENU_CHROMA_SMOOTH_DEFAULT;
    ic->weak_adapt = MENU_WEAK_ADAPT_DEFAULT;
    ic->rf_bw = MENU_RF_BW_DEFAULT;                   /* 10 MHz */
    ic->back_down_us = 0;
    ic->cmd_path = cmd_path;
    for (int i = 0; i < 4; i++)
        ic->fds[i] = -1;
    input_open_missing(ic, 0);
    ic->reopen_at = now_us() + 1000000ULL;
}

/* A failed write or close (full /data, I/O error) leaves the last good analog.conf in place. */
static void save_analog_conf(const input_ctl_t *ic)
{
    const char *tmp = ANALOG_CONF_PATH ".tmp";
    FILE *fp = fopen(tmp, "w");
    if (!fp) return;
    int bad = fprintf(fp,
            "conf_v=%d\nband=%c\nch=%d\nstd=%d\nfast_bw=%d\npreset=%d\nauto_level=%d\n"
            "vsign=%d\naspect169=%d\nosd=%d\nsaturation=%d\ndvr_mode=%d\n"
            "brightness=%d\ncontrast=%d\ngamma=%d\nsharpness=%d\ndespike=%d\nmono_comb=%d\n"
            "chroma_smooth=%d\nweak_adapt=%d\nrf_bw=%d\nlow_latency=%d\n",
            ANALOG_CONF_VERSION, k_band_names[ic->band_idx], ic->ch_idx + 1, ic->std_mode,
            ic->fast_bw, ic->preset, ic->auto_level,
            ic->vsign_pos, ic->aspect_16_9, ic->show_osd, ic->saturation, dvr_mode,
            ic->brightness, ic->contrast, ic->gamma, ic->sharpness, ic->despike, ic->mono_comb,
            ic->chroma_smooth, ic->weak_adapt, ic->rf_bw, ic->menu.low_latency) < 0;
    bad |= ferror(fp) != 0;
    bad |= fclose(fp) != 0;
    if (bad || rename(tmp, ANALOG_CONF_PATH)) unlink(tmp);
}

/* For the next start: the renderer reads analog.conf, Settings > Analog reads choice.conf. */
static void save_channel(const input_ctl_t *ic)
{
    save_analog_conf(ic);
    const char *tmp = CHOICE_CONF_PATH ".tmp";
    FILE *fp = fopen(tmp, "w");
    if (!fp) return;
    fprintf(fp, "%d %d\n", ic->band_idx, ic->ch_idx);
    if (fclose(fp) || rename(tmp, CHOICE_CONF_PATH)) unlink(tmp);
}

/* The receiver is on this channel, or has just been asked for it by the caller. */
static void channel_set(input_ctl_t *ic, const char *name, tuned_channel at, unsigned mhz, uint64_t now)
{
    chan_own(&ic->chan, name, mhz, now);
    menu_tuned(&ic->menu, at.band, at.ch);
    hud_tuned(&ic->hud, now);
    if (at.band < 0) return; /* outside the grid: shown, not remembered */
    ic->band_idx = at.band;
    ic->ch_idx = at.ch;
    save_channel(ic);
}

static void channel_set_grid(input_ctl_t *ic, int band, int ch, uint64_t now)
{
    const char name[4] = { k_band_names[band], (char)('1' + ch) };
    channel_set(ic, name, (tuned_channel){ band, ch }, k_ui_mhz[band][ch], now);
}

/* Follow channels picked by a scan or the PC app. live: pictures of one channel arrive. */
static void channel_follow(input_ctl_t *ic, unsigned mhz, int live, uint64_t now)
{
    ui_readings_get(&ic->read);
    const tuned_channel at = ic->read.tuned;
    const scan_hit *tried = &ic->chan.tried;
    char text[24];
    switch (chan_poll(&ic->chan, &ic->read, live, now)) {
    case CHAN_OTHER:
        channel_set(ic, ic->read.name, at, at.band < 0 ? mhz : k_ui_mhz[at.band][at.ch], now);
        break;
    case CHAN_TRY:
        fprintf(stderr, "n3_analog_disp: search, last read: %d%% of lines in sync, %d kHz off\n", ic->read.sync, ic->read.offset_khz);
        hud_tuned(&ic->hud, now);
        send_tune(ic, tried->name, tried->mhz);
        break;
    case CHAN_FOUND:
        fprintf(stderr, "n3_analog_disp: search ends, %d%% of lines in sync, last read %d kHz off\n", ic->chan.best, ic->read.offset_khz);
        channel_set(ic, tried->name, grid_place(tried->name), tried->mhz, now);
        send_tune(ic, tried->name, tried->mhz);
        snprintf(text, sizeof text, "Found %s", tried->name);
        dvr_notify("SEARCH: CHANNEL FOUND", 0, text);
        break;
    case CHAN_BACK:
        hud_tuned(&ic->hud, now);
        send_tune(ic, ic->chan.name, ic->chan.mhz);
        dvr_notify("SCAN: NO CHANNEL FOUND", 0, "No channel found");
        break;
    case CHAN_SCAN_FAILED:
        dvr_notify("SCAN DID NOT FINISH", 1, "The search didn't finish");
        break;
    case CHAN_SAME:
        break;
    }
}

/* A saved brightness / contrast / gamma: kept only on the menu's grid. Older confs have none (neutral). */
static void picture_adj_load(int *out, const char *v)
{
    const int value = atoi(v);
    if (value >= -PICTURE_ADJ_MAX && value <= PICTURE_ADJ_MAX && value % PICTURE_ADJ_STEP == 0) *out = value;
}

/* One menu step of brightness / contrast / gamma, wrapping round at the ends like Colour. */
static int picture_adj_step(int value, int delta)
{
    value += delta * PICTURE_ADJ_STEP;
    if (value > PICTURE_ADJ_MAX) value = -PICTURE_ADJ_MAX;
    if (value < -PICTURE_ADJ_MAX) value = PICTURE_ADJ_MAX;
    return value;
}

/* Menu value of brightness / contrast / gamma: "0", "+5", "-10". */
static void picture_adj_text(char *out, size_t n, int value)
{
    snprintf(out, n, value ? "%+d" : "%d", value);
}

/* At the start, only what differs from the receiver's own defaults (levels 0, the filters on): with an old
 * conf, or none, nothing more is sent than before, and a value a bench script gave the receiver is not undone.
 * A saved despike=0, mono_comb=0, chroma_smooth=0 or weak_adapt=0 is a choice and is sent. */
static void send_picture_tuning(const input_ctl_t *ic)
{
    char cmd[192], *p = cmd;
    const char *const end = cmd + sizeof cmd;
    if (ic->brightness) p += snprintf(p, (size_t)(end - p), "set-brightness %d\n", ic->brightness);
    if (ic->contrast)   p += snprintf(p, (size_t)(end - p), "set-contrast %d\n", ic->contrast);
    if (ic->gamma)      p += snprintf(p, (size_t)(end - p), "set-gamma %d\n", ic->gamma);
    if (ic->sharpness)  p += snprintf(p, (size_t)(end - p), "set-sharpness %d\n", ic->sharpness);
    if (ic->despike != MENU_DESPIKE_DEFAULT)
        p += snprintf(p, (size_t)(end - p), "set-despike %d\n", ic->despike);
    if (ic->mono_comb != MENU_MONO_COMB_DEFAULT)
        p += snprintf(p, (size_t)(end - p), "set-mono-comb %d\n", ic->mono_comb);
    if (ic->chroma_smooth != MENU_CHROMA_SMOOTH_DEFAULT)
        p += snprintf(p, (size_t)(end - p), "set-chroma-smooth %d\n", ic->chroma_smooth);
    if (ic->weak_adapt != MENU_WEAK_ADAPT_DEFAULT)
        p += snprintf(p, (size_t)(end - p), "set-weak-adapt %d\n", ic->weak_adapt);
    if (p != cmd) send_analog_cmd(ic->cmd_path, cmd);
}

static void load_and_apply_analog_conf(input_ctl_t *ic, int cli_band_set, int cli_ch_set)
{
    send_analog_cmd(ic->cmd_path, "renderer-yuv 1\n");
    FILE *fp = fopen(ANALOG_CONF_PATH, "r");
    const int have_conf = fp != NULL;
    int conf_v = 0, saved_preset = -1, saved_rf_bw = 0, saved_chroma = -1;
    char line[64];
    while (fp && fgets(line, sizeof line, fp)) {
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
        } else if (strcmp(k, "conf_v") == 0) {
            conf_v = atoi(v);
        } else if (strcmp(k, "preset") == 0) {
            saved_preset = atoi(v) ? 1 : 0;
        } else if (strcmp(k, "rf_bw") == 0) {
            /* Shown and saved only. Never sent: the receiver reads it at its next start (pick_startup_bw),
             * because a bw change on a live radio is a site=5 trigger (audit P0-5). */
            saved_rf_bw = atoi(v);
        } else if (strcmp(k, "auto_level") == 0) {
            ic->auto_level = atoi(v) ? 1 : 0;
        } else if (strcmp(k, "vsign") == 0) {
            ic->vsign_pos = atoi(v) ? 1 : 0;
        } else if (strcmp(k, "aspect169") == 0) {
            ic->aspect_16_9 = atoi(v) ? 1 : 0;
        } else if (strcmp(k, "low_latency") == 0) {
            const int mode = atoi(v);
            ic->menu.low_latency = mode >= 0 && mode < LOW_LATENCY_MODES ? mode : LOW_LATENCY_STANDARD;
        } else if (strcmp(k, "osd") == 0) {
            ic->show_osd = atoi(v) ? 1 : 0;
        } else if (strcmp(k, "dvr_mode") == 0) {
            if (atoi(v) >= 0 && atoi(v) <= 2) dvr_mode = atoi(v);
        } else if (strcmp(k, "saturation") == 0) {
            int value = atoi(v);
            if (value >= SATURATION_MIN && value <= SATURATION_MAX && value % SATURATION_STEP == 0)
                ic->saturation = value;
        } else if (strcmp(k, "brightness") == 0) {
            picture_adj_load(&ic->brightness, v);
        } else if (strcmp(k, "contrast") == 0) {
            picture_adj_load(&ic->contrast, v);
        } else if (strcmp(k, "gamma") == 0) {
            picture_adj_load(&ic->gamma, v);
        } else if (strcmp(k, "sharpness") == 0) {
            const int value = atoi(v);
            if (value >= 0 && value <= SHARPNESS_MAX) ic->sharpness = value;
        } else if (strcmp(k, "despike") == 0) {
            ic->despike = atoi(v) ? 1 : 0;
        } else if (strcmp(k, "mono_comb") == 0) {
            ic->mono_comb = atoi(v) ? 1 : 0;
        } else if (strcmp(k, "chroma_smooth") == 0) {
            saved_chroma = atoi(v) ? 1 : 0;
        } else if (strcmp(k, "weak_adapt") == 0) {
            ic->weak_adapt = atoi(v) ? 1 : 0;
        }
    }
    if (fp) fclose(fp);
    /* Confs written before conf_v=2 saved the old QUALITY default, not a choice:
     * move them to HYBRID once; conf_v=2 saved chroma_smooth=1 as v0.6.0's default.
     * A saved QUALITY is not restored either: it is the older decoder, kept to compare, and decodes at about
     * 36 fps with lat_us near 40 ms (ANALOG_RESEARCH section 37), so a comparison left on must not become every
     * later session's picture. It still works for the session it is chosen in (Settings > Decoder). */
    if (saved_preset == 1 && conf_v >= 2) ic->preset = 1;
    if (saved_preset == 0 && conf_v >= 2)
        fprintf(stderr, "n3_analog_disp: saved preset=Quality not restored at start (Hybrid; Quality is per session)\n");
    if (conf_v >= 2 && (saved_rf_bw == 4 || saved_rf_bw == 5)) ic->rf_bw = saved_rf_bw;
    if (saved_chroma >= 0 && conf_v >= ANALOG_CONF_VERSION) ic->chroma_smooth = saved_chroma;
    /* Always push the decoder preferences (defaults when there is no conf), so the
     * daemon and this renderer agree from the first frame. Never set-bw here: the
     * receiver has read rf_bw itself before its first bandwidth write. */
    char cmd[256];
    snprintf(cmd, sizeof cmd,
             "set-standard %d\n%sset-preset %d\nset-auto-level %d\n"
             "%sset-ntsc-vflip %d\n%sset-sat %d\nset-low-latency %d\n",
             ic->std_mode,
             ic->fast_bw ? "set-vmode fast\n" : "set-vmode quality\n",
             ic->preset, ic->auto_level,
             k_ant_cmds[menu_antenna(&ic->menu, ic->ant_mode)],
             ic->vsign_pos,
             ic->aspect_16_9 ? "set-aspect 16:9\n" : "set-aspect 4:3\n", ic->saturation, !!ic->menu.low_latency);
    send_analog_cmd(ic->cmd_path, cmd);
    send_picture_tuning(ic);
    fprintf(stderr, "n3_analog_disp: %s %s (std=%d fast=%d preset=%d ant=%s vsign=%d)\n",
            !have_conf ? "defaults, no" : (conf_v >= ANALOG_CONF_VERSION ? "loaded" : "migrated"), ANALOG_CONF_PATH,
            ic->std_mode, ic->fast_bw, ic->preset, k_ant_names[ic->ant_mode], ic->vsign_pos);
}

static void apply_setting(input_ctl_t *ic, menu_setting_t set, int delta)
{
    char cmd[64];
    switch (set) {
    case SET_ASPECT:
        ic->aspect_16_9 = !ic->aspect_16_9;
        send_analog_cmd(ic->cmd_path, ic->aspect_16_9 ? "set-aspect 16:9\n" : "set-aspect 4:3\n");
        break;
    case SET_SATURATION:
        ic->saturation += delta * SATURATION_STEP;
        if (ic->saturation > SATURATION_MAX) ic->saturation = SATURATION_MIN;
        if (ic->saturation < SATURATION_MIN) ic->saturation = SATURATION_MAX;
        snprintf(cmd, sizeof cmd, "set-sat %d\n", ic->saturation);
        send_analog_cmd(ic->cmd_path, cmd);
        break;
    case SET_BW:
        ic->fast_bw = !ic->fast_bw;
        send_analog_cmd(ic->cmd_path, ic->fast_bw ? "set-vmode fast\n" : "set-vmode quality\n");
        break;
    case SET_STANDARD:
        ic->std_mode = (ic->std_mode + 3 + delta) % 3;
        snprintf(cmd, sizeof cmd, "set-standard %d\n", ic->std_mode);
        send_analog_cmd(ic->cmd_path, cmd);
        break;
    case SET_LOW_LATENCY: {
        const int antenna = menu_antenna(&ic->menu, ic->ant_mode);
        ic->menu.low_latency = (ic->menu.low_latency + LOW_LATENCY_MODES + delta) % LOW_LATENCY_MODES;
        send_analog_cmd(ic->cmd_path, ic->menu.low_latency ? "set-low-latency 1\n" : "set-low-latency 0\n");
        if (menu_antenna(&ic->menu, ic->ant_mode) != antenna)
            send_analog_cmd(ic->cmd_path, k_ant_cmds[menu_antenna(&ic->menu, ic->ant_mode)]);
        break;
    }
    case SET_STATUS_LINE:
        ic->show_osd = !ic->show_osd;
        break;
    case SET_FORMAT:
        if (!worker && !avi_active) dvr_mode = (dvr_mode + 3 + delta) % 3;
        break;
    case SET_DECODER:
        ic->preset = !ic->preset;
        snprintf(cmd, sizeof cmd, "set-preset %d\n", ic->preset);
        send_analog_cmd(ic->cmd_path, cmd);
        break;
    case SET_AUTOLEVEL:
        ic->auto_level = !ic->auto_level;
        snprintf(cmd, sizeof cmd, "set-auto-level %d\n", ic->auto_level);
        send_analog_cmd(ic->cmd_path, cmd);
        break;
    case SET_ANTENNA:
        ic->ant_mode = (ic->ant_mode + ANT_MODES + delta) % ANT_MODES;
        send_analog_cmd(ic->cmd_path, k_ant_cmds[ic->ant_mode]);
        break;
    case SET_VSIGN:
        ic->vsign_pos = !ic->vsign_pos;
        snprintf(cmd, sizeof cmd, "set-ntsc-vflip %d\n", ic->vsign_pos);
        send_analog_cmd(ic->cmd_path, cmd);
        break;
    case SET_BRIGHTNESS:
        ic->brightness = picture_adj_step(ic->brightness, delta);
        snprintf(cmd, sizeof cmd, "set-brightness %d\n", ic->brightness);
        send_analog_cmd(ic->cmd_path, cmd);
        break;
    case SET_CONTRAST:
        ic->contrast = picture_adj_step(ic->contrast, delta);
        snprintf(cmd, sizeof cmd, "set-contrast %d\n", ic->contrast);
        send_analog_cmd(ic->cmd_path, cmd);
        break;
    case SET_GAMMA:
        ic->gamma = picture_adj_step(ic->gamma, delta);
        snprintf(cmd, sizeof cmd, "set-gamma %d\n", ic->gamma);
        send_analog_cmd(ic->cmd_path, cmd);
        break;
    case SET_SHARPNESS:
        ic->sharpness = (ic->sharpness + SHARPNESS_MAX + 1 + delta) % (SHARPNESS_MAX + 1);
        snprintf(cmd, sizeof cmd, "set-sharpness %d\n", ic->sharpness);
        send_analog_cmd(ic->cmd_path, cmd);
        break;
    case SET_DESPIKE:
        ic->despike = !ic->despike;
        snprintf(cmd, sizeof cmd, "set-despike %d\n", ic->despike);
        send_analog_cmd(ic->cmd_path, cmd);
        break;
    case SET_MONO_COMB:
        ic->mono_comb = !ic->mono_comb;
        snprintf(cmd, sizeof cmd, "set-mono-comb %d\n", ic->mono_comb);
        send_analog_cmd(ic->cmd_path, cmd);
        break;
    case SET_CHROMA_SMOOTH:
        ic->chroma_smooth = !ic->chroma_smooth;
        snprintf(cmd, sizeof cmd, "set-chroma-smooth %d\n", ic->chroma_smooth);
        send_analog_cmd(ic->cmd_path, cmd);
        break;
    case SET_WEAK_ADAPT:
        ic->weak_adapt = !ic->weak_adapt;
        snprintf(cmd, sizeof cmd, "set-weak-adapt %d\n", ic->weak_adapt);
        send_analog_cmd(ic->cmd_path, cmd);
        break;
    case SET_RF_BW:
        /* For the next Analog start only. The receiver never changes the bandwidth while it streams
         * (CLAUDE.md section 4): set-bw only records the choice, and rf_bw in the conf keeps it. */
        ic->rf_bw = ic->rf_bw == 5 ? 4 : 5;
        snprintf(cmd, sizeof cmd, "set-bw %d\n", ic->rf_bw);
        send_analog_cmd(ic->cmd_path, cmd);
        break;
    case SET_COUNT:
        return;
    }
    save_analog_conf(ic);
}

static void run_action(input_ctl_t *ic, menu_action a)
{
    const uint64_t now = now_us();
    switch (a.act) {
    case ACT_NONE:
        break;
    case ACT_TUNE: {
        channel_set_grid(ic, a.band, a.ch, now);
        send_tune(ic, ic->chan.name, ic->chan.mhz);
        /* Picked in the goggles: say where it went, unless a failure is still on screen. */
        if (!(dvr_notice_text() && dvr_notice_bad)) {
            char now_on[16];
            snprintf(now_on, sizeof now_on, "Now on %s", ic->chan.name);
            dvr_notify("menu tune", 0, now_on);
        }
        break;
    }
    case ACT_SCAN:
        chan_scan(&ic->chan, &ic->read, now);
        send_analog_cmd(ic->cmd_path, "search common\n");
        break;
    case ACT_LEAVE:
        fprintf(stderr, "n3_analog_disp: menu Leave Analog selected\n");
        g_stop = 1;
        break;
    case ACT_RECORD:
        record_control(ic, !worker && !avi_active, dvr_mode);
        break;
    case ACT_SET:
        apply_setting(ic, a.set, a.delta);
        break;
    /* SD scans and clip opens run on the DVR service thread (n3_dvr.h). */
    case ACT_CLIPS_LIST:
        dvr_browse();
        break;
    case ACT_CLIP_STEP:
        if (!worker && !avi_active && !svc_busy() && clip_count)
            selected = (selected + clip_count + (unsigned)a.delta) % clip_count;
        break;
    case ACT_CLIP_PLAY:
        if (clip_count) start_replay(ic);
        else dvr_browse();
        break;
    }
}

static int menu_key_of(unsigned code, menu_key_t *key)
{
    switch (code) {
    case KEY_UP: *key = MK_UP; return 1;
    case KEY_DOWN: *key = MK_DOWN; return 1;
    case KEY_LEFT: *key = MK_LEFT; return 1;
    case KEY_RIGHT: *key = MK_RIGHT; return 1;
    case KEY_ENTER: case KEY_OK: *key = MK_OK; return 1;
    case KEY_BACK: case KEY_ESC: *key = MK_BACK; return 1;
    default: return 0;
    }
}

static void input_poll(input_ctl_t *ic)
{
    if (!guard_alive() || access(PATH_DISP_STOP, F_OK) == 0) {
        g_stop = 1;
        return;
    }
    struct input_event ev;
    uint64_t now = now_us();
    static int guard_inputs;
    if (guard_on && !guard_inputs) {
        /* The UI just attached: its event1..3 are new devices. */
        guard_inputs = 1;
        for (int i = 1; i < 4; i++) {
            if (ic->fds[i] >= 0)
                close(ic->fds[i]);
            ic->fds[i] = -1;
        }
        ic->reopen_at = 0;
    }
    if (now >= ic->reopen_at) {
        input_open_missing(ic, 1);
        ic->reopen_at = now + 1000000ULL;
    }
    /* The joystick counts only while the guard keeps its keys from DJI's own screen. */
    menu_stick(&ic->menu, guard_on && ic->fds[3] >= 0, now);
    menu_tick(&ic->menu, now);
    if (ic->scanning || ic->chan.n_tries) ic->menu.page = MP_CLOSED;
    if (ic->back_down_us > 0 && (now - ic->back_down_us) >= 1200000ULL) {
        fprintf(stderr, "n3_analog_disp: Back held >=1.2s -> exiting Analog to O4\n");
        g_stop = 1;
        return;
    }
    for (int i = 0; i < 4; i++) {
        if (ic->fds[i] < 0) continue;
        ssize_t got;
        while ((got = read(ic->fds[i], &ev, sizeof ev)) == (ssize_t)sizeof ev) {
            if (ev.type != EV_KEY) continue;
            if (ev.value == 1) fprintf(stderr,"Analog input event%d key=%u menu=%d row=%d\n",
                                       i,ev.code,ic->menu.page,ic->menu.row);
            if (playing && ev.value == 1) {
                end_replay();
                if (ev.code == KEY_BACK) ic->back_down_us = now;
                continue;
            }
            menu_key_t key;
            if (!menu_key_of(ev.code, &key)) continue;
            if (key == MK_BACK && ev.value != 2) ic->back_down_us = ev.value ? now : 0; /* held 1.2 s: leave */
            if (ev.value != 1) continue;
            /* Nothing is drawn over the start-up and test pictures, so nothing may act there. */
            if (!ic->live) continue;
            if (ic->scanning || chan_busy(&ic->chan)) {
                if (key == MK_OK) dvr_notify("SCAN STILL RUNNING", 0, "Still searching");
                continue;
            }
            run_action(ic, menu_key(&ic->menu, key, now));
            if (g_stop) return;
        }
        /* A removed device (dji_glasses stopped or restarted) reads ENODEV. */
        if (got < 0 && errno == ENODEV) {
            close(ic->fds[i]);
            ic->fds[i] = -1;
        }
    }
}

/* The receiver's own line at the top has something to show. */
static int strip_visible(const uint32_t *strip)
{
    uint32x4_t alpha = vdupq_n_u32(0);
    for (unsigned i = 0; strip && i < SHM3_OVL_W * SHM3_OVL_H; i += 4)
        alpha = vorrq_u32(alpha, vld1q_u32(strip + i));
    return vmaxvq_u32(alpha) >> 24 != 0;
}

/* A scan step may wait 4 s for the radio, and its card is redrawn every second step. */
#define SCAN_STEP_US 9000000ULL

/* What to draw now. frame_age: how long ago the last picture came. */
static ui_view ui_now(input_ctl_t *ic, const sdr_shm3_t *shm, uint64_t frame_age, uint64_t now)
{
    static const char *const std[3] = { "Auto", "NTSC", "PAL" }, *const ant[ANT_MODES] = { "Auto", "2", "3", "Dual", "Quad" };
    static const char *const fmt[3] = { "MP4 clean", "AVI", "MP4 + HUD" };
    static const char *const sharp[SHARPNESS_MAX + 1] = { "Off", "Low", "Medium", "High" };
    static hud_view hud;
    static char sat[8], trying[32], bright[8], contr[8], gam[8], ant_label[8], left_key[32];
    static const char *names[3];
    /* Bandwidth: the one running now, or the one picked for the next start */
    const int wide_now = ic->read.wide_radio, wide_next = ic->rf_bw == 5;
    const char *const rf_bw = wide_next == wide_now ? (wide_now ? "20 MHz" : "10 MHz")
                            : wide_next ? "20 MHz next start" : "10 MHz next start";
    const char *notice = dvr_notice_text();
    const int scanning = shm->mode == 2u && frame_age < SCAN_STEP_US, searching = scanning || ic->chan.n_tries;
    if (ic->chan.n_tries)
        snprintf(trying, sizeof trying, "Trying %s, %u MHz", ic->chan.tried.name, ic->chan.tried.mhz);
    if (searching) {
        /* The search card or the channel being tried is on screen. */
        hud_tuned(&ic->hud, now);
        hud = (hud_view){ .warn = notice ? WARN_NOTICE : WARN_NONE };
    } else {
        hud = hud_update(&ic->hud, shm->hsync_score, shm->signal_db, frame_age, notice != NULL, now);
    }
    /* The arrow after the dB compares readings of one picture: none while there is none. */
    const int picture = hud.bars > 0 && !hud.gone && !hud.card && !searching;
    if (!picture) ic->trend.n = 0;
    const int trend = picture ? hud_trend_step(&ic->trend, shm->signal_db, now) : 0;
    /* The picture itself says which antennas made it; before the first one, the status file (2 s old at most). */
    const char *const live = shm->mode == 1u ? menu_ant_live(shm->ant_sel, shm->hud_meta) : "";
    const char *const ants = *live ? live : ic->read.ant_active;
    const int ant_kind = menu_ant_label(ic->ant_mode, ants, ant_label);
    snprintf(left_key, sizeof left_key, "%s|%d|%d|%d", ic->chan.name, ic->ant_mode, wide_now, ant_kind);
    const int left_shown = hud_left_shown(&ic->left, left_key, ic->menu.page != MP_CLOSED, hud.bars <= 1, now);
    /* The clips page: up to 3 names; without any, why (recording, reading the SD), or none yet. */
    int clip_pick = 0;
    const unsigned n_clips = clip_window(names, &clip_pick);
    const char *clip_note = n_clips ? NULL : clip_text();
    snprintf(sat, sizeof sat, "%d %%", ic->saturation);
    picture_adj_text(bright, sizeof bright, ic->brightness);
    picture_adj_text(contr, sizeof contr, ic->contrast);
    picture_adj_text(gam, sizeof gam, ic->gamma);
    return (ui_view){
        .menu = &ic->menu, .hud = &hud, .channel = ic->chan.name, .mhz = ic->chan.mhz, .db = shm->signal_db,
        .searching = scanning ? shm->freq_mhz : 0,
        .rec_s = worker ? (int)((now - started) / 1000000u)
               : shm->hud_meta & (1u << 10) ? (int)((shm->hud_meta >> 11) & 0x1fffu) : -1,
        .status_line = ic->show_osd && !menu_low_latency_locked(&ic->menu, SET_STATUS_LINE) && !searching,
        .notice = notice, .notice_bad = notice && dvr_notice_bad,
        .clip_name = { n_clips > 0 ? names[0] : NULL, n_clips > 1 ? names[1] : NULL, n_clips > 2 ? names[2] : NULL },
        .clip_pick = clip_pick, .clip_note = clip_note,
        .tall = !ic->aspect_16_9,
        .picture_adjusted = ic->brightness || ic->contrast || ic->gamma || ic->sharpness || ic->fast_bw || ic->std_mode,
        .filters_on = !!ic->mono_comb + !!ic->weak_adapt +
                      (!ic->menu.low_latency ? !!ic->despike + !!ic->chroma_smooth : 0),
        .hits = scan_hit_bits(ic->read.hits, ic->read.n_hits),
        .batt_pct = ic->read.goggles_pct, .trend = trend, .left_shown = left_shown,
        .ant_label = ant_label, .ants = menu_ants(ic->ant_mode, ants), .wide = wide_now,
        .trying = !scanning && ic->chan.n_tries ? trying : NULL,
        .value = {
            [SET_ASPECT] = ic->aspect_16_9 ? "16:9" : "4:3", [SET_SATURATION] = sat,
            [SET_BW] = ic->fast_bw ? "On" : "Off", [SET_STANDARD] = std[ic->std_mode],
            [SET_STATUS_LINE] = ic->show_osd && !menu_low_latency_locked(&ic->menu, SET_STATUS_LINE) ? "On" : "Off", [SET_FORMAT] = fmt[dvr_mode],
            [SET_LOW_LATENCY] = ic->menu.low_latency == LOW_LATENCY_ULTRA ? "Ultra" : ic->menu.low_latency ? "Standard" : "Off",
            [SET_DECODER] = ic->preset || ic->menu.low_latency ? "Hybrid" : "Quality", [SET_AUTOLEVEL] = ic->auto_level ? "On" : "Off",
            [SET_ANTENNA] = ic->menu.low_latency == LOW_LATENCY_ULTRA ? "Dual" : ant[ic->ant_mode], [SET_VSIGN] = ic->vsign_pos ? "+1" : "-1",
            [SET_BRIGHTNESS] = bright, [SET_CONTRAST] = contr, [SET_GAMMA] = gam,
            [SET_SHARPNESS] = sharp[ic->sharpness], [SET_DESPIKE] = ic->despike && !ic->menu.low_latency ? "On" : "Off",
            [SET_MONO_COMB] = ic->mono_comb ? "On" : "Off",
            [SET_CHROMA_SMOOTH] = ic->chroma_smooth && !ic->menu.low_latency ? "On" : "Off", [SET_WEAK_ADAPT] = ic->weak_adapt ? "On" : "Off",
            [SET_RF_BW] = rf_bw,
        },
        .anim_ms = (unsigned)(now / 1000u),
    };
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "--avc-test"))
        _exit(avc_run(1, 1, 0));
    if (argc == 4 && !strcmp(argv[1], "--avc"))
        _exit(avc_run(0, atoi(argv[2]), atoi(argv[3])));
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

    if (!synth_test) n3_lcd_start();

    /* Pin display thread to Core 3 (isolated from USB Core 0 & CVBS decode Cores 1-2) + SCHED_FIFO prio 20 */
    {
        cpu_set_t cpuset;
        CPU_ZERO(&cpuset);
        CPU_SET(3, &cpuset);
        int aff_rc = sched_setaffinity(0, sizeof cpuset, &cpuset);
        int rt_rc = display_thread_sched(1);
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
    /* Every push goes through the counter (inflight= / recyc_us= on the shm3: line), unchanged otherwise. */
    real_disp_push = disp_push;
    disp_push = disp_push_counted;

    static duss_hal_dev_desc_t devs[3];
    devs[0] = (duss_hal_dev_desc_t){ "/dev/ion0", attach_ion, detach_ion, NULL };
    devs[1] = (duss_hal_dev_desc_t){ "/dev/dji_display", attach_disp, detach_disp, NULL };
    devs[2] = (duss_hal_dev_desc_t){ NULL, NULL, NULL, NULL };

    int rc = hal_init(devs);
    if (rc != 0) { fprintf(stderr, "hal_init ret=%d\n", rc); _exit(1); }

    uint32_t zero = 0;
    void *ion = NULL, *disp_dev = NULL, *disp_inst = NULL;
    if (dev_open("/dev/ion0", &zero, &ion) != 0 || dev_start(ion, &zero) != 0) {
        fprintf(stderr, "ion open/start failed\n");
        _exit(1);
    }
    if (dev_open("/dev/dji_display", &zero, &disp_dev) != 0 || disp_open(disp_dev, &disp_inst, 0) != 0) {
        fprintf(stderr, "disp open failed\n");
        _exit(1);
    }

    int8_t plane = PLANE_VIDEO0;
    rc = disp_acquire(disp_inst, ACQUIRE_MODE_DISP, &plane);
    if (rc != 0 || plane != PLANE_VIDEO0) { fprintf(stderr, "VIDEO0 acquire plane=%d ret=%d\n", plane, rc); _exit(1); }

    duss_disp_blend_t bl;
    memset(&bl, 0, sizeof bl);
    bl.enable = 1;
    bl.glb_alpha_en = 1;
    bl.glb_alpha_val = 255;
    bl.order = 0;
    rc = disp_blend(disp_inst, plane, &bl);
    if (rc != 0) { fprintf(stderr, "disp_blend ret=%d\n", rc); _exit(1); }

    int (*reg_cb)(void *, int8_t, void *, void *) =
        must_sym(h_hal, "duss_hal_display_register_frame_cycle_callback");
    if (!reg_cb || reg_cb(disp_inst, plane, (void *)recycle_frame, NULL)) {
        fprintf(stderr, "VIDEO0 recycle callback registration failed\n");
        _exit(1);
    }
    /* exp_vsync / exp_race: looked up here, called only when a flag file asks for it */
    g_vs_wait = (fn_disp_wait_sync_t)dlsym(h_hal, "duss_hal_display_wait_sync_signal");
    g_vs_timing_get = (fn_disp_timing_get_t)dlsym(h_hal, "duss_hal_display_timing_detail_get");
    g_vs_inst = disp_inst;
    if (n3_lcd) {
        int (*vsync_cb)(void *, int8_t, void *, void *) =
            dlsym(h_hal, "duss_hal_display_register_vsync_callback");
        if (!vsync_cb || vsync_cb(disp_inst, plane, (void *)n3_lcd_vsync, NULL))
            fprintf(stderr, "LCDPHASE VSYNC unavailable\n");
    }
    void *ion_mem[NBUFS] = {0}, *ion_va[NBUFS] = {0};
    const size_t buf_bytes = DISP_STRIDE * ((DISP_H + 15) & ~15) * 3 / 2 + 4096u;
    for (int i = 0; i < NBUFS; i++) {
        if (mem_alloc(ion, &ion_mem[i], buf_bytes, 0x80, 0, 0) != 0 ||
            mem_map(ion_mem[i], &ion_va[i]) != 0) {
            fprintf(stderr, "VIDEO0 NV12 ION alloc/map [%d] failed\n", i);
            _exit(1);
        }
        desc[i] = calloc(1, FRM_DESC_SZ);
        if (!desc[i]) {
            fprintf(stderr, "calloc(FRM_DESC_SZ) [%d] failed\n", i);
            _exit(1);
        }
        PUT_PTR(desc[i], 0x20, ion_mem[i]);
        PUT_U32(desc[i], 0x28, DUSS_FMT_NV12);
        PUT_U32(desc[i], 0x38, DISP_W);
        PUT_U32(desc[i], 0x3c, DISP_H);
        PUT_U32(desc[i], 0x40, DISP_STRIDE);
        PUT_U32(desc[i], 0x4c, DISP_H);
        PUT_U32(desc[i], 0x50, (uint32_t)(DISP_STRIDE * DISP_H));
        PUT_U32(desc[i], 0x5c, DISP_STRIDE);
        PUT_U32(desc[i], 0x60, DISP_STRIDE * DISP_H);
        PUT_U32(desc[i], 0x68, DISP_H / 2);
        PUT_U32(desc[i], 0x6c, DISP_STRIDE * DISP_H / 2);
        PUT_U32(desc[i], 0xb0, 2);
    }

    fprintf(stderr, "n3_analog_disp: plane=%d 1920x1080 NV12 ready (mode=%s)\n",
            plane, synth_test ? "synth-test" : shm_path);

    input_ctl_t ic = {0};
    ic.read.goggles_pct = -1; /* no battery reading yet: none drawn, not "0 %" */
    input_init(&ic, cmd_path, init_band, init_ch, !no_osd);
    menu_init(&ic.menu, ic.band_idx, ic.ch_idx, now_us());
    if (!synth_test) {
        load_and_apply_analog_conf(&ic, cli_band_set, cli_ch_set);
        ui_reader_start();
    }
    menu_tuned(&ic.menu, ic.band_idx, ic.ch_idx);

    uint32_t *work_canvas = malloc(CANVAS_W * CANVAS_H * 4);
    if (!work_canvas) {
        fprintf(stderr, "malloc(work_canvas) failed\n");
        _exit(1);
    }
    helper_cores_read();
    prestage_par_read();
    if (!render_helpers_start()) fprintf(stderr, "NV12 using single-thread fallback\n");
    uint64_t t_start = now_us();
    uint64_t t_report = t_start;
    uint32_t frames = 0;
    double cur_fps = 0.0;
    static ui_list ui;    /* the menu and HUD of the frame being made */
    static struct ui_cache status_cache; /* its status line, from earlier frames */
    uint64_t blit_us = 0, scale_us = 0, prestage_us = 0;
    uint64_t blit_max = 0, work_max = 0, pre_since = 0;   /* slowest frame of the window */

    if (synth_test) {
        while (!g_stop) {
            input_poll(&ic);
            render_synth_frame(work_canvas, frames);
            if (!no_osd) {
                char osd[96];
                snprintf(osd, sizeof osd, "Test picture | %.1f fps | Hold Back to leave", cur_fps);
                ui_banner(&ui, osd);
            }
            int slot = next_surface(frames);
            render_nv12(work_canvas, CANVAS_H, CANVAS_W, NULL, &ui, ion_va[slot]);
            if (disp_push(disp_inst, plane, desc[slot])) {
                fprintf(stderr, "VIDEO0 synth push failed\n");
                _exit(1);
            }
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
    shm_link link = {0};
    uint64_t t_wait_osd = 0, daemon_check = t_start + WAIT_DAEMON_GRACE_US;
    uint32_t surf_seq = 0;
    const char *outdated = NULL;
    if (wait_menu_outdated(VENDOR_STAMP_PATH, DATA_STAMP_PATH)) {
        outdated = "Menu files out of date - run Update in PC app";
        fprintf(stderr, "n3_analog_disp: %s and %s differ\n", VENDOR_STAMP_PATH, DATA_STAMP_PATH);
    }
    while (!g_stop) {
        char status[96];
        const char *last_word = NULL; /* why Analog ends without a picture */
        input_poll(&ic);
        if (g_stop) {
            /* The receiver gave up: it left the reason and asked for the end with disp_stop.
             * Any other stop has no error message and ends at once. */
            if (!g_signal && access(PATH_DISP_STOP, F_OK) == 0 && wait_status(RF_POPUP_PATH, status, sizeof status)) {
                g_stop = 0; /* next_surface() leaves when it is set; a signal sets it again */
                last_word = status;
            } else break;
        } else if (shm_attach(shm_path, &link) > 0) break;
        uint64_t now = now_us();
        if (!last_word && now >= daemon_check) {
            daemon_check = now + 500000ULL;
            if (wait_daemon_gone(DAEMON_PID_PATH) && access(shm_path, F_OK) != 0)
                last_word = "Receiver stopped - returning to O4";
        }
        if (duration_sec > 0 && (now - t_start) >= (uint64_t)duration_sec * 1000000ULL) {
            fprintf(stderr, "n3_analog_disp: timed out waiting for %s\n", shm_path);
            _exit(0);
        }
        if (last_word || ((now - t_start) >= 1000000ULL && (now - t_wait_osd) >= 500000ULL)) {
            t_wait_osd = now;
            memset(work_canvas, 0, CANVAS_W * CANVAS_H * sizeof(uint32_t));
            char msg[64];
            if (last_word) {
                fprintf(stderr, "n3_analog_disp: no picture: %s\n", last_word);
            } else {
                snprintf(msg, sizeof msg, "Analog %c%d, %u MHz | Hold Back to leave",
                         k_band_names[ic.band_idx], ic.ch_idx + 1, (unsigned)k_ui_mhz[ic.band_idx][ic.ch_idx]);
            }
            ui_banner(&ui, last_word ? last_word : msg);
            if (!last_word) {
                wait_status(RF_POPUP_PATH, status, sizeof status);
                ui_banner_above(&ui, access(shm_path, F_OK) == 0 ? "Starting the picture"
                                     : status[0] ? status : "Starting the receiver", UI_FG);
            }
            if (outdated) ui_banner_above(&ui, outdated, UI_PICK);
            int slot = next_surface(surf_seq++);
            render_nv12(work_canvas, CANVAS_H, CANVAS_W, NULL, &ui, ion_va[slot]);
            (void)disp_push(disp_inst, plane, desc[slot]);
            if (last_word) {
                for (const uint64_t until = now_us() + WAIT_LAST_WORD_US; !g_signal && now_us() < until; ) usleep(50000);
                _exit(0);
            }
        }
        usleep(50000);
    }
    if (g_stop || !link.shm) _exit(0);
    sdr_shm3_t *shm = link.shm;
    fprintf(stderr, "n3_analog_disp: mapped SHM3 %s in %s (magic=0x%08x commit=%u)\n", shm_path,
            link.st.st_size >= (off_t)sizeof(sdr_shm3_t) ? "the file" : "memory", shm->magic, shm->commit_seq);
    /* A stream that stops committing (radio reset, daemon restart) must not leave the
     * last field frozen on VIDEO0 as if it were live: after STALE_FRAME_US without a
     * new frame, show grey with the HUD and menu, which stay usable, and check
     * whether the daemon re-created the SHM file under a new inode (audit P0-9). */
    const uint64_t STALE_FRAME_US = 150000ULL;
    uint64_t last_frame_us = now_us(), last_stale_draw_us = 0, last_inode_check_us = 0;

    uint32_t last_commit = 0;
    uint32_t last_report_frames = 0;
    int pending_slot = -1;
    yuv_stage_t staged;
    memset(&staged, 0, sizeof staged);
    int ui_rows = PRESTAGE_ROWS; /* display rows above the menu and HUD of the last frame */
    int live_low_latency = -1;
    uint32_t lcd_mhz = 0; /* the channel the LCD's phase belongs to */
    ultra_hold weak_hold = {0};
    int ultra_is_held = 0; /* Ultra runs as Standard: weak signal (n3_beam.h) */
    const int no_ultra_hold = access("/data/local/tmp/odji/no_ultra_hold", F_OK) == 0; /* for the bench */
    int picture_only = 0; /* the last frame had no menu, message or card: only then Beam may run */
    channel_set_grid(&ic, ic.band_idx, ic.ch_idx, now_us());
    ic.live = 1;
    exp_disp_latest_update();
    beam_replace_update();
    exp_vsync_update();
    uint32_t restage_n = 0;   /* restage=: YUV frames scaled from row 0 at commit (nothing usable staged) */
    while (!g_stop) {
        avi_active = !!(shm->hud_meta & (1u << 10));
        avi_error = !!(shm->hud_meta & (1u << 28));
        int was_playing = playing;
        ic.scanning = shm->mode == 2u && now_us() - last_frame_us < SCAN_STEP_US;
        input_poll(&ic);
        if (g_stop) break;
        const int ultra = ic.menu.low_latency == LOW_LATENCY_ULTRA;
        if (!ultra || no_ultra_hold) {
            weak_hold = (ultra_hold){0};
            ultra_is_held = 0;
        } else if (!playing && !ic.scanning) {
            const uint64_t t = now_us();
            const int held = ultra_held(&weak_hold, ic.hud.tuned_at, video_locked(shm) && t - last_frame_us < STALE_FRAME_US,
                                        shm->signal_db, ic.menu.page != MP_CLOSED, t);
            if (held != ultra_is_held)
                fprintf(stderr, "beam: %s (%d dB, sync %u%%)\n", held ? "weak signal, as Standard for now" : "signal good again, Ultra",
                        shm->signal_db, shm->hsync_score);
            ultra_is_held = held;
        }
        const int beam_on = ultra && !ultra_is_held;
        n3_lcd_want_beam(beam_on, ic.menu.page != MP_CLOSED);
        if (live_low_latency != !!ic.menu.low_latency) {
            live_low_latency = !!ic.menu.low_latency;
            n3_lcd_enable(0);
            for (int par = 0; par < 2; ++par) {
                yuv_geom[par].hlinear = yuv_geom[par].vlinear = live_low_latency;
                yuv_geom[par].height = 0; /* regenerate the taps for the same input dimensions */
            }
            staged.gen = 0;
            race_held = live_low_latency;
        }
        if (was_playing && !playing) {
            t_report = now_us();
            last_report_frames = frames;
            blit_us = scale_us = prestage_us = 0;
            blit_max = work_max = 0;
            staged.gen = 0;
        }
        dvr_poll(&ic);
        if (playing) {
            if (g_rc.surf >= 0) {   /* exp_race: that surface is on VIDEO0 already; the clip takes a fresh one */
                if (pending_slot == g_rc.surf) pending_slot = -1;
                g_rc.surf = -1;
                g_rc.aborts++;
            }
            if (duration_sec > 0 && now_us() - t_start >= (uint64_t)duration_sec * 1000000ULL) break;
            n3_lcd_enable(0); /* a clip plays at the stock 60 Hz */
            if (n3_lcd_quiet()) { usleep(1000); continue; }
            const uint64_t now = now_us();
            if (now < next_frame) {
                const uint64_t wait = next_frame - now;
                usleep(wait < 5000 ? (useconds_t)wait : 5000);
                continue;
            }
            /* Behind the clip's clock: decode, don't draw (issue #46, replay_pace in n3_play.h). */
            const int show = replay_pace(now, &next_frame, replay_period, &replay_dropped);
            if (show && pending_slot < 0) pending_slot = next_surface(surf_seq++);
            ui_banner(&ui, "Playing a clip | Any key: live picture");
            const play_overlay banner = { play_ui_on_row, ui_compose, &ui };
            unsigned delay = 0;
            const int got = replay_frame(&player, show, work_canvas, show ? ion_va[pending_slot] : NULL,
                                         DISP_STRIDE, &banner, &delay);
            if (!got) {
                end_replay();
                staged.gen = 0;
                t_report = now_us();
                last_report_frames = frames;
                blit_us = scale_us = prestage_us = 0;
                blit_max = work_max = 0;
                continue;
            }
            next_frame += delay;
            replay_period = delay;
            if (!show) continue;
            /* MP4 is already in the surface at 1920x1080 with the banner; AVI is 640x360. */
            if (got == 1) render_nv12(work_canvas, CANVAS_H, CANVAS_W, NULL, &ui, ion_va[pending_slot]);
            if (disp_push(disp_inst,plane,desc[pending_slot])) break;
            pending_slot = -1;
            staged.gen = 0;
            continue;
        }
        channel_follow(&ic, shm->freq_mhz, shm->mode == 1u && now_us() - last_frame_us < 1000000u, now_us());
        if (shm->mode == 1u && shm->freq_mhz != lcd_mhz) {
            lcd_mhz = shm->freq_mhz;
            n3_lcd_retuned();
        }
        if (n3_lcd_quiet()) {
            /* Drop the fields of a timing change; the LCD holds the last picture. */
            const uint32_t seq = __atomic_load_n(&shm->commit_seq, __ATOMIC_ACQUIRE);
            if (shm->mode != 2u && seq != last_commit) { last_commit = seq; last_frame_us = now_us(); } /* a scan card stays due */
            staged.gen = 0; staged.done_y = 0;
            usleep(1000);
            continue;
        }
        if (pending_slot < 0) pending_slot = next_surface(surf_seq++);
        uint32_t cur_commit = __atomic_load_n(&shm->commit_seq, __ATOMIC_ACQUIRE);
        int sent = 0; /* this field by Beam (beam_send) */
        beam_times by_beam = {0};
        if (cur_commit == last_commit) {
            uint32_t cur_pub = __atomic_load_n(&shm->pub_seq, __ATOMIC_ACQUIRE);
            const uint64_t pre0 = prestage_us;
            /* Recording does not matter here: both formats copy the receiver's complete field, never this surface. */
            const int early = beam_on && picture_only && ic.menu.page == MP_CLOSED && !ic.scanning && !g_dl.cap && g_rc.surf < 0 &&
                              shm->mode == 1u && beam_sync(&beam, video_locked(shm)) && n3_lcd_beam_ready(now_us()) &&
                              beam.decided != __atomic_load_n(&shm->slot[__atomic_load_n(&shm->build_slot, __ATOMIC_ACQUIRE) % SHM3_NSLOTS].gen, __ATOMIC_ACQUIRE);
            if (race_replaced(shm, last_commit)) {   /* exp_race: the raced field was dropped before its commit */
                if (pending_slot == g_rc.surf) pending_slot = next_surface(surf_seq++);
                g_rc.surf = -1;
                g_rc.aborts++;
                staged.gen = 0; staged.done_y = 0;
            }
            prestage_us += try_prestage_yuv(shm, ic.aspect_16_9,
                                            early ? beam_first_rows(shm, ic.aspect_16_9, ui_rows) : ui_rows,
                                            ion_va[pending_slot], &staged, g_rc.surf >= 0 ? g_rc.gen : 0u, g_rc.slot);
            if (!early && !g_race.on && !g_dl.cap)
                prestage_us += tail_follow(shm, last_commit, ic.aspect_16_9, ui_rows, ion_va[pending_slot], &staged);
            if (early && staged.gen && staged.gen != beam.decided &&
                staged.done_y == beam_first_rows(shm, ic.aspect_16_9, ui_rows) &&
                staged.h == 240u && (staged.fmt & SHM3_FMT_FIELD)) {
                sent = beam_send(shm, last_commit, &staged, disp_inst, plane, pending_slot, ion_va[pending_slot], &by_beam);
                n3_lcd_trouble(beam.trouble);
                prestage_us += by_beam.work;
                if (sent) { pending_slot = -1; staged.gen = 0; staged.done_y = 0; }
                if (sent < 0) { last_commit = cur_commit - 1u; continue; } /* show the newest complete field */
            }
            pre_since += prestage_us - pre0;
            if (g_race.on) {
                const uint64_t tn = now_us();
                race_track(&staged, tn);
                race_decide(disp_inst, plane, pending_slot, tn);
            }
            cur_commit = __atomic_load_n(&shm->commit_seq, __ATOMIC_ACQUIRE);
            if (cur_commit == last_commit &&
                __atomic_load_n(&shm->pub_seq, __ATOMIC_ACQUIRE) == cur_pub) {
                struct timespec ts = { 0, 40000000 }; /* 40 ms */
                if (g_race.on && g_rc.wake_us) {   /* exp_race: wake at the next decide point as well */
                    const uint64_t tn = now_us();
                    const uint64_t w = g_rc.wake_us > tn ? g_rc.wake_us - tn : 0u;
                    if (w < 40000u) ts.tv_nsec = (long)(w * 1000u);
                }
                syscall(SYS_futex, (uint32_t *)&shm->pub_seq, FUTEX_WAIT, cur_pub, &ts, NULL, 0);
                /* Draw a new field at once: one more turn of this loop takes 0.1 ms, and it is
                 * taken after every push and every other strip anyway. */
                cur_commit = __atomic_load_n(&shm->commit_seq, __ATOMIC_ACQUIRE);
            }
            if (cur_commit == last_commit) {
                uint64_t now = now_us();
                if (duration_sec > 0 && (now - t_start) >= (uint64_t)duration_sec * 1000000ULL) break;
                if (now - last_inode_check_us >= 500000ULL) {
                    last_inode_check_us = now;
                    if (shm_attach(shm_path, &link) > 0) {
                        shm = link.shm;
                        last_commit = 0;
                        staged.gen = 0; staged.done_y = 0;
                        fprintf(stderr, "n3_analog_disp: SHM3 re-created; re-mapped %s\n", shm_path);
                        continue;
                    }
                }
                const uint64_t stale_after = shm->mode == 2u ? SCAN_STEP_US : STALE_FRAME_US;
                if (now - last_frame_us >= stale_after && now - last_stale_draw_us >= 100000ULL) {
                    last_stale_draw_us = now;
                    if (g_rc.surf >= 0) {   /* exp_race: no commit came for the raced field */
                        if (pending_slot == g_rc.surf) pending_slot = next_surface(surf_seq++);
                        g_rc.surf = -1;
                        g_rc.aborts++;
                    }
                    staged.gen = 0; staged.done_y = 0;
                    for (unsigned i = 0; i < CANVAS_W * CANVAS_H; i++) work_canvas[i] = 0xff101010u;
                    const ui_view view = ui_now(&ic, shm, now - last_frame_us, now);
                    ui_draw(&ui, &view);
                    render_nv12(work_canvas, CANVAS_H, CANVAS_W, NULL, &ui, ion_va[pending_slot]);
                    if (disp_push(disp_inst, plane, desc[pending_slot])) break;
                    pending_slot = -1;
                }
                continue;
            }
        }
        last_commit = cur_commit;
        if (shm->magic != SDR_SHM3_MAGIC) { staged.gen = 0; staged.done_y = 0; continue; }
        last_frame_us = now_us();
        if (sent) last_frame_us = by_beam.seen;
        uint32_t sidx = __atomic_load_n(&shm->active_slot, __ATOMIC_ACQUIRE) % SHM3_NSLOTS;
        const sdr_shm3_slot_t *sl = &shm->slot[sidx];
        uint32_t sgen = __atomic_load_n(&sl->gen, __ATOMIC_ACQUIRE);
        uint32_t sw = sl->w, sh = sl->h, sstride = sl->stride, sfmt = sl->fmt;
        const uint64_t sts = sl->ts_us;   /* set before the commit: stable until the slot is two commits old */
        if (sw == 0 || sh == 0 || sw > SHM3_MAX_W || sh > SHM3_MAX_H ||
            sstride < sw || sstride > SHM3_MAX_W ||
            (uint64_t)sh * (uint64_t)sstride > (uint64_t)SHM3_MAX_W * (uint64_t)SHM3_MAX_H) {
            staged.gen = 0; staged.done_y = 0;
            continue;
        }

        const int lcd_field = live_low_latency && video_locked(shm) &&
                              (sfmt & SHM3_FMT_FIELD) && sh == 240u;
        if (beam_on) beam_field(&beam, sgen, live_low_latency && (sfmt & SHM3_FMT_FIELD) && sh == 240u, video_locked(shm), sts, last_frame_us);
        const ui_view view = ui_now(&ic, shm, 0, now_us());
        /* The receiver's strip holds its own recording time; the HUD shows that already. */
        const uint32_t *strip = (shm->hud_meta & (1u << 10)) ? NULL : shm->ovl;
        uint64_t start_blit = now_us(), frame_scale = 0;
        ui_draw(&ui, &view);
        if (view.status_line) ui_cache_find(&status_cache, &ui);
        picture_only = beam_on && !ui.areas && !strip_visible(strip);
        if (sent) { /* on the LCD already */
            if (lcd_field) { n3_lcd_enable(1); n3_lcd_submitted(0, sts); }
            const uint64_t tail = by_beam.finished - by_beam.seen;
            scale_us += tail;
            blit_us += tail;
            if (tail > blit_max) blit_max = tail;
            if (tail + pre_since > work_max) work_max = tail + pre_since;
            pre_since = 0;
            n3_lat_add(&g_lat, sts, by_beam.finished);
            frames++;
            goto report;
        }
        int slot = pending_slot;
        pending_slot = -1;
        /* the staged rows are this field's (same build slot and generation) */
        const int same_field = (sfmt & SHM3_FMT_YUV) && staged.gen != 0u && staged.gen == sgen && staged.slot == sidx;
        int raced = g_rc.surf >= 0 && g_rc.surf == slot;
        if (raced && !same_field) {
            /* exp_race: the surface on VIDEO0 holds another field; this one is drawn into a fresh surface */
            raced = 0;
            g_rc.surf = -1;
            g_rc.aborts++;
            slot = next_surface(surf_seq++);
        }
        g_rc.strip_on = 1;   /* exp_race: only after a YUV frame without the receiver's strip */
        if (sfmt & SHM3_FMT_YUV) {
            if (sw != CANVAS_W) _exit(1);
            int staged_ok = (staged.gen != 0u && staged.gen == sgen && staged.slot == sidx &&
                             staged.w == sw && staged.h == sh && staged.stride == sstride &&
                             staged.fmt == sfmt && staged.aspect == ic.aspect_16_9);
            live_overlay overlay = { .strip = { .canvas = work_canvas }, .ui = &ui };
            ui_rows = overlay_first_row(ui.area, ui.areas, prestage_rows(shm));
            if (staged_ok && staged.done_y - ui_rows > RESTAGE_MAX) staged_ok = 0;
            int y_from = staged_ok ? staged.done_y : 0;
            if (!staged_ok) restage_n++;
            if (strip_visible(strip)) {
                memcpy(work_canvas, strip, SHM3_OVL_W * SHM3_OVL_H * sizeof *work_canvas);
                overlay.strip.rect[overlay.strip.count++] = (overlay_rect){0, SHM3_OVL_H, 0, SHM3_OVL_W};
            }
            g_rc.strip_on = overlay.strip.count != 0u;
            const uint64_t start_scale = now_us();
            render_yuv_finish(shm->pixels[sidx], sh, sstride, sfmt, ic.aspect_16_9,
                              ion_va[slot], &overlay, y_from, !staged_ok, 1);
            frame_scale = now_us() - start_scale;
            scale_us += frame_scale;
        } else {
            if (view.searching) {
                /* Our card replaces the receiver's, which is drawn at 640x360. */
                for (unsigned i = 0; i < CANVAS_W * CANVAS_H; i++) work_canvas[i] = 0xff101010u;
                render_nv12(work_canvas, CANVAS_H, CANVAS_W, NULL, &ui, ion_va[slot]);
            } else if (!(sfmt & SHM3_FMT_UI) && sw == CANVAS_W && ic.aspect_16_9) {
                render_nv12(shm->pixels[sidx], sh, sstride, strip, &ui, ion_va[slot]); /* keeps every picture line */
            } else {
                resample_shm3_to_640x360(shm->pixels[sidx], sw, sh, sstride, strip,
                                         ic.aspect_16_9, (sfmt & SHM3_FMT_UI), work_canvas);
                render_nv12(work_canvas, CANVAS_H, CANVAS_W, NULL, &ui, ion_va[slot]);
            }
        }
        staged.gen = 0; staged.done_y = 0;
        const uint64_t frame_blit = now_us() - start_blit, frame_work = frame_scale + pre_since;
        blit_us += frame_blit;
        pre_since = 0;
        if (frame_blit > blit_max) blit_max = frame_blit;
        if (frame_work > work_max) work_max = frame_work;
        if (g_race.on) race_field_end(!!(sfmt & SHM3_FMT_YUV), same_field, raced, sts, start_blit + frame_blit);
        /* exp_race: a raced surface has been on VIDEO0 since its push; its last rows are in now, no second push */
        if (!raced) {
            if (g_dl.cap) {
                /* exp_disp_latest: never stack a frame behind one already queued in VOP (n3_disp_policy.h) */
                const uint64_t w0 = now_us();
                n3_dp_action act;
                for (;;) {
                    const int32_t depth = (int32_t)(pushed_seq - __atomic_load_n(&recycled, __ATOMIC_ACQUIRE));
                    const int newer = __atomic_load_n(&shm->commit_seq, __ATOMIC_ACQUIRE) != last_commit;
                    act = n3_dp_decide(g_dl, depth, newer, now_us() - w0, g_dl_consec);
                    if (act != N3_DP_WAIT || g_stop) break;
                    usleep(200);
                }
                g_dl_wait_us += now_us() - w0;
                if (act == N3_DP_DROP) {
                    g_dl_drops++;
                    g_dl_consec++;
                    pending_slot = slot;   /* never pushed: the next field is drawn into the same surface */
                    continue;
                }
                g_dl_consec = 0;
            }
            if (shm->mode != 2u && n3_lcd_quiet()) { /* the change came while this field was drawn */
                pending_slot = slot;
                continue;
            }
            if (beam_on && beam_skip(&beam, sgen)) {
                pending_slot = slot;   /* never pushed: the next field is drawn into the same surface */
                continue;
            }
            if (lcd_field) n3_lcd_enable(1);
            uint64_t lcd_submit = now_us();
            rc = disp_push(disp_inst, plane, desc[slot]);
            if (!rc && lcd_field) n3_lcd_submitted(lcd_submit, sts);
            if (rc) {
                fprintf(stderr, "VIDEO0 NV12 push failed ret=%d\n", rc);
                _exit(1);
            }
            if (g_vs_want) vsync_note_push(now_us());
        }
        n3_lat_add(&g_lat, sts, now_us());
        if (view.status_line) ui_cache_build(&status_cache);
        frames++;

report:;
        uint64_t now = now_us();
        if (duration_sec > 0 && (now - t_start) >= (uint64_t)duration_sec * 1000000ULL) break;
        if (now - t_report >= 2000000ULL) {
            cur_fps = (double)(frames - last_report_frames) * 1e6 / (double)(now - t_report);
            unsigned nrep = (unsigned)(frames - last_report_frames);
            unsigned avg_blit = (unsigned)(blit_us / nrep);
            unsigned avg_scale = (unsigned)(scale_us / nrep);
            unsigned avg_work = (unsigned)((scale_us + prestage_us) / nrep);
            blit_us = scale_us = prestage_us = 0;
            const unsigned max_blit = (unsigned)blit_max, max_work = (unsigned)work_max;
            blit_max = work_max = 0;
            last_report_frames = frames;
            /* Phase 0: frames VIDEO0 held after each push (mean), and push-to-recycle time (mean) */
            const uint32_t n_rec = __atomic_exchange_n(&recyc_n, 0u, __ATOMIC_RELAXED);
            const uint64_t rec_sum = __atomic_exchange_n(&recyc_us_sum, 0, __ATOMIC_RELAXED);
            const uint64_t rec_min = __atomic_exchange_n(&recyc_min_us, UINT64_MAX, __ATOMIC_RELAXED);
            const double inflight = inflight_n ? (double)inflight_sum / (double)inflight_n : 0.0;
            inflight_sum = 0;
            inflight_n = 0;
            uint32_t lat50 = 0, lat95 = 0;
            n3_lat_report(&g_lat, &lat50, &lat95);   /* capture (field arrival) to push, this window */
            char dl[96] = "";   /* only with exp_disp_latest on: the default line is unchanged */
            char vs[224] = "";  /* only with exp_vsync / exp_race on */
            if (g_vs_want) {
                uint64_t vl = 0;
                uint32_t vp = 0, q50 = 0, q95 = 0;
                const int vok = vsync_grid(now, &vl, &vp);
                n3_lat_report(&g_vsq, &q50, &q95);
                int k = snprintf(vs, sizeof vs, " vs_ok=%d vs_p_us=%u vs_jit_us=%u vs_n=%u vs_bad=%u vs_err=%u q_us=%u/%u",
                                 vok, (unsigned)vp, (unsigned)__atomic_exchange_n(&g_vs_jit, 0u, __ATOMIC_RELAXED),
                                 (unsigned)__atomic_load_n(&g_vs_n, __ATOMIC_RELAXED),
                                 (unsigned)__atomic_load_n(&g_vs_bad, __ATOMIC_RELAXED),
                                 (unsigned)__atomic_load_n(&g_vs_err, __ATOMIC_RELAXED), (unsigned)q50, (unsigned)q95);
                if (g_race.on && k > 0 && (size_t)k < sizeof vs)
                    snprintf(vs + k, sizeof vs - (size_t)k, " race=%u race_late=%u race_abort=%u field_us=%u",
                             (unsigned)g_rc.n, (unsigned)g_rc.late, (unsigned)g_rc.aborts, (unsigned)g_rc.field_us);
            }
            g_rc.n = g_rc.late = g_rc.aborts = 0;
            if (g_dl.cap)
                snprintf(dl, sizeof dl, " exp_dl=%u/%u drop_late=%u dl_wait_us=%u", (unsigned)g_dl.cap,
                         (unsigned)g_dl.wait_us, (unsigned)g_dl_drops,
                         (unsigned)(g_dl_wait_us / (nrep + g_dl_drops)));
            g_dl_drops = 0;
            g_dl_wait_us = 0;
            fprintf(stderr, "shm3: frames=%u fps=%.1f %ux%u freq=%uMHz rssi=%ddB hsync=%u%% mode=%u blit_us=%u fmt=0x%x scale_us=%u work_us=%u"
                            " blit_max_us=%u work_max_us=%u inflight=%.2f recyc_us=%u recyc_n=%u recyc_min_us=%u lat_us=%u/%u restage=%u%s%s\n",
                    frames, cur_fps, sw, sh, shm->freq_mhz, shm->signal_db, shm->hsync_score, shm->mode, avg_blit, sfmt, avg_scale, avg_work, max_blit, max_work,
                    inflight, n_rec ? (unsigned)(rec_sum / n_rec) : 0u, n_rec,
                    rec_min == UINT64_MAX ? 0u : (unsigned)rec_min, (unsigned)lat50, (unsigned)lat95,
                    (unsigned)restage_n, dl, vs);
            restage_n = 0;
            if (beam_on)
                fprintf(stderr, "beam: early=%u/%u wait=%u phase=%u margin=%u queue=%u late=%u ahead_us=%u margin_min_us=%u\n", beam.fields, nrep,
                        beam.count[BEAM_WAIT], beam.count[BEAM_PHASE], beam.count[BEAM_MARGIN], beam.count[BEAM_QUEUE], beam.count[BEAM_LATE],
                        beam.fields ? (unsigned)(beam.early_sum / beam.fields) : 0u, (unsigned)beam.margin_min);
            if (beam_on) fprintf(stderr, "beam: replaced=%u slack_min_us=%d late_strips=%u\n", beam.replaced, beam_slack_min, beam_behind);
            beam_slack_n = beam_behind = 0;
            beam_slack_min = 0;
            beam_report_reset(&beam);
            beam_replace_update();
            exp_disp_latest_update();
            exp_vsync_update();
            t_report = now;
        }
    }

    n3_lcd_stop(); /* first: the waits below can outlast the launcher's patience */
    /* A worker spawn still in flight on the service thread: collect its pid. */
    for (int i = 0; i < 100 && svc_busy() && !atomic_load(&svc.done); ++i) usleep(10000);
    if (atomic_load(&svc.done) == SVC_SPAWN && svc.spawn_pid > 0) worker = svc.spawn_pid;
    if (worker) {
        unlink(AVC_REQUEST);
        for (int i=0; i<150 && waitpid(worker,NULL,WNOHANG)==0; ++i) usleep(20000);
    }
    fprintf(stderr, "n3_analog_disp: exiting cleanly after %u frames\n", frames);
    free(work_canvas);
    _exit(0);
}
