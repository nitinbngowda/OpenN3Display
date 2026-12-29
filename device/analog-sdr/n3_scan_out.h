/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Rows ahead of the scan, the part that draws: part of n3_analog_disp.c. The rules are in n3_scan.h.
 *
 * A thread of its own on core 3, one priority above the main loop: a log line that waits for /data, or a new status line, must not
 * hold up rows the LCD is about to read. The main loop starts it after a picture it pushed itself and stops it before it pushes again
 * (menu, clip, message card, scan, no signal), so only one of the two ever uses VIDEO0 and the surfaces. scan_turn() has no thread in
 * it: tests/test_rows_ahead.py runs it against a made-up receiver and LCD. */
#ifndef N3_SCAN_OUT_H
#define N3_SCAN_OUT_H
#include "n3_scan.h"

/* A field in one of the receiver's slots. gen 0: none, or nothing that can be shown so. */
typedef struct { uint32_t gen, slot, h, stride, fmt; int guess; } scan_source; /* guess: it has not begun, see scan_begun */

typedef struct {
    scan_source from, old;   /* its field; the last complete one, for rows that come too late */
    int surface, y;          /* rows above y are drawn */
    int late, on_old;        /* it needed old rows; the last block was one */
    int behind;              /* the LCD was faster than the drawing */
    double v;                /* the VSYNC that starts it */
} scan_picture;

/* Where the thread can stand still, us at the longest: in the push; drawing a block; after the longest wait it asked for (so up to
 * SCAN_LOOK_US late after the receiver woke it is not seen); for the main loop's lock. */
enum { SCAN_IN_PUSH, SCAN_IN_DRAW, SCAN_IN_WAKE, SCAN_IN_LOCK, SCAN_STEPS };

/* Since the last report. */
typedef struct {
    uint32_t pictures, late; /* out; with rows of the picture before, or drawn too late */
    uint32_t held;           /* refreshes without a new picture */
    uint32_t left_out;       /* pictures never shown, to be a refresh faster */
    uint32_t close;          /* pushes that ended less than SCAN_LATCH_US before their VSYNC */
    uint32_t behind;         /* rows finished after the LCD had begun them: they can show an older picture */
    uint64_t busy_us;        /* the thread's own time on the core */
    int64_t wait_sum;        /* from the end of a field to the VSYNC that starts it, below 0: the VSYNC came first */
    uint32_t wait_n;
    uint32_t slow[SCAN_STEPS];
} scan_counts;

typedef struct {
    scan_clock clock;
    scan_feed feed;
    scan_least least;
    scan_picture cur, next;  /* being drawn; pushed and waiting for that. from.gen 0: none */
    uint32_t kind;           /* height and format of the fields that feed was learned from */
    uint32_t shown;          /* the last field that went out */
    double v_last, due;      /* its VSYNC; the one the next push is for */
    scan_again again;
    uint32_t blame;          /* a field with late rows: slow, or did it break off? 0: none */
    uint32_t seq;            /* surf_seq of the main loop */
    int aspect;
    scan_source done;        /* the last picture drawn, */
    double refused, refused_at; /* since when, and last, VIDEO0 has kept the surface that is next; 0: it has not */
    double done_v;           /* and its VSYNC: the end of its field is known only later */
    scan_counts count;
    cubic_geometry geom[2];
    cubic_rows cache, cache_old;
    ui_list ui;              /* drawn with the rows */
    struct ui_cache ui_cache;
    int ui_known;            /* its status line is in ui_cache */
} scan_out;
static scan_out scan;
static int scan_pause;       /* no push now: the display driver changes the LCD's timing */
static void *scan_inst;              /* VIDEO0 and its surfaces, set once */
static int8_t scan_plane;
static uint8_t *scan_surface[NBUFS];

/* From the main loop: what is drawn over the next pictures. */
static struct {
    pthread_mutex_t lock;
    ui_list list;
    int status_line, fresh;
} scan_ui = { .lock = PTHREAD_MUTEX_INITIALIZER };

static void scan_took(scan_counts *c, int step, double us)
{
    if (us > c->slow[step]) c->slow[step] = (uint32_t)us;
}

