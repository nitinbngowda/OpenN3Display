/* SPDX-License-Identifier: GPL-3.0-or-later */
/* n3_scan.h and the drawing of n3_scan_out.h against a made-up camera, receiver, VSYNC and LCD. Run by tests/test_rows_ahead.py.
 *
 * The made-up LCD reads each row half a millisecond before it shows it, as late as the film of 2026-12-26 allows, and keeps what was in the
 * surface at that moment. So a row that came too late is seen, whichever part of the code was at fault. Times are made up as well:
 * nothing here says how fast the goggles are. */
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#define UI_ON_TEXT(x, y, w, size, s) ((void)0)
#include "n3_ui_draw.h"
#include "n3_scale_yuv.h"
#include "sdr/sdr_shm3.h"
#include "n3_scan.h"
#define DISP_H 1080
#define DISP_STRIDE 1920
#define OUT (DISP_STRIDE * 1620u)
#define NBUFS 4

#define FAIL(...) do { printf("FAIL %s: ", name); printf(__VA_ARGS__); printf("\n"); exit(1); } while (0)
#define CHECK(c) do { if (!(c)) FAIL("line %d: %s", __LINE__, #c); } while (0)
static const char *name = "";

static uint32_t rnd_state = 1;
static double noise(void)
{
    rnd_state = rnd_state * 1664525u + 1013904223u;
    return (double)(rnd_state >> 8) / 16777216.0;
}

typedef struct { const ui_list *ui; } live_overlay;
static void compose_live_row(uint8_t *out, int y, int chroma, const void *context)
{
    ui_compose(out, y, chroma, ((const live_overlay *)context)->ui);
}

/* ---- The case ---- */
typedef struct {
    const char *name;
    double field_us;         /* from field to field */
    int pal;
    double seconds;
    double stamp_late;       /* one VSYNC stamp in 20 comes up to so much later than the 100 us all may have */
    double slow_strip;       /* one strip in 200 takes up to so much longer */
    double uneven;           /* every strip takes up to so much longer, */
    double tardy;            /* one field in 25 comes in up to so much later, all of it */
    double sleepy;           /* one wait in 2000 ends up to so much later */
    double tail;             /* the last strip of one field in 200 comes up to so much later */
    double hiccup;           /* and one field every 10 s comes so much later */
    double stall;            /* one block in 2000 takes up to so much longer: another thread had the core */
    double hang;             /* one block in 5000 takes so much longer: until the receiver has used the fields again */
    double row_us;           /* to draw a row */
    int lost;                /* one field in so many breaks off in the middle, */
    int gap;                 /* and so many after it do not come at all */
    int real;                /* draw real pictures */
    double phase;            /* the camera against the LCD, us */
    int too_slow;            /* whole pictures have to come */
    int no_recycle;          /* VIDEO0 gives nothing back after so many refreshes */
    double wild;             /* rows so allowed that show a field from before the last one, per second */
    double stop_every;       /* us: the main loop takes over (a menu) for a moment */
    int lcd;             /* which of scan_lcds; the renderer has to find out */
} setup;
static setup S;
/* The LCD as it is, whatever the renderer takes it for. */
static int told_least; /* what n3_lcd_phase.h was told */
static void scan_tell_least(int us) { told_least = us; }
#define LCD_US (scan_lcds[S.lcd].period)
static double lcd_at(int row) { return (scan_lcds[S.lcd].first + row) * scan_lcds[S.lcd].line; }

static double T;             /* the time, us */
static sdr_shm3_t mem;
static uint64_t now_us(void) { return (uint64_t)T; }

