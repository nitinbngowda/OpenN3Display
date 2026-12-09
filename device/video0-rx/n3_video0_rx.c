/*
 * n3_video0_rx.c — Clean-room MIT standalone low-latency H.264 receiver for
 * DJI Goggles N3 (e3t_zv300, fw 01.00.0900).
 *
 * Bypasses OpenMAX IL `extra_blending` by driving DJI's DUSS HAL directly:
 *   TCP 5572 ([u32 LE len][Annex-B AU])
 *     -> /dev/vdec0 (VC8000D, no_reorder=1, 256-byte stride)
 *     -> zero-copy /dev/ion0 NV12 frame descriptor
 *     -> /dev/dji_display VOP 0 plane 4 (VIDEO0)
 *
 * Runs purely from /data/local/tmp/odji/ with ZERO /vendor or /system writes.
 *
 * License: MIT
 */

#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

/* ----------------------------------------------------- DUSS HAL ABI types */

typedef struct {
    const char *name;
    void *attach;
    void *detach;
    void *rsv;
} duss_hal_dev_desc_t;

typedef struct __attribute__((packed)) {
    uint32_t codec;          /* 0 = H.264, 1 = HEVC */
    uint32_t one;            /* 1 */
    void *strm_empty_cb;
    void *frame_start_cb;
    void *frame_full_cb;
    void *error_cb;
    void *user[4];
    uint8_t pad[0x50 - 72];
} duss_vdec_open_cfg_t;      /* 0x50 bytes */

typedef struct {
    void **frames;
    void **strms;
    uint32_t nframes;
    uint32_t nstrm;
} duss_vdec_pool_t;

typedef struct __attribute__((packed)) {
    uint64_t z0;
    uint64_t z1;
    duss_vdec_pool_t *pool;
    uint32_t scale_w;
    uint32_t scale_h;
    uint32_t stride_align;
    uint32_t flag24;
    uint8_t  no_reorder;
    uint8_t  pad29[3];
    uint32_t val2c;
} duss_vdec_start_cfg_t;

typedef struct __attribute__((packed)) {
    uint8_t  enable;         /* 0x00: 1 */
    uint8_t  glb_alpha_en;   /* 0x01: 1 */
    uint8_t  pre_blend;      /* 0x02: 0 */
    uint8_t  pad0;           /* 0x03 */
    uint32_t glb_alpha_val;  /* 0x04: 255 */
    uint8_t  alg;            /* 0x08: 0 */
    uint8_t  order;          /* 0x09: 0 = VIDEO0 */
    uint8_t  pad1[2];        /* 0x0a */
    uint32_t pos;            /* 0x0c: 0 = free */
    int32_t  hoffset;        /* 0x10 */
    int32_t  voffset;        /* 0x14 */
} duss_disp_blend_t;         /* 0x18 bytes */

/* Descriptor sizes and field offsets (64-bit E3T DUSS HAL) */
#define STRM_DESC_SZ       0x1c8
#define FRM_DESC_SZ        0x330
#define STRM_BUF_BYTES     (1024 * 1024)
#define N_STRM_BUFS        8
#define MAX_FRM_BUFS       16
#define MAX_HELD_SLOTS     32
#define MAX_AU_BYTES       STRM_BUF_BYTES
#define DUSS_FMT_NV12      2
#define DUSS_FMT_ARGB8888  20015
#define PLANE_VIDEO0       4
#define PLANE_GFX1         6
#define ACQUIRE_MODE_DISP  6
#define OSD_W              384
#define OSD_H              38
#define OSD_BUFS           2

#define PUT_PTR(base, off, val) (*(void **)((uint8_t *)(base) + (off)) = (val))
#define PUT_U32(base, off, val) (*(uint32_t *)((uint8_t *)(base) + (off)) = (uint32_t)(val))
#define PUT_U64(base, off, val) (*(uint64_t *)((uint8_t *)(base) + (off)) = (uint64_t)(val))
#define GET_U32(base, off)      (*(const uint32_t *)((const uint8_t *)(base) + (off)))

/* Function pointers resolved via dlsym */
typedef int (*fn_hal_init_t)(duss_hal_dev_desc_t *);
typedef int (*fn_dev_open_t)(const char *, void *, void **);
typedef int (*fn_dev_start_t)(void *, void *);
typedef int (*fn_mem_alloc_t)(void *, void **, size_t, uint32_t, uint32_t, uint32_t);
typedef int (*fn_mem_map_t)(void *, void **);
typedef int (*fn_vdec_decstrm_t)(void *, void *req[2]);
typedef int (*fn_disp_open_t)(void *, void **, uint32_t);
typedef int (*fn_disp_acquire_t)(void *, uint32_t, int8_t *);
typedef int (*fn_disp_blend_t)(void *, int8_t, duss_disp_blend_t *);
typedef int (*fn_disp_reg_cb_t)(void *, int8_t, void *, void *);
typedef int (*fn_disp_push_t)(void *, int8_t, void *);

typedef struct {
    fn_hal_init_t     hal_init;
    fn_dev_open_t     dev_open;
    fn_dev_start_t    dev_start;
    fn_mem_alloc_t    mem_alloc;
    fn_mem_map_t      mem_map;
    fn_vdec_decstrm_t vdec_decstrm;
    fn_disp_open_t    disp_open;
    fn_disp_acquire_t disp_acquire;
    fn_disp_blend_t   disp_blend;
    fn_disp_reg_cb_t  disp_reg_cb;
    fn_disp_push_t    disp_push;
    void *attach_vdec, *detach_vdec;
    void *attach_ion, *detach_ion;
    void *attach_disp, *detach_disp;
} hal_syms_t;

typedef struct {
    int in_use;
    int frm_idx;
    uint64_t seq;
    void *fb;
} held_slot_t;

