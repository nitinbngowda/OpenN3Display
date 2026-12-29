/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Verified N3 LCD timings. A separate watcher owns the adjustment so it can restore on renderer failure. */
#ifndef N3_LCD_PHASE_H
#define N3_LCD_PHASE_H
#include <dirent.h>
#include <errno.h>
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
/* A correction is two timing changes. It may follow a lock this soon: when the phase left its range without a known reason, when
 * the measured drift explains it, and with another camera. No lock begins after so many changes in one session. */
#define N3_LCD_RELOCK_US 120000000u
#define N3_LCD_RELOCK_DRIFT_US 60000000u
#define N3_LCD_RELOCK_MOVED_US 10000000u
#define N3_LCD_CHANGES 40u
/* Mean time from a push to the next VSYNC. VIDEO0 takes a push for that refresh until 1.25 ms before it. With the full picture
 * 5 % of the pushes come 0.9-1.0 ms after the median or later, and some of them miss. LIVE, missed in reports of 2 s in step: 26 in
 * 302 from 3.5 ms on, 13 in 76 from 3.0 to 3.5, 17 in 26 below, all 17 in one run. One reading back in the range starts
 * the count of N3_LCD_OUT_US anew, so a correction comes when the mean is some 0.2 ms below this limit: with 2700 at 2540 (LIVE), with
 * 2900 at about 2750 (MODEL). Not higher: a lock may begin 0.4 ms below N3_LCD_TARGET, and would be corrected for nothing. */
#define N3_LCD_PHASE_MIN 2900.0
#define N3_LCD_TARGET 3300.0       /* for a camera without drift */
#define N3_LCD_TARGET_FIRST 4500.0 /* and while the drift is not known */
/* The LCD's clock and the camera's differ by some ppm, that is us a second. A lock starts so far from the end the phase drifts to
 * that it lasts five minutes, up to 5.1 ms. A camera faster than N3_LCD_FAST would use that up in under three: it stays at 60 Hz. */
#define N3_LCD_LIFE_S 300.0
#define N3_LCD_MOVE_MAX 5100.0
#define N3_LCD_MOVE_FIRST 3000.0
#define N3_LCD_SPARE 1000.0
#define N3_LCD_FAST 33.0
/* Beam (n3_beam.h) counts from the end of the field instead: complete frames are pushed 3.3 ms after it, and Beam
 * sends the upper rows 3.1 ms before it. Below 1 ms the lower rows run out of time in the slowest fields. */
#define N3_LCD_BEAM_MIN 1000.0
#define N3_LCD_BEAM_MAX 7500.0
#define N3_LCD_BEAM_TARGET 2500.0
/* Target and range this much earlier: 1 ms, or for the bench the us written in this file (0: as above). A push needs 1.25 ms
 * before the VSYNC, so the VSYNC may come with the end of the field but not much before it. Read before a lock, so it never
 * causes a timing change. After N3_LCD_TROUBLES fields without enough time in one lock, later locks use the usual phase. */
#define N3_LCD_EARLY_PATH "/data/local/tmp/odji/exp_beam_early"
#define N3_LCD_BEAM_EARLIER 1000.0
#define N3_LCD_BEAM_EARLIER_MAX 3000.0
#define N3_LCD_TROUBLES 3u
/* Early rows (n3_lcd_want_early) count from the end of the field too, and the VSYNC may come long before it: the renderer names the
 * mean time and the range. In shared memory the wanted phase is one word: 0 complete frames, 1 Beam, else this number plus the us. */
#define N3_LCD_EARLY 100000
#define N3_LCD_EARLY_LEAST (-8000)
#define N3_LCD_EARLY_MOST 3000
#define N3_LCD_EARLY_AWAY 1000 /* the range without a word from the renderer: so far from the wanted time */
#define N3_LCD_EARLY_EDGE 200.0 /* no lock begins closer to an end of the range */
#define N3_LCD_LIFE_LEAST_S 120.0 /* a camera that crosses the range in less gets complete frames: over 15 ppm for 2 ms */
/* Rows ahead of the scan (n3_scan.h), the normal way: the phase counts from the end of the field, as for early rows, and the renderer
 * says from its own fields which one is the least that has every row in time (n3_lcd_rows_least). A lock aims for the middle of a
 * range above it. No lock before that is known, and no way back to complete frames: a camera that drifts too fast gets 60 Hz. */
#define N3_LCD_ROWS 2
#define N3_LCD_ROWS_NEAR 800.0 /* a later field uses the reserve: SCAN_GUESS_US */
#define N3_LCD_ROWS_FAR 3600.0
/* n3_lcd_step moves the phase without leaving 59.94 Hz: some frames with a line more, or with one less. A frame begins when the output
 * is turned on, just after the end of a picture, so each of the two changes also skips the 42 empty lines before the VSYNC. */
#define N3_LCD_LINE_US 14.444
#define N3_LCD_SKIP_US 610
/* What the change to 59.94 Hz takes off the phase: the driver's by its pause, n3_lcd_regs.h by ending the frame early. */
#define N3_LCD_DRIVER_SHIFT 9500.0
#define N3_LCD_REGS_SHIFT 200.0
/* A weak signal can be too short of steady pictures to measure a phase for the next lock: after a correction, or when Ultra gives
 * way to complete frames (n3_beam.h). But the phase of the lock just left is known, and at 60 Hz it falls by 1 ms a second: the
 * lock comes when the count says so. A wrong one is corrected once the phase can be measured.
 * The first lock is counted too, from the last look at 60 Hz: its moment is half a second long and comes once in 17 s. LIVE one lock
 * took 32 s, with some 20 pictures missing about when the first moment came (it matches in time, not proven). */
#define N3_LCD_COUNT_AGE_US 120000000u /* how old the last measured phase may be: the camera drifts 0.4 ms a minute */
#define N3_LCD_COUNT_NEAR 100.0
#define N3_LCD_COUNT_RIGHT 500.0 /* the first phase measured in a counted lock is so near to the count: it was right */
#define N3_LCD_NOT_COUNTED 1e9
#define N3_LCD_STABLE_US 600000u /* n3_lcd_angle has some 30 fields of a steady picture then */
#define N3_LCD_FITS_US 9000000u /* only samples of the new camera by then */
#define N3_LCD_SETTLE_US 700000u /* n3_lcd_angle looks 600 ms back: only VSYNCs of the new timing */
#define N3_LCD_FINISH_US 40000u  /* longer than Beam needs to finish the field it sent early */
/* The bench file fast_lock, read at start: the phase is set by a delayed restart of the controller's output (n3_lcd_regs.h) instead
 * of waiting at 60 Hz for up to 17 s. Only while no picture is lost by it: before the first one of a session, which the renderer
 * holds back for it (n3_lcd_hold), and in a loss of picture. Everything else goes the slow way. Not once on goggles so far; the film
 * (n3_lcd_film.c) comes first. */
#define N3_LCD_FAST_PATH "/data/local/tmp/odji/fast_lock"
#define N3_LCD_DELAY_PATH "/data/local/tmp/odji/lcd_delay" /* there while a restart is under way: found at a start, it was not finished */
#define N3_LCD_HOLD_US_MAX 900000u /* then the first picture is shown in any case, or right after restarts that have begun */
#define N3_LCD_SILENT_US 60000u    /* no VSYNC for so long: the LCD is dark */
enum { N3_LCD_HOLD_NOT_YET, N3_LCD_HOLDS, N3_LCD_HOLD_RESTARTS, N3_LCD_HOLD_OVER };
/* Why the LCD is in step, or is not. */
typedef enum { N3_LCD_LOCKED, N3_LCD_GONE, N3_LCD_NOT_ALLOWED, N3_LCD_NO_PICTURE, N3_LCD_WAITS, N3_LCD_MENU, N3_LCD_OTHER_STANDARD,
               N3_LCD_DRIFTS, N3_LCD_MISSED, N3_LCD_OVERLOAD, N3_LCD_LIMIT, N3_LCD_DARK, N3_LCD_LINK, N3_LCD_CRASHED, N3_LCD_STEP_OFF,
               N3_LCD_NO_MARK } n3_lcd_why_t;
static const char *const n3_lcd_why_word[] = {
    [N3_LCD_LOCKED] = "locked", [N3_LCD_GONE] = "gave_up", [N3_LCD_NOT_ALLOWED] = "no_lcd_step", [N3_LCD_NO_PICTURE] = "no_picture",
    [N3_LCD_WAITS] = "waits", [N3_LCD_MENU] = "menu", [N3_LCD_OTHER_STANDARD] = "not_ntsc", [N3_LCD_DRIFTS] = "camera_drifts",
    [N3_LCD_MISSED] = "missed", [N3_LCD_OVERLOAD] = "overload", [N3_LCD_LIMIT] = "change_limit", [N3_LCD_DARK] = "output_off",
    [N3_LCD_LINK] = "panel_link", [N3_LCD_CRASHED] = "crash_mark", [N3_LCD_STEP_OFF] = "lcd_step_off", [N3_LCD_NO_MARK] = "no_mark",
};

