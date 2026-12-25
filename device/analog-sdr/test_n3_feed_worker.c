/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Host test of the live feed's worker (avc_run in n3_avc.h, --avc-stream): what the receiver publishes for an
 * NTSC or a PAL camera, for no camera at all and for a change between them, against what the encoder is set up
 * for, what the PC receives and what feed.status says. The encoder is a fake that writes the size, the rate and
 * the mean colours it was given into each access unit. The screen's scaler is not part of it. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* ---- what n3_analog_disp.c gives n3_avc.h ---- */
#include "sdr/sdr_shm3.h"
#define DISP_W 1920
#define DISP_H 1080
#define DISP_STRIDE 2048
#define CANVAS_W 640u
#define CANVAS_H 360u
#define DVR_DIR "./"
#define DEFAULT_SHM_PATH "./sdr-shm.bin"
#define FEED_BLANK_US 1500000ULL
#define FEED_LOCK_US 1500000ULL
#include "n3_shm.h"
typedef struct { const char *name; void *attach, *detach, *priv; } duss_hal_dev_desc_t;
typedef int (*fn_hal_init_t)(duss_hal_dev_desc_t *);
static volatile sig_atomic_t g_stop;
static void on_sig(int sig) { (void)sig; g_stop = 1; }
static uint64_t now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}
typedef struct { int areas, count; } ui_list;
typedef struct { int y0, y1, x0, x1; } overlay_rect;
typedef struct { struct { uint32_t *canvas; overlay_rect rect[4]; unsigned count; } strip; const ui_list *ui; } live_overlay;
static struct { int vlinear; } yuv_geom[2];
static int render_background;
static int render_helpers_start(void) { return 1; }
static void ui_banner(ui_list *l, const char *s) { (void)l; (void)s; }
static void render_synth_frame(uint32_t *c, unsigned n) { (void)c; (void)n; }
static void render_nv12(const uint32_t *s, unsigned h, unsigned w, const uint32_t *o, const ui_list *u, uint8_t *to) {
    (void)s; (void)h; (void)w; (void)o; (void)u;
    memset(to, 1, DISP_STRIDE * DISP_H * 3 / 2);
}
static void render_yuv_finish(const uint32_t *s, unsigned h, unsigned w, unsigned f, int a, uint8_t *to,
                              const live_overlay *o, int y, int l, int share) {
    (void)f; (void)a; (void)y; (void)l; (void)share;
    render_nv12(s, h, w, NULL, o->ui, to);
}
static void resample_shm3_to_640x360(const uint32_t *s, unsigned w, unsigned h, unsigned p, const uint32_t *o, int a,
                                     int u, uint32_t *to) {
    (void)s; (void)w; (void)h; (void)p; (void)o; (void)a; (void)u; (void)to;
}

