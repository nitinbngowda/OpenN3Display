/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The LCD watcher of n3_lcd_phase.h (n3_lcd_control) against a simulated display, camera and renderer: when it changes
 * the timing, and that every way out gives 60 Hz back. Linux only. Built and run by tests/test_analog_native.py. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <sched.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>

/* Always evaluated (side effects inside), also under -DNDEBUG. */
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

static uint64_t sim_now;
static uint64_t now_us(void) { return sim_now; }
static int sim_usleep(useconds_t us);
static int sim_ioctl(int fd, unsigned long what, void *arg);
static pid_t sim_getppid(void);
static void *sim_mmap(void *at, size_t size, int prot, int flags, int fd, long offset);
static int sim_munmap(void *at, size_t size) { (void)at; (void)size; return 0; }
static uint32_t sim_read(volatile uint32_t *p);
static void sim_write(volatile uint32_t *p, uint32_t v);
#define N3_REGS_READ(p) sim_read(p)
#define N3_REGS_WRITE(p, v) sim_write(p, v)
/* A /proc of our own, and what the watcher asks of the threads in it. */
static char proc_root[64];
static struct { pid_t tid; int policy, priority; } asked[32];
static unsigned n_asked;
static const char *sim_path(const char *path)
{
    static char p[320];
    snprintf(p, sizeof p, "%s%s", proc_root, path);
    return p;
}
static int sim_open(const char *path, int flags) { return strncmp(path, "/proc/", 6) ? 1000 : open(sim_path(path), flags); }
static int sim_close(int fd) { return fd == 1000 ? 0 : close(fd); }
static DIR *sim_opendir(const char *path) { return *proc_root ? opendir(sim_path(path)) : NULL; }
static int sim_sched(pid_t tid, int policy, const struct sched_param *param)
{
    if (tid && n_asked < 32) {
        asked[n_asked].tid = tid;
        asked[n_asked].policy = policy;
        asked[n_asked++].priority = param->sched_priority;
    }
    return 0;
}
static void (*sim_signal(int sig, void (*handler)(int)))(int) { (void)sig; return handler; }
static int early_file;           /* the bench's own phase for Beam */
static char early_text[16];       /* what is written in it */
static FILE *sim_fopen(const char *path, const char *mode)
{
    CHECK(strstr(path, "exp_beam_early"));
    return early_file ? fmemopen(early_text, sizeof early_text, mode) : NULL;
}
#define fopen sim_fopen
#define mmap sim_mmap
#define munmap sim_munmap
#define usleep sim_usleep
#define ioctl sim_ioctl
#define getppid sim_getppid
#define open sim_open
#define close sim_close
#define opendir sim_opendir
#define signal sim_signal
#define sched_setscheduler sim_sched
#include "n3_lcd_phase.h"
#undef fopen
#undef mmap
#undef munmap
#undef usleep
#undef ioctl
#undef getppid
#undef open
#undef close
#undef opendir
#undef signal
#undef sched_setscheduler

#define S 1000000ull
#define OWNER 77
/* mode: 0 Off, 1 Standard, 2 Ultra. field: a stable NTSC field of the live picture. */
typedef struct { int mode, field; double phase; int channel; } sim_input;
static double standard_wait;     /* push to VSYNC in the last lock of Standard */
static double beam_wait;         /* end of the field to VSYNC in Ultra, at the last field */
static int with_regs;            /* the goggles let us at the controller */
/* The phase of Ultra is one that is moved: with the controller, unless the bench wants another. */
static int sim_deep(void) { return early_file && atof(early_text) <= 30000 && *early_text ? atof(early_text) > N3_LCD_BEAM_FIXED_MAX : with_regs && !n3_lcd_by_driver; }
static struct {
    n3_lcd_shared shm;
    uint32_t timing[13], driver[13]; /* what the LCD runs with, what the driver believes */
    uint32_t lcdc[1024], dsi[1024];  /* the controller's words, for n3_lcd_regs.h */
    unsigned direct, resets;         /* changes made there, resets of the panel's link */
    int failing;                     /* the link asks for pixels that are not there */
    int slipping;                    /* it does so once in every frame */
    double slip_seen;                /* the frame whose error was read */
    uint64_t slip_since, slipped;    /* and how long that lasted, the longest */
    uint64_t back_at;                /* the last change to another timing than stock */
    uint64_t turned_on;              /* when the last change was made */
    uint64_t fails_at, reinit_at;    /* the link fails by itself; the driver starts the display again */
    uint64_t stale_from, stale_to;   /* the driver does not clear the status word */
    double longest;                  /* between two VSYNCs */
    double vsync, field, last_vsync; /* the next of each, us */
    unsigned changes;
    uint64_t end, dead_at;        /* the renderer asks the watcher to stop, or is killed */
    uint64_t out_of_range;        /* time with the LCD locked at a phase outside the range */
    int last_channel;
    double locked_at[8];          /* field end to VSYNC when each lock of Ultra began, signed */
    unsigned locks;
    uint64_t lock_seen;
    sim_input (*input)(uint64_t at);
} sim;

