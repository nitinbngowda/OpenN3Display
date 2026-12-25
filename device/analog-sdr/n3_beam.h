/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Beam (Low Latency Mode Ultra): when a surface may go to VIDEO0 with only its upper rows drawn. No drawing, files or clock.
 *
 * The LCD (59.94 Hz, 1155 lines) starts a surface at a VSYNC and takes 15.6 ms to its last row. The receiver decodes a field in 8
 * strips. So the surface goes out with the rows of the first one, and each strip after it is drawn before the scan reaches it.
 * Any doubt about the time left means a complete frame instead. beam_pace() sets how far the LCD runs ahead of the field. */
#ifndef N3_BEAM_H
#define N3_BEAM_H
#include <stdint.h>

#define BEAM_LINES 30               /* of the field in a strip */
#define BEAM_PERIOD_US 16683u
#define BEAM_LAST_US 13049u         /* from the VSYNC until the last strip must be there: the scan of its first row, 945, less 0.6 ms */
#define BEAM_LATCH_US 1250u         /* a push closer to the VSYNC can miss it (seen from 1.1 ms) */
#define BEAM_JITTER_US 5000u        /* between two fields of a steady signal. Less than that beam_pace() makes room for */
#define BEAM_READY_US 2200u         /* end of the field until the last strip is decoded and its first rows drawn */
#define BEAM_CHUNK_US 200u          /* the scan follows the drawing: only the first rows of a strip are in a hurry */
#define BEAM_HOLD_US 1000000u       /* after a field that came late */
#define BEAM_AGAIN 60u              /* fields since Beam ran in which it may begin again without waiting for the queue */
enum { BEAM_HEALTHY = 10,           /* steady fields before the first try */
       BEAM_PAUSE = 4,              /* complete fields after a fallback, */
       BEAM_STABLE = 3,             /* the last of them good for Beam */
       BEAM_SKIP_FIRST = 8, BEAM_SKIP_MAX = 512 };

/* Why a field was not sent early. LATE: it was, but its lower rows were not ready in time. */
typedef enum { BEAM_GO, BEAM_WAIT, BEAM_PHASE, BEAM_MARGIN, BEAM_QUEUE, BEAM_LATE, BEAM_REASONS } beam_reason;

typedef struct {
    uint32_t gen, healthy;                  /* last complete field, steady fields up to it */
    uint64_t end, hold_until;               /* the field's last samples */
    uint32_t decided, sent, resume, good_gen, good;
    uint32_t blocked_gen, skip_gen, blocked, need;
    int replace;                            /* see beam_decide */
    uint32_t replaced_gen, entry_gen;       /* the last field that took a late one's place; and one that did so to begin again */
    int poor;                               /* the last field had few sync pulses on time */
    uint32_t trouble;                       /* fields that ended Beam for lack of time, or came late */
    /* since the last report */
    uint32_t fields, replaced, count[BEAM_REASONS];
    uint64_t early_sum, margin_min;
} beam_state;

/* When the scan reaches a row, us after the VSYNC. */
static uint32_t beam_scan_us(int row) { return (uint32_t)row * 14444u / 1000u; }

/* How far the LCD may run ahead of the field: as far as the slack allows. slack: once per field, the least time left before its
 * VSYNC at the push or before the scan at any strip, us, below 0 when it was too late. Little slack in one second: the LCD goes
 * later at once. Much slack for a while: earlier again. An earlier step soon taken back doubles the wait before the next one,
 * so a camera or a signal with uneven fields keeps the time it needs. */
#define BEAM_SLACK_LOW_US 300
#define BEAM_SLACK_AIM_US 1300
#define BEAM_SLACK_HIGH_US 2300
#define BEAM_STEP_MAX_US 2000
enum { BEAM_REST_S = 6, BEAM_WAIT_S = 20, BEAM_WAIT_MAX_S = 600, BEAM_TAKEN_BACK_S = 60 }; /* a step takes up to 4 s */
typedef struct { int least, quiet_least; uint32_t fields, seconds, quiet, wait, rest, earlier_at; } beam_pacer;

