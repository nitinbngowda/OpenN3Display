/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The LCD watcher of n3_lcd_phase.h (n3_lcd_control) against a simulated display, camera and renderer: when it changes
 * the timing, and that every way out gives 60 Hz back. Linux only. Built and run by tests/test_analog_native.py. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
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

/* The same numbers on every system. */
static uint32_t dice = 1;
static void sim_srand(uint32_t seed) { dice = seed * 2654435761u + 1; }
static int sim_rand(void)
{
    dice ^= dice << 13;
    dice ^= dice >> 17;
    dice ^= dice << 5;
    return (int)(dice >> 1);
}
#define srand sim_srand
#define rand sim_rand
static double chance(void) { return rand() / 2147483648.0; }

static uint64_t sim_now;
static void sim_wait(void);
static uint64_t now_us(void) { sim_wait(); return sim_now; }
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
/* The two files of n3_lcd_mark and n3_lcd_look_back, and the one of a delayed restart. synced: what a power cut leaves. */
static struct { char text[64]; int there, synced; } files[3];
static int disk_full, refuses;   /* no room for the mark; the driver makes no change */
static useconds_t disk_us = 500000;  /* a slow disk */
static useconds_t create_us, unlink_us, log_us; /* the same for a new file, for a removed one and for a line of the log */
static void sim_slow(useconds_t us);
static int sim_file(const char *path)
{
    if (!strcmp(path, "/data/local/tmp/odji/lcd_step_mark")) return 0;
    if (!strcmp(path, "/data/local/tmp/odji/lcd_delay")) return 2;
    CHECK(!strcmp(path, "/data/local/tmp/odji/lcd_step_off"));
    return 1;
}
static int sim_open(const char *path, int flags, ...)
{
    if (!strncmp(path, "/dev/", 5)) return 1000;
    if (!strncmp(path, "/proc/", 6)) return open(sim_path(path), flags);
    const int k = sim_file(path);
    if (!(flags & O_CREAT) && !files[k].there) return -1;
    if (flags & O_CREAT) { sim_slow(create_us); memset(&files[k], 0, sizeof files[k]); files[k].there = 1; }
    return 1001 + k;
}
static int sim_close(int fd) { return fd >= 1000 ? 0 : close(fd); }
static ssize_t sim_file_read(int fd, void *out, size_t n)
{
    if (fd < 1000) return read(fd, out, n);
    const size_t have = strlen(files[fd - 1001].text);
    memcpy(out, files[fd - 1001].text, have < n ? have : n);
    return (ssize_t)(have < n ? have : n);
}
static ssize_t sim_file_write(int fd, const void *in, size_t n) { CHECK(n < 64); if (disk_full) return -1; memcpy(files[fd - 1001].text, in, n); return (ssize_t)n; }
static int sim_fsync(int fd) { sim_usleep(disk_us); files[fd - 1001].synced = 1; return 0; }
static int sim_access(const char *path, int mode) { (void)mode; return files[sim_file(path)].there ? 0 : -1; }
static int sim_unlink(const char *path)
{
    const int k = sim_file(path);
    CHECK(k != 1);                   /* lcd_step_off is for the installer */
    if (!files[k].there) { errno = ENOENT; return -1; }
    sim_slow(unlink_us);
    memset(&files[k], 0, sizeof files[k]);
    return 0;
}
static int sim_log(FILE *out, const char *text, ...);
static DIR *sim_opendir(const char *path) { return *proc_root ? opendir(sim_path(path)) : NULL; }
#define N3_TEST_STAMP_FIFO 22 /* N3_LCD_CALLBACK_FIFO, defined further down */
static int stamps_first;        /* the thread that stamps the VSYNCs goes before the renderer */
static int sim_sched(pid_t tid, int policy, const struct sched_param *param)
{
    static int in_gap; /* n3_regs_in_gap goes to 45 and back: that is the watcher's own thread */
    if (!tid && !in_gap && param->sched_priority != 45) stamps_first = param->sched_priority == N3_TEST_STAMP_FIFO;
    if (!tid) in_gap = param->sched_priority == 45;
    if (tid && n_asked < 32) {
        asked[n_asked].tid = tid;
        asked[n_asked].policy = policy;
        asked[n_asked++].priority = param->sched_priority;
    }
    return 0;
}
static void (*sim_signal(int sig, void (*handler)(int)))(int) { (void)sig; return handler; }
static int early_file;           /* the bench's own phase for Beam; without the file it is 1 ms earlier */
static char early_text[16];       /* what is written in it */
static FILE *sim_fopen(const char *path, const char *mode)
{
    CHECK(strstr(path, "exp_beam_early"));
    return early_file ? fmemopen(early_text, sizeof early_text, mode) : NULL;
}
static int watcher_lives;
static pid_t sim_waitpid(pid_t pid, int *status, int options) { (void)status; (void)options; return watcher_lives ? 0 : pid; }
static int sim_kill(pid_t pid, int sig);
#define kill sim_kill
#define waitpid sim_waitpid
#define fopen sim_fopen
#define mmap sim_mmap
#define munmap sim_munmap
#define usleep sim_usleep
#define ioctl sim_ioctl
#define getppid sim_getppid
#define open sim_open
#define close sim_close
#define read sim_file_read
#define write sim_file_write
#define fsync sim_fsync
#define access sim_access
#define unlink sim_unlink
#define opendir sim_opendir
#define signal sim_signal
#define sched_setscheduler sim_sched
#define fprintf sim_log
#include "n3_lcd_phase.h"
#undef kill
#undef waitpid
#undef fopen
#undef mmap
#undef munmap
#undef usleep
#undef ioctl
#undef getppid
#undef open
#undef close
#undef read
#undef write
#undef fsync
#undef access
#undef unlink
#undef opendir
#undef signal
#undef sched_setscheduler
#undef fprintf

#define S 1000000ull
#define OWNER 77
/* mode: 0 no NTSC picture ever, 1 complete frames, 2 Ultra, 3 early rows at early_us, 4 rows ahead of the scan. field: 1 a stable NTSC field of the live picture, 2 one of PAL. */
typedef struct { int mode, field; double phase; int channel, menu; } sim_input;
static double standard_wait;     /* push to VSYNC in the last lock for complete frames */
static int fast;                 /* the bench file fast_lock */
static int rows_can;             /* the least phase that the renderer of mode 4 can work with; 0: it does not know yet */
static double early_wait;        /* and end of the field to VSYNC in the last one for early rows, signed */
static int early_us, early_from, early_to; /* what the renderer asks for */
/* us; ppm < 0: the VSYNC comes nearer to the push; busy_us: all pushes so much later from busy_at to busy_to */
static struct { double ppm, jitter, late_share, late_us, busy_us; uint64_t busy_at, busy_to; } camera;
static struct {
    n3_lcd_shared shm;
    uint32_t timing[13], driver[13]; /* what the LCD runs with, what the driver believes */
    uint32_t lcdc[1024], dsi[1024];  /* the controller's words, for n3_lcd_regs.h */
    unsigned direct, resets;         /* changes made there, resets of the panel's link */
    unsigned reads, writes, maps;    /* any word read or written, any page mapped */
    unsigned shared;                 /* memory asked for by n3_lcd_start */
    int failing;                     /* the link asks for pixels that are not there */
    int slipping;                    /* it does so once in every frame */
    double slip_seen;                /* the frame whose error was read */
    uint64_t slip_since, slipped;    /* and how long that lasted, the longest */
    uint64_t back_at;                /* the last change to another timing than stock */
    uint64_t shortest;               /* time that a lock was held, not counting the end of the session */
    uint64_t turned_on;              /* when the last change was made */
    uint64_t fails_at, reinit_at;    /* the link fails by itself; the driver starts the display again */
    uint64_t stale_from, stale_to;   /* the driver does not clear the status word */
    double longest;                  /* between two VSYNCs */
    double vsync, field, last_vsync; /* the next of each, us */
    double drawn;                    /* the end of the last field that the renderer drew */
    unsigned changes;
    uint64_t end, dead_at;        /* the renderer asks the watcher to stop, or is killed */
    uint64_t out_of_range;        /* time with the LCD locked at a phase outside the range */
    int last_channel;
    double locked_at[8];          /* field end to VSYNC when each lock of Ultra began, signed */
    unsigned locks;
    uint64_t lock_seen;
    uint64_t said[N3_LCD_NO_MARK + 1]; /* how long n3_lcd_say said each, us */
    uint64_t last_picture, picture_since;
    uint64_t dark_from, dark_to;  /* DJI's side turns the display off */
    uint64_t dies_at;             /* the watcher is killed: back to `killed` */
    int dies_in_change;           /* the same with the output just turned off */
    uint64_t out_of_step, first_lock; /* time at 60 Hz with a picture */
    double least, closest;        /* to the VSYNC when locked: the camera's mean, and single pushes */
    unsigned missed, pushes;      /* pushes less than 1.25 ms before it */
    /* fast_lock */
    uint64_t off_at;              /* the watcher has turned the output off, 0: it is on */
    unsigned delayed;             /* restarts with a pause */
    unsigned held;                /* fields drawn and not shown */
    uint64_t first_field, first_shown;
    uint64_t report_at;
    int waits_in_guard;           /* the renderer is busy: no field is drawn */
    int looks;                    /* the watcher, at the clock */
    int killed;                   /* the watcher, by the renderer */
    int dies_in_delay;            /* us after the output went off, 0: not */
    int dead_in_delay;            /* the same for the renderer */
    int dies_at_write;            /* at the n-th write of a restart */
    int dies_at_log;              /* at the n-th line of the log after one */
    uint64_t undrawn, undrawn_since; /* a picture is there and the renderer must not draw: the longest time */
    double lowest, highest;       /* early_wait, with the lock settled */
    uint64_t early_shown;         /* so long */
    sim_input (*input)(uint64_t at);
} sim;

static jmp_buf killed;
static int wake_late;            /* us, at most: the watcher sleeps so much too long in a pause */
static int no_start;             /* so many delayed restarts bring no VSYNC */
static int any_time;             /* DJI's side turns the display off at any moment, also while the watcher looks for a gap */
#define NEVER 1e18
static int sim_dark(void) { return sim_now >= sim.dark_from && sim_now < sim.dark_to; }
static double sim_period(void) { return (double)sim.timing[4] * sim.timing[9] / 148.5; }
static const double sim_field_us = 1001000.0 / 60.0;

