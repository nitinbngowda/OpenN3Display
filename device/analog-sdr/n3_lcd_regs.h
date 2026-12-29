/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Changes the LCD timing without the pause that can blank the panel (docs/ANALOG_LCD_TIMING.md, "Blackouts at a timing change").
 *
 * The driver's own change (ioctl 0xc4204423) turns the display controller's output off, waits 10-20 ms and turns it on again.
 * The controller takes a new timing only when its output is turned on, but off and on may follow each other at once: between
 * the end of the picture and the VSYNC, where the panel gets no picture anyway.
 *
 * About 1 change in 100 leaves the panel's link (a DesignWare MIPI DSI host) asking for pixels that are not there: some
 * 220,000 interrupts a second, which in the end hang the goggles. Others leave one error in every frame, and the picture can
 * jump sideways. So the link's error word is watched, and the link reset in a later gap; if that does not help, the driver
 * does the change. The driver's interrupt for that error stays off meanwhile: it would clear the word first, or hang the goggles.
 *
 * Never reset the link in the same gap as the change, although that prevents the failures: the panel went black at 32 of 32.
 *
 * Measured on one N3. Used only when every word is one the driver itself writes for a known timing. Nothing is stored: all of
 * it is lost with the power. Needs now_us() and usleep(). */
#ifndef N3_LCD_REGS_H
#define N3_LCD_REGS_H
#include <fcntl.h>
#include <math.h>
#include <sched.h>
#include <stdint.h>
#include <sys/mman.h>
#include <unistd.h>

#define N3_REGS_LCDC 0xf3480000L /* soc/lcdc@f3480000; reading above 0x3af is a bus error */
#define N3_REGS_DSI 0xf3502000L  /* soc/dsi_host0; the register map of Linux' dw-mipi-dsi */
#ifndef N3_REGS_READ
#define N3_REGS_READ(p) (*(p))
#define N3_REGS_WRITE(p, v) (*(p) = (v))
#endif
enum { N3_LCDC_ON = 0x00, N3_LCDC_COMMIT = 0x20, N3_LCDC_STATUS = 0x3ac,
       N3_DSI_VERSION = 0x00, N3_DSI_POWER = 0x04, N3_DSI_ERROR = 0xc0, N3_DSI_ERROR_IRQ = 0xc8 };
#define N3_LCDC_ENDED 0x300u  /* the picture has ended */
#define N3_LCDC_VSYNC 0x003u  /* and its VSYNC has come */
#define N3_LCDC_LINE 0x0cu    /* the driver's line interrupt, 1.2 ms before the VSYNC */
#define N3_DSI_UNDERFLOW 0x80000u /* the link wanted a pixel that was not there */

/* What the driver writes for each timing: lcdc 08 0c 10 14 1c, dsi 50 (line time) and 5c (front porch lines). */
typedef struct { uint32_t htotal, vtotal, lcdc[5], dsi[2]; } n3_regs_timing;
static const n3_regs_timing n3_regs_timings[] = {
    {2200, 1125, {0x00be0058, 0x00020898, 0x000c001f, 0x00020465, 0x416}, {0x74a, 12}}, /* 60 Hz, the stock timing */
    {2145, 1155, {0x00870058, 0x00020861, 0x002a001f, 0x00020483, 0x43d}, {0x71b, 42}},
    {2216, 1118, {0x00ce0058, 0x000208a8, 0x0005001f, 0x0002045e, 0x41a}, {0x758, 5}},
    {2218, 1117, {0x00d00058, 0x000208aa, 0x0004001f, 0x0002045d, 0x419}, {0x759, 4}},
    {2145, 1156, {0x00870058, 0x00020861, 0x002b001f, 0x00020484, 0x43e}, {0x71b, 43}}, /* 59.94 Hz with a line more, or one less: */
    {2145, 1154, {0x00870058, 0x00020861, 0x0029001f, 0x00020482, 0x43c}, {0x71b, 41}}, /* moves the phase 14.4 us a frame */
};
#define N3_REGS_MOVING 4 /* the first of these two; the driver does not know them */
#define N3_REGS_TIMINGS ((int)(sizeof n3_regs_timings / sizeof *n3_regs_timings))
static const unsigned n3_regs_lcdc_at[5] = {0x08, 0x0c, 0x10, 0x14, 0x1c}, n3_regs_dsi_at[2] = {0x50, 0x5c};
static volatile uint32_t *n3_regs_lcdc, *n3_regs_dsi;
static int n3_regs_error_seen; /* since n3_regs_link_slips() looked */
static unsigned n3_regs_repairs, n3_regs_fault_us; /* link resets, and how long the last fault lasted */