typedef struct {
    hal_syms_t sym;
    void *ion;
    void *disp_dev;
    void *disp_inst;
    int8_t plane;
    void *vdec;

    int width, height, stride, nframes, max_queued;
    int enable_hud;
    void *osd_disp_inst;
    int8_t osd_plane;
    int osd_ready;
    void *osd_mem[OSD_BUFS];
    void *osd_va[OSD_BUFS];
    void *osd_desc[OSD_BUFS];
    pthread_t osd_thr;
    int osd_running;
    void *strm_mem[N_STRM_BUFS];
    void *strm_va[N_STRM_BUFS];
    void *strm_desc[N_STRM_BUFS];
    int   strm_busy[N_STRM_BUFS];

    void *frm_mem[MAX_FRM_BUFS];
    void *frm_va[MAX_FRM_BUFS];
    void *frm_desc[MAX_FRM_BUFS];
    duss_vdec_pool_t pool;

    /* Stream buffer availability */
    pthread_mutex_t strm_mtx;
    pthread_cond_t  strm_cv;

    /* Return-to-vdec queue (never call vdec_decstrm from inside callbacks) */
    pthread_mutex_t ret_mtx;
    pthread_cond_t  ret_cv;
    int ret_q[MAX_HELD_SLOTS];
    int ret_head, ret_tail, ret_count;
    pthread_t ret_thr;
    int ret_running;

    /* Display FIFO held-frame tracker for drop reclamation */
    pthread_mutex_t held_mtx;
    held_slot_t held[MAX_HELD_SLOTS];
    uint64_t next_seq;

    /* Stats */
    unsigned long st_submitted;
    unsigned long st_decoded;
    unsigned long st_pushed;
    unsigned long st_popped;
    unsigned long st_reclaimed;
    unsigned long st_skipped;
    unsigned long st_errors;
} rx_ctx_t;

static volatile sig_atomic_t g_stop = 0;
static int g_sig_pipe[2] = { -1, -1 };

/* Stub out DJI's optional codec debug_hub inotify watcher (which asserts under
 * u:r:su:s0 on /data/codec_debug_hub) via --export-dynamic symbol interposition.
 * debug_hub_init returns a non-NULL opaque handle on success. */
static char g_dummy_hub[256];
__attribute__((visibility("default"))) int debug_hub_init(void **out, void *cfg) {
    (void)cfg;
    if (out) *out = (void *)g_dummy_hub;
    return 0;
}
__attribute__((visibility("default"))) int debug_hub_deinit(void *h) { (void)h; return 0; }
__attribute__((visibility("default"))) int debug_hub_dump_stream_buffer(void *h) { (void)h; return 0; }
__attribute__((visibility("default"))) int debug_hub_dump_frame_buffer(void *h) { (void)h; return 0; }

static void on_sig(int s)
{
    (void)s;
    g_stop = 1;
    if (g_sig_pipe[1] >= 0) {
        char b = 1;
        ssize_t r = write(g_sig_pipe[1], &b, 1);
        (void)r;
    }
}

static uint32_t align_up(uint32_t v, uint32_t a)
{
    return (v + a - 1u) & ~(a - 1u);
}

static uint64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)(ts.tv_nsec / 1000L);
}

static int find_frm_idx(rx_ctx_t *c, void *desc)
{
    for (int i = 0; i < c->nframes; i++) {
        if (c->frm_desc[i] == desc) return i;
    }
    return -1;
}

static void enqueue_return(rx_ctx_t *c, int frm_idx)
{
    if (frm_idx < 0 || frm_idx >= c->nframes) return;
    pthread_mutex_lock(&c->ret_mtx);
    if (c->ret_count < MAX_HELD_SLOTS) {
        c->ret_q[c->ret_tail] = frm_idx;
        c->ret_tail = (c->ret_tail + 1) % MAX_HELD_SLOTS;
        c->ret_count++;
        pthread_cond_signal(&c->ret_cv);
    }
    pthread_mutex_unlock(&c->ret_mtx);
}

static void *return_worker(void *arg)
{
    rx_ctx_t *c = (rx_ctx_t *)arg;
    for (;;) {
        pthread_mutex_lock(&c->ret_mtx);
        while (c->ret_count == 0 && !g_stop) {
            pthread_cond_wait(&c->ret_cv, &c->ret_mtx);
        }
        if (g_stop && c->ret_count == 0) {
            pthread_mutex_unlock(&c->ret_mtx);
            break;
        }
        int idx = c->ret_q[c->ret_head];
        c->ret_head = (c->ret_head + 1) % MAX_HELD_SLOTS;
        c->ret_count--;
        pthread_mutex_unlock(&c->ret_mtx);

        void *req[2] = { c->frm_desc[idx], NULL };
        c->sym.vdec_decstrm(c->vdec, req);
    }
    return NULL;
}

/* -------------------------------------------------------------- Callbacks */

static int on_disp_pop(void *inst, int8_t plane, void *fb, void *user)
{
    (void)inst;
    (void)plane;
    rx_ctx_t *c = (rx_ctx_t *)user;
    if (!fb || !c) return 0;
    int to_ret[MAX_HELD_SLOTS];
    int n_ret = 0;

    pthread_mutex_lock(&c->held_mtx);
    uint64_t pop_seq = 0;
    int found = 0;
    for (int i = 0; i < MAX_HELD_SLOTS; i++) {
        if (c->held[i].in_use && c->held[i].fb == fb) {
            pop_seq = c->held[i].seq;
            to_ret[n_ret++] = c->held[i].frm_idx;
            c->held[i].in_use = 0;
            found = 1;
            __atomic_add_fetch(&c->st_popped, 1, __ATOMIC_RELAXED);
            break;
        }
    }
    if (found) {
        /* Reclaim any older frames silently dropped by the display FIFO */
        for (int i = 0; i < MAX_HELD_SLOTS; i++) {
            if (c->held[i].in_use && c->held[i].seq < pop_seq) {
                to_ret[n_ret++] = c->held[i].frm_idx;
                c->held[i].in_use = 0;
                __atomic_add_fetch(&c->st_reclaimed, 1, __ATOMIC_RELAXED);
            }
        }
    }
    pthread_mutex_unlock(&c->held_mtx);

    for (int i = 0; i < n_ret; i++) {
        enqueue_return(c, to_ret[i]);
    }
    return 0;
}