static void load_words(void);
static int sim_stock(void);
/* There are reports only after a picture that was shown. */
static void sim_report(void)
{
    if (!(fast || any_time) || sim_now <= sim.report_at + 2 * S) return;
    sim.report_at = sim_now;
    n3_lcd_check();
}
static void sim_field(sim_input in, int alive)
{
    if (!alive) return;
    if (sim_now >= sim.end) __atomic_store_n(&sim.shm.stop, 1, __ATOMIC_RELEASE);
    if (in.mode == 4) {
        n3_lcd_want_rows();
        if (rows_can) n3_lcd_rows_least(rows_can);
    } else if (in.mode == 3 || early_us) {
        n3_lcd_early_range(early_from, early_to);
        n3_lcd_want_early(in.mode == 3, early_us, 0);
    } else {
        n3_lcd_want_beam(in.mode == 2, 0);
    }
    n3_lcd_menu(in.menu);
    if (in.channel != sim.last_channel) {
        sim.last_channel = in.channel;
        n3_lcd_retuned();
    }
    n3_lcd_info say;
    const unsigned reads = sim.reads;
    n3_lcd_say(&say);
    CHECK(sim.reads == reads);       /* from memory only */
    if (in.mode) sim.said[say.why] += (uint64_t)sim_field_us;
    CHECK(say.why != N3_LCD_LOCKED || say.locked);
    CHECK(say.changes <= sim.changes && say.changes + 2 >= sim.changes); /* one under way, one of a watcher killed in it */
    /* a short loss is not named, a longer one is, also while the lock is kept */
    const uint64_t without = sim_now - sim.last_picture;
    if (watcher_lives && in.mode && sim.last_picture && !sim.shm.gone && !sim.shm.held && !(any_time && sim_now > sim.dark_from && sim_now < sim.dark_to + 200000) && !sim_dark() && without > (any_time ? 5000000u : 3200000u)) CHECK(say.why == N3_LCD_NO_PICTURE);
    if (sim_now > sim.shm.good + 1900000) sim.picture_since = sim_now;
    else if (watcher_lives && sim_now - sim.picture_since > S) CHECK(say.why != N3_LCD_NO_PICTURE);
    if (!in.mode) return;
    const int quiet = n3_lcd_quiet();
    if (!quiet || in.field != 1) sim.undrawn_since = 0;
    else if (!sim.undrawn_since) sim.undrawn_since = sim_now;
    else if (sim_now - sim.undrawn_since > sim.undrawn) sim.undrawn = sim_now - sim.undrawn_since;
    if (quiet) return;
    n3_lcd_video(in.field);
    if (in.field) sim.last_picture = sim_now;
    if (in.field == 2) sim_report();
    if (in.field != 1) return;
    const uint64_t seen = sim_now, true_end = sim_now + (uint64_t)in.phase;
    sim.drawn = (double)true_end;
    const uint64_t end = true_end + (uint64_t)(camera.jitter * (2 * chance() - 1) + 1000) - 1000;
    const uint64_t push = end + 3300 + (uint64_t)(chance() < camera.late_share ? camera.late_us * chance() : 0) +
                          (uint64_t)(sim_now > camera.busy_at && sim_now < camera.busy_to ? camera.busy_us : 0);
    if (!sim.first_field) sim.first_field = sim_now;
    sim_now = push;
    const int held = n3_lcd_hold(end);
    sim_now = seen;
    if (held) { sim.held++; return; }
    if (!sim.first_shown) sim.first_shown = push;
    /* Stamped at once although the push is 3.3 ms on: the watcher looks 600 ms back, and skips what is ahead. */
    n3_lcd_submitted(push, end);
    sim_report();
    if (!sim.shm.owned || sim_stock()) {
        if (sim_now > 101 * S) sim.out_of_step += (uint64_t)sim_field_us;
        return;
    }
    if (!sim.first_lock) sim.first_lock = sim_now;
    double wait = fmod(sim.vsync - (double)true_end - (in.mode == 2 ? 0 : 3300) + 10 * sim_period(), sim_period());
    if (in.mode == 2 && wait > 12000) wait -= sim_period();
    if (in.mode >= 3) {
        const int about = in.mode == 4 ? rows_can + 1950 : early_us;
        early_wait = about + remainder(wait + 3300 - about, sim_period());
        if (in.mode == 4 ? sim.timing[9] == 1155 && sim_now > sim.turned_on + S && sim_now > sim.back_at + S : sim.shm.beam_since && sim_now > sim.shm.beam_since + S) {
            sim.lowest = fmin(sim.lowest, early_wait);
            sim.highest = fmax(sim.highest, early_wait);
            sim.early_shown += (uint64_t)sim_field_us;
        }
        return;
    }
    if (in.mode == 1) {
        standard_wait = wait;
        const double left = wait - (double)(int64_t)(push - true_end - 3300);
        if (wait < sim.least) sim.least = wait;
        if (left < sim.closest) sim.closest = left;
        sim.missed += left < 1250;
        sim.pushes++;
    }
    if (in.mode == 2 && sim.shm.beam_since && sim.shm.beam_since != sim.lock_seen && sim.locks < 8) {
        sim.lock_seen = sim.shm.beam_since;
        sim.locked_at[sim.locks++] = wait;
    }
    if (in.mode == 2 ? wait < N3_LCD_BEAM_MIN - (early_file && *early_text == '0' ? 0 : N3_LCD_BEAM_EARLIER) || wait > N3_LCD_BEAM_MAX
                     : wait < N3_LCD_PHASE_MIN || wait > N3_LCD_TARGET + N3_LCD_MOVE_FIRST + N3_LCD_SPARE)
        sim.out_of_range += (uint64_t)sim_field_us;
}

/* A VSYNC is stamped when its thread gets the core. The renderer has it from 7.7 to 10.4 ms after the end of a field: the first
 * strip of the next one has come (5.6), is decoded (2.1) and is drawn (2.7). An estimate, not measured. */
static void sim_stamp(void)
{
    const uint64_t at = sim_now;
    const double since = fmod(sim.vsync - sim.drawn + 10 * sim_field_us, sim_field_us);
    if (!stamps_first && sim.drawn > 0 && since > 7700 && since < 10400) sim_now += (uint64_t)(10400 - since);
    n3_lcd_vsync(NULL, NULL, NULL);
    sim_now = at;
}

static void sim_run(uint64_t until)
{
    while (sim_now < until) {
        double next = sim.vsync < sim.field ? sim.vsync : sim.field;
        if (next > (double)until) { sim_now = until; break; }
        if (next > (double)sim_now) sim_now = (uint64_t)next;
        const int alive = !sim.dead_at || sim_now < sim.dead_at;
        if (sim.fails_at && sim_now >= sim.fails_at) { sim.failing = 1; sim.fails_at = 0; }
        if (sim.reinit_at && sim_now >= sim.reinit_at) { sim.reinit_at = 0; memcpy(sim.timing, sim.driver, sizeof sim.timing); load_words(); }
        if (sim_dark()) {
            sim.lcdc[0] = 0;
            sim.off_at = 0;
            sim.reinit_at = sim.dark_to;
            if (sim.vsync == NEVER) sim.vsync = (double)sim.dark_to;
        }
        if (sim.vsync <= sim.field) {
            if (alive && !sim_dark()) sim_stamp();
            if (sim.last_vsync && sim.vsync - sim.last_vsync > sim.longest) sim.longest = sim.vsync - sim.last_vsync;
            sim.last_vsync = sim.vsync;
            sim.vsync += sim_period();
        } else {
            if (!sim.waits_in_guard) {
                sim.waits_in_guard = 1;
                sim_field(sim.input(sim_now), alive);
                sim.waits_in_guard = 0;
            }
            sim.field += sim_field_us * (1 - camera.ppm / 1e6);
        }
    }
    if (sim.killed && !sim.waits_in_guard) {
        sim.killed = sim.looks = 0;
        longjmp(killed, 1);
    }
    if (sim.dies_at && sim_now >= sim.dies_at) {
        sim.dies_at = 0;
        sim.looks = 0;
        longjmp(killed, 1);
    }
}
static int with_regs;           /* the goggles let us at the controller */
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
    sim.shared += fd == -1;
    if (!with_regs || fd != 1000) return MAP_FAILED;
    CHECK(offset == N3_REGS_LCDC || offset == N3_REGS_DSI);
    sim.maps++;
    return offset == N3_REGS_LCDC ? sim.lcdc : sim.dsi;
}
/* From the end of a picture to its VSYNC: 42 lines at 2145 clocks a line and one more or less while the phase moves. The frame that is
 * turned on there begins at once, so the rest of these lines is lost to the phase: 0.6 ms on the panel. Only in test_rows, where the phase is
 * moved by a count of lines; the others were written with 250 us everywhere, and look at the phase again after a change. */
