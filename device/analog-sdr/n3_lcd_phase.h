/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Verified N3 LCD timings. A separate watcher owns the adjustment so it can restore on renderer failure. */
#ifndef N3_LCD_PHASE_H
#define N3_LCD_PHASE_H
#include <dirent.h>
#include <math.h>
#include <sched.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include "n3_lcd_regs.h"

#define N3_LCD_SAMPLES 64
#define N3_LCD_STOCK_US 16666.667
#define N3_LCD_NTSC_US 16683.333
#define N3_LCD_TAU 6.283185307179586

typedef struct {
    uint32_t header[6], timing[13], reserved[245];
} n3_lcd_req;
_Static_assert(sizeof(n3_lcd_req) == 0x420, "N3 display timing ioctl size");

/* The driver's change leaves the LCD 22-28 ms without a VSYNC, and the longer that gap the more often the panel goes black. The
 * renderer's own work stretches it, so it pauses until the first VSYNC after the gap, at most 35 ms after the request. */
#define N3_LCD_QUIET_US 36000u
#define N3_LCD_LONG_US 20000u
/* Each recalibration is two timing changes: a camera far off 59.94 Hz must not cause them all the time. Another
 * channel is another camera, whose fields end at any other time: the first one after it does not wait. */
#define N3_LCD_RELOCK_US 120000000u
/* Mean time from a push to the next VSYNC. VIDEO0 takes a push for that refresh until about 1.1 ms
 * before it, and 1 % of the pushes come 1 ms later than the mean. */
#define N3_LCD_PHASE_MIN 2000.0
#define N3_LCD_PHASE_MAX 6000.0
#define N3_LCD_TARGET 3700.0
/* Beam (n3_beam.h) counts from the end of the field instead: complete frames are pushed 3.3 ms after it. The
 * lock aims for these; where the phase can move, beam_pace goes on from there. Below 1 ms the lower rows run out of time
 * in the slowest fields. */
#define N3_LCD_BEAM_MIN 1000.0
#define N3_LCD_BEAM_MAX 7500.0
#define N3_LCD_BEAM_TARGET 2500.0
/* Where the watcher can move the phase in a lock (n3_lcd_step), Ultra begins with the VSYNC 8 ms before the end of the field and the
 * renderer moves it from there (beam_pace). Range then: from where the first strip just reaches its VSYNC to 3 ms after the end.
 * Where only the driver changes the timing, the phase stays as it was locked: 1.5 ms earlier than the target above, and the usual
 * one after N3_LCD_TROUBLES fields without enough time in one lock.
 * For the bench: the us earlier written in this file instead (0: as above). Read before a lock, so it never causes a timing change. */
#define N3_LCD_EARLY_PATH "/data/local/tmp/odji/exp_beam_early"
#define N3_LCD_BEAM_EARLIER 1500.0
#define N3_LCD_BEAM_DEEP 10500.0
#define N3_LCD_BEAM_FIXED_MAX 3000.0  /* above: a phase that is moved */
#define N3_LCD_BEAM_EARLIER_MAX 13000.0
#define N3_LCD_DEEP_MIN (-13500.0)
#define N3_LCD_DEEP_MAX 3000.0
#define N3_LCD_DEEP_FITS (-3000.0)    /* another camera with a VSYNC later than this: a new lock is sooner than the renderer's steps */
#define N3_LCD_TROUBLES 3u
/* What the change to 59.94 Hz takes off the phase: the driver's by its pause, n3_lcd_regs.h by ending the frame early. */
#define N3_LCD_DRIVER_SHIFT 9500.0
#define N3_LCD_REGS_SHIFT 200.0
/* Ultra gives way to Standard on a weak signal (n3_beam.h), too weak to measure a phase for the lock. But the phase of the lock
 * just left is known, and at 60 Hz it falls by 1 ms a second: the lock for complete frames comes when the count says so. A
 * wrong one is corrected once the phase can be measured. */
#define N3_LCD_COUNT_AGE_US 120000000u /* how old the last measured phase may be: the camera drifts 0.4 ms a minute */
#define N3_LCD_COUNT_NEAR 100.0
#define N3_LCD_FITS_US 9000000u /* only samples of the new camera by then */
#define N3_LCD_SETTLE_US 700000u /* n3_lcd_angle looks 600 ms back: only VSYNCs of the new timing */
#define N3_LCD_FINISH_US 40000u  /* longer than Beam needs to finish the field it sent early */
typedef struct {
    uint64_t push[N3_LCD_SAMPLES], vsync[N3_LCD_SAMPLES];
    uint32_t put_index, vs_index;
    uint64_t good, quiet_until, beam_since; /* beam_since: locked at the phase for Beam, 0: not so now */
    int stop, owned; /* owned: the LCD may be off its stock timing */
    int beam;        /* the phase wanted: 1 for Beam */
    uint32_t trouble; /* beam_state.trouble */
    uint32_t lag;    /* from the end of a field to the push of its complete frame, smoothed */
    int move;        /* us by which the renderer wants the VSYNC later (above 0) or earlier; taken by the watcher */
    int retuned;     /* another channel, or a longer time without a picture, since the last lock */
} n3_lcd_shared;