/* ---- Receiver ---- */
static int field_no, strip_no, strips, broken;
static double field_end[64], strip_at;       /* when each field ended; when the next strip is decoded */
static int lines(void) { return S.pal ? 288 : 240; }
static double end_of(int n) { return 1e6 + S.phase + n * S.field_us; }
static void next_strip(double after)
{
    const int rows = lines() / strips;
    const double in = end_of(field_no) - (lines() - (strip_no + 1) * rows) * (S.pal ? 64.0 : 63.556) + 500;
    static double by;
    if (strip_no == 0) by = S.tardy > 0 && noise() < 0.04 ? noise() * S.tardy : 0;
    strip_at = (in + by > after ? in + by : after) + 200 + rows * 38.3 + (S.uneven > 0 ? noise() * S.uneven : 0) +
               (S.tail > 0 && strip_no == strips - 1 && noise() < 0.005 ? noise() * S.tail : 0) +
               (S.hiccup > 0 && field_no % 600 == 599 && strip_no == 0 ? S.hiccup : 0) + (S.slow_strip > 0 && noise() < 0.005 ? noise() * S.slow_strip : 0);
}
static void begin_field(void)
{
    const uint32_t s = (mem.active_slot + 1u) % SHM3_NSLOTS;
    const int h = 2 * lines();
    mem.slot[s] = (sdr_shm3_slot_t){ .gen = (uint32_t)field_no, .w = 640, .h = (uint32_t)h, .stride = SHM3_MAX_W, .fmt = SHM3_FMT_YUV };
    if (S.real) for (int i = 0; i < (int)SHM3_MAX_W * h / 2; i++) mem.pixels[s][i] = (uint32_t)(noise() * 4e9);
    mem.build_slot = s;
}
static void receiver_step(void)
{
    sdr_shm3_slot_t *sl = &mem.slot[mem.build_slot];
    if (strip_no == 0) {
        begin_field();
        sl = &mem.slot[mem.build_slot];
        broken = S.lost && field_no % S.lost == 0 && field_no > 300 ? 1 + (int)(noise() * (strips - 1)) : 0;
    }
    strip_no++;
    const int rows = strip_no * lines() / strips;
    const int gone = broken && strip_no > broken; /* the receiver leaves the slot as it is until the next field begins */
    if (!gone) sl->rows_ready = strip_no == strips ? sl->h : (uint32_t)(2 * rows - 4);
    if (!gone) {
        sl->ts_us = (uint64_t)T;
        mem.pub_seq++;
    }
    if (strip_no == strips) {
        if (!gone) {
            sl->ts_us = (uint64_t)end_of(field_no);
            field_end[field_no % 64] = end_of(field_no);
            mem.active_slot = mem.build_slot;
            mem.commit_seq++;
        }
        field_no += 1 + (gone ? S.gap : 0);
        strip_no = 0;
    }
    next_strip(strip_at);
}

/* ---- LCD ---- */
static uint32_t tag[NBUFS][DISP_H], seen[DISP_H]; /* which field each row of a surface is from; and each row on the LCD */
static double pushed[NBUFS];
static uint32_t submitted[NBUFS], recycled;
static void *desc[NBUFS] = { &pushed[0], &pushed[1], &pushed[2], &pushed[3] };
static double V;             /* the VSYNC that began this refresh */
static int on = -1, row_no = DISP_H, refresh;
static double stamp_at;
static int stamps_new;
static struct {
    int refreshes, repeats, mixed, skipped;
    long wild; /* rows */
    double sum, most;
    double drew; /* the longest a block took */
    uint32_t last;
} R;
static void refresh_over(void)
{
    uint32_t newest = 0;
    int changes = 0;
    for (int y = 0; y < DISP_H; y++) {
        if (seen[y] > newest) newest = seen[y];
        changes += y && seen[y] != seen[y - 1];
    }
    /* Old rows are of the field right before, never of a surface's earlier life. */
    for (int y = 0; y < DISP_H; y++)
        if (newest - seen[y] > (S.lost ? 2u + (unsigned)S.gap : 1u)) { R.wild++; if (!S.wild && !S.too_slow) FAIL("refresh %d row %d is of field %u, others of %u", refresh, y, seen[y], newest); }
    R.refreshes++;
    R.mixed += changes > 0;
    if (newest == R.last) R.repeats++;
    else if (R.last && newest - R.last > 1) R.skipped += (int)(newest - R.last - 1);
    if (newest < R.last) FAIL("refresh %d goes back from field %u to %u", refresh, R.last, newest);
    R.last = newest;
    const double born = end_of((int)seen[540]) - lines() / 2 * (S.pal ? 64.0 : 63.556), age = V + lcd_at(540) - born;
    R.sum += age;
    if (age > R.most) R.most = age;
}
static void vsync(void)
{
    int best = -1;
    V += LCD_US;
    refresh++;
    for (int i = 0; i < NBUFS; i++) /* latest wins; one that comes too late waits for the next VSYNC */
        if (submitted[i] && pushed[i] < V - 1100 && (best < 0 || submitted[i] > submitted[best])) best = i;
    if (best >= 0 && best != on) {
        on = best;
        if (!S.no_recycle || refresh < S.no_recycle) recycled = submitted[best] - 1; /* all before it come back */
    }
    row_no = 0;
    stamp_at = V + 20 + 80 * noise() + (S.stamp_late > 0 && noise() < 0.05 ? noise() * S.stamp_late : 0);
}