static int panel_porch;
static double sim_porch(void) { return panel_porch && sim.timing[4] == 2145 ? ((double)sim.timing[9] - 1113) * 2145 / 148.5 : 250; }
static int in_gap(void) { return sim.off_at || sim.vsync - (double)sim_now <= sim_porch(); }
static uint32_t sim_read(volatile uint32_t *p)
{
    sim.reads++;
    if (sim_dark()) {
        if (any_time && p == &sim.lcdc[N3_LCDC_STATUS / 4]) { sim_run(sim_now + 1); return 3; }
        CHECK(p == &sim.lcdc[N3_LCDC_ON / 4] || (any_time && sim.shm.restart)); /* nothing else is known to be readable then */
        return 0;
    }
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
/* The mark is on the disk before a change. At the end of a session the way back to 60 Hz does not wait for the disk. */
static int ending(void) { return sim.shm.stop || sim_getppid() != OWNER; }
static int announced(int stock)
{
    return files[0].synced || (stock && (disk_full || (files[0].there && ending())));
}
static void sim_write(volatile uint32_t *p, uint32_t v)
{
    const uint32_t was = *p;
    if (sim_dark() && any_time && sim.shm.dark_by) sim.dark_to = sim_now; /* in our own pause: nobody can know, and it is on again */
    CHECK(!sim_dark() || any_time);
    if (sim_dark()) return;
    *p = v;
    sim.writes++;
    if (sim.shm.restart && sim.dies_at_write && !--sim.dies_at_write) longjmp(killed, 1);
    if (p == sim.lcdc && !v) {
        sim.off_at = sim_now;
        if (sim.dies_in_delay) sim.dies_at = sim_now + (uint64_t)sim.dies_in_delay;
        if (sim.dead_in_delay && !sim.dead_at) sim.dead_at = sim_now + (uint64_t)sim.dead_in_delay;
        sim.vsync = NEVER;           /* no frame ends any more */
    }
    if (sim.dies_in_change && p == sim.lcdc && !v) longjmp(killed, 1);
    if (p == &sim.dsi[N3_DSI_ERROR_IRQ / 4]) {
        CHECK(!(v & N3_DSI_UNDERFLOW) || !sim.failing); /* a failing link with its interrupt on hangs the goggles */
        return;
    }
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
    CHECK(announced(!k));
    sim.changes++;
    sim.direct++;
    CHECK(!(sim.dsi[N3_DSI_ERROR_IRQ / 4] & N3_DSI_UNDERFLOW));
    if (fail_every && sim.direct % fail_every == 0) sim.failing = 1;
    if (slip_every && sim.direct % slip_every == 0 && !sim.slipping) { sim.slipping = 1; sim.slip_since = sim_now; } /* later changes leave it so */
    const int delayed = sim_now > sim.off_at;
    if (delayed) {                   /* fast_lock: never while a picture is shown */
        sim.delayed++;
        CHECK(sim.shm.fast && sim.shm.restart && k);
        CHECK(sim_now - sim.off_at <= N3_REGS_DELAY_MAX + 300u + (unsigned)wake_late);
        CHECK(!sim.first_shown || sim_now > sim.last_picture + 250000);
    }
    sim.off_at = 0;
    sim.turned_on = sim_now;
    if (k) sim.back_at = sim_now;
    else if (sim.back_at && !sim.shm.stop && sim_now - sim.back_at < sim.shortest) sim.shortest = sim_now - sim.back_at;
    if (no_start && delayed) no_start--;
    else sim.vsync = (double)sim_now;
}
static int sim_usleep(useconds_t us)
{
    if (sim.off_at && wake_late && !sim.waits_in_guard) us += (useconds_t)(chance() * wake_late);
    sim_run(sim_now + us);
    return 0;
}
/* Only the watcher waits here: the renderer's own files and lines are few. */
static void sim_slow(useconds_t us) { if (us && !sim.waits_in_guard) sim_usleep(us); }
static int sim_log(FILE *out, const char *text, ...)
{
    va_list with;
    va_start(with, text);
    const int n = vfprintf(out, text, with);
    va_end(with);
    if (sim.delayed && !sim.waits_in_guard && sim.dies_at_log && !--sim.dies_at_log) longjmp(killed, 1);
    sim_slow(log_us);
    return n;
}
/* The watcher waits for the end of a pause by looking at the clock. */
static void sim_wait(void)
{
    if (!sim.off_at || sim.waits_in_guard || sim.looks) return;
    sim.looks = 1;
    sim_run(sim_now + 1);
    sim.looks = 0;
}
/* What the watcher had in its own memory is gone with it. */
static void sim_other_process(void)
{
    n3_regs_close();
    n3_lcd_by_driver = 0;
}
/* The renderer ends its watcher: it comes no further than to its next moment. */
static int sim_kill(pid_t pid, int sig)
{
    CHECK(pid == 1234 && sig == SIGKILL && sim.waits_in_guard);
    if (watcher_lives) sim.killed = 1;
    if (watcher_lives) sim_other_process();
    watcher_lives = 0;
    return 0;
}
static pid_t sim_getppid(void) { return sim.dead_at && sim_now >= sim.dead_at ? 1 : OWNER; }
static int sim_ioctl(int fd, unsigned long what, void *arg)
{
    n3_lcd_req *r = arg;
    (void)fd;
    if (what == 0xc4204424UL) { memcpy(r->timing, sim.driver, sizeof sim.driver); return 0; }
    CHECK(what == 0xc4204423UL && announced(r->timing[4] == 2200) && (!sim_dark() || ending() || sim.shm.gone));
    if (refuses) { sim.changes++; return -1; }
    if (sim_dark()) { sim.dark_to = sim_now; sim.reinit_at = 0; }   /* the driver's change turns the output on */
    memcpy(sim.timing, r->timing, sizeof sim.timing);
    memcpy(sim.driver, r->timing, sizeof sim.driver);
    load_words();
    if (!hopeless) sim.failing = 0;
    sim.changes++;
    sim.off_at = 0;
    sim.vsync = sim.last_vsync + 23870;    /* the measured gap, which takes 9.5 ms off the phase */
    if (sim.vsync < (double)sim_now) sim.vsync = (double)sim_now + 12000; /* it was dark before */
    return 0;
}
static int sim_stock(void)
{
    n3_lcd_req stock, tuned;
    n3_lcd_timings(&stock, &tuned);
    return !memcmp(sim.timing, stock.timing, sizeof sim.timing);
}
static struct { uint64_t fails_at, reinit_at, stale_from, stale_to, dark_from, dark_to; int left_tuned, left_off, keep_files; } later; /* for the next session */
static uint64_t dies_at;         /* the watcher in the next session */
static sim_input off(uint64_t at);
/* A session up to the start of its watcher. */
static void prepare(sim_input (*input)(uint64_t), uint64_t seconds, uint64_t dead_at)
{
    n3_lcd_req stock, tuned;
    n3_lcd_timings(&stock, &tuned);
    memset(&sim, 0, sizeof sim);
    sim.fails_at = later.fails_at;
    sim.reinit_at = later.reinit_at;
    sim.stale_from = later.stale_from;
    sim.stale_to = later.stale_to;
    sim.dark_from = later.dark_from;
    sim.dark_to = later.dark_to;
    sim.least = sim.closest = sim.lowest = 1e9;
    sim.highest = -1e9;
    sim.shortest = ~0ull;
    memcpy(sim.timing, stock.timing, sizeof sim.timing);
    memcpy(sim.driver, stock.timing, sizeof sim.driver);
    if (later.left_tuned) memcpy(sim.timing, tuned.timing, sizeof sim.timing);
    if (later.left_tuned && !with_regs) memcpy(sim.driver, tuned.timing, sizeof sim.driver); /* it made that change itself */
    load_words();
    n3_regs_close();
    if (!later.keep_files) memset(files, 0, sizeof files);
    n3_lcd_marked = 0;
    sim_now = 100 * S;
    sim.vsync = sim.field = (double)sim_now;
    sim.end = sim_now + seconds * S;
    sim.dead_at = dead_at;
    sim.input = input;
    n3_lcd = &sim.shm;
    n3_lcd_watcher = 1234;
    watcher_lives = 1;
    n3_lcd_seen = 0;
    sim.shm.fast = fast;
    sim.shm.hold = fast ? N3_LCD_HOLD_NOT_YET : N3_LCD_HOLD_OVER;
    if (later.left_off) {
        sim.lcdc[0] = 0;
        sim.vsync = NEVER;
    }
    sim.shm.gone = n3_lcd_look_back();
    sim.shm.why = N3_LCD_NO_PICTURE;
}
/* One session of the watcher from its start to its end; the LCD must be at 60 Hz then. */
static void session(sim_input (*input)(uint64_t), uint64_t seconds, uint64_t dead_at)
{
    prepare(input, seconds, dead_at);
    sim.dies_at = dies_at;
    if (!setjmp(killed)) n3_lcd_control(OWNER);
    else sim_other_process();
    watcher_lives = 0;
    if (sim.end > sim_now && !sim.dead_at) sim_run(sim.end); /* without a watcher from here */
    if (!dead_at) n3_lcd_stop();     /* the renderer goes on to its own end */
    CHECK(sim_stock() && !sim.shm.owned);
    const int gone = any_time && sim.shm.gone == N3_LCD_GONE; /* killed: a fault of the link that comes later is as in stock */
    CHECK(sim.driver[4] == 2200 && (gone || hopeless || !sim.writes || !sim.failing) && (gone || stubborn || !sim.slipping));
    CHECK(gone || sim_dark() || sim.dsi[N3_DSI_ERROR_IRQ / 4] == (sim.writes && sim.failing ? 0x101fffu : 0x181fffu)); /* the driver sets it at its next start */
    CHECK(!sim.shm.masked);
    CHECK(input != off || later.left_tuned || (!sim.writes && !sim.changes && sim.maps == (with_regs ? 2u : 0u)));
    CHECK(sim.changes == sim.shm.changes && (sim.changes <= N3_LCD_CHANGES || sim.direct != sim.changes));
    CHECK(!files[0].there || dead_at);    /* no mark after a clean stop */
    CHECK(!files[2].there && !sim.off_at && !sim.shm.restart && !sim.shm.dark_by && (dead_at || !n3_lcd_hold(sim_now)));
    CHECK(fast || (!sim.delayed && !sim.held));
}
static uint64_t t_s(uint64_t at) { return (at - 100 * S) / S; }

static sim_input steady(uint64_t at) { (void)at; return (sim_input){ 1, 1, 0, 0 }; }
static sim_input steady_ultra(uint64_t at) { (void)at; return (sim_input){ 2, 1, 0, 0 }; }
static sim_input off(uint64_t at) { (void)at; return (sim_input){ 0, 1, 0, 0 }; }
static sim_input pal_after_40(uint64_t at) { return (sim_input){ 1, t_s(at) < 40 ? 1 : 2, 0, 0 }; }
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
    n3_lcd_info say;
    n3_lcd_say(&say);
    if (t_s(at) == 80) CHECK(!sim_stock() && say.locked && say.why == N3_LCD_NO_PICTURE); /* 40 s without a picture */
    if (t_s(at) >= 87) CHECK(sim_stock() && !say.locked);
    return (sim_input){ 1, t_s(at) < 40, 0, 0 };
}
static sim_input gone_60(uint64_t at) { return (sim_input){ 1, t_s(at) < 40 || t_s(at) >= 100, t_s(at) >= 100 ? 5000 : 0, 0 }; }
/* NTSC, PAL from 60 to 90 s, and NTSC again: 60 Hz a second after the change, also with a single NTSC field guessed later. */
static sim_input pal_between(uint64_t at)
{
    const int pal = t_s(at) >= 60 && t_s(at) < 90;
    if (pal && at > 162200000) CHECK(sim_stock());
    if (pal && at < 160900000) CHECK(!sim_stock());
    return (sim_input){ 1, pal ? 2 : 1, t_s(at) >= 90 ? 3000 : 0, 0 };
}
static sim_input pal_moment(uint64_t at) { return (sim_input){ 1, t_s(at) >= 60 && at % (5 * S) < 500000 ? 2 : 1, 0, 0 }; }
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
/* Ultra for 60 s, then complete frames on a signal that is gone for 0.5 s of every 0.8: never 0.6 s to measure a phase in. */
static int moved;                /* 1: the channel changes at the same time, to another camera; 2: the menu is opened then */
static uint64_t tuned_since;     /* the first field of the weak part with the LCD locked */
static sim_input weak_after_ultra(uint64_t at)
{
    if (t_s(at) < 60) { tuned_since = 0; return (sim_input){ 2, 1, 0, 0 }; }
    if (!tuned_since && t_s(at) > 61 && !sim_stock()) tuned_since = at;
    return (sim_input){ 1, at % 800000 > 500000, moved == 1 ? 8000 : 0, moved == 1, moved == 2 };
}
/* The transmitter off for 5 s: Standard at once, and its camera is back at another phase, with the same short losses. */
static sim_input restarted_camera(uint64_t at)
{
    const int back = t_s(at) >= 65;
    if (t_s(at) < 60) return (sim_input){ 2, 1, 0, 0 };
    return (sim_input){ 1, back && at % 800000 > 500000, back ? 8000 : 0, 0 };
}
/* A channel change whose camera fits the lock, and weak two minutes later. */
static sim_input weak_after_fitting_channel(uint64_t at)
{
    if (t_s(at) < 160) return (sim_input){ 2, 1, 0, t_s(at) >= 40 };
    return (sim_input){ 1, at % 800000 > 500000, 0, 1 };
}
static int near(double a, double b) { return a > b - 500 && a < b + 500; }