/* Returns the us by which the LCD should go later (above 0) or earlier now, mostly 0. */
static int beam_pace(beam_pacer *p, int slack)
{
    if (!p->fields || slack < p->least) p->least = slack;
    if (++p->fields < 60u) return 0;
    const int least = p->least;
    p->fields = 0;
    p->seconds++;
    if (!p->wait) p->wait = BEAM_WAIT_S;
    if (p->rest) { p->rest--; p->quiet = 0; return 0; } /* the last step is still under way */
    if (least < BEAM_SLACK_LOW_US) {
        if (p->earlier_at && p->seconds - p->earlier_at <= BEAM_TAKEN_BACK_S && p->wait < BEAM_WAIT_MAX_S) p->wait *= 2u;
        p->earlier_at = 0;
        p->quiet = 0;
        p->rest = BEAM_REST_S;
        const int later = BEAM_SLACK_AIM_US - least;
        return later > BEAM_STEP_MAX_US ? BEAM_STEP_MAX_US : later;
    }
    if (least < BEAM_SLACK_HIGH_US) { p->quiet = 0; return 0; }
    if (!p->quiet || least < p->quiet_least) p->quiet_least = least;
    if (++p->quiet < p->wait) return 0;
    p->quiet = 0;
    p->rest = BEAM_REST_S;
    p->earlier_at = p->seconds;
    const int earlier = p->quiet_least - BEAM_SLACK_AIM_US;
    return -(earlier > BEAM_STEP_MAX_US ? BEAM_STEP_MAX_US : earlier);
}

/* Every complete field. steady: NTSC fields; good: its sync pulses came on time; end: its last samples; seen: when it was
 * decoded. A sudden change of light spoils the sync of one field while the fields go on ending on time: one such field
 * does not end Beam, two in a row do. */
static void beam_field(beam_state *b, uint32_t gen, int steady, int good, uint64_t end, uint64_t seen)
{
    const uint64_t step = end - b->end;
    const int forgiven = !good && !b->poor && b->healthy >= BEAM_HEALTHY;
    b->poor = !good;
    /* The display thread was held up and never drew one field. The receiver went on in step: no reason to count again. */
    const uint32_t n = b->healthy >= BEAM_HEALTHY && gen == b->gen + 2u ? 2u : 1u;
    if (!steady || !(good || forgiven) || !b->end || gen != b->gen + n || seen < end ||
        step < n * BEAM_PERIOD_US - BEAM_JITTER_US || step > n * BEAM_PERIOD_US + BEAM_JITTER_US) b->healthy = 0;
    else if (b->healthy < BEAM_HEALTHY) b->healthy++;
    b->gen = gen;
    b->end = end;
}

/* 1 if the field being decoded may go early. locked: the sync of the last complete field was good. */
static int beam_sync(const beam_state *b, int locked) { return locked || (b->poor && b->healthy >= BEAM_HEALTHY); }

/* vs: the last VSYNC, 0 if unknown. */
static beam_reason beam_time(const beam_state *b, uint32_t gen, uint64_t now, uint64_t vs, uint64_t *deadline)
{
    *deadline = 0;
    if (now < b->hold_until || b->healthy < BEAM_HEALTHY || gen != b->gen + 1u) return BEAM_WAIT;
    if (!vs || now < vs || now - vs >= BEAM_PERIOD_US - BEAM_LATCH_US) return BEAM_PHASE;
    const uint64_t ready = b->end + BEAM_PERIOD_US + BEAM_READY_US;
    *deadline = vs + BEAM_PERIOD_US + BEAM_LAST_US;
    return (ready > now ? ready : now) <= *deadline ? BEAM_GO : BEAM_MARGIN;
}

/* Once per field, with the rows of its first strip drawn. queue_free: VIDEO0 holds only the frame on the LCD.
 *
 * replace: now and then the display takes a surface one refresh late. When two are ready VIDEO0 shows the newer one and
 * gives both others back, so this field may go out early all the same and takes the late one's place. If the next decision
 * finds the queue busy again it falls back. After a pause the complete frames keep the queue busy, each one refresh late, so
 * Beam begins again in the same way: once a second at most, and only if it ran in the last second. */
static beam_reason beam_decide(beam_state *b, uint32_t gen, uint64_t now, uint64_t vs, int queue_free, uint64_t *deadline)
{
    const int running = b->sent && b->sent + 1u == gen;
    beam_reason r = beam_time(b, gen, now, vs, deadline);
    b->decided = gen;
    if (running) {
        if (r == BEAM_GO && !queue_free) {
            if (b->replace && b->replaced_gen + 1u != gen) {
                b->replaced_gen = gen;
                b->replaced++;
            } else r = BEAM_QUEUE;
        }
        if (r == BEAM_PHASE || r == BEAM_MARGIN) b->trouble++;
        if (r != BEAM_GO) {
            b->resume = gen + BEAM_PAUSE;
            b->good = 0;
        }
    } else if (r != BEAM_GO) {
        b->good = 0;
    } else {
        b->good = b->good && b->good_gen + 1u == gen ? b->good + 1u : 1u;
        b->good_gen = gen;
        /* resume is at most BEAM_PAUSE fields away. Farther: the receiver started again and counts from 1. */
        const uint32_t pause = b->resume ? b->resume - gen : 0;
        if ((pause && pause <= BEAM_PAUSE) || b->good < BEAM_STABLE) r = BEAM_WAIT;
        else if (!queue_free) {
            if (b->replace && b->sent && gen - b->sent <= BEAM_AGAIN && (!b->entry_gen || gen - b->entry_gen > BEAM_AGAIN)) {
                b->entry_gen = b->replaced_gen = gen;
                b->replaced++;
            } else r = BEAM_QUEUE;
        }
    }
    if (r == BEAM_QUEUE) b->blocked_gen = gen;
    b->count[r]++;
    return r;
}

