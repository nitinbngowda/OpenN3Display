/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Rows ahead of the scan: which picture goes to VIDEO0 for which refresh, and by when each of its rows has to be there. No drawing,
 * files, threads or system clock (n3_scan_out.h has those), so that test_n3_scan_out.c can run it against a made-up camera and LCD.
 *
 * The LCD keeps what DJI set, 60 or 59.94 Hz, or n3_lcd_phase.h has it in step with an NTSC camera. A picture goes out with its first strip decoded, and every other row is drawn before the LCD gets to it.
 * Camera and LCD have two clocks, so the time between them slides through a whole refresh and begins anew: with NTSC one picture is
 * shown twice every 17 s at 60 Hz. Nothing here belongs to one camera or one pair of goggles: the time a field takes is learned from the fields.
 *
 * Seen on film, 2026-12-26 (docs/ANALOG_LCD_TIMING.md): a row written 0.5 ms before scan_at() is shown, one written at it is not. */
#ifndef N3_SCAN_H
#define N3_SCAN_H
#include <stdint.h>

/* What DJI sets on this LCD, always at 148.5 MHz (/proc/display/timing, 2026-12-27), and the last one, which n3_lcd_phase.h sets. first:
 * lines from the VSYNC to row 0, sync and back porch. */
static const struct { double period, line; int first; } scan_lcds[] = {
    { 16666.667, 16666.667 / 1125, 33 }, /* 2200 x 1125, 60.00 Hz: the panel's own, from power-on */
    { 16683.273, 16683.273 / 1119, 19 }, /* 2214 x 1119, 59.94 Hz: seen after an O4 drone linked, then in every session of that power-on */
    { 16683.333, 16683.333 / 1155, 33 }, /* 2145 x 1155, 59.94 Hz: in step with the camera */
};
enum { SCAN_LCDS = sizeof scan_lcds / sizeof scan_lcds[0], SCAN_OURS = SCAN_LCDS - 1 };
static int scan_lcd;             /* which of them runs; scan_lcd_follow() finds out */
static int scan_ours;            /* the last one runs: told by who set it, its rate is that of the one before */
#define SCAN_LCD scan_lcds[__atomic_load_n(&scan_lcd, __ATOMIC_RELAXED)]
#define SCAN_PERIOD_US (SCAN_LCD.period)
#define SCAN_LINE_US (SCAN_LCD.line)
#define SCAN_FIRST (SCAN_LCD.first)

/* When the LCD draws a row, us after its VSYNC. */
static inline double scan_at(int row) { return (SCAN_FIRST + row) * SCAN_LINE_US; }

/* The VSYNC's clock, from stamps that come a little late and never early: it follows the early ones. A delay that all stamps have
 * cannot be seen here; then the times ahead look longer than they are for the display itself, but fit whoever uses the same stamps. */
typedef struct {
    double at;        /* the newest VSYNC; 0: none yet */
    double late, late_most, late_sum; /* the last stamp after it, us; the worst, and the sum, since the reader set these three to 0 */
    unsigned late_n;
    unsigned odd;     /* stamps in a row that fit no VSYNC of this grid */
    double first;     /* where the mean of the period begins, */
    unsigned from;    /* and which VSYNC that was */
    unsigned n, lost; /* VSYNCs on this grid; and times it began anew */
} scan_clock;

static inline void scan_stamp(scan_clock *c, double t)
{
    const double dt = t - c->at;
    const int k = c->at > 0 && dt > 0 && dt < 8 * SCAN_PERIOD_US ? (int)(dt / SCAN_PERIOD_US + 0.5) : 0;
    const double off = dt - k * SCAN_PERIOD_US;
    if (c->at > 0 && dt > -SCAN_PERIOD_US / 2 && dt < SCAN_PERIOD_US / 2) { /* twice for one VSYNC, or on time after one that counted for the next */
        if (dt >= -1000 && dt <= 3000) c->odd = 0;
        return;
    }
    const int fits = off <= 3000 && off >= -1000; /* a stamp is never early: 14 ms late looks like that for the VSYNC after it */
    if (k && !fits && ++c->odd < 8) { /* a busy core delays some in a row: they do not move the clock */
        c->at += k * SCAN_PERIOD_US;
        c->n += (unsigned)k;
        const double late = off > 0 ? off : off + SCAN_PERIOD_US;
        if (late > c->late_most) c->late_most = late;
        return;
    }
    if (k == 0 || !fits) {
        c->lost += c->at > 0;
        c->at = c->first = t;
        c->n = c->from = c->odd = 0;
        return;
    }
    c->odd = 0;
    c->at += k * SCAN_PERIOD_US + (off < 0 ? off / 4 : (off < 300 ? off : 300) / 16);
    c->late = off > 0 ? off : 0;
    if (c->late > c->late_most) c->late_most = c->late;
    c->late_sum += c->late < 300 ? c->late : 300; /* no more than the clock follows */
    c->late_n++;
    c->n += (unsigned)k;
    if (!c->from && c->n >= 64) { /* the first ones pull the clock into place */
        c->first = c->at;
        c->from = c->n;
    }
}

