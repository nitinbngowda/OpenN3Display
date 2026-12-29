/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The thread of n3_scan_out.h, running for real: the main loop starts and stops it again and again, also at once, while a made-up receiver,
 * VSYNC and VIDEO0 go on. Only one of the two may ever use VIDEO0 and the surfaces, the numbers of the surfaces go on without a gap, and
 * nobody waits for ever. How long anything takes is not looked at: this PC is not the goggles. Run by tests/test_rows_ahead.py. */
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#define UI_ON_TEXT(x, y, w, size, s) ((void)0)
#include "n3_ui_draw.h"
#include "n3_scale_yuv.h"
#include "sdr/sdr_shm3.h"
#define DISP_H 1080
#define DISP_STRIDE 1920
#define NBUFS 4
#define FAIL(...) do { printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); fflush(stdout); _exit(1); } while (0)

typedef struct { const ui_list *ui; } live_overlay;
static void compose_live_row(uint8_t *out, int y, int chroma, const void *context) { (void)out; (void)y; (void)chroma; (void)context; }

static uint64_t now_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}
static void until(uint64_t t) { while (now_us() < t) sched_yield(); }

static sdr_shm3_t mem;
static uint32_t submitted[NBUFS], recycled;
static uint32_t vsync_n;
static uint64_t vsync_at[16];
static void *desc[NBUFS] = { &submitted[0], &submitted[1], &submitted[2], &submitted[3] };
static int mine;      /* VIDEO0 is the main loop's */
static uint32_t last; /* the number of the last push */
static int over;

static void used(const char *what) { if (__atomic_load_n(&mine, __ATOMIC_ACQUIRE)) FAIL("the thread %s while VIDEO0 is the main loop's", what); }
static void push(int surface)
{
    const uint32_t n = __atomic_load_n(&submitted[surface], __ATOMIC_ACQUIRE);
    if (n != __atomic_load_n(&last, __ATOMIC_ACQUIRE) + 1u) FAIL("push %u after %u", n, last);
    __atomic_store_n(&last, n, __ATOMIC_RELEASE);
}
static int disp_push_counted(void *inst, int8_t plane, void *fb)
{
    (void)inst; (void)plane;
    used("pushes");
    for (int i = 0; i < NBUFS; i++) if (fb == desc[i]) push(i);
    return 0;
}
static void rows_drawn(void)
{
    used("draws");
    until(now_us() + 60);
    used("draws");
}
static void wait_us_or_more(const unsigned *pub, unsigned was, long us)
{
    const uint64_t end = now_us() + (uint64_t)us;
    while (now_us() < end && __atomic_load_n(pub, __ATOMIC_ACQUIRE) == was) sched_yield();
}
static uint64_t thread_us(void) { return now_us(); }

/* What only the goggles have. */
#undef SCHED_FIFO
#define SCHED_FIFO 1
#define sched_setscheduler(pid, policy, param) ((void)(param), 0)
#define SYS_futex 0
#define FUTEX_WAIT 0
#define syscall(nr, at, op, was, ts, a, b) wait_us_or_more((const unsigned *)(at), (was), (ts)->tv_nsec / 1000)
#define cubic_render_rows(...) rows_drawn()
#define SCAN_FIFO 21
/* n3_lcd_phase.h: the LCD keeps DJI's timing here */
static int n3_lcd_quiet(void) { return 0; }
static int n3_lcd_ours(void) { return 0; }
static void n3_lcd_rows_least(int us) { (void)us; }
#include "n3_scan_out.h"

#ifndef LCD_US
#define LCD_US 16667
#endif
static void *display(void *arg)
{
    (void)arg;
    uint64_t v = now_us();
    while (!__atomic_load_n(&over, __ATOMIC_ACQUIRE)) {
        until(v += LCD_US);
        const uint32_t n = __atomic_load_n(&vsync_n, __ATOMIC_RELAXED), l = __atomic_load_n(&last, __ATOMIC_ACQUIRE);
        __atomic_store_n(&vsync_at[n % 16u], v + (n % 20u ? 50 : 5000), __ATOMIC_RELAXED);
        __atomic_store_n(&vsync_n, n + 1u, __ATOMIC_RELEASE);
        if (l) __atomic_store_n(&recycled, l - 1u, __ATOMIC_RELEASE);
    }
    return NULL;
}

