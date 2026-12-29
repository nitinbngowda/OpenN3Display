/* SPDX-License-Identifier: GPL-3.0-or-later */
/* n3_analog_disp --lcd-restore (n3_lcd_restore.h) against a simulated display: what it finds after a session, and that only
 * a killed one makes it write. Linux only. Built and run by tests/test_analog_native.py. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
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

enum { FD_MEM = 1000, FD_DISPLAY, FD_LOCK };
static struct {
    uint64_t now, held_until;       /* the renderer or its watcher has the lock */
    uint32_t lcdc[1024], dsi[1024]; /* the controller's words */
    uint32_t driver[13];            /* what the driver believes */
    int no_mem, failing, stubborn, hopeless; /* the link: no reset helps; nor does the driver */
    unsigned opened, writes, changes, asked; /* asked: changes by the driver */
    int lock;
    int delay_file;                 /* lcd_delay: a delayed restart (fast_lock) was under way */
} sim;

static uint64_t now_us(void) { return sim.now; }
static int sim_usleep(useconds_t us) { sim.now += us; return 0; }
static int sim_open(const char *path, int flags, ...)
{
    (void)flags;
    if (strstr(path, "lcd_watch.lock")) return FD_LOCK;
    sim.opened++;
    if (!strcmp(path, "/dev/dji_display")) return FD_DISPLAY;
    CHECK(!strcmp(path, "/dev/mem"));
    return sim.no_mem ? -1 : FD_MEM;
}
static int sim_unlink(const char *path)
{
    if (!strcmp(path, "/data/local/tmp/odji/lcd_delay")) sim.delay_file = 0;
    return 0;
}
static int sim_close(int fd) { (void)fd; return 0; }
static int sim_flock(int fd, int how)
{
    CHECK(fd == FD_LOCK && how & LOCK_NB); /* never waits for good */
    if (how & LOCK_EX && sim.now < sim.held_until) { errno = EWOULDBLOCK; return -1; }
    sim.lock = how & ~LOCK_NB;
    return 0;
}
static void *sim_mmap(void *at, size_t size, int prot, int flags, int fd, long offset)
{
    (void)at; (void)size; (void)prot; (void)flags;
    CHECK(fd == FD_MEM && (offset == 0xf3480000L || offset == 0xf3502000L));
    return offset == 0xf3480000L ? sim.lcdc : sim.dsi;
}
static int sim_munmap(void *at, size_t size) { (void)at; (void)size; return 0; }
static uint32_t sim_read(volatile uint32_t *p);
static void sim_write(volatile uint32_t *p, uint32_t v);
static int sim_ioctl(int fd, unsigned long what, void *arg);
#define N3_REGS_READ(p) sim_read(p)
#define N3_REGS_WRITE(p, v) sim_write(p, v)
#define open sim_open
#define close sim_close
#define unlink sim_unlink
#define flock sim_flock
#define mmap sim_mmap
#define munmap sim_munmap
#define usleep sim_usleep
#define ioctl sim_ioctl
#include "n3_lcd_restore.h"
#undef open
#undef close
#undef unlink
#undef flock
#undef mmap
#undef munmap
#undef usleep
#undef ioctl

static uint64_t to_vsync(void) { return 16683 - sim.now % 16683; }
static uint32_t sim_read(volatile uint32_t *p)
{
    CHECK(sim.lcdc[N3_LCDC_ON] == 1 || p == sim.lcdc); /* with the output off nothing else is known to be readable */
    if (p == &sim.lcdc[N3_LCDC_STATUS / 4]) {
        sim.now++;
        return to_vsync() <= 250 ? 0x384 : to_vsync() <= 1170 ? 8 : 3;
    }
    if (p == &sim.dsi[N3_DSI_ERROR / 4]) return sim.failing ? N3_DSI_UNDERFLOW : 0;
    return *p;
}
static void sim_write(volatile uint32_t *p, uint32_t v)
{
    CHECK(sim.lock == LOCK_EX); /* never beside a renderer or its watcher */
    sim.writes++;
    if (p == &sim.dsi[N3_DSI_ERROR_IRQ / 4]) CHECK(!(v & N3_DSI_UNDERFLOW) || !sim.failing); /* that hangs the goggles */
    else CHECK(to_vsync() <= 250); /* never while a picture is on its way */
    if (p == sim.lcdc && v && !*p) sim.changes++;
    if (p == &sim.dsi[N3_DSI_POWER / 4] && v && !*p && !sim.stubborn) sim.failing = 0;
    *p = v;
}
static void words(int k)
{
    sim.lcdc[N3_LCDC_ON] = 1;
    for (int i = 0; i < 5; ++i) sim.lcdc[n3_regs_lcdc_at[i] / 4] = n3_regs_timings[k].lcdc[i];
    for (int i = 0; i < 2; ++i) sim.dsi[n3_regs_dsi_at[i] / 4] = n3_regs_timings[k].dsi[i];
    sim.dsi[N3_DSI_VERSION / 4] = 0x3134312a;
    sim.dsi[N3_DSI_POWER / 4] = 1;
    sim.dsi[N3_DSI_ERROR_IRQ / 4] = 0x181fff;
}
static void believe(int k)
{
    n3_lcd_req of[2];
    n3_lcd_timings(&of[0], &of[1]);
    memcpy(sim.driver, of[k].timing, sizeof sim.driver);
}
static int sim_ioctl(int fd, unsigned long what, void *arg)
{
    n3_lcd_req *r = arg;
    CHECK(fd == FD_DISPLAY);
    if (what == 0xc4204424UL) { memcpy(r->timing, sim.driver, sizeof sim.driver); return 0; }
    CHECK(what == 0xc4204423UL && r->timing[4] == 2200 && r->timing[9] == 1125 && sim.lock == LOCK_EX);
    memcpy(sim.driver, r->timing, sizeof sim.driver);
    words(0);
    if (!sim.hopeless) sim.failing = 0;
    sim.asked++;
    return 0;
}