static void go(double until)
{
    for (;;) {
        const double row = on >= 0 && row_no < DISP_H ? V + lcd_at(row_no) - 480 : 1e18, next = V + LCD_US;
        double at = row < next ? row : next;
        if (strip_at < at) at = strip_at;
        if (stamp_at < at) at = stamp_at;
        if (at > until) break;
        if (at > T) T = at;
        if (at == stamp_at) { stamp_at = 1e18; stamps_new = 1; }
        else if (at == strip_at) receiver_step();
        else if (at == row) {
            seen[row_no] = tag[on][row_no];
            if (++row_no == DISP_H) refresh_over();
        } else vsync();
    }
    if (until > T) T = until;
}

/* ---- What n3_scan_out.h needs ---- */
static uint8_t surface[NBUFS][OUT];
static int disp_push_counted(void *inst, int8_t plane, void *fb)
{
    (void)inst; (void)plane;
    go(T + 60);
    for (int i = 0; i < NBUFS; i++) if (fb == desc[i]) {
        if (i == on) FAIL("a push of the surface on the LCD");
        pushed[i] = T;
    }
    return 0;
}
static void rows_drawn(const cubic_geometry *g, cubic_rows *c, const uint8_t *src, int pitch, uint8_t *dst, int stride, int y0, int y1,
                       cubic_overlay fn, const void *ov)
{
    int k = 0, s = 0;
    while (dst != surface[k]) k++;
    while (src != (const uint8_t *)mem.pixels[s]) s++;
    if (k == on && T > V + lcd_at(DISP_H) && !S.too_slow) FAIL("draws on a surface that was shown");
    if (S.real) cubic_render_rows(g, c, src, pitch, dst, stride, y0, y1, fn, ov);
    const uint32_t gen = mem.slot[s].gen;
    const double began = T;
    static int blocks;
    go(T + (y1 - y0) * S.row_us * (0.9 + 0.2 * noise()) + (S.stall > 0 && noise() < 0.0005 ? noise() * S.stall : 0) + (S.hang > 0 && ++blocks % 5000 == 0 ? S.hang : 0));
    if (T - began > R.drew) R.drew = T - began;
    for (int y = y0; y < y1; y++) tag[k][y] = gen;
}
#define cubic_render_rows rows_drawn
#define SCAN_NO_THREAD
#include "n3_scan_out.h"
#undef cubic_render_rows

/* ---- A real picture must be what a drawing in one go gives ---- */
static uint8_t whole[OUT];
static void compare(int k, uint32_t gen)
{
    static cubic_geometry g;
    static cubic_rows c;
    int s = 0;
    while (s < (int)SHM3_NSLOTS && mem.slot[s].gen != gen) s++;
    if (s == (int)SHM3_NSLOTS) return;
    for (int y = 0; y < DISP_H; y++) if (tag[k][y] != gen) return;
    cubic_setup(&g, (int)mem.slot[s].h, 1, 0, 0);
    cubic_cache_reset(&c);
    ui_list plain = scan.ui;
    plain.cache = NULL;
    const live_overlay ov = { .ui = &plain };
    cubic_render_rows(&g, &c, (const uint8_t *)mem.pixels[s], 2 * SHM3_MAX_W, whole, DISP_STRIDE, 0, DISP_H, compose_live_row, &ov);
    if (memcmp(whole, surface[k], OUT)) FAIL("field %u is not drawn as in one go", gen);
}