typedef struct {
    uint64_t push[N3_LCD_SAMPLES], field[N3_LCD_SAMPLES], vsync[N3_LCD_SAMPLES]; /* field: when it ended */
    uint32_t put_index, field_index, vs_index;
    uint64_t good, quiet_until, beam_since; /* beam_since: locked at the phase for Beam, 0: not so now */
    uint64_t other_since, other_at; /* the first and last field of a steady picture that is not NTSC; other_at 0: none */
    int stop, owned; /* owned: the LCD may be off its stock timing */
    int ours;        /* the timing of 59.94 Hz made here runs, also while its phase is moved: n3_scan.h needs its lines */
    int masked;      /* the link's error interrupt is off until the watcher ends: n3_lcd_mask */
    int beam;        /* the phase wanted: 1 for Beam, more: N3_LCD_EARLY */
    int early_least, early_most; /* n3_lcd_early_range; both 0: not given */
    int rows_least, rows_known;  /* n3_lcd_rows_least */
    int menu;        /* open: no phase is judged */
    uint32_t trouble; /* beam_state.trouble */
    uint32_t lag;    /* from the end of a field to the push of its complete frame, smoothed */
    int retuned;     /* since the last lock 1: a longer time without a picture, or a jump of the phase; 2: another channel */
    int held;        /* an n3_lcd_why_t: 60 Hz until the next channel change */
    int gone;        /* the same until the session ends; 1: the watcher has ended, or there are no VSYNCs */
    int why, phase_us, drift_ppm, drift_known; /* for n3_lcd_say */
    unsigned changes;
    uint64_t since;  /* of why */
    int fast;        /* fast_lock is there */
    int hold;        /* the first picture: N3_LCD_HOLD_... */
    uint64_t hold_since;
    int restart;     /* 1 during delayed restarts, from before the first until the link was looked at after the last */
    uint64_t dark_by; /* the watcher has turned the output off, and without a VSYNC until then the LCD is dark. 0: it is on, or DJI's
                       * side has turned it off */
} n3_lcd_shared;

static n3_lcd_shared *n3_lcd;
static pid_t n3_lcd_watcher;

static void n3_lcd_stamp(uint64_t *samples, uint32_t *index, uint64_t stamp)
{
    unsigned slot = __atomic_fetch_add(index, 1, __ATOMIC_RELAXED) % N3_LCD_SAMPLES;
    __atomic_store_n(&samples[slot], stamp, __ATOMIC_RELEASE);
}

/* The HAL's callback thread starts with the core and priority of the renderer (3, FIFO 20) and waits while that
 * draws: with the menu open every VSYNC was stamped 2.7-5.3 ms late. Above it: 0.1 ms at most. 21 is the thread
 * of n3_scan_out.h, which draws most of the time. */
#define N3_LCD_CALLBACK_FIFO 22
static void n3_lcd_callback_priority(void)
{
    static int raised;
    const struct sched_param above = { .sched_priority = N3_LCD_CALLBACK_FIFO };
    if (raised) return;
    raised = 1;
    if (sched_setscheduler(0, SCHED_FIFO, &above)) fprintf(stderr, "LCDPHASE callback priority unchanged\n");
}