static double sim_period(void) { return (double)sim.timing[4] * sim.timing[9] / 148.5; }
static const double sim_field_us = 1001000.0 / 60.0;

static void load_words(void);
static void sim_run(uint64_t until)
{
    while (sim_now < until) {
        double next = sim.vsync < sim.field ? sim.vsync : sim.field;
        if (next > (double)until) { sim_now = until; break; }
        if (next > (double)sim_now) sim_now = (uint64_t)next;
        const int alive = !sim.dead_at || sim_now < sim.dead_at;
        if (sim.fails_at && sim_now >= sim.fails_at) { sim.failing = 1; sim.fails_at = 0; }
        if (sim.reinit_at && sim_now >= sim.reinit_at) { sim.reinit_at = 0; memcpy(sim.timing, sim.driver, sizeof sim.timing); load_words(); }
        if (sim.vsync <= sim.field) {
            if (alive) n3_lcd_vsync(NULL, NULL, NULL);
            if (sim.last_vsync && sim.vsync - sim.last_vsync > sim.longest) sim.longest = sim.vsync - sim.last_vsync;
            sim.last_vsync = sim.vsync;
            sim.vsync += sim_period();
        } else {
            const sim_input in = sim.input(sim_now);
            if (alive) {
                if (sim_now >= sim.end) __atomic_store_n(&sim.shm.stop, 1, __ATOMIC_RELEASE);
                n3_lcd_want_beam(in.mode == 2, 0);
                if (!in.mode) n3_lcd_enable(0);
                if (in.channel != sim.last_channel) {
                    sim.last_channel = in.channel;
                    n3_lcd_retuned();
                }
                const uint64_t push = sim_now + (uint64_t)in.phase;
                if (in.mode && in.field && !n3_lcd_quiet()) {
                    n3_lcd_enable(1);
                    /* Stamped at once although the push is 3.3 ms on: the watcher looks 600 ms back, and skips what is ahead. */
                    n3_lcd_submitted(push + 3300, push);
                    if (sim.shm.owned && sim.timing[4] != 2200) {
                        double wait = fmod(sim.vsync - (double)push - (in.mode == 2 ? 0 : 3300) + 10 * sim_period(), sim_period());
                        if (in.mode == 2 && wait > (sim_deep() ? N3_LCD_DEEP_MAX : 12000)) wait -= sim_period();
                        if (in.mode == 2) beam_wait = wait;
                        if (in.mode == 1) standard_wait = wait;
                        if (in.mode == 2 && sim.shm.beam_since && sim.shm.beam_since != sim.lock_seen && sim.locks < 8) {
                            sim.lock_seen = sim.shm.beam_since;
                            sim.locked_at[sim.locks++] = wait;
                        }
                        if (in.mode == 2 && sim_deep() ? wait < N3_LCD_DEEP_MIN : in.mode == 2 ? wait < N3_LCD_BEAM_MIN - (early_file && *early_text == '0' ? 0 : N3_LCD_BEAM_EARLIER) || wait > N3_LCD_BEAM_MAX : wait < N3_LCD_PHASE_MIN || wait > N3_LCD_PHASE_MAX)
                            sim.out_of_range += (uint64_t)sim_field_us;
                    }
                }
            }
            sim.field += sim_field_us;
        }
    }
}
static unsigned fail_every;     /* every n-th change leaves the link failing */
static unsigned slip_every;     /* every n-th change leaves the link with an error in every frame */
static int stubborn, hopeless;  /* a reset of the link does not help; nor does the driver */
static void load_words(void)
{
    const int k = n3_regs_known(sim.timing[4], sim.timing[9]);
    CHECK(k >= 0);
    sim.lcdc[0] = 1;
    for (int i = 0; i < 5; ++i) sim.lcdc[n3_regs_lcdc_at[i] / 4] = n3_regs_timings[k].lcdc[i];
    sim.dsi[0] = 0x3134312a;
    sim.dsi[1] = 1;
    sim.dsi[N3_DSI_ERROR_IRQ / 4] = 0x181fff;
    for (int i = 0; i < 2; ++i) sim.dsi[n3_regs_dsi_at[i] / 4] = n3_regs_timings[k].dsi[i];
}
static void *sim_mmap(void *at, size_t size, int prot, int flags, int fd, long offset)
{
    (void)at; (void)size; (void)prot; (void)flags;
    if (!with_regs || fd != 1000) return MAP_FAILED;
    CHECK(offset == N3_REGS_LCDC || offset == N3_REGS_DSI);
    return offset == N3_REGS_LCDC ? sim.lcdc : sim.dsi;
}
/* The empty lines between a picture and its VSYNC: 12 at 60 Hz, 42 at 59.94 Hz. */
static double sim_porch(void) { return (double)sim.timing[4] / 148.5 * ((double)sim.timing[9] - 1113); }
static int in_gap(void) { return sim.vsync - (double)sim_now <= sim_porch(); }
static uint32_t sim_read(volatile uint32_t *p)
{
    if (p == &sim.lcdc[N3_LCDC_STATUS / 4]) {
        sim_run(sim_now + 1);
        const double left = sim.vsync - (double)sim_now;
        if (sim_now >= sim.stale_from && sim_now < sim.stale_to) return 0x384;
        return left <= sim_porch() ? 0x384 : left <= 1170 ? 8 : 3;
    }
    if (p == &sim.dsi[N3_DSI_ERROR / 4]) {
        if (sim.failing) return 0x80000;
        if (!sim.slipping || sim.dsi[N3_DSI_ERROR_IRQ / 4] & N3_DSI_UNDERFLOW) return 0; /* the driver's interrupt clears it at once */
        const int fresh = sim.slip_seen != sim.vsync;
        sim.slip_seen = sim.vsync;
        return fresh ? 0x80000 : 0;
    }
    return *p;
}
static void sim_write(volatile uint32_t *p, uint32_t v)
{
    const uint32_t was = *p;
    *p = v;
    if (p == &sim.dsi[N3_DSI_ERROR_IRQ / 4]) return;
    /* nothing is touched while a picture is on its way: 31 empty lines follow the start of a frame */
    CHECK(in_gap());
    if (p == &sim.dsi[N3_DSI_POWER / 4] && v && !was) {
        CHECK(!sim.turned_on || sim_now - sim.turned_on > 5000); /* in the gap of a change the panel goes black */
        sim.resets++;
        if (!stubborn) sim.failing = 0;
        if (!stubborn && sim.slipping) {
            sim.slipping = 0;
            if (sim_now - sim.slip_since > sim.slipped) sim.slipped = sim_now - sim.slip_since;
        }
    }
    if (p != sim.lcdc || !v || was) return;
    /* turned on again: the controller takes the new timing and starts a frame */
    CHECK(sim.lcdc[N3_LCDC_COMMIT / 4] == 1);
    const int k = n3_regs_now();
    CHECK(k >= 0);                   /* a whole timing, for both circuits */
    const uint32_t ht = n3_regs_timings[k].htotal, vt = n3_regs_timings[k].vtotal;
    const uint32_t t[13] = {148500, 1920, ht - 90, ht - 88, ht, 0, 1080, vt - 33, vt - 31, vt, 0, 0, 0};
    memcpy(sim.timing, t, sizeof t);
    sim.changes++;
    sim.direct++;
    CHECK(!(sim.dsi[N3_DSI_ERROR_IRQ / 4] & N3_DSI_UNDERFLOW));
    if (fail_every && sim.direct % fail_every == 0) sim.failing = 1;
    if (slip_every && sim.direct % slip_every == 0 && !sim.slipping) { sim.slipping = 1; sim.slip_since = sim_now; } /* later changes leave it so */
    sim.turned_on = sim_now;
    if (k) sim.back_at = sim_now;
    sim.vsync = (double)sim_now;
}
static int sim_usleep(useconds_t us) { sim_run(sim_now + us); return 0; }
static pid_t sim_getppid(void) { return sim.dead_at && sim_now >= sim.dead_at ? 1 : OWNER; }
static int sim_ioctl(int fd, unsigned long what, void *arg)
{
    n3_lcd_req *r = arg;
    (void)fd;
    if (what == 0xc4204424UL) { memcpy(r->timing, sim.driver, sizeof sim.driver); return 0; }
    CHECK(what == 0xc4204423UL);
    memcpy(sim.timing, r->timing, sizeof sim.timing);
    memcpy(sim.driver, r->timing, sizeof sim.driver);
    load_words();
    if (!hopeless) sim.failing = 0;
    sim.changes++;
    sim.vsync = sim.last_vsync + 23870;    /* the measured gap, which takes 9.5 ms off the phase */
    return 0;
}
static int sim_stock(void)
{
    n3_lcd_req stock, tuned;
    n3_lcd_timings(&stock, &tuned);
    return !memcmp(sim.timing, stock.timing, sizeof sim.timing);
}
static struct { uint64_t fails_at, reinit_at, stale_from, stale_to; int left_tuned; } later; /* for the next session */
/* One session of the watcher from its start to its end; the LCD must be at 60 Hz then. */
static void session(sim_input (*input)(uint64_t), uint64_t seconds, uint64_t dead_at)
{
    n3_lcd_req stock, tuned;
    n3_lcd_timings(&stock, &tuned);
    memset(&sim, 0, sizeof sim);
    sim.fails_at = later.fails_at;
    sim.reinit_at = later.reinit_at;
    sim.stale_from = later.stale_from;
    sim.stale_to = later.stale_to;
    memcpy(sim.timing, stock.timing, sizeof sim.timing);
    memcpy(sim.driver, stock.timing, sizeof sim.driver);
    if (later.left_tuned) memcpy(sim.timing, tuned.timing, sizeof sim.timing);
    load_words();
    n3_regs_close();
    sim_now = 100 * S;
    sim.vsync = sim.field = (double)sim_now;
    sim.end = sim_now + seconds * S;
    sim.dead_at = dead_at;
    sim.input = input;
    n3_lcd = &sim.shm;
    n3_lcd_control(OWNER);
    CHECK(sim_stock() && !sim.shm.owned);
    CHECK(!memcmp(sim.driver, stock.timing, sizeof sim.driver) && (hopeless || !sim.failing) && (stubborn || !sim.slipping));
    CHECK(sim.dsi[N3_DSI_ERROR_IRQ / 4] == 0x181fff);
}
static uint64_t t_s(uint64_t at) { return (at - 100 * S) / S; }