static void beam_sent(beam_state *b, uint32_t gen)
{
    b->sent = gen;
    b->blocked = b->need = 0;
}

/* A complete frame that reaches the LCD one refresh late keeps VIDEO0 full, and so does every one after it: the
 * entry would never come. 1: leave this frame out. The fields between two tries double. */
static int beam_skip(beam_state *b, uint32_t gen)
{
    if (!gen || b->blocked_gen != gen) { b->blocked = 0; return 0; }
    if (!b->need) b->need = BEAM_SKIP_FIRST;
    b->blocked = b->blocked && b->skip_gen + 1u == gen ? b->blocked + 1u : 1u;
    b->skip_gen = gen;
    if (b->blocked < b->need) return 0;
    b->blocked = 0;
    if (b->need < BEAM_SKIP_MAX) b->need *= 2u;
    return 1;
}

/* The field sent early at `sent`: its last rows were drawn at `finish`, or not at all (drawn 0). */
static void beam_done(beam_state *b, uint64_t sent, uint64_t finish, uint64_t deadline, int drawn)
{
    if (drawn) {
        const uint64_t margin = finish < deadline ? deadline - finish : 0;
        if (!b->fields || margin < b->margin_min) b->margin_min = margin;
        b->early_sum += finish - sent;
        b->fields++;
    }
    if (drawn && finish <= deadline) return;
    b->count[BEAM_LATE]++;
    b->trouble++;
    b->hold_until = finish + BEAM_HOLD_US;
    b->healthy = 0;
    b->resume = b->sent + 1u + BEAM_PAUSE;
    b->sent = 0;
}

static void beam_report_reset(beam_state *b)
{
    b->fields = b->replaced = 0;
    b->early_sum = b->margin_min = 0;
    for (int i = 0; i < BEAM_REASONS; i++) b->count[i] = 0;
}

/* Ultra on a weak signal. A complete frame in Ultra's LCD phase waits for the next refresh, and below -62 dB the HUD shows its
 * left corner: anything drawn turns Beam off, so there Standard is faster. The first loss of sync, or the mean of the last
 * seconds, gives Standard for 30 s and until the signal has been good for 3 s. The mean, because a weak signal jumps by 10 dB
 * from one reading to the next. Each way costs two timing changes of the LCD. */
#define ULTRA_WEAK_DB (-62)
#define ULTRA_GOOD_DB (-61)
#define ULTRA_MEAN_US 2000000ull
#define ULTRA_HOLD_US 30000000ull
#define ULTRA_GOOD_US 3000000ull
typedef struct { uint64_t tuned, picture, good, held, at; float db; } ultra_hold; /* since when, 0: not so now; the mean and its time */

static void ultra_since(uint64_t *since, int so, uint64_t now)
{
    if (!so) *since = 0;
    else if (!*since) *since = now;
}

/* 1 while Ultra runs as Standard. tuned: when the channel was set. menu: open, where another antenna or bandwidth
 * costs signal and sync too. */
static int ultra_held(ultra_hold *h, uint64_t tuned, int locked, int db, int menu, uint64_t now)
{
    if (tuned != h->tuned || !h->at) *h = (ultra_hold){ .tuned = tuned, .at = now, .db = (float)db };
    const uint64_t dt = now - h->at;
    if (!menu || h->held) h->db += ((float)db - h->db) * (dt < ULTRA_MEAN_US ? (float)dt / (float)ULTRA_MEAN_US : 1.0f);
    h->at = now;
    if (!h->held) {
        const int had = h->picture && now - h->picture >= ULTRA_GOOD_US; /* a picture on this channel before */
        if (had && !menu && (h->db < ULTRA_WEAK_DB || (!locked && db < ULTRA_WEAK_DB))) {
            h->held = now;
            h->good = 0;
        } else if (!had) ultra_since(&h->picture, locked, now); /* once is enough: a weak one loses its sync all the time */
    } else {
        ultra_since(&h->good, locked && h->db >= ULTRA_GOOD_DB, now);
        if (now - h->held >= ULTRA_HOLD_US && h->good && now - h->good >= ULTRA_GOOD_US) {
            h->picture = h->good;
            h->held = 0;
        }
    }
    return h->held != 0;
}

#endif