static int cb_strm_empty(void *user, void *desc)
{
    rx_ctx_t *c = (rx_ctx_t *)user;
    pthread_mutex_lock(&c->strm_mtx);
    for (int i = 0; i < N_STRM_BUFS; i++) {
        if (c->strm_desc[i] == desc) {
            c->strm_busy[i] = 0;
            pthread_cond_signal(&c->strm_cv);
            break;
        }
    }
    pthread_mutex_unlock(&c->strm_mtx);
    return 0;
}

static int cb_frame_start(void *user, void *desc)
{
    (void)user;
    (void)desc;
    return 0;
}

static int cb_frame_full(void *user, void *desc)
{
    rx_ctx_t *c = (rx_ctx_t *)user;
    int idx = find_frm_idx(c, desc);
    if (idx < 0) return 0;

    uint32_t va = GET_U32(desc, 0x50);
    uint32_t vb = GET_U32(desc, 0x6c);
    if (!va || !vb) {
        enqueue_return(c, idx);
        return 0;
    }

    __atomic_add_fetch(&c->st_decoded, 1, __ATOMIC_RELAXED);

    /* Track in held[] before push so on_disp_pop always finds it.
     * Cap in-flight display FIFO depth to prevent startup bursts from
     * building a permanent multi-frame latency backlog. */
    int slot = -1;
    int in_flight = 0;
    pthread_mutex_lock(&c->held_mtx);
    for (int i = 0; i < MAX_HELD_SLOTS; i++) {
        if (c->held[i].in_use) in_flight++;
        else if (slot < 0) slot = i;
    }
    if (c->max_queued > 0 && in_flight >= c->max_queued) {
        pthread_mutex_unlock(&c->held_mtx);
        __atomic_add_fetch(&c->st_skipped, 1, __ATOMIC_RELAXED);
        enqueue_return(c, idx);
        return 0;
    }
    if (slot >= 0) {
        c->held[slot].in_use = 1;
        c->held[slot].frm_idx = idx;
        c->held[slot].seq = ++c->next_seq;
        c->held[slot].fb = desc;
    }
    pthread_mutex_unlock(&c->held_mtx);

    if (slot < 0) {
        enqueue_return(c, idx);
        return 0;
    }

    int rc = c->sym.disp_push(c->disp_inst, c->plane, desc);
    if (rc != 0) {
        pthread_mutex_lock(&c->held_mtx);
        c->held[slot].in_use = 0;
        pthread_mutex_unlock(&c->held_mtx);
        enqueue_return(c, idx);
        __atomic_add_fetch(&c->st_errors, 1, __ATOMIC_RELAXED);
        return 0;
    }
    __atomic_add_fetch(&c->st_pushed, 1, __ATOMIC_RELAXED);
    return 0;
}

static int cb_vdec_error(void *user, void *desc)
{
    (void)desc;
    rx_ctx_t *c = (rx_ctx_t *)user;
    __atomic_add_fetch(&c->st_errors, 1, __ATOMIC_RELAXED);
    return 0;
}

/* ----------------------------------------------------------- HAL bring-up */

static void *must_sym(void *lib, const char *name)
{
    void *p = dlsym(lib, name);
    if (!p) fprintf(stderr, "missing symbol: %s (%s)\n", name, dlerror());
    return p;
}

static int load_hal(rx_ctx_t *c)
{
    void *h_hal = dlopen("libduml_hal.so", RTLD_NOW | RTLD_GLOBAL);
    if (!h_hal) {
        fprintf(stderr, "dlopen libduml_hal.so failed: %s\n", dlerror());
        return -1;
    }
    void *h_vc = dlopen("libduml_vcodec.so", RTLD_NOW | RTLD_GLOBAL);
    if (!h_vc) {
        fprintf(stderr, "dlopen libduml_vcodec.so failed: %s\n", dlerror());
        return -1;
    }

    c->sym.hal_init     = (fn_hal_init_t)must_sym(h_hal, "duss_hal_initialize");
    c->sym.dev_open     = (fn_dev_open_t)must_sym(h_hal, "duss_hal_device_open");
    c->sym.dev_start    = (fn_dev_start_t)must_sym(h_hal, "duss_hal_device_start");
    c->sym.mem_alloc    = (fn_mem_alloc_t)must_sym(h_hal, "duss_hal_mem_alloc");
    c->sym.mem_map      = (fn_mem_map_t)must_sym(h_hal, "duss_hal_mem_map");
    c->sym.disp_open    = (fn_disp_open_t)must_sym(h_hal, "duss_hal_display_open");
    c->sym.disp_acquire = (fn_disp_acquire_t)must_sym(h_hal, "duss_hal_display_aquire_plane");
    c->sym.disp_blend   = (fn_disp_blend_t)must_sym(h_hal, "duss_hal_display_plane_blending_set");
    c->sym.disp_reg_cb  = (fn_disp_reg_cb_t)must_sym(h_hal, "duss_hal_display_register_frame_cycle_callback");
    c->sym.disp_push    = (fn_disp_push_t)must_sym(h_hal, "duss_hal_display_push_frame");
    c->sym.attach_ion   = must_sym(h_hal, "duss_hal_attach_ion_mem");
    c->sym.detach_ion   = must_sym(h_hal, "duss_hal_detach_ion_mem");
    c->sym.attach_disp  = must_sym(h_hal, "duss_hal_attach_disp");
    c->sym.detach_disp  = must_sym(h_hal, "duss_hal_detach_disp");

    c->sym.vdec_decstrm = (fn_vdec_decstrm_t)must_sym(h_vc, "duss_hal_vdec_decstrm");
    c->sym.attach_vdec  = must_sym(h_vc, "duss_hal_attach_vdec");
    c->sym.detach_vdec  = must_sym(h_vc, "duss_hal_detach_vdec");

    if (!c->sym.hal_init || !c->sym.dev_open || !c->sym.dev_start ||
        !c->sym.mem_alloc || !c->sym.mem_map || !c->sym.disp_open ||
        !c->sym.disp_acquire || !c->sym.disp_blend || !c->sym.disp_reg_cb ||
        !c->sym.disp_push || !c->sym.vdec_decstrm ||
        !c->sym.attach_ion || !c->sym.attach_disp || !c->sym.attach_vdec) {
        return -1;
    }

    static duss_hal_dev_desc_t devs[4];
    devs[0] = (duss_hal_dev_desc_t){ "/dev/vdec0", c->sym.attach_vdec, c->sym.detach_vdec, NULL };
    devs[1] = (duss_hal_dev_desc_t){ "/dev/ion0", c->sym.attach_ion, c->sym.detach_ion, NULL };
    devs[2] = (duss_hal_dev_desc_t){ "/dev/dji_display", c->sym.attach_disp, c->sym.detach_disp, NULL };
    devs[3] = (duss_hal_dev_desc_t){ NULL, NULL, NULL, NULL };

    int rc = c->sym.hal_init(devs);
    fprintf(stderr, "hal: initialize ret=%d\n", rc);
    return rc == 0 ? 0 : -1;
}