static n3_lcd_shared *n3_lcd;
static pid_t n3_lcd_watcher;

static void n3_lcd_stamp(uint64_t *samples, uint32_t *index, uint64_t stamp)
{
    unsigned slot = __atomic_fetch_add(index, 1, __ATOMIC_RELAXED) % N3_LCD_SAMPLES;
    __atomic_store_n(&samples[slot], stamp, __ATOMIC_RELEASE);
}

/* The HAL's callback thread starts with the core and priority of the renderer (3, FIFO 20) and waits while that
 * draws: with the menu open every VSYNC was stamped 2.7-5.3 ms late. One step above, for Beam: 0.1 ms at most. */
#define N3_LCD_CALLBACK_FIFO 21
static void n3_lcd_callback_priority(int beam)
{
    static int raised, policy;
    static struct sched_param before;
    if (beam == raised) return;
    const struct sched_param above = { .sched_priority = N3_LCD_CALLBACK_FIFO };
    if (beam) {
        policy = sched_getscheduler(0);
        (void)sched_getparam(0, &before);
    }
    if (sched_setscheduler(0, beam ? SCHED_FIFO : policy, beam ? &above : &before))
        fprintf(stderr, "LCDPHASE callback priority unchanged\n");
    raised = beam;
}

static int n3_lcd_vsync(void *dev, void *event, void *user)
{
    (void)dev; (void)event; (void)user;
    static uint64_t last;
    const uint64_t at = now_us();
    if (n3_lcd && at - last > N3_LCD_LONG_US) __atomic_store_n(&n3_lcd->quiet_until, 0, __ATOMIC_RELEASE);
    last = at;
    if (n3_lcd && __atomic_load_n(&n3_lcd->good, __ATOMIC_RELAXED))
        n3_lcd_stamp(n3_lcd->vsync, &n3_lcd->vs_index, at);
    if (n3_lcd) n3_lcd_callback_priority(__atomic_load_n(&n3_lcd->beam, __ATOMIC_RELAXED));
    return 0;
}

/* The display driver does a timing change in two threads of its own (SCHED_RR 1), and the receiver's decoder (FIFO 30
 * and 38) keeps them waiting. So for the time of the change they go above it and the decoder leaves the real-time class. */
#define N3_LCD_DRIVER_FIFO 46 /* the receiver's USB reader has 45 */
static struct { pid_t tid; int policy; struct sched_param param; } n3_lcd_driver[2];
static ssize_t n3_lcd_proc_read(int tid, const char *file, char *out, size_t size)
{
    char path[40];
    snprintf(path, sizeof path, "/proc/%d/%s", tid, file);
    const int f = open(path, O_RDONLY | O_CLOEXEC);
    if (f < 0) return -1;
    const ssize_t n = read(f, out, size - 1);
    close(f);
    out[n > 0 ? n : 0] = 0;
    return n;
}
/* The priority and policy in a /proc stat line. */
static int n3_lcd_sched(const char *stat, int *priority, int *policy)
{
    const char *p = strrchr(stat, ')');
    for (int field = 2; field < 40 && p; ++field) p = strchr(p + 1, ' ');
    return p && sscanf(p, "%d %d", priority, policy) == 2;
}
/* The two threads and what they run at now. From /proc: the firmware denies sched_getscheduler on them. */
static void n3_lcd_find_driver(void)
{
    static const char *const names[2] = {"(vop0_rt_work_th) ", "(vop0_dly_work_t) "};
    DIR *proc = opendir("/proc");
    if (!proc) return;
    for (struct dirent *e; (e = readdir(proc)) && !(n3_lcd_driver[0].tid && n3_lcd_driver[1].tid);) {
        char stat[512];
        const int tid = atoi(e->d_name);
        if (tid <= 0 || n3_lcd_proc_read(tid, "stat", stat, sizeof stat) <= 0) continue;
        for (int i = 0; i < 2; ++i) {
            int priority, policy;
            if (!strstr(stat, names[i]) || !n3_lcd_sched(stat, &priority, &policy)) continue;
            if (policy == SCHED_FIFO && priority == N3_LCD_DRIVER_FIFO) { priority = 1; policy = SCHED_RR; } /* left by a killed watcher */
            n3_lcd_driver[i].param.sched_priority = priority;
            n3_lcd_driver[i].policy = policy;
            n3_lcd_driver[i].tid = tid;
        }
    }
    closedir(proc);
}
/* The receiver's decoder threads. The search takes tens of milliseconds, so it comes before the change, and at every change:
 * the receiver may have started again. The kernel keeps 15 letters of /vendor/odji_s2_sdr_daemon, the goggles' own copy. */