/* Another timing was set, or the one before again: all stamps so far were of the old one. */
static inline void scan_lcd_set(scan_clock *c, int ours)
{
    if (ours == scan_ours) return;
    scan_ours = ours;
    c->at = 0;
    c->n = c->from = c->odd = 0;
}

/* Which of scan_lcds the stamps are from; SCAN_LCDS: none of them, -1: not known yet. DJI's two are 16.6 us apart. Ours needs no look at
 * its rate, which is another one for some seconds while the phase is moved: only the first stamps, to pull the clock into place. */
static inline int scan_lcd_of(const scan_clock *c)
{
    if (scan_ours) return c->n < 64 ? -1 : SCAN_OURS;
    if (c->n < 256) return -1;
    const double period = (c->at - c->first) / (c->n - c->from);
    int i = 0;
    while (i < SCAN_OURS && (period < scan_lcds[i].period - 3 || period > scan_lcds[i].period + 3)) i++;
    return i < SCAN_OURS ? i : SCAN_LCDS;
}

/* 1: the clock is that of the LCD as it runs. If that is the other one of DJI's, go on with it, but only while no picture is out (idle):
 * its rows were timed with the old one. The clock ran at most 0.3 ms early with the wrong period, and that is gone in a second. */
static inline int scan_lcd_follow(scan_clock *c, int idle)
{
    const int is = scan_lcd_of(c);
    if (is >= 0 && is < SCAN_LCDS && idle) __atomic_store_n(&scan_lcd, is, __ATOMIC_RELAXED);
    return is == scan_lcd;
}

/* ---- The rules of the renderer ---- */
#define SCAN_ROWS_ALL 1080
#define SCAN_BLOCK 16           /* rows drawn between two looks at the clock and the decoder */
#define SCAN_SPARE_US 500       /* the display may read a row so far ahead: the smallest time on the film that worked */
#define SCAN_OLD_US 400         /* to wake up and draw SCAN_BLOCK rows of the last complete picture */
#define SCAN_RESERVE_US 1200    /* on top, for a decoder and a drawing thread that are not always equally fast, and for the push; */
#define SCAN_RESERVE_STEP 500   /* more after each picture with late rows, */
#define SCAN_RESERVE_MOST 4000  /* up to this */
#define SCAN_RESERVE_FALL 4     /* pictures for 1 us less: 500 us are gone after half a minute */
#define SCAN_LATCH_US 1250      /* a push closer to the VSYNC can miss it (seen from 1.1 ms) */
#define SCAN_PUSH_US 3000       /* the wish: as on the film */
#define SCAN_AGAIN_US 3000      /* the picture was ready by so much a refresh earlier, */
#define SCAN_AGAIN 30           /* this often in a row: leave one out and be a refresh faster */
#define SCAN_AGAIN_FEW_US 500   /* a camera that does not slide past the LCD may never have so much: with this little, */
#define SCAN_AGAIN_FEW 240      /* so often */
#define SCAN_AGAIN_STEP 60      /* the LCD in step with the camera: the time to spare stays about as it is: so often is enough, */
#define SCAN_AGAIN_STEP_US 200  /* with so little; */
#define SCAN_AGAIN_MISS 4       /* a field without it takes back so many */
#define SCAN_NEED_MOST 8000
/* In step with a steady camera the next field is known before its first rows are there: its picture goes out at the last moment, and the rows
 * follow. A field so much later than the mean then uses up the reserve, instead of costing a whole refresh. */
#define SCAN_GUESS_US 700
#define SCAN_GUESS_AT_US 5000   /* before the VSYNC. LIVE: a thread that woke up 2 to 4 ms late missed it with 3000 and 1800 */
#define SCAN_GUESS_FIELDS 30    /* so many came one after the other, each at its time, */
#define SCAN_GUESS_OFF_US 1500  /* no more than this away from it; */
#define SCAN_GUESS_MISS 3       /* so many in a row that were not end it. A single one says nothing about the camera */
#define SCAN_JUMP 64            /* rows ahead of the scan where drawing goes on after it was overtaken: 34 for SCAN_SPARE_US, the rest to draw */
#define SCAN_LATE_PCT 25        /* pictures with late rows in a report: too many, */
#define SCAN_LATE_REPORTS 3     /* so often in a row: whole pictures for SCAN_WHOLE_US */
#define SCAN_LATE_FEW 60        /* a report with fewer pictures says nothing */
#define SCAN_WHOLE_US 30000000u