static void play(setup s, double least_pct_new, double mean_ms, double most_ms, double late_per_s)
{
    S = s;
    name = s.name;
    rnd_state = 7;
    memset(&mem, 0, sizeof mem);
    memset(&scan, 0, sizeof scan);
    scan_lcd_set(&scan.clock, s.lcd == SCAN_OURS);
    told_least = 0;
    memset(&R, 0, sizeof R);
    memset(tag, 0, sizeof tag);
    memset(submitted, 0, sizeof submitted);
    recycled = 0;
    on = -1;
    row_no = DISP_H;
    refresh = 0;
    T = 1e6;
    V = T - 5000;
    stamp_at = 1e18;
    field_no = 1;
    strip_no = 0;
    strips = s.pal ? 4 : 8;
    next_strip(T);
    for (int i = 0; i < NBUFS; i++) scan_surface[i] = surface[i];
    double seen_stamp = 0;
    int running = 0;
    uint32_t compared = 0;
    double stop_at = 0;
    int stops = 0, gave_up = 0;
    scan_rest rest = {0};
    scan_counts before = {0};
    double report_at = 0;
    const double end = T + s.seconds * 1e6;
    double from = 0;
    while (T < end) {
        if (stamps_new) { stamps_new = 0; if (T > seen_stamp) scan_stamp(&scan.clock, T); seen_stamp = T; }
        if (!running) {
            go(T + 1000);
            if (scan_lcd_follow(&scan.clock, 1) && mem.slot[mem.active_slot].gen > 20 && T > 1e6 + 5e6) {
                ui_clear(&scan_ui.list);
                ui_area(&scan_ui.list, 12, 321, 616, 34);
                ui_text(&scan_ui.list, 12, 351, UI_STATUS, "-42 dB", UI_WHITE);
                scan_ui.fresh = scan_ui.status_line = 1;
                scan_begin(&scan, mem.slot[mem.active_slot].gen, T, 0, 1);
                running = 1;
                stop_at = T + S.stop_every;
                from = T + 1e6;
            }
            continue;
        }
        if (from > 0 && T > from) { memset(&R, 0, sizeof R); scan.count = before = (scan_counts){0}; from = 0; report_at = T; }
        if (!scan_lcd_follow(&scan.clock, 0) || scan_lcd != S.lcd) FAIL("the VSYNC's clock is lost");
        if (report_at > 0 && T > report_at + 2e6) {
            gave_up += scan_report(&rest, scan.count.pictures - before.pictures, scan.count.late - before.late, (uint64_t)T);
            before = scan.count;
            report_at = T;
            if (gave_up && S.too_slow) { printf("%-34s whole pictures after %.0f s\n", name, (T - 1e6) / 1e6); return; }
        }
        const uint32_t pub = mem.pub_seq;
        const int want = !S.stop_every || T < stop_at;
        const int wait = scan_turn(&scan, &mem, want);
        if (wait < 0 && !want) { /* one whole picture by the main loop, and on */
            const int k = (int)(scan.seq % NBUFS);
            const uint32_t gen = mem.slot[mem.active_slot].gen;
            if (T > stop_at + 25000) FAIL("it took %.0f us to stop", T - stop_at);
            if ((int32_t)(submitted[k] - recycled) > 0) FAIL("no surface for the main loop");
            submitted[k] = ++scan.seq;
            for (int y = 0; y < DISP_H; y++) tag[k][y] = gen;
            (void)disp_push_counted(NULL, 0, desc[k]);
            scan_begin(&scan, gen, T, scan.seq, 1);
            stop_at = T + S.stop_every;
            stops++;
            continue;
        }
        if (S.real && !scan.cur.from.gen && scan.done.gen && scan.done.gen != compared) {
            compared = scan.done.gen;
            compare((int)((scan.seq - 1u - (scan.next.from.gen != 0)) % NBUFS), compared);
        }
        if (wait < 0) FAIL("it ended by itself");
        if (wait > 0) {
            const double until = T + wait;
            while (mem.pub_seq == pub && T < until && !stamps_new) go(T + 20);
            go(T + 30 + 50 * noise() + (S.sleepy > 0 && noise() < 0.0005 ? noise() * S.sleepy : 0));
        }
    }
    const double secs = R.refreshes * LCD_US / 1e6;
    printf("%-34s mean %.1f most %.1f ms, repeats %.2f/s, left out %.2f/s, mixed %.3f/s (late %u behind %u wild %.1f/s) held %u close %u need %.0f extra %.0f clock lost %u least %d is %+.0f\n",
           name, R.sum / R.refreshes / 1000, R.most / 1000, R.repeats / secs, R.skipped / secs, R.mixed / secs, scan.count.late,
           scan.count.behind, R.wild / secs, scan.count.held, scan.count.close, scan.feed.need, scan.feed.extra, scan.clock.lost, told_least, scan.count.wait_n ? (double)scan.count.wait_sum / scan.count.wait_n : 0);
    CHECK(!s.too_slow && !s.no_recycle && !gave_up);
    if (s.lcd == SCAN_OURS && !s.slow_strip) CHECK(told_least > -10400 && told_least < -9500);
    CHECK(R.refreshes > 55 * (s.seconds - 8));
    if (R.wild / secs > s.wild) FAIL("%.1f rows a second are older than the last field", R.wild / secs);
    if (scan.count.slow[SCAN_IN_DRAW] + 1 < R.drew) FAIL("a block took %.0f us, the report says %u", R.drew, scan.count.slow[SCAN_IN_DRAW]);
    if (!s.stall && !s.hang && !s.sleepy && scan.count.behind) FAIL("%u rows were drawn behind the scan", scan.count.behind);
    if (100.0 * (R.refreshes - R.repeats) / R.refreshes < least_pct_new) FAIL("%d of %d refreshes repeat", R.repeats, R.refreshes);
    if (R.sum / R.refreshes / 1000 > mean_ms) FAIL("the mean is above %.1f ms", mean_ms);
    if (R.most / 1000 > most_ms) FAIL("the worst is above %.1f ms", most_ms);
    if (R.mixed / secs > late_per_s) FAIL("more than %.3f pictures of two fields a second", late_per_s);
    if (S.real) CHECK(compared > 20);
    if (S.stop_every) CHECK(stops > 20);
}