static pid_t n3_lcd_decoder[8];
static int n3_lcd_is_receiver(const char *stat)
{
    return strstr(stat, "(s2_sdr_daemon) ") || strstr(stat, "(odji_s2_sdr_dae) ");
}
static void n3_lcd_find_decoder(void)
{
    char path[32], stat[512];
    unsigned count = 0;
    memset(n3_lcd_decoder, 0, sizeof n3_lcd_decoder);
    DIR *proc = opendir("/proc");
    if (!proc) return;
    for (struct dirent *e; (e = readdir(proc)) && !count;) {
        const int pid = atoi(e->d_name);
        if (pid <= 0 || n3_lcd_proc_read(pid, "stat", stat, sizeof stat) <= 0 || !n3_lcd_is_receiver(stat)) continue;
        snprintf(path, sizeof path, "/proc/%d/task", pid);
        DIR *tasks = opendir(path);
        if (!tasks) continue;
        for (struct dirent *t; (t = readdir(tasks)) && count < sizeof n3_lcd_decoder / sizeof *n3_lcd_decoder;) {
            const int tid = atoi(t->d_name);
            int priority, policy;
            if (tid > 0 && n3_lcd_proc_read(tid, "stat", stat, sizeof stat) > 0 && n3_lcd_sched(stat, &priority, &policy) &&
                policy == SCHED_FIFO && priority < 45)
                n3_lcd_decoder[count++] = tid;
        }
        closedir(tasks);
    }
    closedir(proc);
    if (!count) fprintf(stderr, "LCDPHASE no receiver threads found\n");
}
/* To normal scheduling. They go back by themselves 60-100 ms later: n3_rt_budget_lowered. */
static void n3_lcd_decoder_yield(void)
{
    const struct sched_param normal = { 0 };
    for (unsigned i = 0; i < sizeof n3_lcd_decoder / sizeof *n3_lcd_decoder && n3_lcd_decoder[i]; ++i)
        if (sched_setscheduler(n3_lcd_decoder[i], SCHED_OTHER | SCHED_RESET_ON_FORK, &normal))
            fprintf(stderr, "LCDPHASE decoder priority unchanged\n");
}
static void n3_lcd_driver_priority(int raise)
{
    const struct sched_param above = { .sched_priority = N3_LCD_DRIVER_FIFO };
    for (int i = 0; i < 2; ++i)
        if (n3_lcd_driver[i].tid && sched_setscheduler(n3_lcd_driver[i].tid, raise ? SCHED_FIFO : n3_lcd_driver[i].policy,
                                                      raise ? &above : &n3_lcd_driver[i].param)) {
            fprintf(stderr, "LCDPHASE driver priority unchanged\n");
            if (raise) n3_lcd_driver[i].tid = 0; /* not allowed here: do not try again */
        }
}

static int n3_lcd_driver_has(int fd, const n3_lcd_req *expected)
{
    n3_lcd_req current = {0};
    return ioctl(fd, 0xc4204424UL, &current) == 0 &&
           memcmp(current.timing, expected->timing, sizeof current.timing) == 0;
}

static int n3_lcd_known(const n3_lcd_req *r) { return n3_regs_known(r->timing[4], r->timing[9]); }

/* The driver does not learn of a change made in the controller itself (n3_lcd_regs.h): it goes on answering with its own. */
static int n3_lcd_matches(int fd, const n3_lcd_req *expected)
{
    const int now = n3_regs_now();
    return now >= 0 ? now == n3_lcd_known(expected) : n3_lcd_driver_has(fd, expected);
}

static void n3_lcd_timings(n3_lcd_req *stock, n3_lcd_req *tuned);
static int n3_lcd_by_driver; /* the controller is only read from now on */