#ifndef SCAN_NO_THREAD
static void scan_tell_least(int us) { n3_lcd_rows_least(us); }
#endif

static scan_source scan_open(const sdr_shm3_t *shm, uint32_t slot)
{
    const sdr_shm3_slot_t *sl = &shm->slot[slot % SHM3_NSLOTS];
    scan_source s = { .gen = __atomic_load_n(&sl->gen, __ATOMIC_ACQUIRE), .slot = slot % SHM3_NSLOTS };
    s.h = sl->h;
    s.stride = sl->stride;
    s.fmt = sl->fmt;
    const uint32_t w = sl->w;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (__atomic_load_n(&sl->gen, __ATOMIC_ACQUIRE) != s.gen || !(s.fmt & SHM3_FMT_YUV) || (s.fmt & SHM3_FMT_UI) || w != CANVAS_W ||
        s.h < 2u || s.h > SHM3_MAX_H || s.stride < w || s.stride > SHM3_MAX_W) s.gen = 0;
    return s;
}

static cubic_geometry *scan_geometry(scan_out *o, const scan_source *s)
{
    const int par = !!(s->fmt & SHM3_FMT_PARITY);
    cubic_setup(&o->geom[par], (int)s->h, o->aspect, !!(s->fmt & SHM3_FMT_FIELD), par);
    return &o->geom[par];
}

static int scan_rows(scan_out *o, const sdr_shm3_t *shm, const scan_source *s)
{
    return cubic_out_rows_ready(scan_geometry(o, s), (int)__atomic_load_n(&shm->slot[s->slot].rows_ready, __ATOMIC_ACQUIRE));
}

/* A field that went out before it began. 1: it is there, and as expected; 0: not yet; -1: another one came. */
static int scan_begun(const sdr_shm3_t *shm, scan_source *s)
{
    const scan_source now = scan_open(shm, s->slot);
    const uint32_t gen = __atomic_load_n(&shm->slot[s->slot].gen, __ATOMIC_ACQUIRE);
    if (now.gen == s->gen && now.h == s->h && now.stride == s->stride && now.fmt == s->fmt) {
        s->guess = 0;
        return 1;
    }
    return gen == s->gen || scan_newer(gen, s->gen) ? -1 : 0;
}

/* Draws up to SCAN_BLOCK rows from y on, as far as they are decoded. Returns the row it came to; -1: the slot has another field now. */
static int scan_draw(scan_out *o, const sdr_shm3_t *shm, const scan_source *s, int y, uint8_t *dst, cubic_rows *cache)
{
    const volatile unsigned *gen = &shm->slot[s->slot].gen;
    if (!s->gen || __atomic_load_n(gen, __ATOMIC_ACQUIRE) != s->gen) return -1;
    int to = scan_rows(o, shm, s);
    if (to > y + SCAN_BLOCK) to = y + SCAN_BLOCK;
    if (to <= y) return y;
    const live_overlay overlay = { .ui = &o->ui };
    const int drawn_from = overlay_first_row(o->ui.area, o->ui.areas, DISP_H);
    cubic_render_rows(scan_geometry(o, s), cache, (const uint8_t *)shm->pixels[s->slot], (int)(2u * s->stride), dst, DISP_STRIDE, y, to,
                      to > drawn_from ? compose_live_row : NULL, &overlay);
#ifdef __aarch64__
    __asm__ volatile("dsb st" ::: "memory"); /* in memory, not in a write buffer: the display reads it there */
#endif
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return __atomic_load_n(gen, __ATOMIC_ACQUIRE) == s->gen ? to : -1;
}

/* Only between two pictures: all rows of one have the same list. */
static void scan_take_ui(scan_out *o)
{
    if (pthread_mutex_trylock(&scan_ui.lock)) return; /* being written: the one before does as well */
    if (scan_ui.fresh) {
        scan_ui.fresh = 0;
        o->ui = scan_ui.list;
        o->ui.cache = NULL;
        o->ui_known = scan_ui.status_line;
        if (o->ui_known) ui_cache_find(&o->ui_cache, &o->ui);
    }
    pthread_mutex_unlock(&scan_ui.lock);
}