static void *receiver(void *arg)
{
    (void)arg;
    uint64_t t = now_us();
    for (uint32_t gen = 1; !__atomic_load_n(&over, __ATOMIC_ACQUIRE); gen++) {
        const uint32_t s = gen % SHM3_NSLOTS;
        sdr_shm3_slot_t *sl = &mem.slot[s];
        sl->w = 640; sl->h = 480; sl->stride = SHM3_MAX_W; sl->fmt = SHM3_FMT_YUV;
        __atomic_store_n(&sl->rows_ready, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&sl->gen, gen, __ATOMIC_RELEASE);
        __atomic_store_n(&mem.build_slot, s, __ATOMIC_RELEASE);
        for (int k = 1; k <= 8; k++) {
            until(t += 2085);
            __atomic_store_n(&sl->rows_ready, k == 8 ? 480u : (uint32_t)(60 * k - 4), __ATOMIC_RELEASE);
            __atomic_add_fetch(&mem.pub_seq, 1, __ATOMIC_RELEASE);
        }
        sl->ts_us = t;
        __atomic_store_n(&mem.active_slot, s, __ATOMIC_RELEASE);
        __atomic_add_fetch(&mem.commit_seq, 1, __ATOMIC_RELEASE);
    }
    return NULL;
}

static void *watchdog(void *arg)
{
    (void)arg;
    for (int i = 0; i < 400 && !__atomic_load_n(&over, __ATOMIC_ACQUIRE); i++) usleep(100000);
    if (!__atomic_load_n(&over, __ATOMIC_ACQUIRE)) FAIL("it hangs");
    return NULL;
}

int main(void)
{
    pthread_t a, b, c;
    uint32_t seq = 0, rnd = 7, pictures = 0, starts = 0;
    ui_list list;
    ui_clear(&list);
    { /* a stamp that is very late, alone between two pictures, is in the report */
        static scan_out o;
        scan_counts got;
        char text[320] = "", wait[16] = "na";
        o.clock.late_most = 5000;
        for (int i = 0; i < SCAN_STEPS; i++) o.count.slow[i] = (uint32_t)i + 1u;
        scan_share(&o);
        o.count.slow[0] = 4;
        o.clock.late_most = o.clock.late_sum = 60;
        o.clock.late_n = 1;
        scan_share(&o);
        scan_say(&got, 2000000, text, sizeof text, wait, sizeof wait);
        if (!strstr(text, "clock_late_us=60/5000 ") || o.clock.late_n || o.clock.late_most > 0) FAIL("%s", text);
        if (!strstr(text, "slow_us=4/2/3/4")) FAIL("%s", text);
        scan_say(&got, 2000000, text, sizeof text, wait, sizeof wait);
        if (!strstr(text, "slow_us=0/0/0/0")) FAIL("%s", text);
    }
    pthread_create(&a, NULL, display, NULL);
    pthread_create(&b, NULL, receiver, NULL);
    pthread_create(&c, NULL, watchdog, NULL);
    __atomic_store_n(&mine, 1, __ATOMIC_RELEASE);
    scan_thread_start();
    if (!scan_there) FAIL("no thread");
    while (!__atomic_load_n(&scan_ready, __ATOMIC_ACQUIRE)) usleep(1000);
    if (scan_lcd != (LCD_US > 16675)) FAIL("the wrong LCD timing");
    for (const uint64_t end = now_us() + 6000000u; now_us() < end; starts++) {
        /* one whole picture, as the main loop sends it */
        const int k = (int)(seq % NBUFS);
        while ((int32_t)(submitted[k] - __atomic_load_n(&recycled, __ATOMIC_ACQUIRE)) > 0) sched_yield();
        __atomic_store_n(&submitted[k], ++seq, __ATOMIC_RELEASE);
        push(k);
        scan_show(&list, 0);
        const uint32_t shown = mem.slot[__atomic_load_n(&mem.active_slot, __ATOMIC_ACQUIRE)].gen;
        __atomic_store_n(&mine, 0, __ATOMIC_RELEASE);
        scan_start(&mem, shown, now_us(), seq, 1);
        rnd = rnd * 1664525u + 1013904223u;
        if (starts % 4u) until(now_us() + (rnd >> 8) % (starts % 4u == 1 ? 3000u : 150000u)); /* every fourth stop comes at once */
        scan_stop(&seq);
        __atomic_store_n(&mine, 1, __ATOMIC_RELEASE);
        if (scan_ctl.running || seq != __atomic_load_n(&last, __ATOMIC_ACQUIRE)) FAIL("stopped at %u, the last push was %u", seq, last);
        scan_counts got = {0};
        char text[320] = "", wait[16] = "na";
        scan_say(&got, 2000000, text, sizeof text, wait, sizeof wait);
        pictures += got.pictures;
        if (!strstr(text, "clock_lost=") || !strstr(text, "rows_load=")) FAIL("%s", text);
        if (rnd % 3u == 0) until(now_us() + (rnd >> 9) % 40000u);
    }
    __atomic_store_n(&over, 1, __ATOMIC_RELEASE);
    pthread_join(a, NULL);
    pthread_join(b, NULL);
    pthread_join(c, NULL);
    printf("%u starts, %u pictures\n", starts, pictures);
    if (starts < 30 || pictures < 60) FAIL("too few to say anything");
    return 0;
}