/* ---- The clock alone ---- */
static void clocks(void)
{
    name = "clock";
    for (int k = 0; k < 9; k++) {
        const int is = k / 3; /* 60, 59.94, and neither, each with a clock that is a little off */
        const double period = (double[]){ scan_lcds[0].period, scan_lcds[1].period, 16600 }[is] * (1 + (k % 3 - 1) * 1e-4);
        for (scan_lcd = 0; scan_lcd < SCAN_OURS; ) {
            const int took_it_for = scan_lcd;
            scan_clock c = {0};
            double worst = 0;
            CHECK(scan_lcd_of(&c) == -1 && !scan_lcd_follow(&c, 1) && scan_lcd == took_it_for);
            CHECK(scan_next(&c, 5e6, 0) == 0);
            for (int i = 1; i < 6000; i++) {
                const double v = 1e6 + i * period;
                scan_stamp(&c, v + 90 * noise() + (noise() < 0.05 ? 14000 * noise() : 0)); /* late stamps, as seen with the radio on */
                if (i == 300 && is != took_it_for) CHECK(!scan_lcd_follow(&c, 0) && scan_lcd == took_it_for); /* a picture is out */
                if (i >= 300) CHECK(scan_lcd_follow(&c, 1) == (is < SCAN_OURS));
                const double off = fabs(remainder(c.at - v, period)); /* a stamp that is very late counts for the next VSYNC */
                if (i > 360 && off > worst) worst = off;
            }
            if (is < SCAN_OURS) {
                CHECK(scan_lcd == is && worst < 150 && c.lost == 0);
                for (int i = 6000; i < 6040; i++) scan_stamp(&c, 1e6 + i * period + 50 + (i & 1 ? 12000 : 0)); /* every second one is on time */
                CHECK(c.lost == 0 && scan_lcd_of(&c) == is);
                const double v = scan_next(&c, c.at + 100, 0);
                CHECK(fabs(v - c.at - SCAN_PERIOD_US) < 1);
                CHECK(fabs(scan_next(&c, c.at + SCAN_PERIOD_US - 1000, 0) - c.at - 2 * SCAN_PERIOD_US) < 1); /* too close to reach */
                CHECK(fabs(scan_next(&c, c.at + 100, v) - c.at - 2 * SCAN_PERIOD_US) < 1);                   /* that one has its picture */
                CHECK(scan_next(&c, c.at + 7 * SCAN_PERIOD_US, 0) == 0);                                     /* no VSYNCs any more */
            } else CHECK(scan_lcd == took_it_for);
            scan_lcd = took_it_for + 1;
        }
    }
    scan_lcd = 0;
}