static int init_pipeline(rx_ctx_t *c)
{
    uint32_t zero = 0;
    int rc;

    /* 1. ION */
    rc = c->sym.dev_open("/dev/ion0", &zero, &c->ion);
    if (rc != 0) { fprintf(stderr, "ion open ret=%d\n", rc); return -1; }
    rc = c->sym.dev_start(c->ion, &zero);
    if (rc != 0) { fprintf(stderr, "ion start ret=%d\n", rc); return -1; }
    fprintf(stderr, "ion: open+start ok\n");

    /* 2. Display VOP 0 -> plane 4 (VIDEO0) BEFORE vdec */
    rc = c->sym.dev_open("/dev/dji_display", &zero, &c->disp_dev);
    if (rc != 0) { fprintf(stderr, "disp dev_open ret=%d\n", rc); return -1; }
    rc = c->sym.disp_open(c->disp_dev, &c->disp_inst, 0);
    if (rc != 0) { fprintf(stderr, "disp open VOP0 ret=%d\n", rc); return -1; }
    c->plane = PLANE_VIDEO0;
    rc = c->sym.disp_acquire(c->disp_inst, ACQUIRE_MODE_DISP, &c->plane);
    if (rc != 0) { fprintf(stderr, "disp acquire plane 4 ret=%d\n", rc); return -1; }

    duss_disp_blend_t bl;
    memset(&bl, 0, sizeof bl);
    bl.enable = 1;
    bl.glb_alpha_en = 1;
    bl.glb_alpha_val = 255;
    bl.alg = 0;
    bl.order = 0;
    bl.pos = 0;
    bl.hoffset = (1920 - c->width) / 2;
    bl.voffset = (1080 - c->height) / 2;
    rc = c->sym.disp_blend(c->disp_inst, c->plane, &bl);
    if (rc != 0) { fprintf(stderr, "disp blend ret=%d\n", rc); return -1; }

    rc = c->sym.disp_reg_cb(c->disp_inst, c->plane, (void *)on_disp_pop, c);
    if (rc != 0) { fprintf(stderr, "disp reg_cb ret=%d\n", rc); return -1; }
    fprintf(stderr, "disp: VOP0 plane=%d VIDEO0 enabled & callback registered\n", c->plane);

    /* 3. Allocate ION stream + frame pools */
    uint32_t w16 = align_up((uint32_t)c->width, 16);
    uint32_t h16 = align_up((uint32_t)c->height, 16);
    c->stride = (int)align_up(w16, 256);
    size_t fsize = align_up((uint32_t)((size_t)c->stride * h16 * 3 / 2 + 4096), 4096);

    for (int i = 0; i < N_STRM_BUFS; i++) {
        rc = c->sym.mem_alloc(c->ion, &c->strm_mem[i], STRM_BUF_BYTES, 0x80, 0, 0);
        if (rc != 0) { fprintf(stderr, "ion alloc strm[%d] ret=%d\n", i, rc); return -1; }
        rc = c->sym.mem_map(c->strm_mem[i], &c->strm_va[i]);
        if (rc != 0) { fprintf(stderr, "ion map strm[%d] ret=%d\n", i, rc); return -1; }
        c->strm_desc[i] = calloc(1, STRM_DESC_SZ);
        if (!c->strm_desc[i]) return -1;
        PUT_PTR(c->strm_desc[i], 0x20, c->strm_mem[i]);
        PUT_U32(c->strm_desc[i], 0x30, c->width);
        PUT_U32(c->strm_desc[i], 0x34, c->height);
    }

    for (int i = 0; i < c->nframes; i++) {
        rc = c->sym.mem_alloc(c->ion, &c->frm_mem[i], fsize, 0x80, 0, 0);
        if (rc != 0) { fprintf(stderr, "ion alloc frm[%d] ret=%d\n", i, rc); return -1; }
        rc = c->sym.mem_map(c->frm_mem[i], &c->frm_va[i]);
        if (rc != 0) { fprintf(stderr, "ion map frm[%d] ret=%d\n", i, rc); return -1; }
        c->frm_desc[i] = calloc(1, FRM_DESC_SZ);
        if (!c->frm_desc[i]) return -1;
        PUT_PTR(c->frm_desc[i], 0x20, c->frm_mem[i]);
        PUT_U32(c->frm_desc[i], 0x28, DUSS_FMT_NV12);
        PUT_U32(c->frm_desc[i], 0x38, c->width);
        PUT_U32(c->frm_desc[i], 0x3c, c->height);
        PUT_U32(c->frm_desc[i], 0x40, c->stride);
        PUT_U32(c->frm_desc[i], 0x4c, c->height);
        PUT_U32(c->frm_desc[i], 0x5c, c->stride);
        PUT_U32(c->frm_desc[i], 0x60, (uint32_t)c->height * (uint32_t)c->stride);
        PUT_U32(c->frm_desc[i], 0x68, c->height / 2);
        PUT_U32(c->frm_desc[i], 0xb0, 2);
    }
    fprintf(stderr, "ion: allocated %d strm (%d KiB) + %d frm (%zu KiB, stride=%d)\n",
            N_STRM_BUFS, STRM_BUF_BYTES / 1024, c->nframes, fsize / 1024, c->stride);

    /* 4. Open & start /dev/vdec0 */
    duss_vdec_open_cfg_t oc;
    memset(&oc, 0, sizeof oc);
    oc.codec = 0; /* H.264 */
    oc.one = 1;
    oc.strm_empty_cb  = (void *)cb_strm_empty;
    oc.frame_start_cb = (void *)cb_frame_start;
    oc.frame_full_cb  = (void *)cb_frame_full;
    oc.error_cb       = (void *)cb_vdec_error;
    for (int i = 0; i < 4; i++) oc.user[i] = c;

    rc = c->sym.dev_open("/dev/vdec0", &oc, &c->vdec);
    if (rc != 0) { fprintf(stderr, "vdec open ret=%d\n", rc); return -1; }

    c->pool.frames  = c->frm_desc;
    c->pool.strms   = c->strm_desc;
    c->pool.nframes = (uint32_t)c->nframes;
    c->pool.nstrm   = N_STRM_BUFS;

    duss_vdec_start_cfg_t sc;
    memset(&sc, 0, sizeof sc);
    sc.pool         = &c->pool;
    sc.stride_align = 256;
    sc.no_reorder   = 1;

    rc = c->sym.dev_start(c->vdec, &sc);
    if (rc != 0) { fprintf(stderr, "vdec start ret=%d\n", rc); return -1; }

    /* Start return worker & prime all decoder output frames */
    c->ret_running = 1;
    if (pthread_create(&c->ret_thr, NULL, return_worker, c) != 0) {
        fprintf(stderr, "pthread_create return_worker failed\n");
        return -1;
    }
    for (int i = 0; i < c->nframes; i++) {
        void *req[2] = { c->frm_desc[i], NULL };
        rc = c->sym.vdec_decstrm(c->vdec, req);
        if (rc != 0) {
            fprintf(stderr, "vdec prime frm[%d] ret=%d\n", i, rc);
            return -1;
        }
    }
    fprintf(stderr, "vdec: started (no_reorder=1, stride=256) & primed %d frames\n", c->nframes);
    return 0;
}