static const char *n3_regs_why = ""; /* the last change was left to the driver */
static int n3_regs_touched;           /* and this file had begun it */

static uint32_t n3_regs_get(volatile uint32_t *base, unsigned at) { return N3_REGS_READ(&base[at / 4u]); }
static void n3_regs_put(volatile uint32_t *base, unsigned at, uint32_t v) { N3_REGS_WRITE(&base[at / 4u], v); }

/* The timing in the controller, -1: none of these, or the output is off. A word written there counts only from the next time
 * the output is turned on: n3_regs_change() does both. */
static int n3_regs_now(void)
{
    if (!n3_regs_lcdc || n3_regs_get(n3_regs_lcdc, N3_LCDC_ON) != 1u || n3_regs_get(n3_regs_dsi, N3_DSI_POWER) != 1u) return -1;
    for (int k = 0; k < N3_REGS_TIMINGS; ++k) {
        int same = 1;
        for (int i = 0; i < 5; ++i) same &= n3_regs_get(n3_regs_lcdc, n3_regs_lcdc_at[i]) == n3_regs_timings[k].lcdc[i];
        for (int i = 0; i < 2; ++i) same &= n3_regs_get(n3_regs_dsi, n3_regs_dsi_at[i]) == n3_regs_timings[k].dsi[i];
        if (same) return k;
    }
    return -1;
}

/* The output is off. A change made here ends with it on, so DJI's side has turned it off. */
static int n3_regs_dark(void)
{
    return n3_regs_lcdc && n3_regs_get(n3_regs_lcdc, N3_LCDC_ON) != 1u;
}

/* The link's error word. Of the link nothing is read or written while the output is off: it may have no clock then. */
static uint32_t n3_regs_error(void) { return n3_regs_dark() ? 0u : n3_regs_get(n3_regs_dsi, N3_DSI_ERROR); }

static int n3_regs_known(uint32_t htotal, uint32_t vtotal)
{
    for (int k = 0; k < N3_REGS_TIMINGS; ++k)
        if (n3_regs_timings[k].htotal == htotal && n3_regs_timings[k].vtotal == vtotal) return k;
    return -1;
}

static void n3_regs_close(void)
{
    if (n3_regs_lcdc) munmap((void *)(uintptr_t)n3_regs_lcdc, 4096);
    if (n3_regs_dsi) munmap((void *)(uintptr_t)n3_regs_dsi, 4096);
    n3_regs_lcdc = n3_regs_dsi = NULL;
}

/* 1 when the display controller and the link are the ones measured, at a known timing. */
static int n3_regs_open(void)
{
    const int fd = open("/dev/mem", O_RDWR | O_SYNC | O_CLOEXEC);
    if (fd < 0) return 0;
    void *lcdc = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, N3_REGS_LCDC);
    void *dsi = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, N3_REGS_DSI);
    close(fd);
    n3_regs_lcdc = lcdc == MAP_FAILED ? NULL : lcdc;
    n3_regs_dsi = dsi == MAP_FAILED ? NULL : dsi;
    if (n3_regs_lcdc && n3_regs_dsi && !n3_regs_dark() && n3_regs_get(n3_regs_dsi, N3_DSI_VERSION) == 0x3134312au && n3_regs_now() >= 0) return 1;
    n3_regs_close();
    return 0;
}