static int n3_lcd_apply(int fd, const n3_lcd_req *expected)
{
    n3_lcd_req request = *expected;
    n3_lcd_find_decoder();
    if (__atomic_exchange_n(&n3_lcd->beam_since, 0, __ATOMIC_ACQ_REL)) usleep(N3_LCD_FINISH_US);
    /* Without a pause, while the driver itself still believes in the stock timing: then its own change can always follow. */
    n3_lcd_req stock, tuned;
    n3_lcd_timings(&stock, &tuned);
    if (n3_regs_lcdc && !n3_lcd_by_driver && n3_lcd_driver_has(fd, &stock)) {
        const unsigned before = n3_regs_repairs;
        n3_lcd_driver_priority(1); /* its work for this frame is done before the gap */
        const int done = n3_regs_set(n3_lcd_known(expected));
        n3_lcd_driver_priority(0);
        if (n3_regs_repairs != before) fprintf(stderr, "LCDPHASE panel link repaired after %u us\n", n3_regs_fault_us);
        if (done) return 1;
        /* By the driver, and only by it once a change here went wrong. Its pause moves the phase: correct that soon. */
        fprintf(stderr, "LCDPHASE timing change by the driver%s: %s\n", n3_regs_touched ? " from now on" : "", n3_regs_why);
        n3_lcd_by_driver = n3_regs_touched;
        __atomic_store_n(&n3_lcd->retuned, 1, __ATOMIC_RELEASE);
    }
    n3_lcd_driver_priority(1);
    n3_lcd_decoder_yield();
    __atomic_store_n(&n3_lcd->quiet_until, now_us() + N3_LCD_QUIET_US, __ATOMIC_RELEASE);
    int rc = ioctl(fd, 0xc4204423UL, &request);
    usleep(60000);
    n3_lcd_driver_priority(0);
    if (n3_regs_lcdc) n3_regs_error_irq(0); /* the driver may have turned it on again */
    return rc == 0 && n3_lcd_matches(fd, expected);
}

static int n3_lcd_angle(const uint64_t *samples, uint64_t at, double period, double *angle)
{
    double x = 0, y = 0;
    unsigned count = 0;
    for (unsigned i = 0; i < N3_LCD_SAMPLES; ++i) {
        uint64_t t = __atomic_load_n(&samples[i], __ATOMIC_ACQUIRE);
        if (!t || t > at || at - t > 600000u) continue;
        double a = N3_LCD_TAU * (double)(at - t) / period;
        x += cos(a);
        y -= sin(a);
        count++;
    }
    if (count < 20 || hypot(x, y) < 0.86 * count) return 0;
    *angle = atan2(y, x);
    return 1;
}

/* The last VSYNC up to at, 0 if unknown. From the pace of the last 600 ms: single callbacks are over 1 ms off. */
static uint64_t n3_lcd_last_vsync(uint64_t at)
{
    double a;
    if (!n3_lcd || !n3_lcd_angle(n3_lcd->vsync, at, N3_LCD_NTSC_US, &a)) return 0;
    return at - (uint64_t)fmod(N3_LCD_NTSC_US - a * N3_LCD_NTSC_US / N3_LCD_TAU, N3_LCD_NTSC_US);
}

static int n3_lcd_live(pid_t owner)
{
    return getppid() == owner && !__atomic_load_n(&n3_lcd->stop, __ATOMIC_ACQUIRE);
}

/* What the renderer reports: 0 turned off or gone, 1 no picture for now, 2 stable NTSC.
 * Each timing change can blank the LCD for about 70 ms, and a weak signal comes and goes: the timing
 * stays until the picture is gone for good. After N3_LCD_NEW_US another camera may be back, or the
 * same one restarted: its phase may be corrected without waiting for N3_LCD_RELOCK_US. */
#define N3_LCD_FRESH_US 250000u
#define N3_LCD_NEW_US 3000000u
#define N3_LCD_HOLD_US 45000000u
static int n3_lcd_signal(uint64_t good, uint64_t at, int owned)
{
    if (!good) return 0;
    const uint64_t age = at > good ? at - good : 0;
    if (age < N3_LCD_FRESH_US) return 2;
    return owned && age < N3_LCD_HOLD_US;
}

static void n3_lcd_own(int owned)
{
    __atomic_store_n(&n3_lcd->owned, owned, __ATOMIC_RELEASE);
}

static void n3_lcd_timings(n3_lcd_req *stock, n3_lcd_req *tuned)
{
    *stock = (n3_lcd_req){ .timing = {148500,1920,2110,2112,2200,0,1080,1092,1094,1125,0,0,0} };
    *tuned = *stock;
    for (int i = 2; i <= 4; ++i) tuned->timing[i] -= 55;
    for (int i = 7; i <= 9; ++i) tuned->timing[i] += 30;
}