/* ------------------------------------------- Native On-Goggles GFX1 OSD */

static void glyph_5x7(char ch, uint8_t rows[7])
{
    static const uint8_t sp[7] = {0,0,0,0,0,0,0};
    memcpy(rows, sp, 7);
    if (ch >= 'a' && ch <= 'z') ch = (char)(ch - 'a' + 'A');
    switch (ch) {
    case '0': { static const uint8_t g[7]={0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}; memcpy(rows,g,7); break; }
    case '1': { static const uint8_t g[7]={0x04,0x0C,0x04,0x04,0x04,0x04,0x0E}; memcpy(rows,g,7); break; }
    case '2': { static const uint8_t g[7]={0x0E,0x11,0x01,0x02,0x04,0x08,0x1F}; memcpy(rows,g,7); break; }
    case '3': { static const uint8_t g[7]={0x1E,0x01,0x01,0x0E,0x01,0x01,0x1E}; memcpy(rows,g,7); break; }
    case '4': { static const uint8_t g[7]={0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}; memcpy(rows,g,7); break; }
    case '5': { static const uint8_t g[7]={0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E}; memcpy(rows,g,7); break; }
    case '6': { static const uint8_t g[7]={0x06,0x08,0x10,0x1E,0x11,0x11,0x0E}; memcpy(rows,g,7); break; }
    case '7': { static const uint8_t g[7]={0x1F,0x01,0x02,0x04,0x08,0x08,0x08}; memcpy(rows,g,7); break; }
    case '8': { static const uint8_t g[7]={0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}; memcpy(rows,g,7); break; }
    case '9': { static const uint8_t g[7]={0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C}; memcpy(rows,g,7); break; }
    case 'A': { static const uint8_t g[7]={0x0E,0x11,0x11,0x1F,0x11,0x11,0x11}; memcpy(rows,g,7); break; }
    case 'B': { static const uint8_t g[7]={0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E}; memcpy(rows,g,7); break; }
    case 'C': { static const uint8_t g[7]={0x0E,0x11,0x10,0x10,0x10,0x11,0x0E}; memcpy(rows,g,7); break; }
    case 'N': { static const uint8_t g[7]={0x11,0x19,0x15,0x13,0x11,0x11,0x11}; memcpy(rows,g,7); break; }
    case 'O': { static const uint8_t g[7]={0x0E,0x11,0x11,0x11,0x11,0x11,0x0E}; memcpy(rows,g,7); break; }
    case 'S': { static const uint8_t g[7]={0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E}; memcpy(rows,g,7); break; }
    case 'T': { static const uint8_t g[7]={0x1F,0x04,0x04,0x04,0x04,0x04,0x04}; memcpy(rows,g,7); break; }
    case 'V': { static const uint8_t g[7]={0x11,0x11,0x11,0x11,0x11,0x0A,0x04}; memcpy(rows,g,7); break; }
    case '%': { static const uint8_t g[7]={0x18,0x19,0x02,0x04,0x08,0x13,0x03}; memcpy(rows,g,7); break; }
    case '.': { static const uint8_t g[7]={0x00,0x00,0x00,0x00,0x00,0x0C,0x0C}; memcpy(rows,g,7); break; }
    case '-': { static const uint8_t g[7]={0x00,0x00,0x00,0x1F,0x00,0x00,0x00}; memcpy(rows,g,7); break; }
    case ':': { static const uint8_t g[7]={0x00,0x0C,0x0C,0x00,0x0C,0x0C,0x00}; memcpy(rows,g,7); break; }
    default: break;
    }
}