static void jumps(void)
{
    name = "jump";
    const double v = 5e6;
    for (int y = 0; y < SCAN_ROWS_ALL; y += 8) {
        CHECK(scan_jump(v, y, v + scan_at(y) - 1) == y && scan_jump(v, y, v - 3000) == y);
        const int to = scan_jump(v, y, v + scan_at(y) + 2000);
        CHECK(!(to & 1) && to > y && to <= SCAN_ROWS_ALL);
        if (to < SCAN_ROWS_ALL) CHECK(v + scan_at(to) - SCAN_SPARE_US > v + scan_at(y) + 2000 && to < y + 200); /* before the display reads it */
    }
    scan_again a = {0};
    int n = 0;
    while (!scan_leave_out(&a, SCAN_AGAIN_US, 0)) n++;
    CHECK(n == SCAN_AGAIN - 1);
    for (n = 0; !scan_leave_out(&a, SCAN_AGAIN_FEW_US, 0); n++);
    CHECK(n == SCAN_AGAIN_FEW - 1);
    for (n = 0; n < 1000; n++) CHECK(!scan_leave_out(&a, SCAN_AGAIN_FEW_US - 1, 0));
    a = (scan_again){0};
    for (n = 0; !scan_leave_out(&a, n % 10 == 9 ? SCAN_AGAIN_STEP_US - 1 : SCAN_AGAIN_STEP_US, 1); n++); /* in step: one field in ten without time to spare only delays it */
    CHECK(n > SCAN_AGAIN_STEP && n < 2 * SCAN_AGAIN_STEP);
    for (n = 0; n < 1000; n++) CHECK(!scan_leave_out(&a, n % 3 ? SCAN_AGAIN_STEP_US : 0, 1));
}

static void rules(void)
{
    name = "rules";
    CHECK(scan_pick(0, 5, 6) == 5 && scan_pick(5, 5, 6) == 6 && scan_pick(4, 5, 6) == 5 && scan_pick(6, 5, 6) == 0);
    CHECK(scan_pick(0xffffffffu, 0xffffffffu, 1) == 1 && scan_pick(5, 5, 0) == 0);
    scan_rest r = {0};
    CHECK(!scan_report(&r, 120, 40, 1000) && !scan_report(&r, 120, 40, 1000) && scan_report(&r, 120, 40, 1000) && r.until == 1000 + SCAN_WHOLE_US);
    CHECK(!scan_report(&r, 120, 40, 0) && !scan_report(&r, 120, 40, 0) && !scan_report(&r, 120, 30, 0) && !scan_report(&r, 120, 40, 0));
    CHECK(!scan_report(&r, 20, 20, 0) && r.bad == 1); /* too few to say */
    scan_feed f = {0};
    for (int i = 0; i < 20; i++) scan_went(&f, 1);
    CHECK(f.extra == SCAN_RESERVE_MOST);
    for (int i = 0; i < SCAN_RESERVE_FALL * 500; i++) scan_went(&f, 0);
    CHECK(f.extra == SCAN_RESERVE_MOST - 500);
}