static double n3_lcd_earlier(void)
{
    const double usual = n3_regs_lcdc && !n3_lcd_by_driver ? N3_LCD_BEAM_DEEP : N3_LCD_BEAM_EARLIER;
    double us = usual;
    FILE *f = fopen(N3_LCD_EARLY_PATH, "r");
    if (!f) return us;
    if (fscanf(f, "%lf", &us) != 1 || !(us >= 0 && us <= N3_LCD_BEAM_EARLIER_MAX)) us = usual;
    fclose(f);
    return us;
}

#define N3_LCD_RESTARTS 3 /* by the driver, in one session, for a link that no reset cures: each can blank the panel */
/* From 60 Hz to 59.94 Hz. */
static int n3_lcd_lock(int fd, const n3_lcd_req *stock, const n3_lcd_req *tuned, int *owned)
{
    if (!n3_lcd_matches(fd, stock)) {
        fprintf(stderr, "LCDPHASE skipped unsupported timing\n");
        return 0;
    }
    __atomic_store_n(&n3_lcd->retuned, 0, __ATOMIC_RELEASE);
    n3_lcd_own(*owned = 1); /* Restore even if the change succeeded but readback failed. */
    return n3_lcd_apply(fd, tuned);
}

/* Moves the VSYNC by us, later above 0, without a pause: some frames with a line more, or with one less. A frame begins when the
 * output is turned on, just after the end of a picture. So each of the two changes also skips the 42 empty lines before the VSYNC.
 * 0: a change went wrong. */
#define N3_LCD_LINE_US 14.444
#define N3_LCD_SKIP_US 610
static int n3_lcd_step(pid_t owner, const n3_lcd_req *tuned, int us)
{
    const int run = us + 2 * N3_LCD_SKIP_US;
    const uint64_t frames = (uint64_t)(abs(run) / N3_LCD_LINE_US + 0.5);
    n3_lcd_find_driver();
    n3_lcd_driver_priority(1);
    int done = n3_regs_set(n3_regs_known(2145, run > 0 ? 1156 : 1154));
    n3_lcd_driver_priority(0);
    const uint64_t end = now_us() + frames * (uint64_t)N3_LCD_NTSC_US;
    while (done && n3_lcd_live(owner) && now_us() + 60000u < end) usleep(20000); /* n3_regs_set looks at the link for 60 ms */
    n3_lcd_driver_priority(1);
    done = n3_regs_set(n3_lcd_known(tuned)) && done;
    n3_lcd_driver_priority(0);
    return done;
}