static sim_input steady(uint64_t at) { (void)at; return (sim_input){ 1, 1, 0, 0 }; }
static sim_input steady_ultra(uint64_t at) { (void)at; return (sim_input){ 2, 1, 0, 0 }; }
static sim_input off(uint64_t at) { (void)at; return (sim_input){ 0, 1, 0, 0 }; }
static sim_input short_losses(uint64_t at) { return (sim_input){ 1, t_s(at) < 30 || t_s(at) % 10 > 1, 0, 0 }; }
/* A weak signal: no picture for 8 of every 12 s. Then a battery change: 20 s without a picture, and the camera is back
 * at another phase. Then the transmitter is gone. */
static sim_input weak(uint64_t at) { return (sim_input){ 1, t_s(at) < 30 || t_s(at) % 12 > 7, 0, 0 }; }
static sim_input battery_change(uint64_t at)
{
    return (sim_input){ 1, t_s(at) < 40 || t_s(at) >= 60, t_s(at) >= 60 ? 8000 : 0, 0 };
}
static sim_input gone(uint64_t at)
{
    if (t_s(at) == 80) CHECK(!sim_stock());    /* 40 s without a picture */
    if (t_s(at) >= 87) CHECK(sim_stock());
    return (sim_input){ 1, t_s(at) < 40, 0, 0 };
}
static sim_input pal_after_60(uint64_t at) { return (sim_input){ 1, t_s(at) < 60, 0, 0 }; }
/* Another drone after 40 s: the picture is gone for a second and the new camera's fields end 8 ms later. */
static sim_input other_channel(uint64_t at)
{
    const int b = t_s(at) >= 40;
    return (sim_input){ 1, t_s(at) != 40, b ? 8000 : 0, b };
}
static sim_input other_channel_ultra(uint64_t at)
{
    sim_input in = other_channel(at);
    in.mode = 2;
    return in;
}