/* ---- the encoder ---- */
#include <OMX_Component.h>
static OMX_CALLBACKTYPE fake_cb;
static OMX_PARAM_PORTDEFINITIONTYPE fake_port[2];
static OMX_BUFFERHEADERTYPE *fake_out[16];
static unsigned fake_n, fake_pictures;
#ifndef FAKE_ENCODE
#define FAKE_ENCODE fake_encode
/* SPS and PPS with every 30th picture; the slice says what the encoder saw. Text, so no start code can appear in it. */
static size_t fake_encode(const OMX_VIDEO_PORTDEFINITIONTYPE *v, const uint8_t *nv12, uint8_t *to, unsigned n) {
    unsigned long long sum[3] = {0, 0, 0};
    for (unsigned y = 0; y < v->nFrameHeight; y++)
        for (unsigned x = 0; x < v->nFrameWidth; x++)
            sum[0] += nv12[y * (unsigned)v->nStride + x];
    const uint8_t *c = nv12 + (size_t)v->nStride * v->nSliceHeight;
    for (unsigned y = 0; y < v->nFrameHeight / 2; y++)
        for (unsigned x = 0; x < v->nFrameWidth; x++)
            sum[1 + (x & 1u)] += c[y * (unsigned)v->nStride + x];
    const unsigned all = v->nFrameWidth * v->nFrameHeight;
    int k = 0;
    if (n % 30 == 0)
        k = sprintf((char *)to, "%c%c%c%c%csps%c%c%c%c%cpps", 0, 0, 0, 1, 0x67, 0, 0, 0, 1, 0x68);
    k += sprintf((char *)to + k, "%c%c%c%c%cw=%u h=%u rate=%u y=%u cb=%u cr=%u ", 0, 0, 0, 1, n % 30 ? 0x41 : 0x65,
                 (unsigned)v->nFrameWidth, (unsigned)v->nFrameHeight, (unsigned)v->xFramerate,
                 (unsigned)(sum[0] / all), (unsigned)(sum[1] / (all / 4)), (unsigned)(sum[2] / (all / 4)));
    return (size_t)k;
}
#endif
static OMX_ERRORTYPE fake_command(OMX_HANDLETYPE h, OMX_COMMANDTYPE c, OMX_U32 s, OMX_PTR d) {
    (void)d;
    if (s == OMX_StateLoaded || (s == OMX_StateIdle && fake_pictures))
        usleep(150000); /* the real one takes its time to close */
    return fake_cb.EventHandler(h, NULL, OMX_EventCmdComplete, c, s, NULL);
}
static OMX_ERRORTYPE fake_get(OMX_HANDLETYPE h, OMX_INDEXTYPE i, OMX_PTR p) {
    (void)h; (void)i;
    OMX_PARAM_PORTDEFINITIONTYPE *q = p;
    *q = fake_port[q->nPortIndex];
    return OMX_ErrorNone;
}
static OMX_ERRORTYPE fake_set(OMX_HANDLETYPE h, OMX_INDEXTYPE i, OMX_PTR p) {
    (void)h; (void)i;
    OMX_PARAM_PORTDEFINITIONTYPE q = *(OMX_PARAM_PORTDEFINITIONTYPE *)p;
    if (!q.nPortIndex) { /* like the N3's: rows of 768 bytes for 640, the slice height kept */
        q.format.video.nStride = (q.format.video.nStride + 255) & ~255;
        q.format.video.nSliceHeight = (q.format.video.nSliceHeight + 7) & ~7u;
        q.nBufferSize = (OMX_U32)q.format.video.nStride * q.format.video.nSliceHeight * 3 / 2;
    }
    fake_port[q.nPortIndex] = q;
    return OMX_ErrorNone;
}
static OMX_ERRORTYPE fake_alloc(OMX_HANDLETYPE h, OMX_BUFFERHEADERTYPE **b, OMX_U32 port, OMX_PTR a, OMX_U32 n) {
    (void)h; (void)port; (void)a;
    *b = calloc(1, sizeof **b);
    (*b)->pBuffer = calloc(1, n);
    (*b)->nAllocLen = n;
    return OMX_ErrorNone;
}
static OMX_ERRORTYPE fake_free(OMX_HANDLETYPE h, OMX_U32 p, OMX_BUFFERHEADERTYPE *b) { (void)h; (void)p; (void)b; return OMX_ErrorNone; }
static OMX_ERRORTYPE fake_fill(OMX_HANDLETYPE h, OMX_BUFFERHEADERTYPE *b) { (void)h; fake_out[fake_n++] = b; return OMX_ErrorNone; }
static OMX_ERRORTYPE fake_empty(OMX_HANDLETYPE h, OMX_BUFFERHEADERTYPE *b) {
    OMX_BUFFERHEADERTYPE *o = fake_out[--fake_n];
    o->nFilledLen = (OMX_U32)FAKE_ENCODE(&fake_port[0].format.video, b->pBuffer, o->pBuffer, fake_pictures++);
    o->nTimeStamp = b->nTimeStamp;
    fake_cb.EmptyBufferDone(h, NULL, b);
    return fake_cb.FillBufferDone(h, NULL, o);
}
static OMX_ERRORTYPE fake_config(OMX_HANDLETYPE h, OMX_INDEXTYPE i, OMX_PTR p) { (void)h; (void)i; (void)p; return OMX_ErrorNotImplemented; }
static int fake_hal(duss_hal_dev_desc_t *d) { (void)d; return 0; }
static OMX_ERRORTYPE fake_init(void) { return OMX_ErrorNone; }
static OMX_ERRORTYPE fake_handle(OMX_HANDLETYPE *h, OMX_STRING n, OMX_PTR a, OMX_CALLBACKTYPE *cb) {
    static OMX_COMPONENTTYPE c;
    (void)n; (void)a;
    fake_cb = *cb;
    c.SendCommand = fake_command;
    c.GetParameter = fake_get;
    c.SetParameter = fake_set;
    c.AllocateBuffer = fake_alloc;
    c.FreeBuffer = fake_free;
    c.FillThisBuffer = fake_fill;
    c.EmptyThisBuffer = fake_empty;
    c.SetConfig = fake_config;
    for (unsigned i = 0; i < 2; i++) {
        fake_port[i] = (OMX_PARAM_PORTDEFINITIONTYPE){.nSize = sizeof fake_port[i], .nPortIndex = i, .eDir = i};
        fake_port[i].nBufferSize = i ? 1u << 20 : DISP_STRIDE * DISP_H * 3 / 2;
        fake_port[i].format.video.eCompressionFormat = i ? OMX_VIDEO_CodingAVC : OMX_VIDEO_CodingUnused;
        fake_port[i].format.video.eColorFormat = OMX_COLOR_FormatYUV420SemiPlanar;
        fake_port[i].format.video.nFrameWidth = DISP_W; /* the recorder takes these as they are */
        fake_port[i].format.video.nFrameHeight = DISP_H;
        fake_port[i].format.video.nStride = i ? 0 : DISP_STRIDE;
        fake_port[i].format.video.nSliceHeight = i ? 0 : DISP_H;
    }
    *h = &c;
    return OMX_ErrorNone;
}
static OMX_ERRORTYPE fake_release(OMX_HANDLETYPE h) { (void)h; return OMX_ErrorNone; }
static void *fake_dlopen(const char *name, int how) { (void)name; (void)how; return fake_out; }
static void *fake_dlsym(void *lib, const char *name) {
    (void)lib;
    return !strcmp(name, "duss_hal_initialize") ? (void *)fake_hal : !strcmp(name, "OMX_GetHandle") ? (void *)fake_handle
           : !strcmp(name, "OMX_FreeHandle") ? (void *)fake_release : (void *)fake_init;
}
#define dlopen fake_dlopen
#define dlsym fake_dlsym
#include "n3_avc.h"
#undef dlopen
#undef dlsym