static void n3_lcd_control(pid_t owner)
{
    signal(SIGTERM, SIG_IGN);
    signal(SIGINT, SIG_IGN);
    signal(SIGHUP, SIG_IGN);
    int fd = open("/dev/dji_display", O_RDWR | O_CLOEXEC);
    if (fd < 0) return;
    n3_lcd_by_driver = 0;
    if (!n3_regs_open()) fprintf(stderr, "LCDPHASE timing changes by the driver, with a pause\n");
    else n3_regs_error_irq(0); /* until the watcher ends: it looks itself */

    n3_lcd_req stock, tuned;
    n3_lcd_timings(&stock, &tuned);
    if (n3_lcd_matches(fd, &tuned) || n3_regs_now() >= N3_REGS_MOVING) /* a session that was killed left it behind */
        fprintf(stderr, "LCDPHASE %s left by an earlier session\n", n3_lcd_apply(fd, &stock) ? "restored 60 Hz" : "restore failed");

    int owned = 0, hits = 0, beam = 0, lost = 0, restarts = 0;
    int careful = 0;        /* the earlier phase left too little time once */
    double earlier = 0;     /* of this lock */
    double known = 0;       /* end of a field to the VSYNC, as last measured in a lock for Beam, */
    uint64_t known_at = 0, left_at = 0; /* when that was, 0: not known; and when that lock was left for complete frames */
    uint64_t moved_at = 0; /* since when `retuned` is set */
    uint32_t trouble = 0;   /* the count when it began */
    uint64_t next = now_us(), stable_since = 0, drift_since = 0, locked_at = 0;
    while (n3_lcd_live(owner)) {
        uint64_t at = now_us(), good = __atomic_load_n(&n3_lcd->good, __ATOMIC_ACQUIRE);
        const int wanted = __atomic_load_n(&n3_lcd->beam, __ATOMIC_ACQUIRE);
        if (n3_regs_lcdc && !n3_regs_link_well()) {
            fprintf(stderr, "LCDPHASE the panel's link failed: 60 Hz by the driver\n");
            n3_lcd_by_driver = 1;
            left_at = 0; /* the restart moves the phase */
            if (!n3_lcd_apply(fd, &stock)) break;
            n3_lcd_own(owned = hits = 0);
            next = at + 1000000u;
            if (++restarts == N3_LCD_RESTARTS) {
                fprintf(stderr, "LCDPHASE gave up on the panel's link: 60 Hz until Analog starts again\n");
                break;
            }
        }
        if (n3_regs_lcdc && n3_regs_link_slips(N3_REGS_SLIP_LOOKS)) fprintf(stderr, "LCDPHASE panel link reset: an error in every frame\n");
        /* The driver may start the display again by itself: at 60 Hz, all it knows of. */
        lost = owned && n3_regs_lcdc && n3_regs_now() == 0 ? lost + 1 : 0;
        if (lost == 2) {
            fprintf(stderr, "LCDPHASE the driver went back to 60 Hz\n");
            __atomic_store_n(&n3_lcd->beam_since, 0, __ATOMIC_RELEASE);
            n3_lcd_own(owned = hits = lost = 0);
            drift_since = 0;
            next = at + 1000000u;
        }
        if (beam != wanted) {
            if (owned) {
                if (!n3_lcd_apply(fd, &stock)) break;
                fprintf(stderr, "LCDPHASE restored 60 Hz (another phase wanted)\n");
                n3_lcd_own(owned = 0);
                left_at = beam && known_at && at - known_at < N3_LCD_COUNT_AGE_US && n3_regs_lcdc && !n3_lcd_by_driver ? now_us() : 0; /* the driver's pause moves the phase */
            } else {
                left_at = 0;
            }
            known_at = 0;
            beam = wanted;
            hits = 0;
            drift_since = 0;
            next = at + 1000000u;
        }
        const int signal_state = n3_lcd_signal(good, at, owned);
        const int move = __atomic_exchange_n(&n3_lcd->move, 0, __ATOMIC_ACQ_REL);
        if (move && owned && beam && signal_state == 2 && n3_regs_lcdc && !n3_lcd_by_driver) {
            const int done = n3_lcd_step(owner, &tuned, move);
            fprintf(stderr, "LCDPHASE moved by %d us%s\n", move, done ? "" : ": failed");
            if (!done) {
                if (!n3_lcd_apply(fd, &stock)) break;
                n3_lcd_own(owned = hits = 0);
            }
            next = now_us() + 1000000u;
            drift_since = 0;
            continue;
        }
        if (!__atomic_load_n(&n3_lcd->retuned, __ATOMIC_ACQUIRE)) moved_at = 0;
        else if (!moved_at) moved_at = at;
        if (signal_state < 2) {
            stable_since = drift_since = 0;
            hits = 0;
            if (at > good + N3_LCD_NEW_US) left_at = 0; /* the camera may have restarted, at another phase */
            if (owned && at > good + N3_LCD_NEW_US) __atomic_store_n(&n3_lcd->retuned, 1, __ATOMIC_RELEASE);
            if (owned && !signal_state) {
                if (!n3_lcd_apply(fd, &stock)) break;
                fprintf(stderr, "LCDPHASE restored 60 Hz (inactive)\n");
                n3_lcd_own(owned = 0);
            }
        } else {
            if (!stable_since) stable_since = at;
            double p, v;
            if (at >= next && at - stable_since >= 3000000u &&
                n3_lcd_angle(n3_lcd->push, at, N3_LCD_NTSC_US, &p) &&
                n3_lcd_angle(n3_lcd->vsync, at, owned ? N3_LCD_NTSC_US : N3_LCD_STOCK_US, &v)) {
                const double period = owned ? N3_LCD_NTSC_US : N3_LCD_STOCK_US;
                double phase = fmod(period + (v - p) * period / N3_LCD_TAU, period);
                const int deep = beam && earlier > N3_LCD_BEAM_FIXED_MAX;
                if (owned) {
                    if (beam && phase > (deep ? N3_LCD_DEEP_MAX + 100.0 : period - 4000.0)) phase -= period; /* the VSYNC comes before the end of the field */
                    if (beam) { known = phase; known_at = at; }
                    if (phase < (deep ? N3_LCD_DEEP_MIN : beam ? N3_LCD_BEAM_MIN - earlier : N3_LCD_PHASE_MIN) ||
                        phase > (deep ? moved_at ? N3_LCD_DEEP_FITS : N3_LCD_DEEP_MAX : beam ? N3_LCD_BEAM_MAX : N3_LCD_PHASE_MAX)) {
                        if (!drift_since) drift_since = at;
                    } else {
                        drift_since = 0;
                        /* The other camera fits this lock too: its phase counts from now on. */
                        if (moved_at && at - moved_at >= N3_LCD_FITS_US && at - stable_since >= N3_LCD_FITS_US)
                            __atomic_store_n(&n3_lcd->retuned, 0, __ATOMIC_RELEASE);
                    }
                    if (drift_since && at - drift_since >= 6000000u &&
                        (at - locked_at >= N3_LCD_RELOCK_US || __atomic_load_n(&n3_lcd->retuned, __ATOMIC_ACQUIRE))) {
                        if (!n3_lcd_apply(fd, &stock)) break;
                        fprintf(stderr, "LCDPHASE restored 60 Hz (recalibrating, phase %.0f us)\n", phase);
                        n3_lcd_own(owned = hits = 0);
                        drift_since = 0;
                        next = at + 1000000u;
                    }
                } else {
                    if (earlier > 0 && earlier <= N3_LCD_BEAM_FIXED_MAX && __atomic_load_n(&n3_lcd->trouble, __ATOMIC_ACQUIRE) - trouble >= N3_LCD_TROUBLES) careful = 1;
                    earlier = beam && !careful ? n3_lcd_earlier() : 0;
                    trouble = __atomic_load_n(&n3_lcd->trouble, __ATOMIC_ACQUIRE);
                    double off = phase - (beam ? N3_LCD_BEAM_TARGET - earlier : N3_LCD_TARGET) - (n3_regs_lcdc && !n3_lcd_by_driver ? N3_LCD_REGS_SHIFT : N3_LCD_DRIVER_SHIFT);
                    if (off > period / 2) off -= period;
                    hits = fabs(off) < 400.0 ? hits + 1 : 0;
                    if (hits >= 2 && n3_lcd_live(owner) &&
                        __atomic_load_n(&n3_lcd->good, __ATOMIC_ACQUIRE)) {
                        const int done = n3_lcd_lock(fd, &stock, &tuned, &owned);
                        if (!done) break;
                        locked_at = at;
                        known_at = left_at = 0;
                        fprintf(stderr, "LCDPHASE locked 59.94006 Hz%s (prior phase %.0f us)\n", beam ? " for Beam" : "", phase);
                        if (earlier > 0) fprintf(stderr, "LCDPHASE that is %.0f us earlier than usual\n", earlier);
                        if (beam) __atomic_store_n(&n3_lcd->beam_since, now_us(), __ATOMIC_RELEASE);
                        next = at + 1000000u;
                    }
                }
            }
        }
        if (left_at && !owned) {
            const double lag = __atomic_load_n(&n3_lcd->lag, __ATOMIC_ACQUIRE);
            const double phase = fmod(known - lag - N3_LCD_SKIP_US - (double)(at - left_at) * (N3_LCD_NTSC_US - N3_LCD_STOCK_US) / N3_LCD_NTSC_US + 4 * N3_LCD_NTSC_US, N3_LCD_NTSC_US);
            if (at > left_at + 20000000u || __atomic_load_n(&n3_lcd->retuned, __ATOMIC_ACQUIRE)) {
                left_at = 0; /* another camera, or its moment has passed */
            } else if (at >= next && fabs(phase - N3_LCD_TARGET - N3_LCD_REGS_SHIFT) < N3_LCD_COUNT_NEAR && good && at < good + 1000000u) { /* a picture a second ago: not a camera that restarts */
                if (!n3_lcd_lock(fd, &stock, &tuned, &owned)) break;
                fprintf(stderr, "LCDPHASE locked 59.94006 Hz (counted phase %.0f us)\n", phase);
                locked_at = at;
                left_at = 0;
                next = at + 1000000u;
                __atomic_store_n(&n3_lcd->retuned, 1, __ATOMIC_RELEASE); /* if it was wrong, do not wait two minutes */
            }
        }
        usleep(45000);
    }

    if (owned) {
        int restored = n3_lcd_apply(fd, &stock) || n3_lcd_apply(fd, &stock);
        if (restored) n3_lcd_own(0);
        fprintf(stderr, "LCDPHASE %s on exit\n", restored ? "restored 60 Hz" : "restore failed");
    }
    if (n3_regs_lcdc) { /* nobody looks at the link from now on */
        for (int i = 0; i < 3; ++i) {
            usleep(17000);
            (void)n3_regs_link_well();
            if (n3_regs_link_slips(2)) fprintf(stderr, "LCDPHASE panel link reset: an error in every frame\n");
        }
        n3_regs_error_irq(1);
    }
    close(fd);
}