/* Away from core 0 while a change is made: the display's interrupts run there, and those of a failing link fill it. */
static void n3_regs_leave_core0(cpu_set_t *before)
{
    if (sched_getaffinity(0, sizeof *before, before)) { CPU_ZERO(before); return; }
    cpu_set_t others = *before;
    CPU_CLR(0, &others);
    if (CPU_COUNT(&others)) (void)sched_setaffinity(0, sizeof others, &others);
}

/* Runs change(k) between the end of a picture and its VSYNC. Sleeps until the line interrupt and only then keeps a core,
 * for 1.4 ms at most: the driver's threads must not wait for this one. The driver clears the status word, and may be late:
 * only an end of picture seen to come counts, never one that was there already. 0: no such gap was met, nothing was changed. */
static int n3_regs_in_gap(void (*change)(int), int k)
{
    struct sched_param before = {0};
    const struct sched_param high = { .sched_priority = 45 }; /* above the decoder (30, 38), for these 1.4 ms */
    const int policy = sched_getscheduler(0);
    (void)sched_getparam(0, &before);
    for (int tries = 0; tries < 20; ++tries) {
        const uint64_t limit = now_us() + 40000u;
        uint32_t s;
        while ((s = n3_regs_get(n3_regs_lcdc, N3_LCDC_STATUS)) & (N3_LCDC_ENDED | N3_LCDC_LINE) && now_us() < limit) usleep(100);
        if (s & (N3_LCDC_ENDED | N3_LCDC_LINE)) continue;
        while (!((s = n3_regs_get(n3_regs_lcdc, N3_LCDC_STATUS)) & (N3_LCDC_ENDED | N3_LCDC_LINE)) && now_us() < limit) usleep(100);
        if (!(s & N3_LCDC_LINE) || s & N3_LCDC_ENDED) continue;
        (void)sched_setscheduler(0, SCHED_FIFO, &high);
        const uint64_t spin = now_us() + 1400u;
        int in = 0;
        s = n3_regs_get(n3_regs_lcdc, N3_LCDC_STATUS);
        if (!(s & N3_LCDC_ENDED)) {
            while (!((s = n3_regs_get(n3_regs_lcdc, N3_LCDC_STATUS)) & N3_LCDC_ENDED) && s & N3_LCDC_LINE && now_us() < spin) {}
            in = (s & (N3_LCDC_ENDED | N3_LCDC_VSYNC)) == N3_LCDC_ENDED;
        }
        if (in) { /* two and a half lines on: away from the last line and from a line's sync */
            const uint64_t at = now_us() + 37u;
            while (now_us() < at) (void)n3_regs_get(n3_regs_lcdc, N3_LCDC_STATUS);
            in = now_us() < at + 60u && /* not held up on the way */
                 (n3_regs_get(n3_regs_lcdc, N3_LCDC_STATUS) & (N3_LCDC_ENDED | N3_LCDC_VSYNC)) == N3_LCDC_ENDED &&
                 n3_regs_get(n3_regs_lcdc, N3_LCDC_ON) == 1u; /* the driver has not turned it off meanwhile */
            if (in) change(k);
        }
        (void)sched_setscheduler(0, policy < 0 ? SCHED_OTHER : policy, &before);
        if (in) return 1;
        usleep(3000);
    }
    return 0;
}

static void n3_regs_link_reset(int k)
{
    (void)k;
    n3_regs_put(n3_regs_dsi, N3_DSI_POWER, 0);
    n3_regs_put(n3_regs_dsi, N3_DSI_POWER, 1);
    __sync_synchronize();
}