/* When a row has to be in memory, and from when on rows of the last complete picture take its place. v: the VSYNC that starts it. */
static inline double scan_row_by(double v, int row) { return v + scan_at(row) - SCAN_SPARE_US; }
static inline double scan_old_at(double v, int row) { return scan_row_by(v, row) - SCAN_OLD_US; }

/* The LCD is past row y already: the row to go on with. Drawing is only a little faster than the LCD, so without the jump
 * hundreds of rows would come too late after a stall, and show what the surface had long ago. */
static inline int scan_jump(double v, int y, double now)
{
    if (now <= v + scan_at(y)) return y;
    const int to = ((int)((now - v) / SCAN_LINE_US) - SCAN_FIRST + SCAN_JUMP) & ~1;
    return to < y ? y : to < SCAN_ROWS_ALL ? to : SCAN_ROWS_ALL;
}

/* The first VSYNC that a push at `now` still reaches, after `not_before`. 0: the clock is not known. */
static inline double scan_next(const scan_clock *c, double now, double not_before)
{
    if (!(c->at > 0) || now - c->at > 6 * SCAN_PERIOD_US || now < c->at - 6 * SCAN_PERIOD_US) return 0;
    double from = now + SCAN_LATCH_US;
    if (from < not_before + SCAN_PERIOD_US / 2) from = not_before + SCAN_PERIOD_US / 2;
    const double k = (from - c->at) / SCAN_PERIOD_US;
    const int64_t n = (int64_t)k;
    return c->at + (double)(k > (double)n ? n + 1 : n) * SCAN_PERIOD_US;
}

/* How a field comes in, against a scan that has row 0 at time 0. first: when its first rows were there; need: how much later than that
 * its worst rows are, once the LCD's own pace is taken off. About 0 with NTSC, 2 ms with PAL, whose lines come slower than the LCD's. */
typedef struct {
    uint32_t gen;
    int rows, steps;                /* output rows that can be drawn; how often there were more */
    double first, worst;
    uint32_t before;                /* the field before this one, */
    double before_first;            /* and its first */
    double need;
    int known;                      /* need is */
    double extra;                   /* reserve after late rows */
    double due;                     /* when the first rows of the last field had to be there, by those before it */
    unsigned steady, odd;           /* fields that came when they had to; and now in a row that did not */
    unsigned fall;
} scan_feed;

/* At every look: the field that is being decoded has `rows` output rows ready. */
static inline void scan_look(scan_feed *f, uint32_t gen, int rows, double now)
{
    if (gen != f->gen) {
        f->before = f->steps ? f->gen : 0;
        f->before_first = f->first;
        f->gen = gen;
        f->rows = f->steps = 0;
        f->first = f->worst = 0;
    }
    if (!gen || rows <= f->rows) return;
    const double at = now - scan_at(f->rows); /* row f->rows could not be drawn before now */
    if (!f->steps++) {
        f->first = f->worst = at;
        const double off = at - f->due - SCAN_PERIOD_US;
        const int next = f->before && gen == f->before + 1u, fits = off < SCAN_GUESS_OFF_US && off > -SCAN_GUESS_OFF_US;
        if (next && (fits || (f->steady && ++f->odd < SCAN_GUESS_MISS))) {
            f->due += SCAN_PERIOD_US;
            if (fits) {
                f->due += off / 8;
                f->odd = 0;
                f->steady++;
            }
        } else {
            f->due = at;
            f->steady = f->odd = 0;
        }
    }
    else if (at > f->worst) f->worst = at;
    f->rows = rows;
    if (rows < SCAN_ROWS_ALL || f->steps < 4) return; /* seen only when it was nearly complete: says nothing */
    double seen = f->worst - f->first;
    if (seen > SCAN_NEED_MOST) seen = SCAN_NEED_MOST;
    if (!f->known) f->need = seen;
    else {
        double by = seen - f->need;
        by = by > 1000 ? 1000 : by < -1000 ? -1000 : by; /* one field that came late changes little */
        f->need += by / 8;
    }
    f->known = 1;
}

/* Another channel or camera: learn again. */
static inline void scan_forget(scan_feed *f) { *f = (scan_feed){0}; }

/* In step the phase has the time for late rows: more reserve would only keep the picture a refresh behind for half a minute. */
static inline double scan_extra(const scan_feed *f) { return scan_ours ? 0 : f->extra; }

/* Spare time of the field being decoded if it goes out for the VSYNC v, us; below 0: not all of its rows would be in time.
 * Fields that are complete always are. */
static inline double scan_slack(const scan_feed *f, uint32_t gen, double v)
{
    if (!gen || gen != f->gen || !f->rows) return -1e9;
    if (f->rows >= SCAN_ROWS_ALL) return 1e9;
    if (!f->known) return -1e9;
    return v - SCAN_SPARE_US - SCAN_RESERVE_US - scan_extra(f) - (f->first + f->need);
}