static void scan_finish(scan_out *o)
{
    o->count.late += o->cur.late || o->cur.behind;
    if (o->cur.late) o->blame = o->cur.from.gen;
    else scan_went(&o->feed, 0);
    o->done = o->cur.from;
    o->done_v = o->cur.v;
    o->cur.from.gen = 0;
    if (o->ui_known) ui_cache_build(&o->ui_cache);
}

/* The field of the last picture is complete by now: when did it end? */
static void scan_count_wait(scan_out *o, const sdr_shm3_t *shm, const scan_source *active)
{
    if (!o->done.gen || scan_newer(o->done.gen, active->gen)) return;
    const sdr_shm3_slot_t *sl = &shm->slot[o->done.slot];
    const uint64_t ended = sl->ts_us;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (ended && __atomic_load_n(&sl->gen, __ATOMIC_ACQUIRE) == o->done.gen) {
        o->count.wait_sum += (int64_t)(o->done_v - (double)ended);
        o->count.wait_n++;
    }
    o->done.gen = 0;
}

/* VIDEO0 gives no surface back any more: end, as next_surface() does, so that the launcher brings DJI's picture back. Without this the
 * last picture would stay on the LCD as if it were live. */
#define SCAN_REFUSED_US 250000
static void scan_refused(scan_out *o, double now)
{
    if (!(o->refused > 0) || now - o->refused_at > 5 * SCAN_PERIOD_US) o->refused = now; /* nothing was asked for in between */
    o->refused_at = now;
    if (now - o->refused < SCAN_REFUSED_US) return;
    fprintf(stderr, "VIDEO0 frame recycle timeout at frame %u, rows ahead of the scan\n", o->seq);
    _exit(1);
}

/* The field after the complete one that is out already (one that is not may have broken off), a moment before it is too late for the VSYNC v. 0: no telling, or not needed. */
static int scan_guess(const scan_out *o, const scan_source *active, double now, double v, scan_source *next)
{
    if (!scan_ours || !active->gen || active->gen != o->shown || (active->fmt & SHM3_FMT_FIELD) || now < v - SCAN_GUESS_AT_US ||
        scan_slack_after(&o->feed, active->gen, v) < -SCAN_GUESS_US) return 0;
    *next = *active;
    next->gen = active->gen + 1u;
    next->slot = (active->slot + 1u) % SHM3_NSLOTS; /* where the receiver puts it */
    next->guess = 1;
    return next->gen != 0;
}

/* The picture for the VSYNC v, if there is one whose rows will all be in time. 1: it went out. */
static int scan_push(scan_out *o, const sdr_shm3_t *shm, const scan_source *active, const scan_source *build, double v)
{
    const scan_source *s = active;
    scan_source guess;
    uint32_t gen = scan_pick(o->shown, active->gen, build->gen);
    if (!gen) {
        if (!scan_guess(o, active, (double)now_us(), v, &guess)) return 0;
        s = &guess;
        gen = guess.gen;
    } else if (gen != active->gen) {
        s = build;
        if (scan_slack(&o->feed, gen, v) < (scan_ours ? -SCAN_GUESS_US : 0)) return 0;
    }
    const uint32_t seq = o->seq;
    const int surface = (int)(seq % NBUFS);
    if ((int32_t)(__atomic_load_n(&submitted[surface], __ATOMIC_RELAXED) - __atomic_load_n(&recycled, __ATOMIC_ACQUIRE)) > 0) {
        scan_refused(o, (double)now_us());
        return 0;
    }
    o->refused = 0;
    if (s == active) { /* once a refresh: what is complete goes out at the first look */
        if (scan_leave_out(&o->again, scan_slack_before(&o->feed, gen, v) + (scan_ours ? SCAN_GUESS_US : 0), scan_ours)) {
            o->shown = gen; /* the next look takes the one after it, as soon as that has begun */
            o->count.left_out++;
            return 0;
        }
    } else if (scan_ours && o->again.fair > SCAN_AGAIN_MISS) {
        o->again.fair -= SCAN_AGAIN_MISS; /* a field that broke off: the count goes on */
    } else {
        o->again = (scan_again){0};
    }
    __atomic_store_n(&submitted[surface], seq + 1u, __ATOMIC_RELEASE);
    const double from = (double)now_us();
    if (disp_push_counted(scan_inst, scan_plane, desc[surface])) {
        fprintf(stderr, "VIDEO0 push failed\n");
        _exit(1);
    }
    const double out = (double)now_us();
    scan_took(&o->count, SCAN_IN_PUSH, out - from);
    if (out > v - SCAN_LATCH_US) o->count.close++;
    o->seq = seq + 1u;
    o->next = (scan_picture){ .from = *s, .surface = surface, .v = v };
    if (s != active && active->h == s->h && active->stride == s->stride && !((active->fmt ^ s->fmt) & ~SHM3_FMT_PARITY)) o->next.old = *active;
    o->shown = s->gen;
    o->v_last = v;
    o->due = 0;
    o->count.pictures++;
    scan_count_wait(o, shm, active);
    return 1;
}