/* The earlier phase: another target and range, no more timing changes, and the usual phase again after trouble. */
static void test_early(void)
{
    unsigned usual[2];
    for (with_regs = 0; with_regs < 2; with_regs++) {
        for (int early = 0; early < 2; early++) {
            const double target = N3_LCD_BEAM_TARGET - early * N3_LCD_BEAM_EARLIER;
            early_file = !early;
            strcpy(early_text, "0");
            session(steady_ultra, 300, 0);
            CHECK(sim.changes == 2 && !sim.out_of_range && sim.locks == 1 && near(sim.locked_at[0], target));
            session(steady, 300, 0);             /* Standard does not know the file */
            CHECK(sim.changes == 2 && !sim.out_of_range);
            session(drifting, 1500, 0);
            CHECK(sim.locks > 3 && sim.locks < 8 && sim.out_of_range < 60 * S);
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
        CHECK(near(sim.locked_at[0], 1500));
        *early_text = 0;
        session(in_trouble, 400, 0);
        CHECK(sim.changes == 6 && sim.locks == 3 && near(sim.locked_at[0], 1500) && near(sim.locked_at[1], 2500) && near(sim.locked_at[2], 2500));
        early_file = 0;
    }
    with_regs = 0;
}

/* Complete frames, Ultra and PAL in any order, each for 0.3 to 25 s, with losses, channel changes and the menu. After 2.5 s of
 * PAL the LCD is at 60 Hz. */
static uint64_t mode_until, pal_since;
static sim_input now_is;
static sim_input any_order(uint64_t at)
{
    if (at >= mode_until) {
        mode_until = at + 300000 + (uint64_t)(rand() % 2 ? rand() % 2000 : rand() % 25000) * 1000;
        const int what = rand() % 4;
        if (what != 3) now_is.mode = 1 + rand() % 2;
        now_is.field = what == 3 ? 2 : rand() % 5 != 0;
        now_is.menu = rand() % 5 == 0;
        if (rand() % 3 == 0) { now_is.channel++; now_is.phase = rand() % 16000; }
        pal_since = at;
    }
    const int was_off = at > sim.dark_from && at < sim.dark_to + 2500000; /* nothing is written then */
    if (now_is.field == 2 && at - pal_since > 2500000 && !was_off) CHECK(sim_stock());
    return now_is;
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
        { gone, 120, 2, 0 }, { gone_60, 160, 4, 0 }, { battery_change, 200, 4, 6 },
        { pal_after_40, 120, 2, 0 }, { pal_between, 150, 4, 0 }, { pal_moment, 200, 2, 0 },
        /* the lock on the other camera takes some seconds, not the two minutes between recalibrations */
        { other_channel, 200, 4, 6 }, { other_channel_ultra, 200, 4, 6 },
    };
    for (with_regs = 0; with_regs < 2; with_regs++) {
        for (unsigned i = 0; i < sizeof T / sizeof *T; i++) {
            session(T[i].input, T[i].seconds, 0);
            CHECK(sim.changes == T[i].changes && sim.direct == (with_regs ? sim.changes : 0) && !sim.resets);
            CHECK(T[i].out ? sim.out_of_range < T[i].out * S : !sim.out_of_range);
            CHECK(!with_regs || sim.longest < 17000);
            if (T[i].input == steady || T[i].input == steady_ultra)     /* waits up to 18 s, then locked to the end */
                CHECK(sim.said[N3_LCD_WAITS] < 18 * S && sim.said[N3_LCD_LOCKED] > 280 * S && !sim.said[N3_LCD_GONE] && !sim.said[N3_LCD_MENU]);
        }
        srand(1 + (unsigned)with_regs);
        for (int i = 0; i < 40; i++) {
            mode_until = 0;
            now_is = (sim_input){ 1, 1, 0, 0 };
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
        { pal_after_40, 200, 0, 0, 1, 1, 60, 5, 2, 20, 0 },
        { off, 200, 0, 0, 1, 1, 30, 0, 0, 0, 0 },           /* never an NTSC picture: the display is not ours */
        { steady, 100, 0, 1, 0, 0, 0, 2, 2, 2, 2 },         /* every change leaves the link a little off: reset soon */
        { steady_ultra, 100, 0, 1, 0, 0, 0, 2, 2, 2, 2 },
        { steady, 100, 0, 2, 0, 0, 0, 2, 2, 1, 5 },         /* the way back: seen by the watcher's last looks */
        { steady, 200, 0, 1, 1, 0, 0, 2, 2, 3, 0 },         /* no reset helps: left alone, not reset for ever */
        { steady, 200, 0, 0, 0, 0, 60, 2, 2, 1, 0 },        /* the link fails long after a change */
        { pal_after_40, 100, 0, 0, 0, 0, 60, 2, 2, 1, 0 },  /* and back at 60 Hz */
        { off, 100, 0, 0, 0, 0, 60, 0, 0, 0, 0 },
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
    CHECK(sim.direct && sim.direct < sim.changes && sim.out_of_range < 25 * S);
    later.stale_from = later.stale_to = 0;
    later.left_tuned = 1;            /* a session was killed together with its watcher; the driver says 60 Hz */
    session(off, 30, 0);
    CHECK(sim.direct == 1 && sim.changes == 1);
    with_regs = 0;
    session(off, 30, 0);
    CHECK(!sim.direct && sim.changes == 1);
    later.left_tuned = 0;
}

/* The watcher was killed after it had turned the link's interrupt off: the renderer's clean end turns it on again, at 60 Hz
 * and off it, but not while the link fails. */
static void test_watcher_killed(void)
{
    n3_lcd_req stock, tuned;
    n3_lcd_timings(&stock, &tuned);
    with_regs = 1;
    n3_lcd_watcher = 1234;
    for (int c = 0; c < 4; c++) {
        const int owned = c & 1, fails = c >> 1;
        memset(&sim, 0, sizeof sim);
        memcpy(sim.timing, (owned ? &tuned : &stock)->timing, sizeof sim.timing);
        memcpy(sim.driver, stock.timing, sizeof sim.driver);
        load_words();
        n3_regs_close();
        sim_now = 100 * S;
        sim.vsync = sim.field = (double)sim_now;
        sim.end = ~0ull;
        sim.input = off;
        n3_lcd = &sim.shm;
        n3_lcd_by_driver = 0;
        CHECK(n3_regs_open());
        n3_lcd_mask(1);
        n3_lcd_own(owned);
        sim.failing = stubborn = hopeless = fails;
        n3_lcd_stop();
        CHECK(sim_stock() && !sim.shm.masked && sim.dsi[N3_DSI_ERROR_IRQ / 4] == (fails ? 0x101fffu : 0x181fffu));
    }
    stubborn = hopeless = with_regs = 0;
    n3_lcd_watcher = 0;
}

/* On a weak signal the lock for complete frames is counted from the phase Ultra had, and never with another camera. */
static void test_counted(void)
{
    with_regs = 1;
    moved = 0;
    session(weak_after_ultra, 200, 0);
    /* From 1.5 ms after the end of the field to 3.3 + 3.3 ms, the other way round and 1 ms a second: 11.5 s. */
    CHECK(sim.changes == 4 && tuned_since > 170 * S && tuned_since < 173 * S && sim.out_of_range < S / 4);
    CHECK(standard_wait > N3_LCD_TARGET - 200 && standard_wait < N3_LCD_TARGET + 200);
    moved = 1;
    session(weak_after_ultra, 200, 0);
    CHECK(sim.changes == 2 && !tuned_since);
    moved = 2;
    session(weak_after_ultra, 200, 0);
    CHECK(sim.changes == 2 && !tuned_since);
    moved = 1;
    session(restarted_camera, 200, 0);
    CHECK(sim.changes == 2 && !sim.out_of_range);
    session(weak_after_fitting_channel, 260, 0);
    CHECK(sim.changes == 4 && sim.out_of_range < S / 4);
    moved = 0;
    stubborn = 1;                    /* the link fails in the count: the driver's restart moves the phase */
    later.fails_at = 165 * S;
    session(weak_after_ultra, 200, 0);
    CHECK(sim.changes == 3 && !tuned_since);
    stubborn = 0;
    later.fails_at = 0;
    with_regs = 0;                   /* the driver's pause moves the phase: not counted */
    moved = 0;
    session(weak_after_ultra, 200, 0);
    CHECK(sim.changes == 2 && !tuned_since);
}

/* The phase from some 30 fields: ends that move by +-0.6 ms, and one push in ten up to 3.6 ms late. */
static void test_phase_error(void)
{
    static n3_lcd_shared shm;
    srand(3);
    for (int late = 0; late < 2; late++) {
        double sum = 0, worst = 0;
        const int trials = 4000;
        for (int k = 0; k < trials; k++) {
            memset(&shm, 0, sizeof shm);
            n3_lcd = &shm;
            const int owned = k & 1;
            const double phase = 1000 + 14000 * chance(), at = 100e6;
            const double mean = phase - late * 0.1 * 1800; /* of all pushes, late ones too */
            for (int i = 1; i <= 36; i++) {
                const double vsync = at + phase - 3000 - i * (owned ? N3_LCD_NTSC_US : N3_LCD_STOCK_US);
                n3_lcd_stamp(shm.vsync, &shm.vs_index, (uint64_t)vsync);
                n3_lcd_stamp(shm.push, &shm.put_index, (uint64_t)(at - 3000 - i * N3_LCD_NTSC_US + 1200 * chance() - 600 + (late && chance() < 0.1 ? 3600 * chance() : 0)));
            }
            /* a field before `at` the two are `phase` apart; at 60 Hz that shrinks by 16.7 us a field, up to `at` */
            const double got = n3_lcd_phase(shm.push, (uint64_t)at, owned);
            CHECK(got >= 0);
            const double error = fabs(remainder(got - mean, N3_LCD_STOCK_US));
            sum += error * error;
            if (error > worst) worst = error;
        }
        printf("phase over 0.6 s, %s: error rms %.0f us, largest of %d %.0f us\n", late ? "1 push in 10 late" : "jitter only", sqrt(sum / trials), trials, worst);
        CHECK(sqrt(sum / trials) < (late ? 140 : 75) && worst < (late ? 800 : 300));
    }
}

/* 15 minutes with cameras of any clock. A field's end moves by +-0.6 ms, one push in 20 comes up to 2.5 ms late. */
static void test_drift(void)
{
    static const struct { double ppm; unsigned least, most; int stays; } T[] = {
        { -50, 2, 2, 0 }, { -30, 8, 12, 1 }, { -9, 6, 6, 1 }, { 0, 2, 2, 1 }, { 9, 4, 6, 1 }, { 30, 8, 12, 1 }, { 50, 2, 2, 0 },
    };
    for (with_regs = 0; with_regs < 2; with_regs++) {
        for (unsigned i = 0; i < sizeof T / sizeof *T; i++) {
            srand(10 + i);
            camera.ppm = T[i].ppm;
            camera.jitter = 600;
            camera.late_share = 0.05;
            camera.late_us = 2500;
            session(steady, 900, 0);
            printf("%s %+3.0f ppm: %2u changes, first lock after %4.1f s, %5.1f s out of step, mean phase >= %4.0f us, closest push %4.0f us, %u of %u pushes missed\n",
                   with_regs ? "controller" : "driver    ", T[i].ppm, sim.changes, (double)(sim.first_lock - 100 * S) / 1e6, (double)sim.out_of_step / 1e6,
                   sim.least, sim.closest, sim.missed, sim.pushes);
            CHECK(sim.changes >= T[i].least && sim.changes <= T[i].most + (with_regs ? 0 : 2));
            CHECK(sim.least > 2200 && sim.missed * 60 < sim.pushes);
            CHECK(fabs(T[i].ppm) > 10 || sim.least > 2700); /* below that, live, some 25 refreshes a minute repeated a picture */
            CHECK(T[i].stays ? sim.said[N3_LCD_LOCKED] > 800 * S && !sim.said[N3_LCD_DRIFTS] : sim.said[N3_LCD_DRIFTS] > 700 * S);
        }
    }
    memset(&camera, 0, sizeof camera);
    with_regs = 0;
}

/* The first lock, for 40 phases of the camera: as soon as the phase fits, and close to where it is wanted. */
static double begin_at;
static sim_input from_phase(uint64_t at)
{
    if (t_s(at) == 15) CHECK(!files[2].there); /* no delayed restart is announced any more */
    return (sim_input){ 1, 1, begin_at, 0 };
}
/* Another camera after 100 s, while this one's drift is known. A camera that starts again within one field at 60 s. */
static sim_input other_after_100(uint64_t at) { const int b = t_s(at) >= 100; return (sim_input){ 1, t_s(at) != 100, b ? 8000 : 0, b }; }
static sim_input jump_at_60(uint64_t at)
{
    if (t_s(at) >= 90 && !sim.shm.stop) CHECK(!sim_stock() && standard_wait > N3_LCD_PHASE_MIN);
    return (sim_input){ 1, 1, t_s(at) >= 60 ? 3000 : 0, 0 };
}
static uint64_t hop_at;
static int hops;
static sim_input hopping(uint64_t at)
{
    if (at >= hop_at) { hop_at = at + 3 * S + (uint64_t)(chance() * 9e6); hops++; }
    return (sim_input){ 1, hop_at - at > S, (hops * 7000) % 16000, hops };
}
static void test_first_lock_and_new_cameras(void)
{
    double first = 1e9, last = 0;
    with_regs = 1;
    srand(6);
    camera.jitter = 600;
    for (int i = 0; i < 40; i++) {
        begin_at = i * 417;
        session(from_phase, 30, 0);
        const double s = (double)(sim.first_lock - 100 * S) / 1e6;
        first = fmin(first, s);
        last = fmax(last, s);
        CHECK(standard_wait > N3_LCD_TARGET_FIRST - 600 && standard_wait < N3_LCD_TARGET_FIRST + 300);
    }
    CHECK(first < 1.5 && last < 17.5);
    camera.ppm = -9;
    session(other_after_100, 130, 0);
    CHECK(sim.changes == 4 && standard_wait > N3_LCD_TARGET_FIRST - 500 && standard_wait < N3_LCD_TARGET_FIRST + 300);
    camera.ppm = 0;
    session(jump_at_60, 200, 0);
    CHECK(sim.changes == 4 && !sim.said[N3_LCD_DRIFTS]);
    hop_at = 0;
    session(hopping, 600, 0);
    CHECK(sim.changes > 10 && sim.shortest >= 10 * S);
    camera.busy_at = 160 * S;        /* later pushes are no drift of the camera */
    camera.busy_to = ~0ull;
    camera.busy_us = 800;
    session(steady, 200, 0);
    CHECK(sim.changes == 2 && sim.shm.drift_known && abs(sim.shm.drift_ppm) <= 2);
    camera.busy_at = 230 * S;        /* and 3 s of them no reason for a correction, long after the lock */
    camera.busy_to = 233 * S;
    camera.busy_us = 3500;
    session(steady, 200, 0);
    CHECK(sim.changes == 2);
    memset(&camera, 0, sizeof camera);
    with_regs = 0;
}

/* The picture is gone for lost_s from lost_from on, s of the session, about when the first lock is due. What else happens then: */
static enum { ONLY_LOST, OTHER_CHANNEL, OTHER_CAMERA, MENU_INSTEAD, PAL_INSTEAD } in_loss; /* OTHER_CAMERA: on the same channel */
static double lost_from, lost_s;
static int loss_mode = 1;
static sim_input loss_at_first_lock(uint64_t at)
{
    const double t = (double)(at - 100 * S) / 1e6;
    const int in = t >= lost_from && t < lost_from + lost_s, after = t >= lost_from + lost_s;
    const int field = !in || in_loss == MENU_INSTEAD ? 1 : in_loss == PAL_INSTEAD ? 2 : 0;
    const int other = after && (in_loss == OTHER_CHANNEL || in_loss == OTHER_CAMERA);
    if (field == 2 && t > lost_from + 0.1) CHECK(sim_stock()); /* no change in front of it */
    return (sim_input){ loss_mode, field, other ? 15000 : 9000, (in || after) && in_loss == OTHER_CHANNEL, in && in_loss == MENU_INSTEAD };
}
/* How much later the first lock comes, s, when the loss begins `from` s after the moment it comes at without one. */
static double first_lock_later(double from, double length, uint64_t seconds)
{
    lost_from = 1000;
    session(loss_at_first_lock, 30, 0);
    const double due = (double)(sim.first_lock - 100 * S) / 1e6;
    lost_from = due + from;
    lost_s = length;
    session(loss_at_first_lock, seconds, 0);
    return sim.first_lock ? (double)(sim.first_lock - 100 * S) / 1e6 - due : 1e9;
}
static int first_wait_fits(void) { return standard_wait > N3_LCD_TARGET_FIRST - 700 && standard_wait < N3_LCD_TARGET_FIRST + 300; }
static void test_first_lock_in_a_loss(void)
{
    for (with_regs = 0; with_regs < 2; with_regs++) {
        srand(8);
        camera.jitter = 600;
        camera.ppm = -8.5;
        in_loss = ONLY_LOST;             /* live a first lock took 32 s: 21 pictures were missing about when it was due */
        for (double from = -0.8; from < 0.05; from += 0.05) CHECK(first_lock_later(from, 0.35, 30) < 0.8 && sim.changes == 2 && first_wait_fits());
        for (double from = -2.3; from < -0.2; from += 0.3) CHECK(first_lock_later(from, 2.5, 30) < 2.8 && sim.changes == 2 && first_wait_fits());
        CHECK(first_lock_later(-3.4, 3.6, 40) > 15 && sim.changes == 2 && first_wait_fits()); /* maybe another camera by then: measured again */
        in_loss = OTHER_CHANNEL;         /* nor counted from the last fields before a channel change */
        CHECK(first_lock_later(-0.4, 0.35, 30) > 2 && sim.changes == 2 && first_wait_fits());
        in_loss = OTHER_CAMERA;          /* nobody says so: a wrong lock, corrected after 10 s */
        CHECK(first_lock_later(-0.4, 0.35, 45) < 0.8 && sim.changes == 4 && standard_wait > N3_LCD_PHASE_MIN && sim.out_of_range < 13 * S);
        in_loss = MENU_INSTEAD;
        CHECK(first_lock_later(-0.4, 0.4, 30) < 0.8 && sim.changes == 2);
        in_loss = PAL_INSTEAD;
        CHECK(first_lock_later(-0.4, 0.6, 30) > 0.15 && sim.changes == 2);
        in_loss = ONLY_LOST;             /* and with early rows */
        loss_mode = 3;
        early_us = -2800;
        early_from = -4300;
        early_to = -1000;
        for (double from = -0.5; from < 0; from += 0.1) CHECK(first_lock_later(from, 0.35, 30) < 0.8 && sim.changes == 2 && early_wait > -3400 && early_wait < -2300);
        early_us = early_from = early_to = 0;
        loss_mode = 1;
    }
    memset(&camera, 0, sizeof camera);
    with_regs = 0;
}

/* The picture is there for 0.8 of every 2 s: the locks are counted, and no 9 s without a loss ever show that one was right. */
static unsigned back_shown, back_hidden; /* corrections with the picture on, and in a loss */
static int was_stock;
static sim_input mostly_lost(uint64_t at)
{
    const int stock = sim_stock(), ends = sim.end - at < S / 10 || at >= sim.end;
    if (stock && !was_stock && !ends) *(at - sim.last_picture < 250000 ? &back_shown : &back_hidden) += 1;
    was_stock = stock;
    return (sim_input){ 1, at % (2 * S) < 800000, begin_at, 0, 0 };
}
/* The menu is open for the last 5 s before the first lock is due, and closed again at menu_to. */
static double menu_from, menu_to;
static sim_input menu_before_lock(uint64_t at)
{
    const double t = (double)(at - 100 * S) / 1e6;
    return (sim_input){ 1, 1, 9000, 0, t >= menu_from && t < menu_to };
}
static void test_counted_locks(void)
{
    with_regs = 1;
    srand(10);
    camera.jitter = 600;
    camera.ppm = -8.5;
    disk_us = 60000;                 /* a slower one makes the change when the picture is back */
    back_shown = back_hidden = 0;
    for (int i = 0; i < 20; i++) {
        begin_at = i * 834;
        was_stock = 1;
        session(mostly_lost, 300, 0);
        CHECK(sim.shm.drift_known && sim.changes == 4 && sim.least > 2700);
    }
    printf("counted locks: %u corrections in a loss, %u with the picture on\n", back_hidden, back_shown);
    CHECK(back_hidden >= 20 && !back_shown);
    menu_from = menu_to = 1000;
    session(menu_before_lock, 30, 0);
    const double due = (double)(sim.first_lock - 100 * S) / 1e6;
    for (int slow = 0; slow < 2; slow++) {  /* no phase from before the wait for the disk */
        disk_us = slow ? 1500000 : 500000;
        for (double to = -2.5; to < 0.55; to += 0.1) {
            menu_from = due - 5;
            menu_to = due + to;
            session(menu_before_lock, 60, 0);
            CHECK(sim.changes == 2 && sim.least > 3600 && !sim.out_of_range);
        }
    }
    disk_us = 500000;
    memset(&camera, 0, sizeof camera);
    with_regs = 0;
}

/* A signal that breaks for 0.3 s every 4 s gets its corrections all the same. */
static sim_input often_lost(uint64_t at) { return (sim_input){ 1, at % (4 * S) >= 300000, 0, 0 }; }
/* A source with another number of lines for 3 s, or for 40 s and then 30 s without a picture: the own camera follows on this channel. */
static double odd_ppm;
static int odd_s;
static sim_input odd_source(uint64_t at)
{
    const double s = (double)(at - 100 * S) / 1e6 - 100;
    const int odd = s >= 0 && s < odd_s;
    camera.ppm = odd ? odd_ppm : -9;
    return (sim_input){ 1, !(s >= 0 && s < 0.1) && (odd || s < odd_s || s >= odd_s + (odd_s > 10 ? 30 : 0.1)), 0, 0 };
}
/* It used up its tries, and after a channel change comes the own camera, with 3 s of the other one. */
static sim_input odd_then_channel(uint64_t at)
{
    camera.ppm = t_s(at) < 200 || (t_s(at) >= 300 && t_s(at) < 303) ? odd_ppm : -9;
    return (sim_input){ 1, 1, 0, t_s(at) >= 200, 0 };
}
/* 262 or 263 lines a field, and a slower one: no lock holds it. The first kind is tried twice more, the other one not. */
static void test_short_losses_and_other_line_counts(void)
{
    static const double ppm[] = { 1904, -1897, 950, -950, 400, -400 };
    for (with_regs = 0; with_regs < 2; with_regs++) {
        srand(9);
        camera.jitter = 600;
        camera.ppm = -9;
        session(often_lost, 900, 0);
        CHECK(sim.changes >= 6 && sim.changes <= 8 && sim.least > 2200);
        for (unsigned i = 0; i < sizeof ppm / sizeof *ppm; i++) {
            camera.ppm = ppm[i];
            session(steady, 300, 0);
            printf("%s %+5.0f ppm: %u changes, %4.1f s in step\n", with_regs ? "controller" : "driver    ", ppm[i], sim.changes, (double)sim.said[N3_LCD_LOCKED] / 1e6);
            CHECK(sim.changes <= (fabs(ppm[i]) > 900 ? 6 : 2) && sim.said[N3_LCD_LOCKED] < (fabs(ppm[i]) > 900 ? 24 : 40) * S);
            CHECK(!sim.changes || sim.said[N3_LCD_DRIFTS]);
            for (odd_s = 3; odd_s < 50 && fabs(ppm[i]) > 1000; odd_s += 37) {
                odd_ppm = ppm[i];
                session(odd_source, 600, 0);
                printf("%s %+5.0f ppm for %2d s: %u changes, %5.1f s in step\n", with_regs ? "controller" : "driver    ", ppm[i], odd_s, sim.changes, (double)sim.said[N3_LCD_LOCKED] / 1e6);
                CHECK(sim.changes <= 10 && sim.said[N3_LCD_LOCKED] > (600 - 100 - odd_s) * S);
            }
            session(odd_then_channel, 600, 0);
            CHECK(fabs(ppm[i]) < 1000 || sim.said[N3_LCD_LOCKED] > 280 * S);
        }
    }
    memset(&camera, 0, sizeof camera);
    with_regs = 0;
}

static n3_lcd_why_t why_now(void)
{
    n3_lcd_info say;
    n3_lcd_say(&say);
    return say.why;
}

/* A correction that is due soon is made while the picture is gone, and only then. The picture is gone for 1.5 s at lost_at. */
static unsigned lost_at;
static uint64_t back_in_loss, lost_us = 1500000;
static sim_input one_loss(uint64_t at)
{
    const uint64_t from = (100 + lost_at) * S;
    if (at < from && at + 100000 > from) CHECK(!sim_stock());
    if (at >= from && at < from + lost_us) {
        if (sim_stock() && !back_in_loss) back_in_loss = at;
        return (sim_input){ 1, 0, 0, 0 };
    }
    return (sim_input){ 1, 1, 0, 0 };
}
static void test_correction_in_a_loss(void)
{
    static const struct { double ppm; unsigned lost_at, changes; int in_loss; } T[] = {
        { -9, 160, 4, 1 },    /* it would be due at about 210 s */
        { -9, 40, 2, 0 },     /* there is time */
        { 0, 160, 2, 0 },     /* and a camera without drift has no end of it */
    };
    with_regs = 1;
    for (unsigned i = 0; i < sizeof T / sizeof *T; i++) {
        srand(5);
        camera.ppm = T[i].ppm;
        camera.jitter = 600;
        lost_at = T[i].lost_at;
        back_in_loss = 0;
        session(one_loss, 200, 0);
        CHECK(sim.changes == T[i].changes && !!back_in_loss == T[i].in_loss);
    }
    memset(&camera, 0, sizeof camera);
    with_regs = 0;
}

/* The menu: open for the first 50 s, and from 100 s until long after the drift left the range. */
static sim_input menu_open(uint64_t at)
{
    const uint64_t t = t_s(at);
    const int open = t < 50 || (t >= 100 && t < 500);
    if (t < 50) CHECK(sim_stock());
    if (t >= 5 && t < 50) CHECK(why_now() == N3_LCD_MENU);
    if (t >= 80 && t < 500) CHECK(!sim_stock() && why_now() == N3_LCD_LOCKED);
    if (t >= 540 && !sim.shm.stop) CHECK(!sim_stock() && sim.changes == 3);
    return (sim_input){ 1, 1, 0, 0, open };
}
static sim_input menu_and_pal(uint64_t at)
{
    if (t_s(at) >= 62) CHECK(sim_stock());
    return (sim_input){ 1, t_s(at) >= 60 ? 2 : 1, 0, 0, t_s(at) >= 40 };
}
/* The renderer counts too many missed refreshes at 60 s; another channel at 120 s starts afresh. */
static sim_input given_up(uint64_t at)
{
    const uint64_t t = t_s(at);
    if (t == 60) n3_lcd_give_up(N3_LCD_MISSED);
    if (t >= 61 && t < 120) CHECK(sim_stock() && why_now() == N3_LCD_MISSED);
    if (t >= 145 && !sim.shm.stop) CHECK(!sim_stock());
    return (sim_input){ 1, 1, 0, t >= 120 };
}
/* A pilot who goes through the channels, each camera with another phase: the changes end, at 60 Hz. */
static sim_input channel_surfing(uint64_t at)
{
    const int k = (int)(t_s(at) / 25);
    return (sim_input){ 1, at % (25 * S) > S, (k * 7000) % 16000, k };
}
static void test_menu_and_limits(void)
{
    for (with_regs = 0; with_regs < 2; with_regs++) {
        camera.ppm = -9;
        session(menu_open, 560, 0);
        CHECK(sim.changes == 4);
        camera.ppm = 0;
        session(menu_and_pal, 100, 0);
        CHECK(sim.changes == 2);
        session(given_up, 200, 0);
        CHECK(sim.changes == 4);
        session(channel_surfing, 1500, 0);
        CHECK(sim.changes == N3_LCD_CHANGES && sim.said[N3_LCD_LIMIT] > 100 * S);
    }
    with_regs = 0;
}

/* A session that ends at once, without a word: a power cut, or renderer and watcher killed together. */
static void cut_off(sim_input (*input)(uint64_t), uint64_t dies_at, int in_change)
{
    prepare(input, 1000, 0);
    sim.dies_at = dies_at;
    sim.dies_in_change = in_change;
    if (!setjmp(killed)) {
        n3_lcd_control(OWNER);
        CHECK(!"killed");
    }
    sim.dies_in_change = sim.dies_at_write = watcher_lives = 0;
    sim.dies_at = 0;
    n3_lcd_marked = 0;               /* that was in the watcher's memory */
}

static void test_mark(void)
{
    with_regs = 1;
    later.keep_files = 1;
    memset(files, 0, sizeof files);
    cut_off(steady, 120 * S, 0);            /* some 10 s after the lock */
    CHECK(!sim_stock() && files[0].there && files[0].synced);
    session(steady, 50, 0);                 /* the whole next session at 60 Hz, nothing written */
    CHECK(!sim.changes && !sim.writes && sim.said[N3_LCD_CRASHED] > 49 * S && !files[1].there);
    session(steady, 100, 0);                /* and then as usual */
    CHECK(sim.changes == 2);
    cut_off(steady, 180 * S, 0);            /* more than a minute after it */
    CHECK(!sim_stock() && !files[0].there);

    cut_off(steady, 120 * S, 0);            /* the pilot leaves the next session before there is a picture */
    session(off, 20, 0);
    session(steady, 50, 0);
    CHECK(sim.changes == 2);

    later.dark_from = 130 * S;              /* the display goes off after the lock, and the battery is pulled much later */
    later.dark_to = 9999 * S;
    cut_off(steady, 200 * S, 0);
    CHECK(!files[0].there);
    later.dark_from = later.dark_to = 0;

    cut_off(steady, 120 * S, 0);            /* two starts in a row find it */
    cut_off(steady, 150 * S, 0);
    CHECK(sim_stock() && files[0].there);
    session(steady, 50, 0);
    CHECK(!sim.changes && sim.said[N3_LCD_STEP_OFF] > 49 * S && files[1].there);
    session(steady, 50, 0);
    CHECK(!sim.changes && files[1].there);
    memset(&files[1], 0, sizeof files[1]);  /* the installer */
    session(steady, 50, 0);
    CHECK(sim.changes == 2);

    cut_off(steady, 120 * S, 0);            /* the mark goes after a minute at 60 Hz too */
    cut_off(steady, 165 * S, 0);
    CHECK(sim_stock() && !files[0].there && !files[1].there);

    session(steady, 100, 130 * S);          /* only the renderer dies: soon after a change, and long after it */
    CHECK(files[0].there);
    memset(files, 0, sizeof files);
    session(steady, 200, 250 * S);
    CHECK(!files[0].there);

    stubborn = hopeless = 1;                /* a link that no restart cures */
    later.fails_at = 130 * S;
    session(steady, 100, 0);
    CHECK(files[1].there && why_now() == N3_LCD_LINK);
    stubborn = hopeless = 0;
    later.fails_at = 0;
    memset(files, 0, sizeof files);

    disk_us = 3000000;                      /* the end of a session does not wait for the disk */
    session(steady, 200, 0);
    CHECK(sim.changes == 2 && sim.turned_on > sim.end && sim.turned_on < sim.end + 100000);
    session(steady, 1000, 280 * S);
    CHECK(sim.changes == 2 && sim.turned_on < sim.dead_at + 150000);
    disk_us = 500000;
    memset(files, 0, sizeof files);

    disk_full = 1;                          /* no mark, no 59.94 Hz; but back to 60 Hz always */
    CHECK(!n3_lcd_mark(1) && !files[0].there);
    session(steady, 50, 0);
    CHECK(!sim.changes && why_now() == N3_LCD_NO_MARK && !files[0].there);
    later.left_tuned = 1;
    session(steady, 50, 0);
    CHECK(sim.changes == 1);
    disk_full = later.left_tuned = later.keep_files = 0;
    with_regs = 0;
}

/* The watcher alone is killed, at any moment, or with the output just turned off: the next report gives 60 Hz back, once. */
static void test_check(void)
{
    srand(8);
    for (with_regs = 0; with_regs < 2; with_regs++) {
        for (int i = 0; i < 60; i++) {
            const int in_change = with_regs && i % 10 == 0;
            cut_off(steady, in_change ? 0 : 100 * S + (uint64_t)(rand() % 40000) * 1000, in_change);
            n3_lcd_watcher = 1234;
            watcher_lives = 1;
            const unsigned before = sim.changes;
            n3_lcd_check();
            CHECK(sim.changes == before && n3_lcd_watcher == 1234);
            watcher_lives = 0;
            n3_lcd_check();
            CHECK(sim_stock() && sim.lcdc[0] == 1 && !sim.shm.owned && !sim.shm.masked && why_now() == N3_LCD_GONE);
            const unsigned after = sim.changes;
            n3_lcd_check();
            n3_lcd_stop();
            CHECK(sim.changes == after && !files[0].there);
        }
        for (int pal = 0; pal < 2; pal++) { /* the mark goes after a minute, also without the watcher; pal: it was at 60 Hz again */
            cut_off(pal ? pal_after_40 : steady, (pal ? 145 : 120) * S, 0);
            n3_lcd_watcher = 1234;
            n3_lcd_check();
            sim_run(sim_now + 50 * S);
            n3_lcd_check();
            CHECK(files[0].there);
            sim_run(sim_now + 11 * S);
            n3_lcd_check();
            CHECK(!files[0].there);
        }
    }
    with_regs = 0;
}

/* DJI's side turns the display off for 15 s, or until the end: nothing is written meanwhile (sim_write, sim_ioctl). */
static void test_dark(void)
{
    with_regs = 1;
    later.dark_from = 160 * S;
    later.dark_to = 175 * S;
    session(steady, 200, 0);
    CHECK(sim.direct == 3 && sim.back_at > 175 * S && sim.back_at < 200 * S && sim.said[N3_LCD_DARK] > 14 * S);
    later.dark_to = 400 * S;
    session(steady, 100, 0);
    CHECK(sim.said[N3_LCD_DARK] > 39 * S);
    session(pal_after_40, 100, 0);   /* the same at 60 Hz: no other word is read at the end (sim_read) */
    CHECK(sim.changes == 2 && sim_dark());
    for (int pal = 0; pal < 2; pal++) { /* the watcher is killed then, and the renderer looks */
        cut_off(pal ? pal_after_40 : steady, 180 * S, 0);
        CHECK(sim_dark());
        n3_lcd_watcher = 1234;
        n3_lcd_check();
        n3_lcd_stop();
        CHECK(sim_stock() && !sim.shm.owned);
    }
    cut_off(steady, 180 * S, 0);     /* the driver refuses to turn it on: still no other word is read */
    n3_lcd_req stock, tuned;
    n3_lcd_timings(&stock, &tuned);
    sim.shm.stop = refuses = 1;
    CHECK(!n3_lcd_apply(1000, &stock) && sim_dark());
    refuses = 0;
    later.dark_from = 100 * S;       /* off at the start and the first picture: the controller is found later, not never */
    later.dark_to = 105 * S;
    session(steady, 100, 0);
    CHECK(sim.changes == 2 && sim.direct == 2);
    for (int i = 0; i < 300; i++) {  /* on again at any moment, also just before a lock */
        srand(i + 1);
        camera.ppm = -9;
        begin_at = 9000;
        later.dark_to = 106 * S + (uint64_t)i * 5000;
        session(from_phase, 45, 0);
        CHECK(sim.direct == sim.changes && sim.changes);
    }
    memset(&camera, 0, sizeof camera);
    later.dark_from = later.dark_to = 0;
    with_regs = 0;
}

/* Early rows: the VSYNC from 3 ms after the end of the field to 8 ms before it, for cameras of any clock. */
static sim_input early_rows(uint64_t at)
{
    if (sim.shm.beam_since && at > sim.shm.beam_since + S && !sim_stock()) {
        /* the VSYNC the renderer counts from is the one that was there */
        const double wrong = remainder((double)n3_lcd_last_vsync(at) - sim.last_vsync, N3_LCD_NTSC_US), since = (double)at - sim.last_vsync;
        CHECK(n3_lcd_beam_ready(at) && fabs(wrong) < 60);
        if (since > 100 && since < N3_LCD_NTSC_US - 100) CHECK(fabs((double)n3_lcd_last_vsync(at) - sim.last_vsync) < 60);
    }
    return (sim_input){ 3, 1, 5000, 0 };
}
static void test_early_rows(void)
{
    static const int T[][3] = { { 1500, 500, 2500 }, { -2800, -3800, -1800 }, { -7400, -8400, -6400 }, { 3000, 0, 0 }, { -8000, 0, 0 }, { -2800, -4000, -2700 } };
    static const double ppm[] = { -50, -30, -9, 0, 9, 30, 50 };
    camera.jitter = 600;
    for (with_regs = 0; with_regs < 2; with_regs++)
        for (unsigned i = 0; i < sizeof T / sizeof *T; i++)
            for (unsigned j = 0; j < sizeof ppm / sizeof *ppm; j++) {
                early_us = T[i][0];
                early_from = T[i][1];
                early_to = T[i][2];
                camera.ppm = ppm[j];
                srand(20 + j);
                session(early_rows, 900, 0);
                const double from = early_from ? early_from : early_us - 1000, to = early_from ? fmax(early_to, early_us + 400) : early_us + 1000; /* an end is never closer */
                printf("early %+5d us %+3.0f ppm: %2u changes, %+5.0f to %+5.0f us, %3.0f s in step\n", early_us, ppm[j], sim.changes, sim.lowest, sim.highest,
                                      (double)sim.said[N3_LCD_LOCKED] / 1e6);
                /* the owner's camera and slower ones keep early rows; a faster one gets complete frames, the fastest 60 Hz */
                CHECK(sim.changes <= 14);
                CHECK(fabs(ppm[j]) > 40 || sim.said[N3_LCD_LOCKED] > 750 * S);
                /* past its range for 6 s, and a mean over 0.6 s is up to 0.2 ms off: as with complete frames */
                const double past = fabs(ppm[j]) < 10 ? 300 : 850; /* 20 s to know that it is too fast */
                CHECK(sim.lowest > from - past && sim.highest < to + past);
                CHECK(fabs(ppm[j]) < 10 ? sim.early_shown > 800 * S : sim.early_shown > 20 * S && sim.early_shown < 100 * S);
            }
    memset(&camera, 0, sizeof camera);
    with_regs = 0;
}

/* From early rows to complete frames and back: each a move that counts, and none with the menu open. */
static sim_input early_and_whole(uint64_t at)
{
    const uint64_t t = t_s(at);
    n3_lcd_want_early(t < 100 || t >= 200, early_us, t >= 90 && t < 130); /* sim_field asks again, without the menu */
    if (t >= 130 && t < 200 && !sim_stock() && t > 150) CHECK(!sim.shm.beam_since);
    return (sim_input){ t < 100 || t >= 200 ? 3 : 1, 1, 0, 0 };
}

static void test_moves(void)
{
    camera.jitter = 600;
    for (with_regs = 0; with_regs < 2; with_regs++) {
        early_us = -2800;
        session(early_and_whole, 300, 0);
        CHECK(sim.changes == 6 && near(early_wait, -2800) && near(standard_wait, N3_LCD_TARGET));
        n3_lcd_want_early(1, -99999, 0);
        CHECK(sim.shm.beam == N3_LCD_EARLY - 8000);
        n3_lcd_want_early(1, 99999, 0);
        CHECK(sim.shm.beam == N3_LCD_EARLY + 3000);
    }
    early_us = 0;
    memset(&camera, 0, sizeof camera);
    with_regs = 0;
}

static sim_input early_from_phase(uint64_t at) { (void)at; return (sim_input){ 3, 1, begin_at, 0 }; }
static sim_input pal_first(uint64_t at) { return (sim_input){ 1, t_s(at) < 10 ? 2 : 1, 0, 0 }; }

/* fast_lock: from the first field to a lock, before a picture is shown. */
static void test_fast_start(void)
{
    static const int early[] = { 0, 1500, -2800, -7400 };
    with_regs = fast = 1;
    camera.jitter = 600;
    disk_us = 60000;
    for (unsigned e = 0; e < 4; e++) {
        double longest = 0, gap = 0, worst = 0;
        unsigned most = 0;
        early_us = early[e];
        early_from = early_us - 1000;
        early_to = early_us + 1000;
        for (int i = 0; i < 80; i++) {
            srand(i + 1);
            begin_at = i * 208.5;
            session(e ? early_from_phase : from_phase, 20, 0);
            const double took = (double)(sim.back_at - sim.first_field) / 1e6, off_by = e ? early_wait - early_us : standard_wait - N3_LCD_TARGET_FIRST;
            CHECK(sim.delayed && sim.changes == sim.delayed + 1 && sim.delayed <= 3 && sim.first_shown > sim.back_at && sim.first_shown - sim.first_field < S);
            CHECK(fabs(off_by) < 300 && !sim.out_of_range && sim.said[N3_LCD_LOCKED] > 18 * S);
            longest = fmax(longest, took);
            gap = fmax(gap, sim.longest);
            worst = fmax(worst, fabs(off_by));
            if (sim.delayed > most) most = sim.delayed;
        }
        printf("fast_lock, VSYNC %+5d us: in step after %.2f s at most, %u restarts, %.1f ms without a VSYNC, %.0f us off\n", early_us, longest, most, gap / 1000, worst);
        CHECK(longest < 1 && gap < 23000 && most == 3);
    }
    early_us = 0;
    disk_us = 3000000;               /* the mark takes too long: the picture is shown, and the lock comes the slow way */
    session(from_phase, 60, 0);
    CHECK(!sim.delayed && sim.changes == 2 && sim.first_shown - sim.first_field < S);
    disk_us = 60000;
    disk_full = 1;
    session(from_phase, 60, 0);
    CHECK(!sim.changes && why_now() == N3_LCD_NO_MARK && sim.first_shown - sim.first_field < S);
    disk_full = 0;
    session(pal_first, 100, 0);      /* a picture was shown before: the slow way */
    CHECK(!sim.delayed && sim.changes == 2 && !sim.held);
    with_regs = 0;                   /* no controller */
    session(from_phase, 60, 0);
    CHECK(!sim.delayed && sim.changes == 2);
    disk_us = 500000;
    fast = 0;
    memset(&camera, 0, sizeof camera);
}

/* One loss of 1.5 s with early rows, and from early rows to complete frames in one loss and back in the next. */
static unsigned first_delayed;   /* restarts of the start */
static sim_input early_loss(uint64_t at)
{
    sim_input in = one_loss(at);
    in.mode = 3;
    return in;
}
static sim_input counted_loss(uint64_t at)
{
    if (t_s(at) == 30) first_delayed = sim.delayed;
    if (t_s(at) == 190) CHECK(!files[2].there);
    return early_us ? early_loss(at) : one_loss(at);
}
/* The live picture gives way to a clip, at once or a moment later: that is a picture too. */
static unsigned clip_later;
static sim_input clip_after(uint64_t at)
{
    const uint64_t from = (100 + lost_at) * S;
    if (at > from + 1400000 && at < from + 20 * S) CHECK(sim_stock());
    return (sim_input){ early_us ? 3 : 1, at >= from && at < from + clip_later ? 0 : at >= from && at < from + 20 * S ? 2 : 1, 0, 0 };
}
static sim_input clip_and_move(uint64_t at)
{
    sim_input in = clip_after(at);
    if (at >= (100 + lost_at) * S + 100000) in.mode = 1; /* and complete frames are wanted meanwhile */
    return in;
}
static sim_input moves_in_losses(uint64_t at)
{
    const uint64_t t = t_s(at), ms = at < 100 * S ? 0 : (at - 100 * S) / 1000; /* asked for when the renderer has seen the loss */
    const int whole = ms >= 60400 && ms < 120400, gone = t == 60 || t == 120;
    if (ms > 62500 && ms < 119000) CHECK(!sim_stock() && !sim.shm.beam_since && standard_wait > N3_LCD_TARGET - 400 && standard_wait < N3_LCD_TARGET_FIRST + 200);
    if (ms > 122500 && !sim.shm.stop) CHECK(!sim_stock() && sim.shm.beam_since && fabs(early_wait - early_us) < 1000);
    return (sim_input){ whole ? 1 : 3, !gone, 0, 0 };
}

/* A loss of picture hides a correction, or a move to the other phase, in one go and without 60 Hz between. */
static void test_fast_in_a_loss(void)
{
    static const struct { double ppm; unsigned lost_at; int early; unsigned delayed; } T[] = {
        { -9, 160, 0, 1 }, { 9, 260, 0, 3 }, { -9, 40, 0, 0 }, { 0, 160, 0, 0 }, { -9, 130, -2800, 1 }, { 9, 130, -2800, 3 },
    };
    with_regs = fast = 1;
    for (unsigned i = 0; i < sizeof T / sizeof *T; i++) {
        srand(5);
        camera.ppm = T[i].ppm;
        camera.jitter = 600;
        lost_at = T[i].lost_at;
        back_in_loss = 0;
        early_us = T[i].early;
        early_from = early_us - 1500;
        early_to = early_us + 1500;
        session(counted_loss, 300, 0);
        const unsigned first = first_delayed;
        printf("fast_lock, a loss after %u s, %+.0f ppm: %u restarts in it, then %.0f us\n", T[i].lost_at, T[i].ppm, sim.delayed - first, early_us ? early_wait : standard_wait);
        CHECK(sim.delayed - first == T[i].delayed && sim.longest < 23000);
    }
    camera.ppm = -9;                 /* a clip begins when a correction is due: the way back to 60 Hz, without a dark LCD */
    for (int i = 0; i < 4; i++) {
        early_us = i ? -2800 : 0;
        lost_at = i ? 130 : 160;
        clip_later = i == 3 ? 700000 : 0; /* while the mark is on its way to the disk */
        session(i == 2 ? clip_and_move : clip_after, 300, 0);
        CHECK(sim.delayed && sim.delayed <= 3 && sim.longest < 23000);
    }
    early_us = 0;                    /* the picture is back while the disk still has to make or remove the watcher's files */
    lost_at = 160;
    unsigned in_time = 0;
    for (int i = 0; i < 60; i++) {
        srand(i + 1);
        lost_us = 520000 + (uint64_t)i * 20000;
        create_us = i % 3 == 0 ? 1000000 : i % 3 == 1 ? 100000 : 0;
        unlink_us = i % 3 == 2 ? 1000000 : 0;
        session(counted_loss, 200, 0);
        CHECK(sim.undrawn < 250000);
        in_time += sim.delayed > first_delayed;
    }
    CHECK(in_time > 10);
    lost_us = 1500000;
    create_us = unlink_us = 0;
    camera.ppm = 0;
    for (early_us = -7400; early_us < 3000; early_us += 1500) {
        early_from = early_us - 1000;
        early_to = early_us + 1000;
        srand(5);                    /* the drift, measured over less than a minute here, is up to 13 ppm off with other numbers */
        session(moves_in_losses, 200, 0);
        CHECK(sim.changes == sim.delayed + 1 && sim.longest < 23000);
    }
    memset(&camera, 0, sizeof camera);
    early_us = 0;
    with_regs = fast = 0;
}

/* What goes wrong with a delayed restart: one fault, and no more of them in this session. */
static void test_fast_faults(void)
{
    with_regs = fast = 1;
    disk_us = 60000;
    camera.jitter = 600;
    camera.ppm = -9;
    lost_at = 160;
    begin_at = 0;
    session(one_loss, 300, 0);       /* without a fault: at the start and in the loss */
    const unsigned well = sim.delayed;
    for (int i = 1; i <= 3; i++) {
        no_start = 1;                /* no VSYNC after the first restart: 60 Hz by the driver, and the slow way from there */
        begin_at = 4000 * i;
        session(from_phase, 100, 0);
        CHECK(sim.delayed == 1 && !no_start && sim.longest < 130000 && sim.said[N3_LCD_LOCKED] > 70 * S && sim.changes > sim.direct);
    }
    for (int k = 0; k < 2; k++) {    /* the link fails after each change; k: and no reset helps */
        fail_every = 1;
        stubborn = k;
        session(one_loss, 300, 0);
        CHECK(sim.delayed == 1 && well > 1 && sim.said[N3_LCD_LOCKED] > 200 * S);
        CHECK(k || sim.changes == sim.direct);
    }
    stubborn = 0;
    fail_every = 0;
    slip_every = 1;                  /* a link that is only a little off is reset, as ever */
    session(one_loss, 300, 0);
    CHECK(sim.delayed && !sim.slipping);
    slip_every = 0;
    for (int i = 0; i < 100; i++) {  /* awake up to 5 ms too late: the output is on at once then, and the phase corrected later */
        wake_late = 5000;
        srand(i + 1);
        begin_at = 160 * i;
        session(from_phase, 60, 0);
        CHECK(sim.delayed <= 3 && sim.longest < 28500 && sim.said[N3_LCD_LOCKED] > 35 * S);
    }
    int ended = 0;
    for (int i = 0; i < 100; i++) {  /* or so late that the LCD is dark: the renderer ends the watcher and asks the driver */
        wake_late = 400000;
        srand(i + 1);
        session(from_phase, 60, 0);
        CHECK(sim.longest < 220000);
        ended += sim.shm.gone == N3_LCD_GONE;
    }
    CHECK(ended > 50);
    wake_late = 0;
    disk_us = 500000;
    memset(&camera, 0, sizeof camera);
    with_regs = fast = 0;
}

/* The watcher, the renderer, or both are killed at any moment of a delayed restart, at each word and in the pause. */
static void test_fast_killed(void)
{
    static double dark;              /* longjmp */
    static int i, who, write;
    with_regs = fast = 1;
    disk_us = 60000;
    for (i = 0; i < 1200; i++) {
        who = i % 3;                 /* 0 the watcher, 1 the renderer, 2 both */
        write = i / 3 < 60 ? i / 3 + 1 : 0;
        srand(i + 1);
        begin_at = rand() % 16683;
        later.keep_files = 0;
        prepare(from_phase, 20, 0);
        if (who == 1) sim.dead_in_delay = 1 + rand() % 6000;
        else if (write) sim.dies_at_write = write;
        else sim.dies_in_delay = 1 + rand() % 6000;
        if (!setjmp(killed)) {
            n3_lcd_control(OWNER);
            CHECK(who == 1 || write);  /* the renderer's end is seen by the watcher; or there were fewer words */
        } else {
            sim_other_process();
        }
        const int left = !sim.dies_at_write && !sim.dead_at && who != 1;
        sim.dies_at_write = watcher_lives = sim.dies_in_delay = 0;
        n3_lcd_marked = 0;
        if (who == 0) {
            sim_run(sim_now + 300000);
            CHECK(!n3_lcd_quiet());  /* the renderer does not wait for the next report */
            sim_run(sim_now + 2 * S);
            CHECK(!left || (sim_stock() && sim.lcdc[0] == 1 && !sim.off_at && !n3_lcd_quiet()));
            dark = fmax(dark, sim.longest);
            CHECK(sim.longest < 150000);
            n3_lcd_stop();
        } else if (who == 2) {       /* nobody is left: the next start, or --lcd-restore before it (test_n3_lcd_restore.c) */
            if (!left) continue;
            later.keep_files = 1;
            later.left_off = sim.lcdc[0] == 0;
            later.left_tuned = !later.left_off && n3_regs_known(sim.timing[4], sim.timing[9]) == 1;
            CHECK(files[0].there && files[2].there);
            session(steady, 5, 0);
            later.left_off = later.left_tuned = 0;
        }
        CHECK(sim_stock() && sim.lcdc[0] == 1 && !sim.off_at && !files[2].there && !sim.shm.owned);
    }
    printf("fast_lock, the watcher killed in it: dark for %.0f ms at most\n", dark / 1000);
    later.keep_files = 0;
    disk_us = 500000;
    with_regs = fast = 0;
}

/* Killed after its restarts, while it writes what it did or ends: the first picture must not stay held back. Nor may a slow log
 * hold it, or a disk that takes its time for the files. */
static void test_fast_first_picture(void)
{
    static int i;                    /* longjmp */
    static double longest;
    with_regs = fast = 1;
    disk_us = 60000;
    for (i = 0; i < 60; i++) {
        srand(i + 1);
        begin_at = rand() % 16683;
        no_start = i / 5 % 3 == 1;   /* and with a restart that went wrong: no VSYNC, */
        fail_every = stubborn = refuses = i / 5 % 3 == 2; /* or a link that fails, and the driver does not help at once */
        prepare(from_phase, 20, 0);
        sim.dies_at_log = i % 5 + 1;
        if (!setjmp(killed)) n3_lcd_control(OWNER);
        else sim_other_process();
        CHECK(sim.delayed && (!sim.dies_at_log || i % 5 > 1));
        watcher_lives = no_start = stubborn = refuses = 0;
        fail_every = 0;
        n3_lcd_marked = 0;
        sim_run(sim_now + 3 * S);
        CHECK(sim.first_shown && sim.first_shown - sim.first_field < 1500000 && sim_stock() && !files[2].there && !sim.shm.owned);
        n3_lcd_stop();
    }
    for (i = 0; i < 60; i++) {
        srand(i + 1);
        begin_at = rand() % 16683;
        log_us = i % 3 == 0 ? 500000 : 0;
        create_us = i % 3 == 1 ? (useconds_t)i * 15000 : 0;
        unlink_us = i % 3 == 2 ? 2000000 : 0;
        session(from_phase, 60, 0);
        CHECK(sim.delayed || create_us > 200000);
        longest = fmax(longest, (double)(sim.first_shown - sim.first_field) / 1e6);
    }
    printf("fast_lock, slow disk or log: the first picture after %.2f s at most\n", longest);
    CHECK(longest < 1.25);           /* 0.9 s, and restarts that began just before */
    log_us = create_us = unlink_us = 0;
    disk_us = 500000;
    with_regs = fast = 0;
}

static sim_input any_order_early(uint64_t at)
{
    sim_input in = any_order(at);
    if (in.mode == 2 && early_us) in.mode = 3;
    return in;
}

/* Everything in any order, with kills, faults, slow wake-ups and DJI's side: never dark for long, and 60 Hz at the end. */
static void test_fast_random(void)
{
    unsigned delayed = 0, most = 0, dark = 0;
    double longest = 0;
    with_regs = any_time = 1;
    for (int i = 0; i < 1500; i++) {
        srand(i + 1);
        fast = i % 10 != 0;
        disk_us = (useconds_t)(rand() % 3 ? 40000 : 700000);
        mode_until = 0;
        now_is = (sim_input){ 1, 1, rand() % 16000, 0, 0 };
        early_us = rand() % 2 ? 0 : rand() % 11000 - 8000;
        early_from = early_us - 1000;
        early_to = early_us + 1000;
        camera.ppm = rand() % 80 - 40;
        camera.jitter = 600;
        fail_every = rand() % 3 ? 0 : 1 + (unsigned)rand() % 6;
        slip_every = rand() % 3 ? 0 : 1 + (unsigned)rand() % 6;
        stubborn = rand() % 8 == 0;
        no_start = rand() % 10 == 0;
        wake_late = rand() % 6 ? 0 : 3000 << rand() % 7;
        later.fails_at = rand() % 6 ? 0 : (100 + (uint64_t)rand() % 200) * S;
        later.dark_from = rand() % 5 ? 0 : 100 * S + (uint64_t)rand() % (200 * S);
        if (later.dark_from && rand() % 2) later.dark_from = 100 * S + (uint64_t)rand() % (2 * S); /* around the first restarts */
        later.dark_to = later.dark_from ? later.dark_from + 100000 + (uint64_t)rand() % (20 * S) : 0;
        dies_at = rand() % 6 ? 0 : 100 * S + (uint64_t)rand() % (rand() % 2 ? 200 * S : 2 * S);
        if (dies_at) later.fails_at = 0; /* later than that nobody looks after the link */
        const uint64_t dead_at = dies_at || rand() % 6 ? 0 : 100 * S + (uint64_t)rand() % (rand() % 2 ? 200 * S : 2 * S);
        session(any_order_early, 200, dead_at);
        CHECK(sim_dark() || sim.lcdc[0] == 1);
        delayed += sim.delayed;
        if (sim.changes > most) most = sim.changes;
        if (!later.dark_from && !dead_at) {
            longest = fmax(longest, sim.longest);
            dark += sim.longest > 60000;
            if (sim.longest >= 320000) printf("fast_lock, session %d: dark for %.0f ms; fast %d late %d stubborn %d fails %llu every %u no_start %d dies %llu\n", i, sim.longest / 1000, fast, wake_late, stubborn, (unsigned long long)later.fails_at, fail_every, no_start, (unsigned long long)dies_at);
        }
    }
    printf("fast_lock, 1500 random sessions: %u delayed restarts, at most %u changes; dark for over 60 ms in %u, %.0f ms at most\n", delayed, most, dark, longest / 1000);
    memset(&later, 0, sizeof later);
    memset(&camera, 0, sizeof camera);
    fail_every = slip_every = 0;
    stubborn = no_start = wake_late = any_time = with_regs = fast = early_us = 0;
    dies_at = 0;
    disk_us = 500000;
}

static sim_input rows_ahead(uint64_t at) { (void)at; return (sim_input){ 4, 1, 0, 0 }; }
static sim_input rows_other_channel(uint64_t at)
{
    sim_input in = other_channel(at);
    in.mode = 4;
    return in;
}
static uint64_t knows_at;
static sim_input rows_known_late(uint64_t at)
{
    rows_can = at < knows_at ? 0 : -9800;
    if (at < knows_at) CHECK(sim_stock());
    return (sim_input){ 4, 1, 0, 0 };
}

/* Rows ahead of the scan: one lock, then the phase is moved at 59.94 Hz. Never complete frames, and 60 Hz only for a camera that is
 * too fast, at the limit of changes, or where only the driver changes the timing. */
static void test_rows(void)
{
    static const double ppm[] = { -50, -25, -9, 0, 9, 25, 50 };
    camera.jitter = 600;
    panel_porch = 1;
    for (with_regs = 0; with_regs < 2; with_regs++)
        for (rows_can = -11000; rows_can <= -6000; rows_can += 2500)
            for (unsigned j = 0; j < sizeof ppm / sizeof *ppm; j++) {
                camera.ppm = ppm[j];
                srand(40 + j);
                session(rows_ahead, 900, 0);
                printf("rows %+6d us %+3.0f ppm: %2u changes, %+5.0f to %+5.0f us, %3.0f s in step, %3.0f s at 60 Hz after the start\n", rows_can, ppm[j], sim.changes,
                       sim.lowest - rows_can, sim.highest - rows_can, (double)sim.said[N3_LCD_LOCKED] / 1e6, (double)sim.out_of_step / 1e6);
                /* some 32 ppm is the limit (N3_LCD_FAST), measured to 2 or 3; by the driver a correction takes a way back and a new lock, so a faster camera gets 60 Hz there */
                CHECK(fabs(ppm[j]) > (with_regs ? 40 : 10) || sim.said[N3_LCD_LOCKED] > (with_regs ? 860 : 750) * S);
                CHECK(sim.lowest > rows_can - 850 && sim.highest < rows_can + N3_LCD_ROWS_FAR + 850);
                CHECK(fabs(ppm[j]) > 10 || (sim.lowest > rows_can && sim.highest < rows_can + N3_LCD_ROWS_FAR + 300));
                CHECK(ppm[j] != 0 || sim.changes == 2);
            }
    memset(&camera, 0, sizeof camera);
    with_regs = 1;
    rows_can = -9800;
    session(rows_other_channel, 200, 0); /* the new camera's phase by a step: one lock, two changes, one way back */
    CHECK(sim.changes == 4 && early_wait > rows_can && early_wait < rows_can + N3_LCD_ROWS_FAR);
    knows_at = 140 * S;
    session(rows_known_late, 200, 0);
    CHECK(sim.changes == 2 && sim.first_lock > knows_at);
    camera.ppm = -30;                /* killed at any time, in a step too: 60 Hz again (session) */
    for (int i = 0; i < 100; i++) {
        srand(i + 1);
        dies_at = 100 * S + (uint64_t)rand() % (400 * S);
        rows_can = -9800;
        session(rows_ahead, 420, 0);
        dies_at = 0;
        session(rows_ahead, 420, 100 * S + (uint64_t)rand() % (400 * S));
    }
    fail_every = 3;                  /* the link fails after a change of a step */
    session(rows_ahead, 600, 0);
    fail_every = 0;
    memset(&camera, 0, sizeof camera);
    with_regs = rows_can = panel_porch = 0;
}

static void test_not_allowed(void)
{
    n3_lcd = NULL;
    sim.maps = sim.shared = 0;
    n3_lcd_start(0);
    n3_lcd_video(1);
    n3_lcd_menu(1);
    n3_lcd_retuned();
    n3_lcd_give_up(N3_LCD_OVERLOAD);
    n3_lcd_check();
    n3_lcd_stop();
    CHECK(!n3_lcd && !sim.maps && !sim.shared && !n3_lcd_quiet() && why_now() == N3_LCD_NOT_ALLOWED);
    n3_lcd_start(1);                 /* no memory for it here */
    CHECK(!n3_lcd && sim.shared == 1 && why_now() == N3_LCD_GONE);
    for (unsigned i = 0; i <= N3_LCD_NO_MARK; i++) CHECK(n3_lcd_why_word[i]);
}

int main(void)
{
    test_sessions();
    sim_now = 0;
    test_priorities("s2_sdr_daemon");
    test_priorities("odji_s2_sdr_dae");
    test_faults();
    test_watcher_killed();
    test_early();
    test_counted();
    test_phase_error();
    test_drift();
    test_first_lock_and_new_cameras();
    test_first_lock_in_a_loss();
    test_counted_locks();
    test_correction_in_a_loss();
    test_short_losses_and_other_line_counts();
    test_menu_and_limits();
    test_mark();
    test_check();
    test_dark();
    test_early_rows();
    test_moves();
    test_fast_start();
    test_fast_in_a_loss();
    test_fast_faults();
    test_fast_killed();
    test_fast_first_picture();
    test_fast_random();
    test_rows();
    test_not_allowed();
    puts("lcd: ok");
    return 0;
}