static void after_session(int timing, int believed, int masked)
{
    memset(&sim, 0, sizeof sim);
    sim.now = 100000000u;
    words(timing);
    believe(believed);
    if (masked) sim.dsi[N3_DSI_ERROR_IRQ / 4] = 0x101fff;
    n3_regs_close();
}
static int run(const char *option)
{
    char *argv[] = { (char *)"n3_analog_disp", (char *)option };
    return n3_lcd_restore_main(option ? 2 : 1, argv);
}
/* 60 Hz, known to the driver, and the link's interrupt as it was before Analog. */
static int stock(void)
{
    n3_lcd_req expected, tuned;
    n3_lcd_timings(&expected, &tuned);
    return n3_regs_open() && n3_regs_now() == 0 && !memcmp(sim.driver, expected.timing, sizeof sim.driver) &&
           sim.dsi[N3_DSI_ERROR_IRQ / 4] == 0x181fff;
}

int main(void)
{
    after_session(0, 0, 0); /* a normal start: only the lock */
    CHECK(run(NULL) == -1 && sim.lock == LOCK_SH && !sim.opened);
    CHECK(run("--synth-test") == -1 && !sim.opened);
    after_session(0, 0, 0); /* the recorder, the same binary: it writes no display register and may outlive the renderer */
    CHECK(run("--avc") == -1 && !sim.lock && !sim.opened);

    CHECK(run("--lcd-restore") == 0 && !sim.writes && !sim.asked); /* a normal end: looked at, nothing written, no wait */
    CHECK(sim.now == 100000000u);

    after_session(1, 0, 1); /* both killed: changed in the controller, which the driver does not know */
    CHECK(run("--lcd-restore") == 0 && stock() && sim.changes == 1 && !sim.asked);
    CHECK(sim.now - 100000000u < 300000u);

    after_session(1, 1, 1); /* the driver had made the change */
    CHECK(run("--lcd-restore") == 0 && stock() && !sim.changes && sim.asked == 1);

    after_session(0, 0, 1); /* killed at 60 Hz: the link's interrupt is still off */
    CHECK(run("--lcd-restore") == 0 && stock() && !sim.changes && !sim.asked);

    after_session(1, 0, 1); /* killed with the output off: the driver would say 60 Hz */
    sim.lcdc[N3_LCDC_ON] = 0;
    CHECK(run("--lcd-restore") == 0 && stock() && sim.asked == 1);

    after_session(1, 0, 1); /* or between two words */
    sim.lcdc[0x10 / 4] = n3_regs_timings[0].lcdc[2];
    CHECK(run("--lcd-restore") == 0 && stock() && sim.asked == 1);

    /* fast_lock: killed after any word of a delayed restart, the first one or a later one, or in its pause */
    for (int from = 0; from < 2; ++from)
        for (int written = 0; written <= 9; ++written) {
            after_session(from, 0, 1);
            sim.delay_file = 1;
            if (written) sim.lcdc[N3_LCDC_ON] = 0;
            for (int i = 0; i < written - 1 && i < 2; ++i) sim.dsi[n3_regs_dsi_at[i] / 4] = n3_regs_timings[1].dsi[i];
            for (int i = 0; i < written - 3 && i < 5; ++i) sim.lcdc[n3_regs_lcdc_at[i] / 4] = n3_regs_timings[1].lcdc[i];
            if (written == 9) sim.lcdc[N3_LCDC_COMMIT / 4] = 1;
            CHECK(run("--lcd-restore") == 0 && stock() && sim.asked == (written > 0) && !sim.delay_file);
            CHECK(sim.now - 100000000u < 300000u);
        }
    after_session(1, 0, 1); /* all of it written, and the renderer killed as well */
    sim.delay_file = 1;
    CHECK(run("--lcd-restore") == 0 && stock() && !sim.asked && !sim.delay_file);

    after_session(1, 0, 1); /* the link fails and no reset helps */
    sim.failing = sim.stubborn = 1;
    CHECK(run("--lcd-restore") == 0 && stock() && sim.asked == 1);
    after_session(1, 0, 1); /* nor does the driver: the interrupt stays off */
    sim.failing = sim.stubborn = sim.hopeless = 1;
    CHECK(run("--lcd-restore") == 0 && n3_regs_now() == 0 && sim.dsi[N3_DSI_ERROR_IRQ / 4] == 0x101fff);

    for (int tuned = 0; tuned < 2; ++tuned) { /* no /dev/mem: only the driver can have changed it */
        after_session(tuned, tuned, 0);
        sim.no_mem = 1;
        CHECK(run("--lcd-restore") == 0 && sim.asked == (unsigned)tuned && !sim.writes);
    }

    after_session(1, 0, 1); /* the watcher is still at it: its own restore comes first */
    sim.held_until = sim.now + 300000u;
    CHECK(run("--lcd-restore") == 0 && stock() && sim.now > sim.held_until);
    after_session(1, 0, 1); /* it hangs, or a renderer runs that the caller cannot see */
    sim.held_until = ~0ull;
    CHECK(run("--lcd-restore") == 2 && !sim.opened && !sim.writes && sim.now - 100000000u <= 1000000u);

    puts("lcd restore: ok");
    return 0;
}