static void n3_lcd_start(void)
{
    n3_lcd = mmap(NULL, sizeof *n3_lcd, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (n3_lcd == MAP_FAILED) { n3_lcd = NULL; return; }
    n3_lcd_find_driver(); /* before the fork: n3_lcd_stop may need it too */
    if (!n3_lcd_driver[0].tid || !n3_lcd_driver[1].tid) fprintf(stderr, "LCDPHASE driver threads not found\n");
    pid_t owner = getpid();
    n3_lcd_watcher = fork();
    if (n3_lcd_watcher == 0) {
        prctl(PR_SET_NAME, "n3_lcd_watch", 0, 0, 0); /* pkill -x of the renderer must not take it along */
        n3_lcd_control(owner);
        _exit(0);
    }
    if (n3_lcd_watcher < 0) { munmap(n3_lcd, sizeof *n3_lcd); n3_lcd = NULL; }
}

/* 1 with every stable NTSC field; 0 only to give the stock timing back at once. */
static void n3_lcd_enable(int good)
{
    if (n3_lcd) __atomic_store_n(&n3_lcd->good, good ? now_us() : 0, __ATOMIC_RELEASE);
}

/* The receiver went to another channel. */
static void n3_lcd_retuned(void)
{
    if (n3_lcd) __atomic_store_n(&n3_lcd->retuned, 1, __ATOMIC_RELEASE);
}

/* Ultra: the VSYNC later (above 0) or earlier by us. */
static void n3_lcd_move(int us)
{
    if (n3_lcd && us) __atomic_store_n(&n3_lcd->move, us, __ATOMIC_RELEASE);
}

static void n3_lcd_trouble(uint32_t count)
{
    if (n3_lcd) __atomic_store_n(&n3_lcd->trouble, count, __ATOMIC_RELEASE);
}

/* 1 while a timing change is under way: the renderer leaves the display alone. */
static int n3_lcd_quiet(void)
{
    return n3_lcd && now_us() < __atomic_load_n(&n3_lcd->quiet_until, __ATOMIC_ACQUIRE);
}

/* The phase for Beam or for complete frames. Another one costs two timing changes, so with the LCD already
 * adjusted it waits until the menu is closed: the setting may still be on its way to the next value. */
static void n3_lcd_want_beam(int beam, int menu_open)
{
    if (n3_lcd && !(menu_open && __atomic_load_n(&n3_lcd->owned, __ATOMIC_ACQUIRE)))
        __atomic_store_n(&n3_lcd->beam, beam, __ATOMIC_RELEASE);
}

/* 1 while the LCD runs at the phase for Beam and its VSYNCs are known. */
static int n3_lcd_beam_ready(uint64_t at)
{
    const uint64_t since = n3_lcd ? __atomic_load_n(&n3_lcd->beam_since, __ATOMIC_ACQUIRE) : 0;
    return since && at > since && at - since > N3_LCD_SETTLE_US;
}

/* A field on its way to the LCD: when it was pushed and when it ended. */
static void n3_lcd_submitted(uint64_t pushed, uint64_t ended)
{
    if (n3_lcd && pushed > ended && pushed - ended < 10000) {
        const int was = (int)__atomic_load_n(&n3_lcd->lag, __ATOMIC_RELAXED), is = (int)(pushed - ended);
        __atomic_store_n(&n3_lcd->lag, (uint32_t)(was ? was + (is - was) / 8 : is), __ATOMIC_RELEASE); /* one late push must not decide */
    }
    if (n3_lcd && __atomic_load_n(&n3_lcd->good, __ATOMIC_RELAXED))
        n3_lcd_stamp(n3_lcd->push, &n3_lcd->put_index, __atomic_load_n(&n3_lcd->beam, __ATOMIC_ACQUIRE) ? ended : pushed);
}

static void n3_lcd_stop(void)
{
    if (!n3_lcd || n3_lcd_watcher <= 0) return;
    __atomic_store_n(&n3_lcd->stop, 1, __ATOMIC_RELEASE);
    for (unsigned i = 0; i < 30; ++i) {
        if (waitpid(n3_lcd_watcher, NULL, WNOHANG) != 0) {
            if (!__atomic_load_n(&n3_lcd->owned, __ATOMIC_ACQUIRE)) return;
            /* It was killed or gave up with the LCD off its stock timing. */
            n3_lcd_req stock, tuned;
            n3_lcd_timings(&stock, &tuned);
            const int fd = open("/dev/dji_display", O_RDWR | O_CLOEXEC);
            (void)n3_regs_open();
            const int restored = fd >= 0 && (n3_lcd_apply(fd, &stock) || n3_lcd_apply(fd, &stock));
            if (n3_regs_lcdc) n3_regs_error_irq(1);
            if (fd >= 0) close(fd);
            fprintf(stderr, "LCDPHASE %s without its watcher\n", restored ? "restored 60 Hz" : "restore failed");
            return;
        }
        usleep(10000);
    }
}
#endif