static void osd_draw_pill(uint32_t *px, const char *text, uint32_t fg)
{
    const uint32_t bg = 0xD80D1117u;
    const uint32_t bd = 0xFF30363Du;
    for (int y = 0; y < OSD_H; y++) {
        for (int x = 0; x < OSD_W; x++) {
            int edge = (x == 0 || y == 0 || x == OSD_W - 1 || y == OSD_H - 1);
            px[y * OSD_W + x] = edge ? bd : bg;
        }
    }
    int cx = 12;
    const int cy = 12; /* 7*2=14px tall centered in 38px */
    for (size_t i = 0; text[i] && cx + 10 < OSD_W - 8; i++) {
        uint8_t rows[7];
        glyph_5x7(text[i], rows);
        for (int r = 0; r < 7; r++) {
            for (int col = 0; col < 5; col++) {
                if (rows[r] & (1u << (4 - col))) {
                    int x0 = cx + col * 2;
                    int y0 = cy + r * 2;
                    px[(y0 + 0) * OSD_W + (x0 + 0)] = fg;
                    px[(y0 + 0) * OSD_W + (x0 + 1)] = fg;
                    px[(y0 + 1) * OSD_W + (x0 + 0)] = fg;
                    px[(y0 + 1) * OSD_W + (x0 + 1)] = fg;
                }
            }
        }
        cx += 12;
    }
}

static int read_soc_temp_c(void)
{
    int max_c = -1;
    char path[128];
    for (int i = 0; i < 6; i++) {
        snprintf(path, sizeof path, "/sys/devices/platform/soc/f8100000.apb/f8046000.omc/temp%d", i);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        long v = 0;
        if (fscanf(f, "%ld", &v) == 1 && v > 0) {
            int c = (v > 1000) ? (int)((v + 500) / 1000) : (int)v;
            if (c > max_c) max_c = c;
        }
        fclose(f);
    }
    return max_c;
}

static void read_battery_info(int *out_pct, int *out_mv)
{
    FILE *f = fopen("/blackbox/system/system.log", "rb");
    if (!f) return;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return; }
    long sz = ftell(f);
    long want = 4 * 1024 * 1024;
    long off = (sz > want) ? (sz - want) : 0;
    if (fseek(f, off, SEEK_SET) != 0) { fclose(f); return; }

    char line[512];
    int pct = -1, mv = -1;
    while (fgets(line, sizeof line, f)) {
        char *p = strstr(line, "cur_vol:");
        if (!p) continue;
        int v = atoi(p + 8);
        if (v > 0) mv = v;
        char *q = strstr(p, "capacity:");
        if (q) pct = atoi(q + 9);
    }
    fclose(f);
    if (pct >= 0 && pct <= 100) *out_pct = pct;
    if (mv > 0) *out_mv = mv;
}

static void *osd_thread_fn(void *arg)
{
    rx_ctx_t *c = (rx_ctx_t *)arg;
    int slot = 0;
    int bat_pct = -1, bat_mv = -1;
    while (!g_stop) {
        int soc_c = read_soc_temp_c();
        read_battery_info(&bat_pct, &bat_mv);

        char txt[64];
        if (bat_pct >= 0 && bat_mv > 0 && soc_c >= 0) {
            snprintf(txt, sizeof txt, "N3 BAT %d%% %d.%dV  SOC %dC",
                     bat_pct, bat_mv / 1000, (bat_mv % 1000) / 100, soc_c);
        } else if (bat_pct >= 0 && soc_c >= 0) {
            snprintf(txt, sizeof txt, "N3 BAT %d%%  SOC %dC", bat_pct, soc_c);
        } else if (soc_c >= 0) {
            snprintf(txt, sizeof txt, "N3 BAT --%%  SOC %dC", soc_c);
        } else {
            snprintf(txt, sizeof txt, "N3 BAT --%%  SOC --C");
        }

        uint32_t fg = 0xFFF0F6FCu;
        if ((bat_pct >= 0 && bat_pct <= 15) || soc_c >= 85) {
            fg = 0xFFF85149u; /* red */
        } else if ((bat_pct >= 0 && bat_pct <= 25) || soc_c >= 75) {
            fg = 0xFFD29922u; /* amber */
        }

        osd_draw_pill((uint32_t *)c->osd_va[slot], txt, fg);
        c->sym.disp_push(c->osd_disp_inst, c->osd_plane, c->osd_desc[slot]);
        slot ^= 1;

        for (int s = 0; s < 30 && !g_stop; s++) usleep(100000);
    }
    return NULL;
}