/* One push, or one block of rows. Returns 0: go on at once; above 0: nothing to do for so many us, or until the receiver has more;
 * -1: nothing is left, and no more is wanted. */
#define SCAN_LOOK_US 4000
static int scan_turn(scan_out *o, const sdr_shm3_t *shm, int want)
{
    const double now = (double)now_us();
    double wait = SCAN_LOOK_US;
    const scan_source active = scan_open(shm, __atomic_load_n(&shm->active_slot, __ATOMIC_ACQUIRE));
    const scan_source build = scan_open(shm, __atomic_load_n(&shm->build_slot, __ATOMIC_ACQUIRE));
    if (build.gen) {
        const uint32_t kind = build.h << 16 | (build.fmt & ~SHM3_FMT_PARITY);
        if (kind != o->kind) scan_forget(&o->feed);
        o->kind = kind;
        scan_look(&o->feed, build.gen, scan_rows(o, shm, &build), now);
    }
    if (active.gen && active.gen != o->least.gen) {
        const sdr_shm3_slot_t *sl = &shm->slot[active.slot];
        const uint64_t ended = sl->ts_us;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (ended && __atomic_load_n(&sl->gen, __ATOMIC_ACQUIRE) == active.gen && scan_least_of(&o->least, &o->feed, active.gen, (double)ended) &&
            active.h == ((active.fmt & SHM3_FMT_FIELD) ? 240u : 480u)) scan_tell_least((int)o->least.us);
    }
    if (o->blame) { /* more reserve only if it was complete in the end: none helps a field that breaks off */
        if (active.gen == o->blame) scan_went(&o->feed, 1);
        if (active.gen == o->blame || scan_newer(active.gen, o->blame) || scan_newer(build.gen, o->blame)) o->blame = 0;
    }

    const double v = want && !scan_pause && !o->next.from.gen ? scan_next(&o->clock, now, o->v_last) : 0;
    if (v > 0) {
        if (o->due > 0 && v > o->due + SCAN_PERIOD_US / 2) o->count.held += (uint32_t)((v - o->due) / SCAN_PERIOD_US + 0.5);
        o->due = v;
        const double ahead = scan_ours ? SCAN_GUESS_AT_US : SCAN_PUSH_US;
        if (now >= v - ahead) {
            if (scan_push(o, shm, &active, &build, v)) return 0;
            if (wait > 500) wait = 500; /* for a surface; the receiver's rows end the wait by themselves */
        } else if (wait > v - ahead - now) {
            wait = v - ahead - now;
        }
    }

    scan_picture *const p = &o->cur;
    if (!p->from.gen && o->next.from.gen) {
        *p = o->next;
        o->next.from.gen = 0;
        cubic_cache_reset(&o->cache);
        scan_take_ui(o);
    }
    if (p->from.gen) {
        uint8_t *const dst = scan_surface[p->surface];
        const int from = scan_jump(p->v, p->y, now);
        if (from > p->y) { /* those rows keep what the surface had, for this refresh */
            p->behind = 1;
            o->count.behind += (uint32_t)(from - p->y);
            p->y = from;
            p->on_old = 0;
            cubic_cache_reset(&o->cache);
            if (from >= DISP_H) {
                scan_finish(o);
                return 0;
            }
        }
        const int begun = p->from.guess ? scan_begun(shm, &p->from) : 1;
        int to = begun > 0 ? scan_draw(o, shm, &p->from, p->y, dst, &o->cache) : begun < 0 ? -1 : p->y;
        const int gone = to < 0;
        if (to > p->y) {
            p->on_old = 0;
        } else if (gone || now >= scan_old_at(p->v, p->y)) {
            if (!p->on_old) cubic_cache_reset(&o->cache_old);
            p->late = p->on_old = 1;
            to = scan_draw(o, shm, &p->old, p->y, dst, &o->cache_old);
            if (to <= p->y && (gone || now > p->v + 2 * SCAN_PERIOD_US)) { /* there is nothing to draw */
                scan_took(&o->count, SCAN_IN_DRAW, (double)now_us() - now); /* it stood still until both fields were gone */
                o->count.behind += (uint32_t)(DISP_H - p->y);
                p->behind = 1;
                scan_finish(o);
                return 0;
            }
        } else if (wait > scan_old_at(p->v, p->y) - now) {
            wait = scan_old_at(p->v, p->y) - now;
        }
        if (to > p->y) {
            const double at = (double)now_us();
            scan_took(&o->count, SCAN_IN_DRAW, at - now);
            for (int y = p->y; y < to; ++y) if (at > p->v + scan_at(y)) {
                o->count.behind++;
                p->behind = 1;
            }
            p->y = to;
            if (to >= DISP_H) scan_finish(o);
            return 0;
        }
    }
    if (!p->from.gen && !o->next.from.gen && !want) return -1;
    return wait < 1 ? 1 : (int)wait;
}