/* A change is these two, one right after the other. */
static void n3_regs_turn_off(int k)
{
    n3_regs_put(n3_regs_lcdc, N3_LCDC_ON, 0);
    for (int i = 0; i < 2; ++i) n3_regs_put(n3_regs_dsi, n3_regs_dsi_at[i], n3_regs_timings[k].dsi[i]);
    for (int i = 0; i < 5; ++i) n3_regs_put(n3_regs_lcdc, n3_regs_lcdc_at[i], n3_regs_timings[k].lcdc[i]);
}

static void n3_regs_turn_on(void)
{
    n3_regs_put(n3_regs_lcdc, N3_LCDC_COMMIT, 1);
    n3_regs_put(n3_regs_lcdc, N3_LCDC_ON, 1);
    __sync_synchronize();
}

static void n3_regs_change(int k)
{
    n3_regs_turn_off(k);
    n3_regs_turn_on();
}

/* Only with the bench file fast_lock (n3_lcd_phase.h): the output stays off for up to 6 ms. A frame, and its VSYNC, begins when the
 * output is turned on, so that moment sets the LCD's phase. **Not proven on the panel:** none of 375 changes by the driver with less
 * than 24.5 ms from VSYNC to VSYNC went black, and this makes 22.5 at most, but the driver may treat the panel's link otherwise. */
#define N3_REGS_DELAY_MAX 6000u
#define N3_REGS_DARK_US 44000u    /* no VSYNC for so long after the output went off, that is 60 ms in all: the LCD is dark */
#define N3_REGS_RESTARTS 3        /* enough for any phase */
#define N3_REGS_FRAME_US 16683.333
typedef struct {
    double grid;                  /* a VSYNC is wanted at this time, and at every frame from there */
    int fixed;                    /* for the film: this delay in us, whatever the grid says; below 0: not so */
    int left;                     /* restarts that may still be made, with this one */
    uint64_t *dark_by;            /* in shared memory, 0 while the output is on: see n3_lcd_guard */
    uint64_t off_at, on_at;       /* what came of it */
    unsigned delay;
    double missing;               /* how much later than on_at the VSYNC was wanted; below 0: it came too late */
} n3_regs_restart_plan;
static n3_regs_restart_plan n3_regs_plan;

/* The delay for an output that is turned off now. In as few restarts as reach the wanted phase, and in equal parts: the shorter the
 * pause the better. */
static double n3_regs_delay(double off_at, double *wanted)
{
    if (n3_regs_plan.fixed >= 0) return *wanted = n3_regs_plan.fixed;
    double ahead = fmod(n3_regs_plan.grid - off_at, N3_REGS_FRAME_US);
    if (ahead < 0) ahead += N3_REGS_FRAME_US;
    if (ahead > N3_REGS_FRAME_US - 150) ahead = 0; /* just passed: near enough */
    *wanted = ahead;
    for (int n = 1; n <= n3_regs_plan.left; ++n)
        if (ahead / n <= N3_REGS_DELAY_MAX) return ahead / n;
    return N3_REGS_DELAY_MAX;
}

/* All but two of the words are written at once, as in a change: the link may lose its clock should DJI's side turn the display off
 * meanwhile. Sleeps through most of the pause. Awake too late, it turns the output on at once. */
static void n3_regs_change_late(int k)
{
    n3_regs_restart_plan *p = &n3_regs_plan;
    p->off_at = now_us();
    double wanted;
    p->delay = (unsigned)n3_regs_delay((double)p->off_at, &wanted);
    if (p->dark_by) __atomic_store_n(p->dark_by, p->off_at + N3_REGS_DARK_US, __ATOMIC_RELEASE);
    __sync_synchronize();
    n3_regs_turn_off(k);
    __sync_synchronize();
    const uint64_t on_at = p->off_at + p->delay;
    uint64_t now;
    while ((now = now_us()) < on_at)
        if (on_at - now > 400u) usleep((useconds_t)(on_at - now - 300u));
    n3_regs_turn_on();
    p->on_at = now;
    p->missing = wanted - (double)(now - p->off_at);
}