/* A camera 6 ppm slower than the LCD, as on the bench: the phase falls 0.37 ms a minute. */
static sim_input drifting(uint64_t at) { return (sim_input){ 2, 1, (double)(at - 100 * S) * 6.2e-6, 0 }; }
/* Too little time in the first lock; another camera's phase brings the next lock at 100 s, and one more at 260 s. */
static sim_input in_trouble(uint64_t at)
{
    const uint64_t t = t_s(at);
    n3_lcd_trouble(t < 60 ? 0 : 3);
    return (sim_input){ 2, t != 100 && t != 260, t < 100 || t >= 260 ? 0 : 8000, t < 100 ? 0 : t < 260 ? 1 : 2 };
}
/* Ultra for 60 s, then Standard on a signal that is gone for 0.4 s of every 2: never 3 s to measure a phase in. */
static int moved;                /* 1: the channel changes at the same time, to another camera */
static uint64_t tuned_since;     /* the first field of the weak part with the LCD locked */
static sim_input weak_after_ultra(uint64_t at)
{
    if (t_s(at) < 60) { tuned_since = 0; return (sim_input){ 2, 1, 0, 0 }; }
    if (!tuned_since && t_s(at) > 61 && !sim_stock()) tuned_since = at;
    return (sim_input){ 1, at % (2 * S) > 400000, moved ? 8000 : 0, moved };
}
/* The transmitter off for 5 s: Standard at once, and its camera is back at another phase, with the same short losses. */
static sim_input restarted_camera(uint64_t at)
{
    const int back = t_s(at) >= 65;
    if (t_s(at) < 60) return (sim_input){ 2, 1, 0, 0 };
    return (sim_input){ 1, back && at % (2 * S) > 400000, back ? 8000 : 0, 0 };
}
/* A channel change whose camera fits the lock, and weak two minutes later. */
static sim_input weak_after_fitting_channel(uint64_t at)
{
    if (t_s(at) < 160) return (sim_input){ 2, 1, 0, t_s(at) >= 40 };
    return (sim_input){ 1, at % (2 * S) > 400000, 0, 1 };
}
static int near(double a, double b) { return a > b - 500 && a < b + 500; }