/* ---- the receiver: what s2_sdr_daemon_n3.c commits ---- */
static sdr_shm3_t *shm;
static unsigned shm_gen;
static void shm_make(void) {
    unlink(DEFAULT_SHM_PATH);
    int fd = open(DEFAULT_SHM_PATH, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0 || ftruncate(fd, sizeof *shm))
        exit(2);
    shm = mmap(NULL, sizeof *shm, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    shm->magic = SDR_SHM3_MAGIC;
}
static unsigned shm_slot(unsigned h, unsigned fmt) {
    const unsigned s = sdr_shm3_next_slot(shm->active_slot);
    sdr_shm3_slot_t *sl = &shm->slot[s];
    __atomic_store_n(&sl->gen, 0u, __ATOMIC_RELEASE);
    sl->w = sl->stride = 640;
    sl->h = h;
    sl->frame_h = (fmt & SHM3_FMT_FIELD) ? 2 * h : h;
    sl->fmt = fmt;
    __atomic_store_n(&sl->gen, ++shm_gen, __ATOMIC_RELEASE);
    return s;
}
static void shm_commit(unsigned s, unsigned mode, unsigned flags) {
    shm->slot[s].ts_us = now_us();
    shm->mode = mode;
    shm->flags = flags;
    __atomic_store_n(&shm->active_slot, s, __ATOMIC_RELEASE);
    __atomic_fetch_add(&shm->commit_seq, 1u, __ATOMIC_ACQ_REL);
    __atomic_fetch_add(&shm->pub_seq, 1u, __ATOMIC_ACQ_REL);
    syscall(SYS_futex, (uint32_t *)&shm->pub_seq, FUTEX_WAKE, 100, NULL, NULL, 0);
}

#ifndef FEED_WORKER_BENCH
/* What the receiver sends. LOCKED: bit 3 of shm.flags, "a camera's picture". */
enum { LOCKED = 8, NTSC_FRAME, PAL_FRAME, NTSC_FIELD, PAL_FIELD, NTSC_ARGB, PAL_ARGB, PAL_UNFLAGGED, STATIC_480, STATIC_576, SCAN, SILENCE };
static void publish(int what) {
    static unsigned odd;
    if (what == SILENCE)
        return;
    const int pal = what == PAL_FRAME || what == PAL_FIELD || what == PAL_ARGB || what == PAL_UNFLAGGED || what == STATIC_576;
    const int field = what == NTSC_FIELD || what == PAL_FIELD, yuv = field || what == NTSC_FRAME || what == PAL_FRAME || what == PAL_UNFLAGGED;
    const int quiet = what == STATIC_480 || what == STATIC_576;
    const unsigned h = what == SCAN ? 360 : (pal ? 576u : 480u) / (field ? 2 : 1);
    const unsigned s = shm_slot(h, (yuv ? SHM3_FMT_YUV : 0) | (what == SCAN ? SHM3_FMT_UI | SHM3_FMT_NEAREST : 0) |
                                       (field ? SHM3_FMT_FIELD | (odd++ & 1u ? SHM3_FMT_PARITY : 0) : 0));
    uint8_t *p = (uint8_t *)shm->pixels[s];
    if (yuv)
        for (unsigned y = 0; y < h; y++, p += 1280) {
            memset(p, 100, 640);
            memset(p + 640, 90, 320);
            memset(p + 960, 200, 320);
        }
    else
        for (unsigned i = 0; i < 640 * h; i++)
            shm->pixels[s][i] = quiet ? 0xff808080u : 0xffff0000u; /* grey, or pure red */
    shm_commit(s, what == SCAN ? 2 : 1, quiet || what == SCAN || what == PAL_UNFLAGGED ? 0 : LOCKED);
}

static int fails;
#define CHECK(c, ...)                                    \
    do {                                                 \
        if (!(c)) {                                      \
            printf("FAIL line %d: ", __LINE__);          \
            printf(__VA_ARGS__);                         \
            printf("\n");                                \
            fails++;                                     \
        }                                                \
    } while (0)

static void state(char *to, size_t size) {
    char all[512] = "";
    int fd = open(FEED_STATUS, O_RDONLY);
    ssize_t n = fd < 0 ? 0 : read(fd, all, sizeof all - 1);
    if (fd >= 0)
        close(fd);
    all[n > 0 ? n : 0] = 0;
    const char *p = strstr(all, "feed_state=");
    snprintf(to, size, "%.*s", p ? (int)strcspn(p + 11, "\n") : 0, p ? p + 11 : "");
}
static pid_t worker;
static int reader = -1;
static unsigned port;
static void start(void) {
    unlink(FEED_STATUS);
    port = 20000u + (unsigned)getpid() % 20000u + (port % 7u) + 1u;
    fflush(stdout);
    worker = fork();
    if (!worker) {
        if (!getenv("FEED_LOG")) { int n = open("/dev/null", O_WRONLY); dup2(n, 2); }
        feed_status("starting"); /* as main() in n3_analog_disp.c does */
        int rc = avc_run(0, 1, 0, (int)port, 0);
        feed_status(feed_end);
        _exit(rc);
    }
    reader = -1;
}
/* The last picture the PC got, and how the stream stands. */
static struct { unsigned n, w, h, rate, y, cb, cr; int closed; char state[64]; } got;
static void read_feed(void) {
    static char keep[1 << 16];
    static size_t have;
    if (reader < 0) {
        struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
        reader = socket(AF_INET, SOCK_STREAM, 0);
        have = 0;
        if (connect(reader, (struct sockaddr *)&a, sizeof a)) {
            close(reader);
            reader = -1;
            return;
        }
    }
    for (;;) {
        const ssize_t n = recv(reader, keep + have, sizeof keep - 1 - have, MSG_DONTWAIT);
        if (n == 0 || (n < 0 && errno != EAGAIN)) {
            if (!got.closed)
                state(got.state, sizeof got.state); /* what the app reads when its connection ends */
            got.closed = 1;
        }
        if (n <= 0)
            return;
        have += (size_t)n;
        for (size_t i = 0; i < have; i++)
            if (!keep[i])
                keep[i] = 1;
        keep[have] = 0;
        char *p = keep, *q;
        while ((q = strstr(p, "w=")) && strstr(q, "cr=") && strchr(strstr(q, "cr="), ' ')) {
            sscanf(q, "w=%u h=%u rate=%u y=%u cb=%u cr=%u", &got.w, &got.h, &got.rate, &got.y, &got.cb, &got.cr);
            got.n++;
            p = strchr(strstr(q, "cr="), ' ');
        }
        have -= (size_t)(p - keep);
        memmove(keep, p, have);
    }
}
/* The receiver sends this for so long while the PC reads. Stops when the worker is gone. */
static void run(int what, unsigned ms) {
    const uint64_t end = now_us() + ms * 1000u;
    memset(&got, 0, sizeof got);
    while (now_us() < end && !got.closed) {
        publish(what);
        usleep(16000);
        read_feed();
    }
}
static int finish(void) {
    int st = 0;
    if (reader >= 0)
        close(reader);
    if (!got.closed)
        kill(worker, SIGTERM);
    waitpid(worker, &st, 0);
    return st;
}
#define PICTURE(H, RATE) (got.n >= 10 && got.w == 640 && got.h == (H) && got.rate == (RATE) && !got.closed)
#define SHOW "%u pictures, last %ux%u rate %u y %u cb %u cr %u, closed %d, state %s", got.n, got.w, got.h, got.rate, got.y, \
             got.cb, got.cr, got.closed, got.state
enum { R60 = 3928227, R50 = 50 << 16 };

/* Each system at its own size and rate, whole pictures and fields, YUV and ARGB (the Quality preset). */
static void test_systems(void) {
    static const struct { int what; unsigned h, rate; int red; } c[] = {
        {NTSC_FRAME, 480, R60, 0}, {PAL_FRAME, 576, R50, 0}, {NTSC_FIELD, 480, R60, 0},
        {PAL_FIELD, 576, R50, 0}, {NTSC_ARGB, 480, R60, 1}, {PAL_ARGB, 576, R50, 1}};
    for (unsigned i = 0; i < sizeof c / sizeof *c; i++) {
        publish(c[i].what);
        start();
        run(c[i].what, 900);
        CHECK(PICTURE(c[i].h, c[i].rate), "system: " SHOW);
        /* BT.601 red: Y 82, Cb 90, Cr 240 */
        CHECK(c[i].red ? abs((int)got.y - 82) < 3 && abs((int)got.cb - 90) < 3 && abs((int)got.cr - 240) < 3
                       : got.y == 100 && got.cb == 90 && got.cr == 200, "colours: " SHOW);
        finish();
    }
}
/* Another camera: the encoder's picture no longer fits. The feed ends and has said why by the time the PC sees
 * the end, and a new one has the new size. */
static void test_other_system(void) {
    static const int from[] = {NTSC_FRAME, PAL_FRAME, NTSC_FIELD, PAL_FIELD};
    for (unsigned i = 0; i < 4; i++) {
        publish(from[i]);
        start();
        run(from[i], 700);
        CHECK(PICTURE(i & 1 ? 576 : 480, i & 1 ? R50 : R60), "before the change: " SHOW);
        run(from[i ^ 1], 1500);
        CHECK(got.closed && !strcmp(got.state, "ended:picture changed"), "after the change: " SHOW);
        finish();
        start();
        run(from[i ^ 1], 700);
        CHECK(PICTURE(i & 1 ? 480 : 576, i & 1 ? R60 : R50), "started again: " SHOW);
        finish();
    }
}
/* The receiver writes the flags just before it switches the slot, so a picture can carry the flags of its
 * neighbour. A YUV picture is never noise, and one or two of another size are no other system. */
static void test_torn_flags(void) {
    publish(NTSC_FRAME);
    start();
    run(NTSC_FRAME, 500);
    for (int i = 0; i < 5; i++) {
        publish(PAL_UNFLAGGED);
        usleep(16000);
        run(NTSC_FRAME, 100);
    }
    run(NTSC_FRAME, 300);
    CHECK(PICTURE(480, R60) && got.y == 100 && got.cb == 90 && got.cr == 200, "torn flags: " SHOW);
    finish();
}
/* No camera for a while (a channel change, the transmitter off): the receiver publishes grey noise as ARGB, 576
 * lines until it has seen NTSC. That is no other video system: the PC gets the noise and then the picture again. */
static void test_static(void) {
    static const int camera[] = {NTSC_FRAME, PAL_FIELD}, noise[] = {STATIC_576, STATIC_480};
    for (unsigned i = 0; i < 2; i++) {
        publish(camera[i]);
        start();
        run(camera[i], 600);
        run(noise[i], 600);
        CHECK(PICTURE(i ? 576 : 480, i ? R50 : R60) && abs((int)got.y - 126) < 3 && abs((int)got.cb - 128) < 2,
              "noise: " SHOW);
        run(camera[i], 600);
        CHECK(PICTURE(i ? 576 : 480, i ? R50 : R60) && got.y == 100, "camera is back: " SHOW);
        run(i ? PAL_ARGB : NTSC_ARGB, 600);
        CHECK(PICTURE(i ? 576 : 480, i ? R50 : R60) && got.cr > 230, "Quality preset: " SHOW);
        finish();
    }
}
/* Started before the camera: the noise says nothing about the system, so the worker waits for a picture. */
static void test_start_in_static(void) {
    publish(STATIC_576);
    start();
    run(STATIC_576, 500);
    run(NTSC_FRAME, 700);
    CHECK(PICTURE(480, R60), "camera after the start: " SHOW);
    finish();
    publish(STATIC_576);
    start();
    run(STATIC_576, 2500);
    char s[64];
    state(s, sizeof s);
    CHECK(!strcmp(s, "error:no picture"), "no camera: %s", s);
    got.closed = 1;
    finish();
}
/* A channel scan publishes its own screen for longer than FEED_BLANK_US. The session is alive. */
static void test_scan_and_silence(void) {
    publish(PAL_FRAME);
    start();
    run(PAL_FRAME, 500);
    run(SCAN, 2500);
    CHECK(!got.closed, "scan: " SHOW);
    run(PAL_FRAME, 500);
    CHECK(PICTURE(576, R50), "after the scan: " SHOW);
    run(SILENCE, 4000);
    CHECK(got.closed && !strcmp(got.state, "ended:no picture"), "silence: " SHOW);
    finish();
}

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    if (argc > 1 && chdir(argv[1])) /* where the shared picture and feed.status go */
        return 2;
    shm_make();
    test_systems();
    test_other_system();
    test_torn_flags();
    test_static();
    test_start_in_static();
    test_scan_and_silence();
    puts(fails ? "FAILED" : "ALL OK");
    return fails != 0;
}
#endif