/* The word is cleared by reading it. An error that is there again at once, twice, stays: twice, as a new frame with an error of
 * its own may begin between two looks. */
static int n3_regs_link_fails(void)
{
    if (!n3_regs_error()) return 0;
    n3_regs_error_seen = 1;
    for (int i = 0; i < 2; ++i) {
        usleep(300);
        if (!n3_regs_error()) return 0;
    }
    return 1;
}

/* With the output off nothing is written: the driver turns this interrupt on when it starts the display again. */
static void n3_regs_error_irq(int on)
{
    if (n3_regs_dark()) return;
    const uint32_t v = n3_regs_get(n3_regs_dsi, N3_DSI_ERROR_IRQ);
    n3_regs_put(n3_regs_dsi, N3_DSI_ERROR_IRQ, on ? v | N3_DSI_UNDERFLOW : v & ~N3_DSI_UNDERFLOW);
}

/* 1: the link is well, after as many as three resets. 0: the driver has to start the display again. */
static int n3_regs_link_well(void)
{
    const uint64_t begun = now_us();
    for (int resets = 0; n3_regs_link_fails(); ++resets) {
        if (resets == 3 || !n3_regs_in_gap(n3_regs_link_reset, 0)) return 0;
        ++n3_regs_repairs;
        (void)n3_regs_error();
        n3_regs_fault_us = (unsigned)(now_us() - begun);
        usleep(20000);
        (void)n3_regs_error(); /* of the frame the reset cut */
    }
    return 1;
}

/* To be called after n3_regs_link_well(), with at least two frames from call to call. 1: the link had an error at each of the
 * last looks, i.e. in every frame, and was reset. At most three times without a clean look between: more would not help. */
#define N3_REGS_SLIP_LOOKS 4
static int n3_regs_slips, n3_regs_slip_resets;
static int n3_regs_link_slips(int looks)
{
    n3_regs_slips = n3_regs_error_seen ? n3_regs_slips + 1 : 0;
    if (!n3_regs_error_seen) n3_regs_slip_resets = 0;
    n3_regs_error_seen = 0;
    if (n3_regs_slips < looks || n3_regs_slip_resets == 3 || !n3_regs_in_gap(n3_regs_link_reset, 0)) return 0;
    ++n3_regs_slip_resets;
    n3_regs_slips = 0;
    usleep(20000);
    (void)n3_regs_error(); /* of the frame the reset cut */
    return 1;
}

/* The 60 ms after a change. 0: the driver has to start the display again. */
static int n3_regs_settles(int k)
{
    n3_regs_why = "the panel's link fails";
    const uint64_t end = now_us() + 60000u;
    do {
        usleep(1500);
        if (!n3_regs_link_well()) return 0;
    } while (now_us() < end);
    n3_regs_why = "not the timing asked for";
    return n3_regs_now() == k;
}

static int n3_regs_change_to(int k)
{
    (void)n3_regs_error(); /* an old one */
    n3_regs_why = "no gap between pictures"; /* seen when the renderer is killed */
    if (!n3_regs_in_gap(n3_regs_change, k)) return 0;
    n3_regs_touched = 1;
    return n3_regs_settles(k);
}

/* 1: the LCD runs with timing k and the link is well. 0: let the driver do the change, whatever state this left. The
 * link's error interrupt is off afterwards. */
static int n3_regs_set(int k)
{
    n3_regs_why = "unknown timing or output off";
    n3_regs_touched = 0;
    if (k < 0 || n3_regs_now() < 0) return 0;
    cpu_set_t before;
    n3_regs_leave_core0(&before);
    n3_regs_error_irq(0);
    const int done = n3_regs_change_to(k);
    if (CPU_COUNT(&before)) (void)sched_setaffinity(0, sizeof before, &before);
    return done;
}
#endif