/* Ultra's phase moved in the lock, by what was asked and without a pause. */
static int move_us[8];
static sim_input moving(uint64_t at)
{
    static uint64_t last;
    const uint64_t t = t_s(at);
    if (t != last && t >= 40 && t % 10 == 0 && t < 120) n3_lcd_move(move_us[(t - 40) / 10]);
    last = t;
    return (sim_input){ 2, 1, 0, 0 };
}
static void test_moves(void)
{
    static const int one[] = { 1000, -1000, 2000, -2000, 300, -300, -1220 };
    with_regs = 1;
    for (unsigned i = 0; i < sizeof one / sizeof *one; i++) {
        memset(move_us, 0, sizeof move_us);
        session(moving, 60, 0);
        const double before = beam_wait;
        move_us[0] = one[i];
        session(moving, 60, 0);
        printf("asked for %d us, moved by %.0f\n", one[i], beam_wait - before);
        CHECK(fabs(beam_wait - before - one[i]) < 150 && sim.changes == 4 && sim.direct == 4 && sim.locks == 1 && !sim.out_of_range && sim.longest < 17000);
    }
    static const int all[8] = { 1500, 1500, -1500, -1500, 700, -700, 2000, -2000 };
    memcpy(move_us, all, sizeof move_us);
    fail_every = 5;                              /* and with a link to repair now and then */
    session(moving, 200, 0);
    CHECK(sim.changes == 18 && sim.locks == 1 && !sim.out_of_range);
    fail_every = 0;
    for (int i = 0; i < 200; i++) session(moving, 60, 140 * S + (uint64_t)rand() % (4 * S)); /* killed in the middle of one */
    stubborn = 1;                                /* one goes wrong: the driver does the rest, at its own phase */
    fail_every = 2;
    session(moving, 300, 0);
    CHECK(sim.changes > sim.direct && n3_lcd_by_driver);
    fail_every = 0;
    stubborn = 0;
    with_regs = 0;                               /* only the driver changes the timing: nothing moves */
    session(moving, 200, 0);
    CHECK(sim.changes == 2);
}