/* From here on: the next picture is the one after `shown`, for a VSYNC after the one that a push at `pushed` reaches. */
static void scan_begin(scan_out *o, uint32_t shown, double pushed, uint32_t seq, int aspect)
{
    o->cur.from.gen = o->next.from.gen = o->done.gen = 0;
    o->shown = shown;
    o->v_last = scan_next(&o->clock, pushed, 0);
    o->due = 0;
    o->again = (scan_again){0};
    o->blame = 0;
    o->refused = 0;
    o->seq = seq;
    if (aspect != o->aspect) scan_forget(&o->feed);
    o->aspect = aspect;
}

static void scan_add(scan_counts *to, const scan_counts *c)
{
    to->pictures += c->pictures;
    to->late += c->late;
    to->held += c->held;
    to->left_out += c->left_out;
    to->close += c->close;
    to->behind += c->behind;
    to->busy_us += c->busy_us;
    to->wait_sum += c->wait_sum;
    to->wait_n += c->wait_n;
    for (int i = 0; i < SCAN_STEPS; i++) scan_took(to, i, c->slow[i]);
}

#ifndef SCAN_NO_THREAD
static uint64_t thread_us(void);
/* What the main loop and the thread tell each other. */
static struct {
    pthread_mutex_t lock;
    pthread_cond_t changed;
    int want, running;
    uint32_t shown, seq;
    double pushed;
    int aspect;
    const sdr_shm3_t *shm;
    scan_counts count;
    int need_us, extra_us, lost; /* of the feed; how often the VSYNC's clock began anew */
    double late_sum, late_most;  /* its stamps since the last report */
    unsigned late_n;
} scan_ctl = { .lock = PTHREAD_MUTEX_INITIALIZER }; /* changed: scan_thread_start() */
static int scan_there, scan_ready; /* the thread runs; the VSYNC's clock is known, and it is one of scan_lcds */