int main(int argc, char **argv)
{
    const double ntsc = 16683.35;
    const int which = argc > 1 ? atoi(argv[1]) : -1; /* 0: only these three; without a number: all */
    if (which <= 0) {
        clocks();
        jumps();
        rules();
    }
    int n = 0;
#define LAST 46 /* this one ends the program */
#define PLAY(...) do { if (++n == which || (which < 0 && n < LAST)) play(__VA_ARGS__); } while (0)
    PLAY((setup){ "pictures", ntsc, .seconds = 7.5, .row_us = 9.5, .real = 1 }, 99, 27, 27, 0);
    PLAY((setup){ "NTSC", ntsc, .seconds = 45, .row_us = 9.5 }, 99.8, 17.5, 26.5, 0);
    PLAY((setup){ "NTSC, camera 100 ppm slow", ntsc * 1.0001, .seconds = 45, .row_us = 9.5 }, 99.8, 17.5, 26.5, 0);
    PLAY((setup){ "camera at 60.00", SCAN_PERIOD_US, .seconds = 40, .row_us = 9.5 }, 99.9, 13, 13, 0);
    PLAY((setup){ "camera at 60.002", SCAN_PERIOD_US * 0.99997, .seconds = 40, .row_us = 9.5 }, 99.8, 14, 14, 0);
    PLAY((setup){ "262 lines, 60.05", 262 * 63.556, .seconds = 60, .row_us = 9.5 }, 99.5, 20, 30, 0);
    PLAY((setup){ "263 lines, 59.83", 263 * 63.556, .seconds = 45, .row_us = 9.5 }, 99.5, 17.5, 26.5, 0);
    PLAY((setup){ "PAL", 20000, 1, .seconds = 45, .row_us = 9.5 }, 83, 24, 37, 0);
    PLAY((setup){ "NTSC, late stamps", ntsc, .seconds = 45, .row_us = 9.5, .stamp_late = 14000 }, 99.8, 17.5, 26.5, 0);
    PLAY((setup){ "NTSC, slow strips", ntsc, .seconds = 60, .row_us = 9.5, .slow_strip = 4000 }, 99, 21, 30, 0.5);
    PLAY((setup){ "NTSC, drawing stalls", ntsc, .seconds = 60, .row_us = 9.5, .stall = 8000, .wild = 250 }, 98.5, 21, 100, 1.3);
    PLAY((setup){ "NTSC, fields break off", ntsc, .seconds = 60, .row_us = 9.5, .lost = 40 }, 97, 24, 45, 2);
    PLAY((setup){ "NTSC, taken over again and again", ntsc, .seconds = 60, .row_us = 9.5, .stop_every = 1100000 }, 97, 24, 43, 0);
    PLAY((setup){ "NTSC, slow drawing", ntsc, .seconds = 45, .row_us = 13.0 }, 99.8, 17.5, 26.5, 0);
    PLAY((setup){ "NTSC, fades", ntsc, .seconds = 60, .row_us = 9.5, .lost = 240, .gap = 2 }, 96, 18, 80, 0.9);
    PLAY((setup){ "drawing slower than the LCD", ntsc, .seconds = 30, .row_us = 15.5, .too_slow = 1 }, 0, 99, 999, 99);
    PLAY((setup){ "drawing much slower", ntsc, .seconds = 30, .row_us = 18, .too_slow = 1 }, 0, 99, 999, 99);
    PLAY((setup){ "60.00, another phase", SCAN_PERIOD_US, .seconds = 30, .row_us = 9.5, .phase = 3500 }, 99.6, 10.5, 25, 0);
    PLAY((setup){ "60.00, another phase", SCAN_PERIOD_US, .seconds = 30, .row_us = 9.5, .phase = 5000 }, 99.6, 23.5, 24, 0);
    PLAY((setup){ "60.00, another phase", SCAN_PERIOD_US, .seconds = 30, .row_us = 9.5, .phase = 8000 }, 99.6, 20, 30, 0);
    PLAY((setup){ "60.00, another phase", SCAN_PERIOD_US, .seconds = 30, .row_us = 9.5, .phase = 11000 }, 99.6, 20, 30, 0);
    PLAY((setup){ "60.00, another phase", SCAN_PERIOD_US, .seconds = 30, .row_us = 9.5, .phase = 14000 }, 99.6, 20, 30, 0);
    PLAY((setup){ "60.00, the next field not begun", SCAN_PERIOD_US, .seconds = 30, .row_us = 9.5, .phase = 4200 }, 99.6, 11, 25, 0);
    PLAY((setup){ "NTSC, a block hangs", ntsc, .seconds = 60, .row_us = 9.5, .hang = 60000, .wild = 1e9 }, 90, 40, 300, 9);
    /* DJI's other timing, as a power-on that had an O4 drone keeps it. An NTSC camera hardly slides past it: any phase can last. */
    PLAY((setup){ "59.94: pictures", ntsc, .seconds = 9, .row_us = 9.5, .real = 1, .lcd = 1 }, 99, 27, 27, 0);
    PLAY((setup){ "59.94: NTSC", ntsc, .seconds = 45, .row_us = 9.5, .lcd = 1 }, 99.6, 30, 30, 0);
    PLAY((setup){ "59.94: NTSC, another phase", ntsc, .seconds = 30, .row_us = 9.5, .lcd = 1, .phase = 4200 }, 99.6, 30, 30, 0);
    PLAY((setup){ "59.94: NTSC, another phase", ntsc, .seconds = 30, .row_us = 9.5, .lcd = 1, .phase = 8000 }, 99.6, 30, 30, 0);
    PLAY((setup){ "59.94: NTSC, another phase", ntsc, .seconds = 30, .row_us = 9.5, .lcd = 1, .phase = 12000 }, 99.6, 30, 30, 0);
    PLAY((setup){ "59.94: camera at 60.00", 16666.667, .seconds = 45, .row_us = 9.5, .lcd = 1 }, 99.6, 20, 30, 0);
    PLAY((setup){ "59.94: PAL", 20000, 1, .seconds = 45, .row_us = 9.5, .lcd = 1 }, 83, 24, 37, 0);
    PLAY((setup){ "59.94: late stamps, slow strips", ntsc, .seconds = 60, .row_us = 9.5, .lcd = 1, .stamp_late = 14000, .slow_strip = 4000 }, 98, 30, 45, 0.5);
    /* In step with the camera (n3_lcd_phase.h): the ends and the middle of the phases it may lock at, -8500, -7100 and -5700 us from the end
     * of a field to its VSYNC. The first pictures may be a refresh behind, for 4 s,
     * and after late rows all are, until the reserve for them has gone down again. */
    PLAY((setup){ "in step, earliest", 16683.333, .seconds = 45, .row_us = 9.5, .lcd = SCAN_OURS, .phase = 3600 }, 99.9, 9, 24.5, 0);
    PLAY((setup){ "in step, middle", 16683.333, .seconds = 45, .row_us = 9.5, .lcd = SCAN_OURS, .phase = 2200 }, 99.9, 10, 26, 0);
    PLAY((setup){ "in step, latest", 16683.333, .seconds = 45, .row_us = 9.5, .lcd = SCAN_OURS, .phase = 800 }, 99.9, 11.5, 27, 0);
    PLAY((setup){ "in step, late stamps, slow strips", 16683.333, .seconds = 60, .row_us = 9.5, .lcd = SCAN_OURS, .phase = 2900, .stamp_late = 14000, .slow_strip = 4000 }, 98, 25, 45, 0.5);
    PLAY((setup){ "in step, the phase is moved", 16697.778, .seconds = 9, .row_us = 9.5, .lcd = SCAN_OURS, .phase = 2900 }, 99, 24, 30, 0);
    PLAY((setup){ "in step: pictures", 16683.333, .seconds = 9, .row_us = 9.5, .real = 1, .lcd = SCAN_OURS, .phase = 2900 }, 99, 27, 27, 0);
    /* LIVE: strips are uneven, and after a field that came late the picture stayed a refresh behind for 16 to 48 s, 37 % of the time. */
    /* The field after the last one is out before it begins (SCAN_GUESS_US): one that is 5 ms late has rows of the one before, once. */
    PLAY((setup){ "in step, uneven strips", 16683.333, .seconds = 65, .row_us = 9.5, .lcd = SCAN_OURS, .phase = 2200, .uneven = 450, .hiccup = 5000 }, 99.6, 12, 27, 0.15);
    PLAY((setup){ "in step, uneven strips, earliest", 16683.333, .seconds = 65, .row_us = 9.5, .lcd = SCAN_OURS, .phase = 3600, .uneven = 450, .hiccup = 5000 }, 99.6, 7.8, 27, 0.15);
    /* LIVE, 15 min: fields as late as this. With 1100 us above the least phase the picture fell behind some 20 times a minute, with 1500 hardly
     * ever (N3_LCD_ROWS_NEAR). At 60 Hz it slides through all phases. */
    PLAY((setup){ "in step, late fields, earliest", 16683.333, .seconds = 90, .row_us = 9.5, .lcd = SCAN_OURS, .phase = 3530, .uneven = 250, .tardy = 1400 }, 99.8, 9, 25, 0);
    PLAY((setup){ "in step, late fields, latest", 16683.333, .seconds = 90, .row_us = 9.5, .lcd = SCAN_OURS, .phase = 730, .uneven = 250, .tardy = 1400 }, 99.8, 11.5, 28, 0);
    PLAY((setup){ "NTSC, late fields", ntsc, .seconds = 90, .row_us = 9.5, .uneven = 250, .tardy = 1400 }, 99, 19, 41, 0);
    /* LIVE, field numbers read back for 4 min: the two repeated pictures came from a thread that woke up 2 ms late, and (likely) from a field whose end was late:
     * that one still does, because nothing tells it from a field that broke off. */
    PLAY((setup){ "in step, late ends", 16683.333, .seconds = 90, .row_us = 9.5, .lcd = SCAN_OURS, .phase = 4230, .uneven = 250, .tail = 8000, .wild = 1 }, 99.6, 10.5, 41, 0.6);
    PLAY((setup){ "in step, wakes late", 16683.333, .seconds = 90, .row_us = 9.5, .lcd = SCAN_OURS, .phase = 4230, .uneven = 250, .sleepy = 4000, .wild = 30 }, 100, 7.3, 75, 0.3);
    PLAY((setup){ "VIDEO0 gives nothing back", ntsc, .seconds = 15, .row_us = 9.5, .no_recycle = 600 }, 0, 99, 999, 99);
    return 0;
}