/* The earlier phase: another target and range, no more timing changes, and the usual phase again after trouble. */
static void test_early(void)
{
    unsigned usual[2];
    for (with_regs = 0; with_regs < 2; with_regs++) {
        for (int early = 0; early < 2; early++) {
            const double target = N3_LCD_BEAM_TARGET - early * (with_regs ? N3_LCD_BEAM_DEEP : N3_LCD_BEAM_EARLIER);
            early_file = !early;
            strcpy(early_text, "0");
            session(steady_ultra, 300, 0);
            CHECK(sim.changes == 2 && !sim.out_of_range && sim.locks == 1 && near(sim.locked_at[0], target));
            session(steady, 300, 0);             /* Standard does not know the file */
            CHECK(sim.changes == 2 && !sim.out_of_range);
            session(drifting, 1500, 0);
            CHECK(sim.locks > (sim_deep() ? 0 : 3) && sim.locks < 8 && sim.out_of_range < 60 * S);
            for (unsigned i = 0; i < sim.locks; i++) CHECK(near(sim.locked_at[i], target));
            if (!early) usual[with_regs] = sim.changes;
            else CHECK(sim.changes <= usual[with_regs] + 2);
        }
        early_file = 1;                          /* the bench's own value: the VSYNC before the end of the field */
        strcpy(early_text, "3000\n");
        session(steady_ultra, 300, 0);
        CHECK(sim.changes == 2 && sim.locks == 1 && near(sim.locked_at[0], -500));
        strcpy(early_text, "99999");
        session(steady_ultra, 60, 0);
        CHECK(near(sim.locked_at[0], with_regs ? -8000 : 1500));
        *early_text = 0;
        session(in_trouble, 400, 0);
        /* a phase that is moved needs no other one */
        CHECK(sim.changes == 6 && sim.locks == 3 && near(sim.locked_at[0], with_regs ? -8000 : 1500) &&
              near(sim.locked_at[1], with_regs ? -8000 : 2500) && near(sim.locked_at[2], with_regs ? -8000 : 2500));
        early_file = 0;
    }
    with_regs = 0;
}

/* Off, Standard and Ultra in any order, each for 0.3 to 25 s. Once Off for 1.5 s the LCD is at 60 Hz. */
static uint64_t mode_until, off_since;
static int mode_now;
static sim_input any_order(uint64_t at)
{
    if (at >= mode_until) {
        mode_until = at + 300000 + (uint64_t)(rand() % 2 ? rand() % 2000 : rand() % 25000) * 1000;
        mode_now = rand() % 3;
        off_since = at;
    }
    if (!mode_now && at - off_since > 1500000) CHECK(sim_stock());
    return (sim_input){ mode_now, 1, 0, 0 };
}

static void put_stat(const char *dir, int tid, const char *comm, int priority, int policy)
{
    char path[200];
    snprintf(path, sizeof path, "%s/%d", dir, tid);
    CHECK(!mkdir(path, 0700));
    strcat(path, "/stat");
    FILE *f = fopen(path, "w");
    CHECK(f != NULL);
    fprintf(f, "%d (%s) S", tid, comm);
    for (int field = 4; field < 40; field++) fprintf(f, " %d", field);
    fprintf(f, " %d %d 0 0 0\n", priority, policy);
    CHECK(!fclose(f));
}
static int was_asked(pid_t tid, int policy, int priority)
{
    for (unsigned i = 0; i < n_asked; i++)
        if (asked[i].tid == tid && (asked[i].policy & 0xff) == policy && asked[i].priority == priority) return 1;
    return 0;
}

/* During a change the driver's threads go above the receiver's decoder, and the decoder leaves the real-time class.
 * Opened from the goggles' own menu the receiver is /vendor/odji_s2_sdr_daemon, and the kernel keeps 15 letters. */