static void scan_follow(scan_out *o)
{
    static uint32_t seen;
    const uint32_t n = __atomic_load_n(&vsync_n, __ATOMIC_ACQUIRE);
    if (n - seen > 8u) seen = n - 8u;
    static int said;
    scan_pause = n3_lcd_quiet();
    if (n3_lcd_ours() != scan_ours) {
        scan_lcd_set(&o->clock, !scan_ours);
        seen = n;
    }
    for (; seen != n; seen++) scan_stamp(&o->clock, (double)__atomic_load_n(&vsync_at[seen % 16u], __ATOMIC_RELAXED));
    if (scan_lcd_of(&o->clock) == SCAN_LCDS && !said++) fprintf(stderr, "n3_analog_disp: the LCD's rate is not a known one: whole pictures\n");
    const int was = scan_lcd, ready = scan_lcd_follow(&o->clock, !scan_ctl.running); /* only this thread writes the two */
    if (scan_lcd != was) fprintf(stderr, "n3_analog_disp: the LCD runs at %.2f Hz%s\n", 1e6 / SCAN_PERIOD_US, scan_lcd == SCAN_OURS ? ", in step with the camera" : "");
    __atomic_store_n(&scan_ready, ready && (double)now_us() - o->clock.at < 4 * SCAN_PERIOD_US, __ATOMIC_RELEASE);
}

static void scan_share(scan_out *o)
{
    static uint64_t busy;
    if (pthread_mutex_trylock(&scan_ctl.lock)) return; /* next time */
    const uint64_t busy_now = thread_us();
    o->count.busy_us = busy_now - busy;
    busy = busy_now;
    scan_add(&scan_ctl.count, &o->count);
    o->count = (scan_counts){0};
    scan_ctl.need_us = o->feed.known ? (int)o->feed.need : -1;
    scan_ctl.extra_us = (int)o->feed.extra;
    if (o->clock.late_n || o->clock.late_most > 0) { /* a stamp that is very late is only in late_most */
        scan_ctl.late_sum += o->clock.late_sum;
        scan_ctl.late_n += o->clock.late_n;
        if (o->clock.late_most > scan_ctl.late_most) scan_ctl.late_most = o->clock.late_most;
    }
    scan_ctl.lost = (int)o->clock.lost;
    o->clock.late_n = 0;
    o->clock.late_sum = o->clock.late_most = 0;
    pthread_mutex_unlock(&scan_ctl.lock);
}

static void *scan_thread(void *arg)
{
    scan_out *const o = arg;
    const struct sched_param sp = { .sched_priority = SCAN_FIFO };
    const int rc = sched_setscheduler(0, SCHED_FIFO, &sp); /* the core is the main thread's */
    fprintf(stderr, "n3_analog_disp: rows ahead of the scan: core 3, FIFO %d (rc=%d)\n", SCAN_FIFO, rc);
    const sdr_shm3_t *shm = NULL;
    for (;;) {
        scan_follow(o);
        const uint64_t asked = now_us();
        pthread_mutex_lock(&scan_ctl.lock);
        scan_took(&o->count, SCAN_IN_LOCK, (double)(now_us() - asked));
        if (!scan_ctl.running) {
            if (scan_ctl.want) {
                shm = scan_ctl.shm;
                scan_begin(o, scan_ctl.shown, scan_ctl.pushed, scan_ctl.seq, scan_ctl.aspect);
                scan_ctl.running = 1;
            } else {
                struct timespec until;
                clock_gettime(CLOCK_MONOTONIC, &until); /* the other clock can be set back */
                until.tv_nsec += 30000000;
                if (until.tv_nsec >= 1000000000) { until.tv_nsec -= 1000000000; until.tv_sec++; }
                (void)pthread_cond_timedwait(&scan_ctl.changed, &scan_ctl.lock, &until);
                pthread_mutex_unlock(&scan_ctl.lock);
                continue;
            }
        }
        const int want = scan_ctl.want;
        pthread_mutex_unlock(&scan_ctl.lock);
        const uint32_t pub = __atomic_load_n(&shm->pub_seq, __ATOMIC_ACQUIRE);
        const int wait = scan_turn(o, shm, want);
        if (wait < 0) {
            scan_share(o);
            pthread_mutex_lock(&scan_ctl.lock);
            scan_ctl.running = 0;
            scan_ctl.seq = o->seq;
            pthread_cond_broadcast(&scan_ctl.changed);
            pthread_mutex_unlock(&scan_ctl.lock);
        } else if (wait > 0) {
            if (o->count.pictures || o->count.held) scan_share(o);
            const struct timespec ts = { 0, (long)wait * 1000 };
            const uint64_t asleep = now_us();
            syscall(SYS_futex, (uint32_t *)&shm->pub_seq, FUTEX_WAIT, pub, &ts, NULL, 0);
            scan_took(&o->count, SCAN_IN_WAKE, (double)(now_us() - asleep) - wait);
        }
    }
    return NULL;
}