static uint64_t n3_lcd_seen; /* the last VSYNC, in the renderer */
static int n3_lcd_vsync(void *dev, void *event, void *user)
{
    (void)dev; (void)event; (void)user;
    const uint64_t at = now_us(), last = n3_lcd_seen;
    n3_lcd_callback_priority(); /* also without a watcher: missed= counts with these stamps */
    if (n3_lcd && at - last > N3_LCD_LONG_US) __atomic_store_n(&n3_lcd->quiet_until, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&n3_lcd_seen, at, __ATOMIC_RELEASE);
    if (n3_lcd && __atomic_load_n(&n3_lcd->good, __ATOMIC_RELAXED))
        n3_lcd_stamp(n3_lcd->vsync, &n3_lcd->vs_index, at);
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

/* A change can hang the goggles. So a file says that one is being made, and goes after a minute without a fault or at a clean
 * stop: found at a start, that session stays at 60 Hz. Found again at the very next start, or after a link that no restart of the
 * display cured, N3_LCD_OFF_PATH holds until the next install (n3_analog_launcher.sh). */
#define N3_LCD_MARK_PATH "/data/local/tmp/odji/lcd_step_mark"
#define N3_LCD_OFF_PATH "/data/local/tmp/odji/lcd_step_off"
#define N3_LCD_MARK_US 60000000u
static uint64_t n3_lcd_marked; /* when the last change was announced, 0: there is no mark */

static int n3_lcd_note(const char *path, const char *text, int sync)
{
    const int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return 0;
    const int done = write(fd, text, strlen(text)) == (ssize_t)strlen(text) && (!sync || fsync(fd) == 0);
    close(fd);
    return done;
}

static void n3_lcd_unmark(void)
{
    if (unlink(N3_LCD_MARK_PATH) && errno != ENOENT) fprintf(stderr, "LCDPHASE the mark stays: %s\n", strerror(errno));
    n3_lcd_marked = 0;
}

/* A minute after the last change. */
static void n3_lcd_unmark_old(void)
{
    if (n3_lcd_marked && now_us() - n3_lcd_marked >= N3_LCD_MARK_US) n3_lcd_unmark();
}

/* Before each change. 0: it cannot be written, so 59.94 Hz must not be tried. sync 0: at the end of a session, which must not
 * wait for the disk. A stop during an earlier sync still does, and the launcher waits 5 s for the watcher: then DJI's UI starts. */
static int n3_lcd_mark(int sync)
{
    if (!n3_lcd_marked && !n3_lcd_note(N3_LCD_MARK_PATH, "change\n", sync)) {
        n3_lcd_unmark(); /* an empty file would count as one */
        return 0;
    }
    n3_lcd_marked = now_us();
    return 1;
}

/* What an earlier session left: N3_LCD_CRASHED or N3_LCD_STEP_OFF for this whole session, 0: nothing. */
static int n3_lcd_look_back(void)
{
    char was[8] = "";
    const int fd = open(N3_LCD_MARK_PATH, O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        if (read(fd, was, sizeof was - 1) < 0) *was = 0;
        close(fd);
    }
    int off = access(N3_LCD_OFF_PATH, F_OK) == 0;
    if (!off && fd >= 0 && !strncmp(was, "found", 5)) off = n3_lcd_note(N3_LCD_OFF_PATH, "two starts in a row found lcd_step_mark\n", 1);
    if (off) {
        fprintf(stderr, "LCDPHASE 60 Hz until the next install: lcd_step_off\n");
        if (fd >= 0) n3_lcd_unmark();
        return N3_LCD_STEP_OFF;
    }
    if (fd < 0) return 0;
    fprintf(stderr, "LCDPHASE 60 Hz for this session: the last one ended soon after a timing change\n");
    (void)n3_lcd_note(N3_LCD_MARK_PATH, "found\n", 1);
    n3_lcd_marked = now_us();
    return N3_LCD_CRASHED;
}

/* The phase must be measured again. Never less than another channel (2), which the renderer may report meanwhile. */
static void n3_lcd_moved(void)
{
    int none = 0;
    (void)__atomic_compare_exchange_n(&n3_lcd->retuned, &none, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

static void n3_lcd_timings(n3_lcd_req *stock, n3_lcd_req *tuned);
static int n3_lcd_by_driver; /* the controller is only read from now on */

static int n3_lcd_change(int fd, const n3_lcd_req *expected)
{
    n3_lcd_req request = *expected;
    n3_lcd_find_decoder();
    (void)n3_lcd_mark(1); /* back to 60 Hz also without one */
    if (__atomic_exchange_n(&n3_lcd->beam_since, 0, __ATOMIC_ACQ_REL)) usleep(N3_LCD_FINISH_US);
    /* Without a pause, while the driver itself still believes in the stock timing: then its own change can always follow. */
    n3_lcd_req stock, tuned;
    n3_lcd_timings(&stock, &tuned);
    if (n3_regs_lcdc && !n3_lcd_by_driver && n3_lcd_driver_has(fd, &stock)) {
        const unsigned before = n3_regs_repairs;
        n3_lcd_driver_priority(1); /* its work for this frame is done before the gap */
        const int done = n3_regs_set(n3_lcd_known(expected));
        n3_lcd_driver_priority(0);
        if (n3_regs_touched) __atomic_fetch_add(&n3_lcd->changes, 1, __ATOMIC_RELAXED);
        if (n3_regs_repairs != before) fprintf(stderr, "LCDPHASE panel link repaired after %u us\n", n3_regs_fault_us);
        if (done) return 1;
        /* By the driver, and only by it once a change here went wrong. Its pause moves the phase: correct that soon. */
        fprintf(stderr, "LCDPHASE timing change by the driver%s: %s\n", n3_regs_touched ? " from now on" : "", n3_regs_why);
        n3_lcd_by_driver = n3_regs_touched;
        n3_lcd_moved();
    }
    n3_lcd_driver_priority(1);
    n3_lcd_decoder_yield();
    __atomic_store_n(&n3_lcd->quiet_until, now_us() + N3_LCD_QUIET_US, __ATOMIC_RELEASE);
    int rc = ioctl(fd, 0xc4204423UL, &request);
    __atomic_fetch_add(&n3_lcd->changes, 1, __ATOMIC_RELAXED);
    usleep(60000);
    n3_lcd_driver_priority(0);
    if (n3_regs_lcdc) n3_regs_error_irq(0); /* the driver may have turned it on again */
    return rc == 0 && n3_lcd_matches(fd, expected);
}
static int n3_lcd_apply(int fd, const n3_lcd_req *expected)
{
    __atomic_store_n(&n3_lcd->ours, 0, __ATOMIC_RELEASE);
    const int done = n3_lcd_change(fd, expected);
    if (done && expected->timing[4] == 2145) __atomic_store_n(&n3_lcd->ours, 1, __ATOMIC_RELEASE);
    return done;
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

/* The last of these up to at, 0 if unknown. From the pace of the last 600 ms: single callbacks are over 1 ms off. */
static uint64_t n3_lcd_last(const uint64_t *samples, uint64_t at)
{
    double a;
    if (!n3_lcd_angle(samples, at, N3_LCD_NTSC_US, &a)) return 0;
    return at - (uint64_t)fmod(N3_LCD_NTSC_US - a * N3_LCD_NTSC_US / N3_LCD_TAU, N3_LCD_NTSC_US);
}

/* The last VSYNC up to at, whichever field it belongs to: also right when it comes before the end of its field. */
static uint64_t n3_lcd_last_vsync(uint64_t at) { return n3_lcd ? n3_lcd_last(n3_lcd->vsync, at) : 0; }

/* Mean time from these stamps, one a camera field, to the next VSYNC; below 0: not known. */
static double n3_lcd_phase(const uint64_t *stamps, uint64_t at, int owned)
{
    const double period = owned ? N3_LCD_NTSC_US : N3_LCD_STOCK_US;
    double p, v;
    if (!n3_lcd_angle(stamps, at, N3_LCD_NTSC_US, &p) || !n3_lcd_angle(n3_lcd->vsync, at, period, &v)) return -1;
    return fmod(period + (v - p) * period / N3_LCD_TAU, period);
}

/* The camera's drift against the locked LCD, from the ends of its fields: they do not wait for a busy core as a push does. */
#define N3_LCD_DRIFT_S 20.0   /* +-4 ppm then */
#define N3_LCD_DRIFT_GOOD_S 60.0
#define N3_LCD_JUMP 1000.0    /* in a second: another phase, or a camera with another number of lines */
/* Such a camera may be there for a moment only, at a switch between two of them. So its hold ends so
 * long after its lock, but only so many times until the next channel change. */
#define N3_LCD_ODD_US 60000000u
#define N3_LCD_ODD_TRIES 2
typedef struct {
    double ppm;               /* below 0: the VSYNC comes nearer to the push */
    int known;
    double last, moved, seconds; /* of this lock: the last phase, its way since from_at, and how long that is */
    int steps;                /* as large as a jump, in a row; below 0: the VSYNC came nearer */
    uint64_t from_at, last_at;
} n3_lcd_drift;

static void n3_lcd_follow(n3_lcd_drift *d, double phase, uint64_t at)
{
    if (phase < 0 || (d->from_at && at - d->last_at < 1000000u)) return;
    const double step = remainder(phase - d->last, N3_LCD_NTSC_US);
    /* A camera that started again, too quickly for a loss of picture, jumps once. In a phase, a mean over 0.6 s, that can show as
     * two steps. A third is no jump: the camera sends 262 or 263 lines a field, and no lock can hold it. */
    const int way = step > 0 ? 1 : -1, before = d->from_at ? d->steps : 0;
    const int again = before * way > 0 && fabs(step) > N3_LCD_JUMP / 2;
    const int jumped = again || (d->from_at && fabs(step) > N3_LCD_JUMP);
    d->steps = again ? before + way : jumped ? way : 0;
    if (abs(d->steps) == 3) {
        fprintf(stderr, "LCDPHASE this camera moves by %.0f us a second: 60 Hz for at least a minute\n", step);
        __atomic_store_n(&n3_lcd->held, N3_LCD_DRIFTS, __ATOMIC_RELEASE);
    } else if (before && !again) {
        n3_lcd_moved();
    }
    if (jumped || !d->from_at) {
        d->from_at = at;
        d->moved = 0;
    } else {
        d->moved += step;
    }
    d->last = phase;
    d->last_at = at;
    d->seconds = (double)(at - d->from_at) / 1e6;
    if (d->seconds >= (d->known ? N3_LCD_DRIFT_GOOD_S : N3_LCD_DRIFT_S)) {
        d->ppm = d->moved / d->seconds;
        d->known = 1;
        __atomic_store_n(&n3_lcd->drift_ppm, (int)lround(d->ppm), __ATOMIC_RELAXED);
        __atomic_store_n(&n3_lcd->drift_known, 1, __ATOMIC_RELAXED);
    }
}

/* Where the next lock begins, and the longest time from a push to its VSYNC that it may come to. */
static void n3_lcd_aim(const n3_lcd_drift *d, double *target, double *most)
{
    const double move = d->known ? fmin(fabs(d->ppm) * N3_LCD_LIFE_S, N3_LCD_MOVE_MAX) : N3_LCD_MOVE_FIRST;
    *target = !d->known ? N3_LCD_TARGET_FIRST : d->ppm < 0 ? N3_LCD_TARGET + move : N3_LCD_TARGET;
    *most = N3_LCD_TARGET + move + N3_LCD_SPARE;
}

/* The range for early rows. The wanted time lies in it, away from both ends. */
static void n3_lcd_early_limits(int beam, double *target, double *least, double *most)
{
    if (beam == N3_LCD_ROWS) {
        const int can = __atomic_load_n(&n3_lcd->rows_least, __ATOMIC_ACQUIRE);
        *least = can + N3_LCD_ROWS_NEAR;
        *most = can + N3_LCD_ROWS_FAR;
        *target = (*least + *most) / 2;
        return;
    }
    const int from = __atomic_load_n(&n3_lcd->early_least, __ATOMIC_ACQUIRE), to = __atomic_load_n(&n3_lcd->early_most, __ATOMIC_ACQUIRE);
    *target = beam - N3_LCD_EARLY;
    *least = *target - N3_LCD_EARLY_AWAY;
    *most = *target + N3_LCD_EARLY_AWAY;
    if (from < to) {
        *least = fmin(from, *target - 2 * N3_LCD_EARLY_EDGE);
        *most = fmax(to, *target + 2 * N3_LCD_EARLY_EDGE);
    }
}

/* Early rows want their mean time: with a known drift a lock begins half its way to one side of it. */
static double n3_lcd_early_aim(const n3_lcd_drift *d, double target, double least, double most)
{
    if (!d->known) return target;
    return fmax(least + N3_LCD_EARLY_EDGE, fmin(most - N3_LCD_EARLY_EDGE, target - d->ppm * N3_LCD_LIFE_S / 2));
}

/* Where the next lock begins, for each of the wanted phases but Beam's. target: for complete frames. */
static double n3_lcd_aim_now(const n3_lcd_drift *d, int beam, double target)
{
    double early, least, most;
    if (!beam) return target;
    n3_lcd_early_limits(beam, &early, &least, &most);
    return n3_lcd_early_aim(d, early, least, most);
}

static int n3_lcd_live(pid_t owner)
{
    return getppid() == owner && !__atomic_load_n(&n3_lcd->stop, __ATOMIC_ACQUIRE);
}

/* What the renderer reports: 0 nothing yet or gone for good, 1 no picture for now, 2 stable NTSC.
 * Each timing change can blank the LCD for about 70 ms, and a weak signal comes and goes: the timing
 * stays until the picture is gone for good. After N3_LCD_NEW_US another camera may be back, or the
 * same one restarted: its phase may be corrected soon. */
#define N3_LCD_FRESH_US 250000u
#define N3_LCD_NEW_US 3000000u
#define N3_LCD_HOLD_US 45000000u
#define N3_LCD_SAY_GONE_US 2000000u /* n3_lcd_say does not name a shorter loss */
#define N3_LCD_GAP_US 500000u       /* a loss of picture that hides a correction due within N3_LCD_SOON_S */
#define N3_LCD_SOON_S 120.0
#define N3_LCD_OUT_US 6000000u      /* out of its range for so long, a phase is corrected */
#define N3_LCD_OUT_MOVED_US 1000000u
static int n3_lcd_signal(uint64_t good, uint64_t at, int owned)
{
    if (!good) return 0;
    const uint64_t age = at > good ? at - good : 0;
    if (age < N3_LCD_FRESH_US) return 2;
    return owned && age < N3_LCD_HOLD_US;
}

#define N3_LCD_OTHER_US 1000000u
static int n3_lcd_other_standard(uint64_t at)
{
    const uint64_t last = __atomic_load_n(&n3_lcd->other_at, __ATOMIC_ACQUIRE), first = __atomic_load_n(&n3_lcd->other_since, __ATOMIC_ACQUIRE);
    return last >= first + N3_LCD_OTHER_US && at < last + N3_LCD_SAY_GONE_US;
}

/* A picture of another standard or a clip is shown now. It is a picture too, so nothing is hidden behind the loss of the camera's. */
static int n3_lcd_other_shown(uint64_t at)
{
    const uint64_t last = __atomic_load_n(&n3_lcd->other_at, __ATOMIC_ACQUIRE);
    return last && at < last + N3_LCD_FRESH_US;
}

static void n3_lcd_because(int why, uint64_t at)
{
    if (__atomic_load_n(&n3_lcd->why, __ATOMIC_RELAXED) == why) return;
    if (why == N3_LCD_LIMIT) fprintf(stderr, "LCDPHASE %u timing changes: 60 Hz until Analog starts again\n", N3_LCD_CHANGES);
    __atomic_store_n(&n3_lcd->since, at, __ATOMIC_RELAXED);
    __atomic_store_n(&n3_lcd->why, why, __ATOMIC_RELEASE);
}

static void n3_lcd_own(int owned)
{
    if (!owned) __atomic_store_n(&n3_lcd->ours, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&n3_lcd->owned, owned, __ATOMIC_RELEASE);
}

/* The link's error interrupt. Off while the watcher looks at the link itself. Never on again while the link still fails:
 * that many interrupts hang the goggles. The driver turns it on when it starts the display again, or the goggles do. */
static void n3_lcd_mask(int off)
{
    n3_regs_error_irq(!off);
    __atomic_store_n(&n3_lcd->masked, off, __ATOMIC_RELEASE);
}

static void n3_lcd_unmask(void)
{
    if (!n3_regs_link_fails()) {
        n3_lcd_mask(0);
    } else {
        __atomic_store_n(&n3_lcd->masked, 0, __ATOMIC_RELEASE); /* on purpose: nobody else turns it on either */
        fprintf(stderr, "LCDPHASE the panel's link still fails: its error interrupt stays off\n");
    }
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
    double us = N3_LCD_BEAM_EARLIER;
    FILE *f = fopen(N3_LCD_EARLY_PATH, "r");
    if (!f) return us;
    if (fscanf(f, "%lf", &us) != 1 || !(us >= 0 && us <= N3_LCD_BEAM_EARLIER_MAX)) us = N3_LCD_BEAM_EARLIER;
    fclose(f);
    return us;
}

static int n3_lcd_find_controller(void)
{
    if (!n3_regs_open()) return 0;
    fprintf(stderr, "LCDPHASE timing changes in the controller from now on\n");
    n3_lcd_mask(1);
    return 1;
}

#define N3_LCD_RESTARTS 3 /* by the driver, in one session, for a link that no reset cures: each can blank the panel */
/* The stamp of a VSYNC: the first from `at` on, or the last before it. 0: none. */
static uint64_t n3_lcd_vsync_near(uint64_t at, int after)
{
    uint64_t best = 0;
    for (unsigned i = 0; i < N3_LCD_SAMPLES; ++i) {
        const uint64_t t = __atomic_load_n(&n3_lcd->vsync[i], __ATOMIC_ACQUIRE);
        if (t && (after ? t >= at && (!best || t < best) : t < at && t > best)) best = t;
    }
    return best;
}

static int n3_lcd_no_delay;    /* in this session: one went wrong */
static int n3_lcd_fixed = -1;  /* the film (n3_lcd_film.h): this delay in us, whatever the phase */

/* A delayed restart may be made: with the controller, while the driver believes in the stock timing, and with room for three changes
 * and the way back. now: the timing that has to be there. */
static int n3_lcd_may_restart(int fd, const n3_lcd_req *stock, int now)
{
    return n3_lcd->fast && !n3_lcd_no_delay && n3_regs_lcdc && !n3_lcd_by_driver &&
           __atomic_load_n(&n3_lcd->changes, __ATOMIC_RELAXED) + N3_REGS_RESTARTS + 1 <= N3_LCD_CHANGES &&
           n3_regs_now() == now && n3_lcd_driver_has(fd, stock);
}

/* The first picture may be shown now. */
static void n3_lcd_hold_over(void) { __atomic_store_n(&n3_lcd->hold, N3_LCD_HOLD_OVER, __ATOMIC_RELEASE); }

/* The files of a delayed restart, while the renderer still draws: the disk may take its time. 0: no mark, so no restart. Whoever
 * makes none after all removes N3_LCD_DELAY_PATH. */
static int n3_lcd_announce(void)
{
    if (!n3_lcd_mark(1)) return 0;
    (void)n3_lcd_note(N3_LCD_DELAY_PATH, "restart\n", 0);
    return 1;
}

/* 59.94 Hz with a VSYNC at `grid` and every frame from there, by one to three delayed restarts, after n3_lcd_announce. The renderer
 * draws nothing from before the first until after the last (n3_lcd_quiet), so nothing in between waits for the disk.
 * 1: done. 2: DJI's side has turned the display off meanwhile. 0: the LCD is back at 60 Hz, or nothing was changed. -1: not even that.
 * A fault of the link, a restart after which no VSYNC came, or one that was not possible ends them for this session. */
static int n3_lcd_restarts(pid_t owner, int fd, const n3_lcd_req *stock, const n3_lcd_req *tuned, double grid)
{
    static struct { unsigned delay, off, gap, word; double missing; } log[N3_REGS_RESTARTS];
    const int k = n3_lcd_known(tuned);
    int n = 0, reached = 0, fault = 0, dark = 0, ours = 0, well = 1;
    cpu_set_t before;
    __atomic_store_n(&n3_lcd->restart, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&n3_lcd->beam_since, 0, __ATOMIC_RELEASE);
    usleep(N3_LCD_FINISH_US); /* what the renderer has begun */
    n3_lcd_driver_priority(1);
    n3_regs_leave_core0(&before);
    n3_regs_error_irq(0);
    while (n < N3_REGS_RESTARTS && !reached && !fault && n3_lcd_live(owner)) {
        const unsigned repairs = n3_regs_repairs;
        n3_regs_plan.grid = grid;
        n3_regs_plan.fixed = n3_lcd_fixed;
        n3_regs_plan.left = N3_REGS_RESTARTS - n;
        n3_regs_plan.dark_by = &n3_lcd->dark_by;
        (void)n3_regs_error(); /* an old one */
        if (n3_regs_now() < 0 || !n3_regs_in_gap(n3_regs_change_late, k)) { fault = 1; break; }
        __atomic_fetch_add(&n3_lcd->changes, 1, __ATOMIC_RELAXED);
        ours = n3_regs_dark(); /* it was turned on just now */
        const uint64_t limit = n3_regs_plan.on_at + 25000u;
        uint64_t came;
        while (!(came = n3_lcd_vsync_near(n3_regs_plan.on_at, 1)) && now_us() < limit) usleep(500);
        log[n].delay = n3_regs_plan.delay;
        log[n].off = (unsigned)(n3_regs_plan.on_at - n3_regs_plan.off_at);
        log[n].gap = came ? (unsigned)(came - n3_lcd_vsync_near(n3_regs_plan.off_at, 0)) : 0;
        log[n].missing = n3_regs_plan.missing;
        log[n].word = 0;
        if (!came) {
            ++n;
            fault = dark = 1;
            break;
        }
        __atomic_store_n(&n3_lcd->dark_by, 0, __ATOMIC_RELEASE);
        log[n++].word = n3_regs_error();
        well = n3_regs_settles(k); /* as after a change without a delay */
        fault = !well || n3_regs_repairs != repairs;
        reached = well && n3_regs_plan.missing < 500;
    }
    if (CPU_COUNT(&before)) (void)sched_setaffinity(0, sizeof before, &before);
    n3_lcd_driver_priority(0);
    if (fault) n3_lcd_no_delay = 1;
    /* Turned on by the last restart, and seen to be, but off now: by DJI's side. It stays off, and comes back at 60 Hz. */
    const int off = n && !ours && n3_regs_dark();
    int result = off ? 2 : reached;
    if (n && !reached && !off) {
        if (dark) __atomic_store_n(&n3_lcd->dark_by, now_us() + 150000u, __ATOMIC_RELEASE); /* the driver is asked now */
        if (dark || !well) n3_lcd_by_driver = 1; /* dark: no frame, so no gap to look for */
        if (n3_regs_now() != 0) result = n3_lcd_apply(fd, stock) ? 0 : -1;
    }
    if (result >= 0) __atomic_store_n(&n3_lcd->dark_by, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&n3_lcd->restart, 0, __ATOMIC_RELEASE);
    if (result >= 0) { /* before the disk and the log */
        n3_lcd_hold_over();
        (void)unlink(N3_LCD_DELAY_PATH);
    }
    for (int i = 0; i < n; ++i)
        fprintf(stderr, "LCDPHASE delayed restart %d: output off %u us (asked %u), %u us from VSYNC to VSYNC, link word 0x%x, still %.0f us to the phase\n",
                i + 1, log[i].off, log[i].delay, log[i].gap, log[i].word, log[i].missing);
    if (fault) fprintf(stderr, "LCDPHASE no more delayed restarts in this session: %s\n",
                       off ? "the display was turned off" : dark ? "the LCD stayed dark" : !n ? "no gap between pictures" : "the panel's link failed");
    return result;
}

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

/* Moves the VSYNC by us, later above 0, at 59.94 Hz. 0: a change went wrong, or the display was turned off. */
static int n3_lcd_step(pid_t owner, const n3_lcd_req *tuned, int us)
{
    const int run = us + 2 * N3_LCD_SKIP_US;
    const uint64_t frames = (uint64_t)(abs(run) / N3_LCD_LINE_US + 0.5);
    if (!n3_lcd_mark(1)) return 0;
    n3_lcd_driver_priority(1);
    int done = n3_regs_set(n3_regs_known(2145, run > 0 ? 1156 : 1154));
    if (n3_regs_touched) __atomic_fetch_add(&n3_lcd->changes, 1, __ATOMIC_RELAXED);
    n3_lcd_driver_priority(0);
    const uint64_t end = now_us() + frames * (uint64_t)N3_LCD_NTSC_US;
    while (done && n3_lcd_live(owner) && now_us() + 60000u < end) { /* n3_regs_set has looked at the link for 60 ms */
        usleep(20000);
        done = !n3_regs_dark() && n3_regs_link_well();
    }
    if (n3_regs_dark()) return 0;
    n3_lcd_driver_priority(1);
    done = n3_regs_set(n3_lcd_known(tuned)) && done;
    if (n3_regs_touched) __atomic_fetch_add(&n3_lcd->changes, 1, __ATOMIC_RELAXED);
    n3_lcd_driver_priority(0);
    return done;
}

/* The watcher's end: 60 Hz, the link looked after, and its files gone. */
static void n3_lcd_finish(int fd, const n3_lcd_req *stock, int owned)
{
    /* A renderer that died within a minute after a change may have died of it: then the mark stays. */
    const int suspect = n3_lcd_marked && !__atomic_load_n(&n3_lcd->stop, __ATOMIC_ACQUIRE);
    if (owned) {
        (void)n3_lcd_mark(0);
        int restored = n3_lcd_apply(fd, stock) || n3_lcd_apply(fd, stock);
        if (restored) n3_lcd_own(owned = 0);
        fprintf(stderr, "LCDPHASE %s on exit\n", restored ? "restored 60 Hz" : "restore failed");
    }
    if (n3_regs_lcdc) { /* nobody looks at the link from now on */
        for (int i = 0; i < 3; ++i) {
            usleep(17000);
            (void)n3_regs_link_well();
            if (n3_regs_link_slips(2)) fprintf(stderr, "LCDPHASE panel link reset: an error in every frame\n");
        }
        n3_lcd_unmask();
    }
    if (!owned && !suspect) n3_lcd_unmark();
    n3_lcd_hold_over();
    if (!owned && n3_lcd->fast) (void)unlink(N3_LCD_DELAY_PATH); /* announced, but not made */
    close(fd);
}

static void n3_lcd_control(pid_t owner)
{
    signal(SIGTERM, SIG_IGN);
    signal(SIGINT, SIG_IGN);
    signal(SIGHUP, SIG_IGN);
    int fd = open("/dev/dji_display", O_RDWR | O_CLOEXEC);
    if (fd < 0) { n3_lcd_hold_over(); return; }
    n3_lcd_by_driver = n3_lcd_no_delay = 0;
    int regs = n3_regs_open();
    n3_lcd_req stock, tuned;
    n3_lcd_timings(&stock, &tuned);
    if (access(N3_LCD_DELAY_PATH, F_OK) == 0) { /* a session was killed in a delayed restart */
        if (!regs) fprintf(stderr, "LCDPHASE the output was left off: %s\n", n3_lcd_apply(fd, &stock) ? "60 Hz by the driver" : "the driver does not help");
        (void)unlink(N3_LCD_DELAY_PATH);
        if (!regs) regs = n3_regs_open();
    }
    int left = n3_lcd_matches(fd, &tuned) || n3_regs_now() >= N3_REGS_MOVING; /* a session that was killed left it behind */
    /* After that one look nothing is mapped, written or watched until the first NTSC field, and never in a session that has to
     * stay at 60 Hz. From then on, or with an old timing to undo, the watcher keeps looking at the link until it ends: a change
     * it made can show its fault later. */
    if (!left) {
        n3_regs_close();
        while (n3_lcd_live(owner) && (__atomic_load_n(&n3_lcd->gone, __ATOMIC_ACQUIRE) || !__atomic_load_n(&n3_lcd->good, __ATOMIC_ACQUIRE))) {
            n3_lcd_unmark_old();
            usleep(45000);
        }
        if (!n3_lcd_live(owner)) {
            if (__atomic_load_n(&n3_lcd->stop, __ATOMIC_ACQUIRE)) n3_lcd_unmark();
            close(fd);
            return;
        }
        regs = n3_regs_open();
    }
    if (regs) n3_lcd_mask(1);
    else { fprintf(stderr, "LCDPHASE timing changes by the driver, with a pause\n"); n3_lcd_hold_over(); }
    if (left)
        fprintf(stderr, "LCDPHASE %s left by an earlier session\n", n3_lcd_apply(fd, &stock) ? "restored 60 Hz" : "restore failed");

    int owned = 0, hits = 0, beam = 0, lost = 0, dark = 0, restarts = 0;
    int tries = 0;          /* after a camera with another number of lines, on this channel */
    int careful = 0;        /* the earlier phase left too little time once */
    int early_mark = 0;     /* the mark was made for a first restart that may not come */
    int too_fast = 0;       /* this camera drifts too fast for the range of early rows: complete frames */
    double earlier = 0;     /* of this lock */
    n3_lcd_drift drift = {0};
    double target, most;    /* n3_lcd_aim, for this lock and the next */
    n3_lcd_aim(&drift, &target, &most);
    double known = 0;       /* the phase as last measured in a lock, */
    uint64_t known_at = 0, left_at = 0; /* when that was, 0: not known; and when that lock was left to be counted from there */
    int left_beam = 0;      /* it is Beam's phase, from the end of a field */
    int at_60 = 0;          /* no lock was left: both are of the last look at 60 Hz, at the phase wanted now */
    double counted_to = N3_LCD_NOT_COUNTED; /* the phase that a counted lock should have, until one is measured in it */
    uint64_t moved_at = 0; /* since when `retuned` is set */
    uint32_t trouble = 0;   /* the count when it began */
    uint64_t look_at = now_us() + 1000000u; /* for the controller, when it could not be used so far */
    uint64_t next = now_us(), stable_since = 0, drift_since = 0, locked_at = 0;
    while (n3_lcd_live(owner)) {
        uint64_t at = now_us(), good = __atomic_load_n(&n3_lcd->good, __ATOMIC_ACQUIRE);
        int wanted = __atomic_load_n(&n3_lcd->beam, __ATOMIC_ACQUIRE);
        n3_lcd_unmark_old();
        /* Off by DJI's side: no reset and no change, either could turn it on. The driver comes back at 60 Hz, see `lost`. */
        if (n3_regs_dark()) {
            if (++dark == 3) fprintf(stderr, "LCDPHASE the display is off: waiting\n");
            n3_lcd_because(N3_LCD_DARK, at);
            stable_since = left_at = 0;
            usleep(45000);
            continue;
        }
        dark = 0;
        if (n3_regs_lcdc && !n3_regs_link_well()) {
            fprintf(stderr, "LCDPHASE the panel's link failed: 60 Hz by the driver\n");
            n3_lcd_by_driver = 1;
            left_at = 0; /* the restart moves the phase */
            if (!n3_lcd_apply(fd, &stock)) break;
            n3_lcd_own(owned = hits = 0);
            next = at + 1000000u;
            if (++restarts == N3_LCD_RESTARTS) {
                fprintf(stderr, "LCDPHASE gave up on the panel's link: 60 Hz until the next install\n");
                __atomic_store_n(&n3_lcd->gone, N3_LCD_LINK, __ATOMIC_RELEASE);
                (void)n3_lcd_note(N3_LCD_OFF_PATH, "the panel's link failed three times\n", 1);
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
        const int moved = __atomic_load_n(&n3_lcd->retuned, __ATOMIC_ACQUIRE);
        if (moved) drift.from_at = 0;
        if (moved == 2) { /* another camera */
            int two = 2;
            (void)__atomic_compare_exchange_n(&n3_lcd->retuned, &two, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
            drift.known = 0;
            counted_to = N3_LCD_NOT_COUNTED;
            left_at = stable_since = 0; /* the fields of the last 0.6 s are the other camera's */
            hits = 0;
            tries = too_fast = 0;
            __atomic_store_n(&n3_lcd->drift_known, 0, __ATOMIC_RELAXED);
            n3_lcd_aim(&drift, &target, &most);
        }
        if (too_fast && wanted > 1) wanted = 0;
        double early_target = 0, least = N3_LCD_PHASE_MIN, longest = most; /* the range of the phase that is there now */
        if (beam > 1) n3_lcd_early_limits(beam, &early_target, &least, &longest);
        if (!moved) moved_at = 0;
        else if (!moved_at) moved_at = at;

        if (!owned && abs(drift.steps) >= 3 && tries < N3_LCD_ODD_TRIES && at - locked_at >= N3_LCD_ODD_US) {
            int odd = N3_LCD_DRIFTS;
            drift.steps = 0;
            if (__atomic_compare_exchange_n(&n3_lcd->held, &odd, 0, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                tries++;
                fprintf(stderr, "LCDPHASE not held at 60 Hz any more: maybe another camera\n");
            }
        }
        /* 60 Hz for a while or for good, whatever the phase is */
        const int gone = __atomic_load_n(&n3_lcd->gone, __ATOMIC_ACQUIRE), held = __atomic_load_n(&n3_lcd->held, __ATOMIC_ACQUIRE);
        const int stay = gone ? gone : held ? held : n3_lcd_other_standard(at) ? N3_LCD_OTHER_STANDARD :
                         !owned && __atomic_load_n(&n3_lcd->changes, __ATOMIC_RELAXED) + 2 > N3_LCD_CHANGES ? N3_LCD_LIMIT : 0;
        const int signal_state = n3_lcd_signal(good, at, owned), menu = __atomic_load_n(&n3_lcd->menu, __ATOMIC_ACQUIRE);
        const char *back = NULL; /* why to go back to 60 Hz now */
        int count = 0;           /* and the next lock may be counted from there */
        int step = 0;            /* or the phase can be moved at 59.94 Hz instead */
        int shift = 0;           /* or a delayed restart while there is no picture */
        const int lost_now = signal_state < 2 && owned && !moved && at <= good + N3_LCD_NEW_US && known_at && at - known_at < N3_LCD_COUNT_AGE_US &&
                             !n3_lcd_other_shown(at);
        if (owned && stay) {
            back = n3_lcd_why_word[stay];
        } else if (beam != wanted && lost_now && beam != 1 && wanted != 1 && n3_lcd_may_restart(fd, &stock, n3_lcd_known(&tuned))) {
            shift = 1;
        } else if (beam != wanted) {
            if (owned) back = "another phase wanted";
            count = beam;
            drift_since = 0;
            next = at + 1000000u;
        } else if (owned && !signal_state) {
            back = "inactive";
        }
        if (signal_state < 2 || menu) {
            stable_since = 0;
            hits = 0;
            if (menu || at > good + N3_LCD_NEW_US) drift_since = 0; /* a shorter loss does not bring the phase back into its range */
        } else if (!stable_since) {
            stable_since = at;
        }
        if (signal_state < 2 && at > good + N3_LCD_NEW_US) {
            left_at = 0; /* the camera may have restarted, at another phase */
            counted_to = N3_LCD_NOT_COUNTED;
            if (owned) n3_lcd_moved();
        } else if (signal_state < 2 && owned && !back && beam != 1 && !menu && !moved && drift.known && known_at && at - good >= N3_LCD_GAP_US &&
                   at - locked_at >= N3_LCD_RELOCK_US && (drift.ppm < 0 ? known - least : longest - known) < fabs(drift.ppm) * N3_LCD_SOON_S) {
            if (shift || (lost_now && n3_lcd_may_restart(fd, &stock, n3_lcd_known(&tuned)))) {
                shift = 1;
            } else {
                back = "recalibrating while the picture is gone";
                count = step = 1;
            }
        }
        if (shift && !n3_lcd_announce()) {
            n3_lcd_no_delay = 1; /* the slow way, which says what is wrong */
            continue;
        }
        const uint64_t vsync = shift ? n3_lcd_last_vsync(now_us()) : 0;
        /* The disk may have taken its time: not when the picture is there again. */
        if (shift && vsync && n3_lcd_signal(__atomic_load_n(&n3_lcd->good, __ATOMIC_ACQUIRE), now_us(), 1) < 2 && !n3_lcd_other_shown(now_us())) {
            /* The last push or end of a field before that VSYNC, as counted: the camera goes on at its pace. */
            const double lag = __atomic_load_n(&n3_lcd->lag, __ATOMIC_ACQUIRE);
            const double event = (double)vsync - known - (drift.known ? drift.ppm * ((double)vsync - (double)known_at) / 1e6 : 0);
            n3_lcd_aim(&drift, &target, &most);
            double aim = n3_lcd_aim_now(&drift, wanted, target);
            if (!beam && wanted) aim -= lag; /* counted from the push so far, */
            if (beam && !wanted) aim += lag; /* or from the end of the field */
            const int done = n3_lcd_restarts(owner, fd, &stock, &tuned, event + aim);
            fprintf(stderr, "LCDPHASE phase %s while the picture was gone (last phase %.0f us, drift %.1f ppm)\n", done == 1 ? "set" : "not set", known, drift.ppm);
            if (done < 0) break;
            if (!done && n3_regs_now() != 0) continue; /* nothing was changed */
            n3_lcd_own(owned = done > 0);
            beam = wanted;
            hits = 0;
            locked_at = now_us();
            next = locked_at + 1000000u;
            known_at = left_at = drift_since = 0;
            drift.from_at = 0;
            if (done && beam) __atomic_store_n(&n3_lcd->beam_since, locked_at, __ATOMIC_RELEASE);
            if (done) n3_lcd_moved(); /* if it is wrong, do not wait two minutes */
            continue;
        }
        if (shift) (void)unlink(N3_LCD_DELAY_PATH);

        double phase = -1;
        if (!back && beam == wanted && stable_since && at >= next && at - stable_since >= N3_LCD_STABLE_US)
            phase = n3_lcd_phase(beam ? n3_lcd->field : n3_lcd->push, at, owned);
        if (phase >= 0 && owned) {
            if (beam == 1 && phase > N3_LCD_NTSC_US - 4000.0) phase -= N3_LCD_NTSC_US; /* the VSYNC comes before the end of the field */
            if (beam > 1) phase = early_target + remainder(phase - early_target, N3_LCD_NTSC_US);
            known = phase;
            known_at = at;
            __atomic_store_n(&n3_lcd->phase_us, (int)phase, __ATOMIC_RELAXED);
            if (!moved) n3_lcd_follow(&drift, n3_lcd_phase(n3_lcd->field, at, 1), at);
            if (phase < (beam == 1 ? N3_LCD_BEAM_MIN - earlier : least) || phase > (beam == 1 ? N3_LCD_BEAM_MAX : longest)) {
                if (!drift_since) drift_since = at;
            } else {
                drift_since = 0;
                /* The other camera fits this lock too: its phase counts from now on. That of a counted lock does at once when the count
                 * was right: a weak signal may never be steady for 9 s, and without a known drift no loss hides a correction. */
                int one = 1; /* not another channel, reported just now */
                if (moved_at && ((at - moved_at >= N3_LCD_FITS_US && at - stable_since >= N3_LCD_FITS_US) || fabs(phase - counted_to) < N3_LCD_COUNT_RIGHT))
                    (void)__atomic_compare_exchange_n(&n3_lcd->retuned, &one, 0, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
            }
            counted_to = N3_LCD_NOT_COUNTED;
            const int explained = beam != 1 && drift.from_at && drift.seconds >= N3_LCD_DRIFT_S;
            const double ppm = explained ? drift.moved / drift.seconds : 0;
            /* The range for early rows is narrower: such a camera would leave it in under two minutes. */
            const int early_fast = beam > N3_LCD_ROWS && fabs(ppm) * N3_LCD_LIFE_LEAST_S > longest - least - N3_LCD_EARLY_EDGE;
            const uint64_t wait = moved ? N3_LCD_RELOCK_MOVED_US : explained ? N3_LCD_RELOCK_DRIFT_US : N3_LCD_RELOCK_US;
            if (drift_since && at - drift_since >= (moved ? N3_LCD_OUT_MOVED_US : N3_LCD_OUT_US) && (fabs(ppm) > N3_LCD_FAST || early_fast || at - locked_at >= wait)) {
                back = "recalibrating";
                count = step = 1;
                if (early_fast) {
                    fprintf(stderr, "LCDPHASE this camera drifts %.0f ppm, too much for early rows: complete frames until the next channel change\n", ppm);
                    too_fast = 1;
                }
                if (fabs(ppm) > N3_LCD_FAST && !early_fast) { /* after early rows the lock for complete frames measures it, for longer */
                    fprintf(stderr, "LCDPHASE this camera drifts %.0f ppm, more than one correction in 3 minutes: 60 Hz until the next channel change\n", ppm);
                    __atomic_store_n(&n3_lcd->held, N3_LCD_DRIFTS, __ATOMIC_RELEASE);
                    count = step = 0;
                }
            }
        }
        if (back && step && beam == N3_LCD_ROWS && known_at && n3_regs_lcdc && !n3_lcd_by_driver && n3_lcd_driver_has(fd, &stock) &&
            __atomic_load_n(&n3_lcd->changes, __ATOMIC_RELAXED) + 3 <= N3_LCD_CHANGES) { /* two, and the way back */
            const int us = (int)lround(remainder(n3_lcd_aim_now(&drift, beam, target) - known, N3_LCD_NTSC_US));
            const int done = n3_lcd_step(owner, &tuned, us);
            fprintf(stderr, "LCDPHASE moved by %d us%s (%s; last phase %.0f us, drift %.1f ppm)\n", us, done ? "" : ": failed", back, known, drift.ppm);
            if (n3_regs_dark()) continue; /* the driver comes back at 60 Hz, see `lost` */
            if (done) {
                __atomic_store_n(&n3_lcd->retuned, 0, __ATOMIC_RELEASE);
                locked_at = now_us();
                next = locked_at + 1000000u;
                known_at = drift_since = 0;
                drift.from_at = 0;
                continue;
            }
            back = "the phase could not be moved";
            count = 0;
        }
        if (back) {
            if (!n3_lcd_apply(fd, &stock)) break;
            fprintf(stderr, "LCDPHASE restored 60 Hz (%s; last phase %.0f us, drift %.1f ppm)\n", back, known, drift.ppm);
            n3_lcd_own(owned = hits = 0);
            drift_since = 0;
            next = at + 1000000u;
            n3_lcd_aim(&drift, &target, &most);
            /* the driver's pause moves the phase */
            left_at = count && known_at && at - known_at < N3_LCD_COUNT_AGE_US && n3_regs_lcdc && !n3_lcd_by_driver ? now_us() : 0;
            left_beam = beam;
            at_60 = 0;
        }
        if (beam != wanted) {
            if (!back) left_at = 0;
            known_at = 0;
            beam = wanted;
        }

        if (early_mark && __atomic_load_n(&n3_lcd->hold, __ATOMIC_ACQUIRE) == N3_LCD_HOLD_OVER) {
            early_mark = 0;
            (void)unlink(N3_LCD_DELAY_PATH);
            if (!__atomic_load_n(&n3_lcd->changes, __ATOMIC_RELAXED)) n3_lcd_unmark();
        }
        /* fast_lock: the renderer draws the first pictures and holds them back, so their phase is known before one is shown. */
        const int held_back = __atomic_load_n(&n3_lcd->hold, __ATOMIC_ACQUIRE) == N3_LCD_HOLDS;
        if (held_back && (stay || menu || owned || beam == 1 || !n3_lcd_may_restart(fd, &stock, 0))) {
            n3_lcd_hold_over();
        } else if (held_back && signal_state == 2) {
            n3_lcd_because(N3_LCD_WAITS, at);
            if (!early_mark && !n3_lcd_announce()) { /* first: the fields are counted meanwhile */
                n3_lcd_hold_over();
                continue; /* tried again in its usual place, below */
            }
            early_mark = 1;
            const uint64_t now = now_us(), event = n3_lcd_last(beam ? n3_lcd->field : n3_lcd->push, now);
            int holds = N3_LCD_HOLDS;
            /* Not once the renderer has lost its patience: a picture is shown then. */
            if (event && n3_lcd_vsync_near(now - 40000u, 1) &&
                __atomic_compare_exchange_n(&n3_lcd->hold, &holds, N3_LCD_HOLD_RESTARTS, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                __atomic_store_n(&n3_lcd->retuned, 0, __ATOMIC_RELEASE);
                n3_lcd_own(owned = 1);
                const int done = n3_lcd_restarts(owner, fd, &stock, &tuned, (double)event + n3_lcd_aim_now(&drift, beam, target));
                if (done < 0) break;
                if (!done) n3_lcd_own(owned = 0);
                fprintf(stderr, "LCDPHASE %s before the first picture, %u ms after its first field\n",
                        done == 1 ? "locked 59.94006 Hz" : "not locked", (unsigned)((now_us() - n3_lcd->hold_since) / 1000u));
                if (done && beam) __atomic_store_n(&n3_lcd->beam_since, now_us(), __ATOMIC_RELEASE);
                n3_lcd_hold_over();
                locked_at = now_us();
                next = locked_at + 1000000u;
                hits = 0;
                known_at = left_at = 0;
                drift.from_at = 0;
                n3_lcd_moved(); /* if it is wrong, do not wait two minutes */
                continue;
            }
        }
        if (!owned && !stay && !menu && at >= next && (beam != N3_LCD_ROWS || __atomic_load_n(&n3_lcd->rows_known, __ATOMIC_ACQUIRE))) {
            /* The display was off when the watcher looked for the controller. The driver's change is only the second best. */
            if (!n3_regs_lcdc && at >= look_at) {
                look_at = at + 1000000u;
                (void)n3_lcd_find_controller();
            }
            const int measured = phase >= 0;
            int counted = 0;
            double aim = target;
            if (measured) {
                if (earlier > 0 && __atomic_load_n(&n3_lcd->trouble, __ATOMIC_ACQUIRE) - trouble >= N3_LCD_TROUBLES) careful = 1;
                earlier = beam == 1 && !careful ? n3_lcd_earlier() : 0;
                trouble = __atomic_load_n(&n3_lcd->trouble, __ATOMIC_ACQUIRE);
                known = phase;
                known_at = left_at = at;
                left_beam = 0;
                at_60 = 1;
            } else if (left_at && (at > left_at + 20000000u || (!at_60 && (moved || beam)))) {
                left_at = 0; /* another camera, or its moment has passed. `moved` is always set before the first lock */
            } else if (left_at && at < good + N3_LCD_NEW_US && !n3_lcd_other_shown(at)) {
                counted = 1;
                phase = fmod(4 * N3_LCD_STOCK_US + known - (at_60 ? 0 : N3_LCD_REGS_SHIFT) - (left_beam ? (double)__atomic_load_n(&n3_lcd->lag, __ATOMIC_ACQUIRE) : 0) -
                             (double)(at - left_at) * ((N3_LCD_NTSC_US - N3_LCD_STOCK_US) / N3_LCD_NTSC_US - (drift.known ? drift.ppm / 1e6 : 0)), N3_LCD_STOCK_US);
            }
            if (beam == 1) aim = N3_LCD_BEAM_TARGET - earlier;
            if (beam > 1) aim = n3_lcd_aim_now(&drift, beam, target);
            /* It falls by 1 ms a second. */
            const double over = remainder(phase - aim - (n3_regs_lcdc && !n3_lcd_by_driver ? N3_LCD_REGS_SHIFT : N3_LCD_DRIVER_SHIFT), N3_LCD_STOCK_US);
            /* The mark comes up to 2 s before the change: the disk may take its time. */
            if ((measured || counted) && over > -400.0 && over < 2000.0 && !n3_lcd_mark(1)) {
                fprintf(stderr, "LCDPHASE lcd_step_mark cannot be written: 60 Hz\n");
                __atomic_store_n(&n3_lcd->gone, N3_LCD_NO_MARK, __ATOMIC_RELEASE);
                break;
            }
            hits = measured && over > -400.0 && over < (beam == 1 ? 400.0 : N3_LCD_COUNT_NEAR) ? hits + 1 : 0;
            /* A counted one is as late as a measured one, but never made right after a wait for the disk: the next look counts anew. */
            const int due = hits >= 2 || (counted && over > -400.0 && over < N3_LCD_COUNT_NEAR && now_us() - at < 45000u);
            if (due && !n3_regs_lcdc && n3_lcd_find_controller()) {
                hits = 0; /* found just now: its change moves the phase by less, so the moment is another one */
            } else if (due && n3_lcd_live(owner)) {
                if (!n3_lcd_lock(fd, &stock, &tuned, &owned)) break;
                fprintf(stderr, "LCDPHASE locked 59.94006 Hz%s (%s phase %.0f us)\n", beam == 1 ? " for Beam" : beam == N3_LCD_ROWS ? " for rows ahead of the scan" : beam ? " for early rows" : "", counted ? "counted" : "prior", phase);
                if (beam == 1 && earlier > 0) fprintf(stderr, "LCDPHASE that is %.0f us earlier than usual\n", earlier);
                if (beam) __atomic_store_n(&n3_lcd->beam_since, now_us(), __ATOMIC_RELEASE);
                locked_at = at;
                known_at = left_at = 0;
                drift.from_at = 0;
                next = at + 1000000u;
                counted_to = counted ? aim + over : N3_LCD_NOT_COUNTED;
                if (counted) n3_lcd_moved(); /* if it was wrong, do not wait two minutes */
            }
        }
        n3_lcd_because(stay ? stay : !good || at > good + N3_LCD_SAY_GONE_US ? N3_LCD_NO_PICTURE : owned ? N3_LCD_LOCKED : menu ? N3_LCD_MENU : N3_LCD_WAITS, at);
        usleep(45000);
    }

    n3_lcd_finish(fd, &stock, owned);
}

static void n3_lcd_no_more(void)
{
    int none = 0;
    (void)__atomic_compare_exchange_n(&n3_lcd->gone, &none, N3_LCD_GONE, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

static void n3_lcd_fork(void (*watch)(pid_t))
{
    n3_lcd_find_driver(); /* before the fork: n3_lcd_stop may need it too */
    if (!n3_lcd_driver[0].tid || !n3_lcd_driver[1].tid) fprintf(stderr, "LCDPHASE driver threads not found\n");
    pid_t owner = getpid();
    n3_lcd_watcher = fork();
    if (n3_lcd_watcher == 0) {
        prctl(PR_SET_NAME, "n3_lcd_watch", 0, 0, 0); /* pkill -x of the renderer must not take it along */
        watch(owner);
        n3_lcd_no_more();
        _exit(0);
    }
    if (n3_lcd_watcher < 0) { munmap(n3_lcd, sizeof *n3_lcd); n3_lcd = NULL; }
}

/* allowed 0: the display is never touched (the bench file no_lcd_step). */
static int n3_lcd_allowed = 1;
static void n3_lcd_start(int allowed)
{
    n3_lcd_allowed = allowed;
    if (!allowed) return;
    n3_lcd = mmap(NULL, sizeof *n3_lcd, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (n3_lcd == MAP_FAILED) { n3_lcd = NULL; return; }
    n3_lcd->fast = access(N3_LCD_FAST_PATH, F_OK) == 0;
    n3_lcd->hold = n3_lcd->fast ? N3_LCD_HOLD_NOT_YET : N3_LCD_HOLD_OVER;
    if (n3_lcd->fast) fprintf(stderr, "LCDPHASE " N3_LCD_FAST_PATH ": the phase is set by delayed restarts\n");
    n3_lcd->gone = n3_lcd_look_back();
    n3_lcd->why = N3_LCD_NO_PICTURE;
    n3_lcd->since = now_us();
    n3_lcd_fork(n3_lcd_control);
}

/* What the renderer shows. 0: nothing usable; a lock stays for N3_LCD_HOLD_US. 1: a steady NTSC field. 2: a steady picture of
 * another standard, or a clip: after N3_LCD_OTHER_US of them the LCD goes back to 60 Hz. */
static void n3_lcd_video(int what)
{
    if (!n3_lcd) return;
    const uint64_t at = now_us();
    if (what == 1) {
        __atomic_store_n(&n3_lcd->other_at, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&n3_lcd->good, at, __ATOMIC_RELEASE);
    } else if (what == 2) {
        n3_lcd_hold_over(); /* a picture is shown */
        if (at - __atomic_load_n(&n3_lcd->other_at, __ATOMIC_RELAXED) > N3_LCD_FRESH_US) __atomic_store_n(&n3_lcd->other_since, at, __ATOMIC_RELEASE);
        __atomic_store_n(&n3_lcd->other_at, at, __ATOMIC_RELEASE);
    }
}

/* While the menu is open no phase is judged and no lock begins: its pushes come later. */
static void n3_lcd_menu(int open)
{
    if (n3_lcd) __atomic_store_n(&n3_lcd->menu, open, __ATOMIC_RELEASE);
}

/* 60 Hz until the next channel change: too many pushes missed their refresh, or the receiver cannot keep up. */
static void n3_lcd_give_up(n3_lcd_why_t why)
{
    if (n3_lcd) __atomic_store_n(&n3_lcd->held, why, __ATOMIC_RELEASE);
}

/* The receiver went to another channel. */
static void n3_lcd_retuned(void)
{
    if (!n3_lcd) return;
    __atomic_store_n(&n3_lcd->held, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&n3_lcd->retuned, 2, __ATOMIC_RELEASE);
}

static void n3_lcd_trouble(uint32_t count)
{
    if (n3_lcd) __atomic_store_n(&n3_lcd->trouble, count, __ATOMIC_RELEASE);
}

/* The phase for Beam or for complete frames. Another one costs two timing changes, so with the LCD already
 * adjusted it waits until the menu is closed: the setting may still be on its way to the next value. */
static void n3_lcd_want_beam(int beam, int menu_open)
{
    if (n3_lcd && !(menu_open && __atomic_load_n(&n3_lcd->owned, __ATOMIC_ACQUIRE)))
        __atomic_store_n(&n3_lcd->beam, beam, __ATOMIC_RELEASE);
}

/* The phase for early rows, or for complete frames (on 0): the mean time from the end of a field to the VSYNC that begins to show it,
 * +3000 to -8000 us; below 0 the VSYNC comes first. A move from one to the other counts as the timing changes it takes. */
static void n3_lcd_want_early(int on, int field_to_vsync_us, int menu_open)
{
    const int us = field_to_vsync_us < N3_LCD_EARLY_LEAST ? N3_LCD_EARLY_LEAST : field_to_vsync_us > N3_LCD_EARLY_MOST ? N3_LCD_EARLY_MOST : field_to_vsync_us;
    n3_lcd_want_beam(on ? N3_LCD_EARLY + us : 0, menu_open);
}

/* How far that time may drift before it is corrected. */
static void n3_lcd_early_range(int least_us, int most_us)
{
    if (!n3_lcd) return;
    __atomic_store_n(&n3_lcd->early_least, least_us, __ATOMIC_RELEASE);
    __atomic_store_n(&n3_lcd->early_most, most_us, __ATOMIC_RELEASE);
}

/* The phase for rows ahead of the scan, for the whole session: an open menu or whole pictures in between do not change it. */
static void n3_lcd_want_rows(void) { n3_lcd_want_beam(N3_LCD_ROWS, 0); }

/* The least time from the end of a field to the VSYNC that shows it with every row in time, below 0: the VSYNC comes first. */
static void n3_lcd_rows_least(int us)
{
    if (!n3_lcd) return;
    __atomic_store_n(&n3_lcd->rows_least, us, __ATOMIC_RELEASE);
    __atomic_store_n(&n3_lcd->rows_known, 1, __ATOMIC_RELEASE);
}

static int n3_lcd_ours(void) { return n3_lcd && __atomic_load_n(&n3_lcd->ours, __ATOMIC_ACQUIRE); }

/* What the LCD does, for the log. Only words in memory are read, never the display. locked stays 1 while the picture is gone
 * and the lock is kept. */
typedef struct {
    int locked;
    n3_lcd_why_t why;
    int phase_us, drift_ppm, drift_known; /* phase: from a push to its VSYNC, as last measured; drift < 0: it gets shorter */
    unsigned changes;                     /* of the timing, in this session */
    uint64_t since_us;                    /* now_us() when `why` began */
} n3_lcd_info;
static void n3_lcd_say(n3_lcd_info *out)
{
    *out = (n3_lcd_info){ .why = n3_lcd_allowed ? N3_LCD_GONE : N3_LCD_NOT_ALLOWED };
    if (!n3_lcd) return;
    const int gone = __atomic_load_n(&n3_lcd->gone, __ATOMIC_ACQUIRE);
    out->locked = __atomic_load_n(&n3_lcd->owned, __ATOMIC_ACQUIRE);
    out->why = (n3_lcd_why_t)(gone ? gone : __atomic_load_n(&n3_lcd->why, __ATOMIC_ACQUIRE));
    if (out->why == N3_LCD_LOCKED && !out->locked) out->why = N3_LCD_WAITS; /* the watcher has just given it back */
    out->phase_us = __atomic_load_n(&n3_lcd->phase_us, __ATOMIC_RELAXED);
    out->drift_ppm = __atomic_load_n(&n3_lcd->drift_ppm, __ATOMIC_RELAXED);
    out->drift_known = __atomic_load_n(&n3_lcd->drift_known, __ATOMIC_RELAXED);
    out->changes = __atomic_load_n(&n3_lcd->changes, __ATOMIC_RELAXED);
    out->since_us = __atomic_load_n(&n3_lcd->since, __ATOMIC_RELAXED);
}

/* 1 while the LCD runs at the phase for Beam and its VSYNCs are known. */
static int n3_lcd_beam_ready(uint64_t at)
{
    const uint64_t since = n3_lcd ? __atomic_load_n(&n3_lcd->beam_since, __ATOMIC_ACQUIRE) : 0;
    return since && at > since && at - since > N3_LCD_SETTLE_US;
}

/* A field on its way to the LCD: when it was pushed, 0 if Beam sent it before it was complete, and when it ended. */
static void n3_lcd_submitted(uint64_t pushed, uint64_t ended)
{
    if (n3_lcd && pushed > ended && pushed - ended < 10000) {
        const int was = (int)__atomic_load_n(&n3_lcd->lag, __ATOMIC_RELAXED), is = (int)(pushed - ended);
        __atomic_store_n(&n3_lcd->lag, (uint32_t)(was ? was + (is - was) / 8 : is), __ATOMIC_RELEASE); /* one late push must not decide */
    }
    if (!n3_lcd || !__atomic_load_n(&n3_lcd->good, __ATOMIC_RELAXED)) return;
    n3_lcd_stamp(n3_lcd->field, &n3_lcd->field_index, ended);
    if (pushed) n3_lcd_stamp(n3_lcd->push, &n3_lcd->put_index, pushed);
}

/* 1: the watcher has ended. If it was killed, or gave up with the LCD off its stock timing, that is undone. */
static int n3_lcd_ended(void)
{
    if (n3_lcd_watcher > 0) {
        if (waitpid(n3_lcd_watcher, NULL, WNOHANG) == 0) return 0;
        if (!n3_lcd_marked && access(N3_LCD_MARK_PATH, F_OK) == 0) n3_lcd_marked = now_us(); /* its mark: n3_lcd_check removes it */
    }
    n3_lcd_watcher = 0;
    n3_lcd_no_more();
    n3_lcd_hold_over();
    __atomic_store_n(&n3_lcd->restart, 0, __ATOMIC_RELEASE);
    const int owned = __atomic_load_n(&n3_lcd->owned, __ATOMIC_ACQUIRE);
    if (!owned && !__atomic_load_n(&n3_lcd->masked, __ATOMIC_ACQUIRE)) return 1;
    n3_lcd_req stock, tuned;
    n3_lcd_timings(&stock, &tuned);
    const int fd = open("/dev/dji_display", O_RDWR | O_CLOEXEC);
    (void)n3_regs_open();
    if (__atomic_load_n(&n3_lcd->dark_by, __ATOMIC_ACQUIRE)) n3_lcd_by_driver = 1; /* maybe no frames, so no gap to look for */
    if (owned) (void)n3_lcd_mark(!__atomic_load_n(&n3_lcd->stop, __ATOMIC_ACQUIRE));
    const int restored = !owned || (fd >= 0 && (n3_lcd_apply(fd, &stock) || n3_lcd_apply(fd, &stock)));
    if (restored) {
        n3_lcd_own(0);
        __atomic_store_n(&n3_lcd->dark_by, 0, __ATOMIC_RELEASE);
        if (n3_lcd->fast) (void)unlink(N3_LCD_DELAY_PATH);
    }
    if (n3_regs_lcdc || n3_regs_open()) { /* not before, if it was killed with the output just turned off */
        (void)n3_regs_link_well();
        n3_lcd_unmask();
    }
    if (fd >= 0) close(fd);
    fprintf(stderr, "LCDPHASE %s without its watcher\n", restored ? "restored 60 Hz" : "restore failed");
    return 1;
}

/* fast_lock, in the renderer: a dark LCD must not last. 1 while the watcher makes delayed restarts.
 *
 * Off by DJI's side or by the watcher? Only the watcher's own word counts: dark_by. It is set right before the output goes off and
 * cleared when a VSYNC has come. If none came for 60 ms, the watcher was killed or is held up: it is killed for good, since only one
 * may write there, and the driver is asked for 60 Hz. That is tried until it works. */
static int n3_lcd_guard(uint64_t at)
{
    const uint64_t by = __atomic_load_n(&n3_lcd->dark_by, __ATOMIC_ACQUIRE);
    const int silent = at > __atomic_load_n(&n3_lcd_seen, __ATOMIC_ACQUIRE) + N3_LCD_SILENT_US;
    if (by && at > by && silent) {
        if (n3_lcd_watcher > 0) (void)kill(n3_lcd_watcher, SIGKILL);
        int ended = n3_lcd_ended();
        for (int i = 0; !ended && i < 100; ++i) {
            usleep(1000);
            ended = n3_lcd_ended();
        }
        if (__atomic_load_n(&n3_lcd->dark_by, __ATOMIC_ACQUIRE)) __atomic_store_n(&n3_lcd->dark_by, now_us() + 100000u, __ATOMIC_RELEASE);
        fprintf(stderr, "LCDPHASE the LCD was dark after a delayed restart: %s\n", ended && !__atomic_load_n(&n3_lcd->owned, __ATOMIC_ACQUIRE) ? "60 Hz by the driver" : "trying again");
    } else if (n3_lcd_watcher > 0 && (silent || __atomic_load_n(&n3_lcd->restart, __ATOMIC_ACQUIRE))) {
        (void)n3_lcd_ended(); /* killed at another moment: not to be waited for */
    }
    return __atomic_load_n(&n3_lcd->restart, __ATOMIC_ACQUIRE);
}

/* 1 while a timing change is under way: the renderer leaves the display alone. */
static int n3_lcd_quiet(void)
{
    if (!n3_lcd) return 0;
    const uint64_t at = now_us();
    return (n3_lcd->fast && n3_lcd_guard(at)) || at < __atomic_load_n(&n3_lcd->quiet_until, __ATOMIC_ACQUIRE);
}

/* Right before the push of a field that n3_lcd_video(1) was told of. 1: do not push it, the LCD goes in step first. Only with fast_lock,
 * before the first such picture of a session, and for 0.9 s at most. ended: as in n3_lcd_submitted. */
static int n3_lcd_hold(uint64_t ended)
{
    if (!n3_lcd || __atomic_load_n(&n3_lcd->hold, __ATOMIC_ACQUIRE) == N3_LCD_HOLD_OVER) return 0;
    if (n3_lcd_watcher > 0 && n3_lcd_ended()) return 0; /* killed: without a picture there is no report, so no n3_lcd_check */
    const uint64_t at = now_us();
    int holds = N3_LCD_HOLDS;
    if (n3_lcd->hold == N3_LCD_HOLD_NOT_YET) {
        n3_lcd->hold_since = at;
        __atomic_store_n(&n3_lcd->hold, N3_LCD_HOLDS, __ATOMIC_RELEASE);
    }
    if (__atomic_load_n(&n3_lcd->gone, __ATOMIC_ACQUIRE) || (at - n3_lcd->hold_since > N3_LCD_HOLD_US_MAX &&
        __atomic_compare_exchange_n(&n3_lcd->hold, &holds, N3_LCD_HOLD_OVER, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))) return 0;
    n3_lcd_submitted(at, ended);
    return 1;
}

/* With every report: a watcher that was killed looks at nothing any more, so back to 60 Hz, once. */
static void n3_lcd_check(void)
{
    if (!n3_lcd) return;
    if (n3_lcd_watcher > 0) (void)n3_lcd_ended();
    else n3_lcd_unmark_old();
}

static void n3_lcd_stop(void)
{
    if (!n3_lcd) return;
    __atomic_store_n(&n3_lcd->stop, 1, __ATOMIC_RELEASE);
    for (unsigned i = 0; i < 30; ++i) {
        if (n3_lcd_ended()) {
            if (!__atomic_load_n(&n3_lcd->owned, __ATOMIC_ACQUIRE)) n3_lcd_unmark();
            return;
        }
        usleep(10000);
    }
}
#endif