static void test_priorities(const char *receiver)
{
    char dir[200], cmd[100];
    strcpy(proc_root, "/tmp/n3_lcd_XXXXXX");
    CHECK(mkdtemp(proc_root) != NULL);
    snprintf(dir, sizeof dir, "%s/proc", proc_root);
    CHECK(!mkdir(dir, 0700));
    put_stat(dir, 40, "vop0_rt_work_th", 1, SCHED_RR);
    put_stat(dir, 41, "vop0_dly_work_t", 1, SCHED_RR);
    put_stat(dir, 50, "another_daemon", 30, SCHED_FIFO);
    for (int in_task = 0; in_task < 2; in_task++) {    /* the kernel opens /proc/<thread> as well, without listing it */
        put_stat(dir, 60, receiver, 0, SCHED_OTHER);
        put_stat(dir, 61, receiver, 30, SCHED_FIFO);
        put_stat(dir, 62, receiver, 38, SCHED_FIFO);
        put_stat(dir, 63, receiver, 45, SCHED_FIFO);   /* the USB reader */
        snprintf(dir, sizeof dir, "%s/proc/60/task", proc_root);
        CHECK(in_task || !mkdir(dir, 0700));
    }
    n_asked = 0;
    n3_lcd_find_driver();
    session(steady, 20, 0);
    CHECK(sim.changes == 2);
    for (int tid = 40; tid <= 41; tid++) CHECK(was_asked(tid, SCHED_FIFO, N3_LCD_DRIVER_FIFO) && was_asked(tid, SCHED_RR, 1));
    CHECK(was_asked(61, SCHED_OTHER, 0) && was_asked(62, SCHED_OTHER, 0));
    CHECK(!was_asked(60, SCHED_OTHER, 0) && !was_asked(63, SCHED_OTHER, 0) && !was_asked(50, SCHED_OTHER, 0));
    snprintf(cmd, sizeof cmd, "rm -r %s", proc_root);
    CHECK(!system(cmd));
    *proc_root = 0;
    memset(n3_lcd_driver, 0, sizeof n3_lcd_driver);
}

/* Whole sessions. changes: of the timing, all of them made in the controller itself when it can be used; out: seconds with
 * the LCD locked at a phase outside the range, 0 for never. */
static void test_sessions(void)
{
    static const struct { sim_input (*input)(uint64_t); unsigned seconds, changes, out; } T[] = {
        { off, 60, 0, 0 }, { steady, 300, 2, 0 }, { steady_ultra, 300, 2, 0 }, { short_losses, 300, 2, 0 },
        { weak, 600, 2, 0 },                     /* a signal that comes and goes keeps the timing */
        { gone, 120, 2, 0 }, { pal_after_60, 120, 2, 0 }, { battery_change, 200, 4, 10 },
        /* the lock on the other camera takes some seconds, not the two minutes between recalibrations */
        { other_channel, 200, 4, 10 }, { other_channel_ultra, 200, 4, 10 },
    };
    for (with_regs = 0; with_regs < 2; with_regs++) {
        for (unsigned i = 0; i < sizeof T / sizeof *T; i++) {
            session(T[i].input, T[i].seconds, 0);
            CHECK(sim.changes == T[i].changes && sim.direct == (with_regs ? sim.changes : 0) && !sim.resets);
            CHECK(T[i].out ? sim.out_of_range < T[i].out * S : !sim.out_of_range);
            CHECK(!with_regs || sim.longest < 17000);
        }
        srand(1 + (unsigned)with_regs);
        for (int i = 0; i < 40; i++) {
            mode_until = 0;
            fail_every = (unsigned)i % 4;
            slip_every = (unsigned)i % 3;
            session(any_order, 300, 0);
            CHECK(!with_regs || (sim.direct == sim.changes && sim.longest < 17000));
        }
        for (int i = 0; i < 300; i++) session(i & 1 ? steady : steady_ultra, 60, 100 * S + (uint64_t)rand() % (50 * S));
        fail_every = slip_every = 0;
    }
    with_regs = 0;
}