/* The main loop's side. */
static int scan_runs; /* pictures go out over there */

static void scan_start(const sdr_shm3_t *shm, uint32_t shown, uint64_t pushed, uint32_t seq, int aspect)
{
    pthread_mutex_lock(&scan_ctl.lock);
    scan_ctl.shm = shm;
    scan_ctl.shown = shown;
    scan_ctl.pushed = (double)pushed;
    scan_ctl.seq = seq;
    scan_ctl.aspect = aspect;
    scan_ctl.want = scan_runs = 1;
    pthread_cond_broadcast(&scan_ctl.changed);
    pthread_mutex_unlock(&scan_ctl.lock);
}

/* Waits until the pictures that are out are drawn, 20 ms at most in practice. */
static void scan_stop(uint32_t *seq)
{
    if (!scan_runs) return;
    pthread_mutex_lock(&scan_ctl.lock);
    scan_ctl.want = 0;
    while (scan_ctl.running) pthread_cond_wait(&scan_ctl.changed, &scan_ctl.lock);
    *seq = scan_ctl.seq; /* the one from scan_start(), if it had not begun yet */
    pthread_mutex_unlock(&scan_ctl.lock);
    scan_runs = 0;
}

static void scan_show(const ui_list *l, int status_line)
{
    pthread_mutex_lock(&scan_ui.lock);
    scan_ui.list = *l;
    scan_ui.status_line = status_line;
    scan_ui.fresh = 1;
    pthread_mutex_unlock(&scan_ui.lock);
}

/* With every report. text: for the state: line; wait_us: the mean time from the end of a field to its VSYNC, left alone if unknown. */
static void scan_say(scan_counts *c, uint64_t window_us, char *text, size_t size, char *wait_us, size_t wait_size)
{
    pthread_mutex_lock(&scan_ctl.lock);
    *c = scan_ctl.count;
    scan_ctl.count = (scan_counts){0};
    snprintf(text, size, " rows=%s pictures=%u rows_late=%u held=%u left_out=%u close=%u behind_rows=%u need_us=%d extra_us=%d clock_late_us=%d/%d clock_lost=%d rows_load=%u%% slow_us=%u/%u/%u/%u",
             scan_runs ? "ahead" : __atomic_load_n(&scan_ready, __ATOMIC_ACQUIRE) ? "whole" : "no_clock", c->pictures, c->late, c->held,
             c->left_out, c->close, c->behind, scan_ctl.need_us, scan_ctl.extra_us,
             scan_ctl.late_n ? (int)(scan_ctl.late_sum / scan_ctl.late_n) : 0, (int)scan_ctl.late_most, scan_ctl.lost,
             (unsigned)(c->busy_us * 100u / (window_us ? window_us : 1u)),
             c->slow[SCAN_IN_PUSH], c->slow[SCAN_IN_DRAW], c->slow[SCAN_IN_WAKE], c->slow[SCAN_IN_LOCK]);
    scan_ctl.late_sum = scan_ctl.late_most = 0;
    scan_ctl.late_n = 0;
    pthread_mutex_unlock(&scan_ctl.lock);
    if (c->wait_n) snprintf(wait_us, wait_size, "%d", (int)(c->wait_sum / (int64_t)c->wait_n));
}

static void scan_thread_start(void)
{
    pthread_t t;
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(&scan_ctl.changed, &attr);
    if (pthread_create(&t, NULL, scan_thread, &scan)) {
        fprintf(stderr, "n3_analog_disp: no thread for rows ahead of the scan: whole pictures\n");
        return;
    }
    pthread_detach(t);
    scan_there = 1;
}
#endif
#endif