static void init_osd(rx_ctx_t *c)
{
    if (!c->enable_hud) return;
    int rc = c->sym.disp_open(c->disp_dev, &c->osd_disp_inst, 0);
    if (rc != 0 || !c->osd_disp_inst) {
        fprintf(stderr, "osd: disp_open VOP0 ret=%d — continuing without HUD\n", rc);
        return;
    }
    const int8_t candidates[2] = { PLANE_GFX1, 5 };
    int acquired = 0;
    for (int i = 0; i < 2; i++) {
        c->osd_plane = candidates[i];
        rc = c->sym.disp_acquire(c->osd_disp_inst, ACQUIRE_MODE_DISP, &c->osd_plane);
        if (rc == 0 && c->osd_plane == candidates[i]) {
            acquired = 1;
            break;
        }
        fprintf(stderr, "osd: acquire plane %d ret=%d (got %d)\n", candidates[i], rc, c->osd_plane);
    }
    if (!acquired) {
        fprintf(stderr, "osd: no GFX plane available — continuing without HUD\n");
        return;
    }

    duss_disp_blend_t bl;
    memset(&bl, 0, sizeof bl);
    bl.enable = 1;
    bl.glb_alpha_en = 0; /* per-pixel ARGB alpha */
    bl.pre_blend = 0;
    bl.glb_alpha_val = 255;
    bl.alg = 0;
    bl.order = 2; /* above VIDEO0 (order 0) */
    bl.pos = 0;
    bl.hoffset = 1920 - OSD_W - 24;
    bl.voffset = 1080 - OSD_H - 24;
    rc = c->sym.disp_blend(c->osd_disp_inst, c->osd_plane, &bl);
    if (rc != 0) {
        fprintf(stderr, "osd: blending_set ret=%d — continuing without HUD\n", rc);
        return;
    }

    size_t stride = align_up((uint32_t)(OSD_W * 4), 256);
    size_t bytes = align_up((uint32_t)(stride * OSD_H + 4096u), 4096u);
    for (int i = 0; i < OSD_BUFS; i++) {
        if (c->sym.mem_alloc(c->ion, &c->osd_mem[i], bytes, 0x80, 0, 0) != 0 ||
            c->sym.mem_map(c->osd_mem[i], &c->osd_va[i]) != 0) {
            fprintf(stderr, "osd: ION alloc/map failed — continuing without HUD\n");
            return;
        }
        c->osd_desc[i] = calloc(1, FRM_DESC_SZ);
        if (!c->osd_desc[i]) return;
        PUT_PTR(c->osd_desc[i], 0x20, c->osd_mem[i]);
        PUT_U32(c->osd_desc[i], 0x28, DUSS_FMT_ARGB8888);
        PUT_U32(c->osd_desc[i], 0x38, OSD_W);
        PUT_U32(c->osd_desc[i], 0x3c, OSD_H);
        PUT_U32(c->osd_desc[i], 0x40, stride);
        PUT_U32(c->osd_desc[i], 0x4c, OSD_H);
        PUT_U32(c->osd_desc[i], 0x50, stride * OSD_H);
        PUT_U32(c->osd_desc[i], 0xb0, 1);
    }

    c->osd_ready = 1;
    c->osd_running = 1;
    pthread_create(&c->osd_thr, NULL, osd_thread_fn, c);
    fprintf(stderr, "osd: native on-goggles GFX1 HUD active (%dx%d at +%d+%d)\n",
            OSD_W, OSD_H, bl.hoffset, bl.voffset);
}

/* ------------------------------------------------------------- TCP server */

static int wait_fd_or_stop(int fd)
{
    while (!g_stop) {
        struct pollfd pfds[2];
        nfds_t nfds = 1;
        pfds[0].fd = fd;
        pfds[0].events = POLLIN;
        pfds[0].revents = 0;
        if (g_sig_pipe[0] >= 0) {
            pfds[1].fd = g_sig_pipe[0];
            pfds[1].events = POLLIN;
            pfds[1].revents = 0;
            nfds = 2;
        }
        int pr = poll(pfds, nfds, -1);
        if (pr < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (nfds == 2 && (pfds[1].revents & POLLIN)) {
            return -1;
        }
        if (pfds[0].revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL)) {
            return 0;
        }
    }
    return -1;
}

static int read_exact(int fd, uint8_t *buf, size_t n)
{
    size_t got = 0;
    while (got < n && !g_stop) {
        if (wait_fd_or_stop(fd) != 0) return -1;
        ssize_t r = read(fd, buf + got, n - got);
        if (r == 0) return -1;
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        got += (size_t)r;
    }
    return got == n ? 0 : -1;
}

static int acquire_strm_buf(rx_ctx_t *c)
{
    pthread_mutex_lock(&c->strm_mtx);
    for (;;) {
        for (int i = 0; i < N_STRM_BUFS; i++) {
            if (!c->strm_busy[i]) {
                c->strm_busy[i] = 1;
                pthread_mutex_unlock(&c->strm_mtx);
                return i;
            }
        }
        if (g_stop) {
            pthread_mutex_unlock(&c->strm_mtx);
            return -1;
        }
        pthread_cond_wait(&c->strm_cv, &c->strm_mtx);
    }
}