/* The same for the field after `gen`, which has not begun. */
static inline double scan_slack_after(const scan_feed *f, uint32_t gen, double v)
{
    if (!gen || gen != f->gen || !f->steps || !f->known || f->steady < SCAN_GUESS_FIELDS) return -1e9;
    return v - SCAN_SPARE_US - SCAN_RESERVE_US - scan_extra(f) - (f->due + SCAN_PERIOD_US + f->need);
}

/* The spare time that the field `gen` would have had one refresh before v. The next field will have about as much at v: it may not have
 * begun yet when this is asked. */
static inline double scan_slack_before(const scan_feed *f, uint32_t gen, double v)
{
    const int now = gen == f->gen && f->steps, then = gen == f->before;
    if (!gen || !f->known || !(now || then)) return -1e9;
    return v - SCAN_PERIOD_US - SCAN_SPARE_US - SCAN_RESERVE_US - scan_extra(f) - ((now ? f->first : f->before_first) + f->need);
}

/* For the LCD in step with the camera: how long after the end of a field the VSYNC has to come that shows it with all rows in time, below 0:
 * so long before. A mean over many fields; without `extra`, which comes and goes with single late rows. */
typedef struct { uint32_t gen; double sum, us; unsigned n; int known; } scan_least;
#define SCAN_LEAST_FIELDS 60
#define SCAN_LEAST_STEP 300 /* a smaller change is not told: it would move the LCD's phase for nothing */
static inline int scan_least_of(scan_least *l, const scan_feed *f, uint32_t gen, double ended)
{
    if (!gen || gen == l->gen || !f->known || !(gen == f->gen ? f->steps : gen == f->before)) return 0;
    l->gen = gen;
    l->sum += (gen == f->gen ? f->first : f->before_first) + f->need + SCAN_SPARE_US + SCAN_RESERVE_US - ended;
    if (++l->n < SCAN_LEAST_FIELDS) return 0;
    const double us = l->sum / l->n;
    l->sum = l->n = 0;
    if (l->known && us < l->us + SCAN_LEAST_STEP && us > l->us - SCAN_LEAST_STEP) return 0;
    l->us = us;
    return l->known = 1;
}

/* A picture is out. late: rows of it were decoded too late. */
static inline void scan_went(scan_feed *f, int late)
{
    if (late) {
        f->extra = f->extra + SCAN_RESERVE_STEP > SCAN_RESERVE_MOST ? SCAN_RESERVE_MOST : f->extra + SCAN_RESERVE_STEP;
        f->fall = 0;
    } else if (f->extra > 0 && ++f->fall >= SCAN_RESERVE_FALL) {
        f->fall = 0;
        f->extra -= 1;
    }
}

/* The picture after `shown`: the oldest newer one, so that none is left out. active: the last complete one, 0: none; build: the one
 * being decoded, 0: none. 0: there is none yet. */
static inline int scan_newer(uint32_t a, uint32_t than) { return a && (int32_t)(a - than) > 0; }
static inline uint32_t scan_pick(uint32_t shown, uint32_t active, uint32_t build)
{
    if (!shown) return active ? active : build;
    if (scan_newer(active, shown)) return active;
    return scan_newer(build, shown) ? build : 0;
}

/* Right before a push of `next`, which is complete, and could have gone out a refresh earlier with so much time to spare. A drawing stall can leave
 * the picture a refresh behind for up to 17 s, and a camera a little faster than 60 Hz fills up. 1: leave `next` out. */
typedef struct { unsigned good, fair; } scan_again;
static inline int scan_leave_out(scan_again *a, double slack, int in_step)
{
    a->good = slack < SCAN_AGAIN_US ? 0 : a->good + 1u;
    if (!in_step) a->fair = slack < SCAN_AGAIN_FEW_US ? 0 : a->fair + 1u;
    else if (slack >= SCAN_AGAIN_STEP_US) a->fair++;
    else a->fair = a->fair > SCAN_AGAIN_MISS ? a->fair - SCAN_AGAIN_MISS : 0;
    if (a->good < SCAN_AGAIN && a->fair < (in_step ? SCAN_AGAIN_STEP : SCAN_AGAIN_FEW)) return 0;
    *a = (scan_again){0};
    return 1;
}

/* Whole pictures instead, for a while: too many late rows, so the picture would be put together from two all the time. */
typedef struct { unsigned bad; uint64_t until; } scan_rest;
static inline int scan_report(scan_rest *r, uint32_t pictures, uint32_t late, uint64_t now)
{
    if (pictures < SCAN_LATE_FEW) return 0;
    r->bad = late * 100u > pictures * SCAN_LATE_PCT ? r->bad + 1u : 0;
    if (r->bad < SCAN_LATE_REPORTS) return 0;
    r->bad = 0;
    r->until = now + SCAN_WHOLE_US;
    return 1;
}
#endif