/* Changes in the controller that go wrong: a failing link is repaired, else the driver does it. */
static void test_faults(void)
{
    static const struct {
        sim_input (*input)(uint64_t);
        unsigned seconds, fail_every, slip_every, stubborn, hopeless, fails_at; /* what goes wrong; fails_at: s from the start */
        unsigned changes, direct, resets, slipped;          /* what comes of it; slipped: 1/s, the longest it may last */
    } T[] = {
        { steady, 100, 1, 0, 0, 0, 0, 2, 2, 2, 0 },         /* every change leaves a failing link */
        { steady, 200, 1, 0, 1, 0, 0, 5, 1, 3, 0 },         /* no reset helps: the driver does it, then and from there on */
        { steady, 200, 0, 0, 1, 1, 30, 4, 1, 20, 0 },        /* nor does the driver: three tries, not for ever */
        { off, 200, 0, 0, 1, 1, 30, 3, 0, 20, 0 },
        { steady, 100, 0, 1, 0, 0, 0, 2, 2, 2, 2 },         /* every change leaves the link a little off: reset soon */
        { steady_ultra, 100, 0, 1, 0, 0, 0, 2, 2, 2, 2 },
        { steady, 100, 0, 2, 0, 0, 0, 2, 2, 1, 5 },         /* the way back: seen by the watcher's last looks */
        { steady, 200, 0, 1, 1, 0, 0, 2, 2, 3, 0 },         /* no reset helps: left alone, not reset for ever */
        { steady, 200, 0, 0, 0, 0, 60, 2, 2, 1, 0 },        /* the link fails long after a change */
        { off, 100, 0, 0, 0, 0, 60, 0, 0, 1, 0 },           /* and with Low Latency off */
    };
    with_regs = 1;
    for (unsigned i = 0; i < sizeof T / sizeof *T; i++) {
        fail_every = T[i].fail_every;
        slip_every = T[i].slip_every;
        stubborn = (int)T[i].stubborn;
        hopeless = (int)T[i].hopeless;
        later.fails_at = T[i].fails_at ? (100 + T[i].fails_at) * S : 0;
        session(T[i].input, T[i].seconds, 0);
        CHECK(sim.changes == T[i].changes && sim.direct == T[i].direct && sim.resets == T[i].resets);
        CHECK(!T[i].slipped || sim.slipped < S / T[i].slipped);
        CHECK(stubborn || sim.longest < 17000);
    }
    fail_every = slip_every = 0;
    stubborn = hopeless = 0;
    later.fails_at = 0;
    later.reinit_at = 160 * S;       /* the driver starts the display again: locked again soon, not in two minutes */
    session(steady, 200, 0);
    CHECK(sim.direct == 3 && sim.changes == 3 && sim.back_at > 160 * S && sim.back_at < 185 * S);
    later.reinit_at = 0;
    later.stale_from = 100 * S;      /* the status word says "picture ended" for 40 s: nothing is written on its word */
    later.stale_to = 140 * S;
    session(steady, 200, 0);         /* the driver did it meanwhile, and no longer than needed */
    CHECK(sim.direct && sim.direct < sim.changes && sim.out_of_range < 15 * S);
    later.stale_from = later.stale_to = 0;
    later.left_tuned = 1;            /* a session was killed together with its watcher; the driver says 60 Hz */
    session(off, 30, 0);
    CHECK(sim.direct == 1 && sim.changes == 1);
    later.left_tuned = 0;
    with_regs = 0;
}

/* On a weak signal the lock for Standard is counted from the phase Ultra had, and never with another camera. */
static void test_counted(void)
{
    with_regs = 1;
    moved = 0;
    session(weak_after_ultra, 200, 0);
    /* From 8 ms before the end of the field to 3.3 + 3.7 ms after it, the other way round and 1 ms a second. */
    CHECK(sim.changes == 4 && tuned_since > 160 * S && tuned_since < 164 * S && !sim.out_of_range);
    CHECK(near(standard_wait, N3_LCD_TARGET));
    moved = 1;
    session(weak_after_ultra, 200, 0);
    CHECK(sim.changes == 2 && !tuned_since);
    session(restarted_camera, 200, 0);
    CHECK(sim.changes == 2 && !sim.out_of_range);
    session(weak_after_fitting_channel, 260, 0);
    CHECK(sim.changes == 4 && !sim.out_of_range);
    moved = 0;
    stubborn = 1;                    /* the link fails in the count: the driver's restart moves the phase */
    later.fails_at = 160500000;
    session(weak_after_ultra, 200, 0);
    CHECK(sim.changes == 3 && !tuned_since);
    stubborn = 0;
    later.fails_at = 0;
    with_regs = 0;                   /* the driver's pause moves the phase: not counted */
    moved = 0;
    session(weak_after_ultra, 200, 0);
    CHECK(sim.changes == 2 && !tuned_since);
}

int main(void)
{
    test_sessions();
    sim_now = 0;
    test_priorities("s2_sdr_daemon");
    test_priorities("odji_s2_sdr_dae");
    test_faults();
    test_early();
    test_moves();
    test_counted();
    puts("lcd: ok");
    return 0;
}