static int serve_tcp(rx_ctx_t *c, int port)
{
    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    if (lfd < 0) { perror("socket"); return -1; }
    int one = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);

    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = INADDR_ANY;
    sa.sin_port = htons((uint16_t)port);
    if (bind(lfd, (struct sockaddr *)&sa, sizeof sa) < 0) { perror("bind"); close(lfd); return -1; }
    if (listen(lfd, 1) < 0) { perror("listen"); close(lfd); return -1; }

    fprintf(stderr, "listening on 0.0.0.0:%d (VIDEO0 zero-copy)\n", port);
    fflush(stderr);

    if (wait_fd_or_stop(lfd) != 0) {
        close(lfd);
        return -1;
    }
    int cfd = accept(lfd, NULL, NULL);
    close(lfd);
    if (cfd < 0) {
        if (!g_stop) perror("accept");
        return -1;
    }
    setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    fprintf(stderr, "client connected\n");
    fflush(stderr);

    uint64_t t0 = now_us();
    uint8_t hdr[4];
    while (!g_stop && read_exact(cfd, hdr, 4) == 0) {
        uint32_t len = (uint32_t)hdr[0] | ((uint32_t)hdr[1] << 8) |
                       ((uint32_t)hdr[2] << 16) | ((uint32_t)hdr[3] << 24);
        if (len == 0 || len > MAX_AU_BYTES) {
            fprintf(stderr, "bad AU length %u\n", len);
            break;
        }
        int sidx = acquire_strm_buf(c);
        if (sidx < 0) break;
        if (read_exact(cfd, (uint8_t *)c->strm_va[sidx], len) != 0) {
            cb_strm_empty(c, c->strm_desc[sidx]);
            break;
        }
        PUT_U32(c->strm_desc[sidx], 0x40, len);
        PUT_U64(c->strm_desc[sidx], 0x1c0, now_us() - t0);
        void *req[2] = { NULL, c->strm_desc[sidx] };
        int rc = c->sym.vdec_decstrm(c->vdec, req);
        if (rc != 0) {
            cb_strm_empty(c, c->strm_desc[sidx]);
            __atomic_add_fetch(&c->st_errors, 1, __ATOMIC_RELAXED);
        } else {
            c->st_submitted++;
            if (c->st_submitted == 1 || (c->st_submitted % 240) == 0) {
                fprintf(stderr, "stats: sub=%lu dec=%lu push=%lu pop=%lu reclaim=%lu skip=%lu err=%lu\n",
                        c->st_submitted,
                        __atomic_load_n(&c->st_decoded, __ATOMIC_RELAXED),
                        __atomic_load_n(&c->st_pushed, __ATOMIC_RELAXED),
                        __atomic_load_n(&c->st_popped, __ATOMIC_RELAXED),
                        __atomic_load_n(&c->st_reclaimed, __ATOMIC_RELAXED),
                        __atomic_load_n(&c->st_skipped, __ATOMIC_RELAXED),
                        __atomic_load_n(&c->st_errors, __ATOMIC_RELAXED));
                fflush(stderr);
            }
        }
    }

    close(cfd);
    fprintf(stderr, "client closed: sub=%lu dec=%lu push=%lu pop=%lu reclaim=%lu skip=%lu err=%lu\n",
            c->st_submitted,
            __atomic_load_n(&c->st_decoded, __ATOMIC_RELAXED),
            __atomic_load_n(&c->st_pushed, __ATOMIC_RELAXED),
            __atomic_load_n(&c->st_popped, __ATOMIC_RELAXED),
            __atomic_load_n(&c->st_reclaimed, __ATOMIC_RELAXED),
            __atomic_load_n(&c->st_skipped, __ATOMIC_RELAXED),
            __atomic_load_n(&c->st_errors, __ATOMIC_RELAXED));
    fflush(stderr);
    return 0;
}

static int parse_int_range(const char *s, int lo, int hi, int *out)
{
    char *end = NULL;
    errno = 0;
    long v = strtol(s, &end, 10);
    if (errno != 0 || !end || end == s || *end != '\0' || v < lo || v > hi) {
        return -1;
    }
    *out = (int)v;
    return 0;
}

int main(int argc, char **argv)
{
    int port = 5572;
    int width = 1920;
    int height = 1080;
    int nframes = 8;
    int max_queued = 3;
    int enable_hud = 0;
    int smoke_test = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            if (parse_int_range(argv[++i], 1, 65535, &port) != 0) {
                fprintf(stderr, "invalid --port (must be 1..65535)\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--width") == 0 && i + 1 < argc) {
            if (parse_int_range(argv[++i], 320, 3840, &width) != 0 || (width & 1)) {
                fprintf(stderr, "invalid --width (must be even 320..3840)\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--height") == 0 && i + 1 < argc) {
            if (parse_int_range(argv[++i], 240, 2160, &height) != 0 || (height & 1)) {
                fprintf(stderr, "invalid --height (must be even 240..2160)\n");
                return 2;
            }
        } else if (strcmp(argv[i], "--nframes") == 0 && i + 1 < argc) {
            if (parse_int_range(argv[++i], 4, MAX_FRM_BUFS, &nframes) != 0) {
                fprintf(stderr, "invalid --nframes (must be 4..%d)\n", MAX_FRM_BUFS);
                return 2;
            }
        } else if (strcmp(argv[i], "--max-queued") == 0 && i + 1 < argc) {
            if (parse_int_range(argv[++i], 0, MAX_FRM_BUFS, &max_queued) != 0) {
                fprintf(stderr, "invalid --max-queued (must be 0..%d)\n", MAX_FRM_BUFS);
                return 2;
            }
        } else if (strcmp(argv[i], "--hud") == 0) {
            enable_hud = 1;
        } else if (strcmp(argv[i], "--smoke-test") == 0) {
            smoke_test = 1;
        } else {
            fprintf(stderr, "unknown argument: %s\n", argv[i]);
            return 2;
        }
    }

    if (pipe(g_sig_pipe) == 0) {
        fcntl(g_sig_pipe[0], F_SETFL, O_NONBLOCK);
        fcntl(g_sig_pipe[1], F_SETFL, O_NONBLOCK);
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_sig;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0; /* Do NOT set SA_RESTART so accept()/read() unblock immediately */
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    rx_ctx_t *c = calloc(1, sizeof *c);
    if (!c) return 1;
    c->width = width;
    c->height = height;
    c->nframes = nframes;
    c->max_queued = max_queued;
    c->enable_hud = enable_hud;
    pthread_mutex_init(&c->strm_mtx, NULL);
    pthread_cond_init(&c->strm_cv, NULL);
    pthread_mutex_init(&c->ret_mtx, NULL);
    pthread_cond_init(&c->ret_cv, NULL);
    pthread_mutex_init(&c->held_mtx, NULL);

    if (load_hal(c) != 0) _exit(2);
    if (init_pipeline(c) != 0) _exit(3);
    init_osd(c);

    if (smoke_test) {
        /* Intentional live hardware HAL/VDEC/VIDEO0 init verification.
         * _exit(0) skips DJI DUSS C++ destructors (which hang on teardown);
         * the Linux kernel automatically closes /dev/ion and /dev/dji_display fds. */
        fprintf(stderr, "SMOKE_TEST_OK\n");
        fflush(stderr);
        _exit(0);
    }

    serve_tcp(c, port);
    /* Use _exit() to skip DJI HAL framework destructors on teardown */
    _exit(0);
}
