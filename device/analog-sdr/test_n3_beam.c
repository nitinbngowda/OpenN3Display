/* SPDX-License-Identifier: GPL-3.0-or-later */
/* n3_beam.h: when a field goes to VIDEO0 early, and what brings complete frames back. On Linux also the VSYNC
 * grid of n3_lcd_phase.h that it relies on. Built and run by tests/test_analog_native.py (suite beam). */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "n3_beam.h"

/* Always evaluated (side effects inside), also under -DNDEBUG. */
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

/* Field n ends 11.5 ms after a VSYNC, is decoded 2.1 ms later, and its first strip was sent 3.1 ms before its end. */
#define T0 100000000ull
static uint64_t vsync_at(uint32_t n) { return T0 + n * 16683ull; }
static uint64_t field_end(uint32_t n) { return vsync_at(n) + 11500; }

static void complete(beam_state *b, uint32_t n) { beam_field(b, n, 1, 1, field_end(n), field_end(n) + 2100); }

/* Field n up to the LCD; returns why it was not sent early. */
static beam_reason step(beam_state *b, uint32_t n, uint64_t vs, int queue_free)
{
    uint64_t deadline;
    const uint64_t now = field_end(n) - 3100;
    const beam_reason r = beam_decide(b, n, now, vs, queue_free, &deadline);
    if (r == BEAM_GO) {
        CHECK(deadline > field_end(n) + 2100 && deadline == vs + 16683 + BEAM_LAST_US);
        beam_sent(b, n);
        beam_done(b, now, field_end(n) + 3300, deadline, 1);
    }
    complete(b, n);
    return r;
}

/* A steady signal until Beam runs; returns the next field. */
static uint32_t started(beam_state *b)
{
    memset(b, 0, sizeof *b);
    uint32_t n = 1;
    while (step(b, n, vsync_at(n), 1) != BEAM_GO) { CHECK(n < 20); n++; }
    return n + 1;
}

static void test_entry(void)
{
    beam_state b;
    uint32_t n = started(&b);
    CHECK(n == 1 + 1 + BEAM_HEALTHY + BEAM_STABLE);   /* the first field starts the clock */
    for (; n < 500; n++) CHECK(step(&b, n, vsync_at(n), 1) == BEAM_GO);
    CHECK(b.fields == 500 - 1 - BEAM_HEALTHY - BEAM_STABLE && !b.count[BEAM_LATE] && b.margin_min > 5000);
    CHECK(b.early_sum / b.fields == 6400);
    beam_report_reset(&b);
    CHECK(!b.fields && !b.count[BEAM_WAIT] && step(&b, n, vsync_at(n), 1) == BEAM_GO);
}

/* The samples of two antennas come in 1 ms steps: fields 14.8 and 18.6 ms apart keep Beam, 11.5 ms does not. */
static void test_arrival(void)
{
    beam_state b;
    uint32_t n = started(&b);
    for (int k = 0; k < 200; k++, n++) {
        const uint64_t end = field_end(n) + (k % 2) * 1900 - 950;
        uint64_t deadline;
        CHECK(beam_decide(&b, n, end - 3100, vsync_at(n), 1, &deadline) == BEAM_GO && deadline > end + 2100 + 1200);
        beam_sent(&b, n);
        beam_done(&b, end - 3100, end + 3300, deadline, 1);
        beam_field(&b, n, 1, 1, end, end + 2100);
    }
    CHECK(!b.count[BEAM_LATE]);
    beam_field(&b, n, 1, 1, b.end + 11500, b.end + 11500 + 2100);
    CHECK(step(&b, n + 1, vsync_at(n + 1), 1) == BEAM_WAIT);
}

/* After any doubt: complete frames for BEAM_PAUSE fields, the last BEAM_STABLE of them good. */
static void test_fallback(void)
{
    beam_state b;
    uint32_t n = started(&b);
    CHECK(step(&b, n, 0, 1) == BEAM_PHASE);                      /* the LCD's pace is unknown */
    for (int i = 1; i < BEAM_PAUSE; i++) CHECK(step(&b, n + i, vsync_at(n + i), 1) == BEAM_WAIT);
    CHECK(step(&b, n + BEAM_PAUSE, vsync_at(n + BEAM_PAUSE), 1) == BEAM_GO);

    n = started(&b);                                             /* the pause is over, but the last field was bad */
    CHECK(step(&b, n, 0, 1) == BEAM_PHASE);
    for (int i = 1; i < BEAM_PAUSE; i++) (void)step(&b, n + i, i == BEAM_PAUSE - 1 ? 0 : vsync_at(n + i), 1);
    n += BEAM_PAUSE;
    for (int i = 1; i < BEAM_STABLE; i++, n++) CHECK(step(&b, n, vsync_at(n), 1) == BEAM_WAIT);
    CHECK(step(&b, n, vsync_at(n), 1) == BEAM_GO);

    uint64_t deadline;                                           /* the last strip would come after the scan */
    n = started(&b);
    CHECK(beam_decide(&b, n, field_end(n) - 10000, field_end(n) - 27532, 1, &deadline) == BEAM_PHASE);
    n = started(&b);
    CHECK(beam_decide(&b, n, field_end(n) + 14000, field_end(n) - 1000, 1, &deadline) == BEAM_GO);
    n = started(&b);
    CHECK(beam_decide(&b, n, field_end(n) + 14800, field_end(n) - 16683 + 1500, 1, &deadline) != BEAM_GO);
    n = started(&b);
    CHECK(beam_decide(&b, n, field_end(n) - 12500, field_end(n) - 27600, 1, &deadline) == BEAM_MARGIN && b.trouble == 1);
    n = started(&b);                                             /* a push this late can miss its VSYNC */
    CHECK(step(&b, n, field_end(n) - 3100 - (BEAM_PERIOD_US - BEAM_LATCH_US), 1) == BEAM_PHASE);
    CHECK(b.trouble == 1 && step(&b, n + 1, vsync_at(n + 1), 1) != BEAM_GO && b.trouble == 1);   /* once per fallback */

    /* A field that never came, and one drawn too late: a second of complete frames. */
    for (int drawn = 0; drawn < 2; drawn++) {
        n = started(&b);
        const uint64_t now = field_end(n) - 3100;
        CHECK(beam_decide(&b, n, now, vsync_at(n), 1, &deadline) == BEAM_GO);
        beam_sent(&b, n);
        beam_done(&b, now, deadline + 1000, deadline, drawn);
        CHECK(b.count[BEAM_LATE] == 1 && b.trouble == 1);
        complete(&b, n);
        uint32_t k = n + 1;
        while (step(&b, k, vsync_at(k), 1) != BEAM_GO) { CHECK(k < n + 80); k++; }
        CHECK(k - n >= 60);
    }

    /* A weak field, one that came at another time, and two missing ones each start the clock again. One missing field
     * does not, unless the next one is out of step. */
    for (int kind = 0; kind < 3; kind++) {
        n = started(&b);
        if (kind == 0) beam_field(&b, n, 0, 1, field_end(n), field_end(n) + 2100);
        if (kind == 2) beam_field(&b, n, 1, 1, field_end(n) + 5100, field_end(n) + 7200);
        CHECK(step(&b, n + 1, vsync_at(n + 1), 1) == BEAM_WAIT);
        CHECK(kind == 1 ? b.healthy == BEAM_HEALTHY : b.healthy <= 1);
    }
    n = started(&b);
    beam_field(&b, n + 1, 1, 1, field_end(n + 1) + 5100, field_end(n + 1) + 7200);
    CHECK(!b.healthy);
    n = started(&b);
    complete(&b, n + 2);
    CHECK(!b.healthy);
}

/* The receiver starts again and counts its fields from 1: a pause of its last run does not hold for the new one. */
static void test_restart(void)
{
    beam_state b;
    uint32_t n = started(&b);
    for (; n < 5000; n++) CHECK(step(&b, n, vsync_at(n), 1) == BEAM_GO);
    CHECK(step(&b, n, 0, 1) == BEAM_PHASE);
    uint32_t k = 1;
    for (;; k++) {
        const uint64_t end = field_end(n + 200 + k), vs = vsync_at(n + 200 + k);
        uint64_t deadline;
        if (beam_decide(&b, k, end - 3100, vs, 1, &deadline) == BEAM_GO) break;
        beam_field(&b, k, 1, 1, end, end + 2100);
        CHECK(k < 20);
    }
    CHECK(k == 1 + BEAM_HEALTHY + BEAM_STABLE);
}

/* Complete frames one refresh late never leave room: the 8th is left out, then the 16th after it, and so on. */
static void test_queue(void)
{
    beam_state b;
    memset(&b, 0, sizeof b);
    uint32_t n = 1, first = 0, out[4] = { 0 };
    int k = 0;
    for (; n < 80; n++) {
        const beam_reason r = step(&b, n, vsync_at(n), 0);
        CHECK(r == BEAM_WAIT || r == BEAM_QUEUE);
        if (r == BEAM_QUEUE && !first) first = n;
        if (beam_skip(&b, n)) out[k++] = n;
    }
    CHECK(k == 3 && out[0] == first + 7 && out[1] == first + 23 && out[2] == first + 55);

    /* With the queue empty after the field left out, the next one goes early and the count starts again. */
    memset(&b, 0, sizeof b);
    for (n = 1; step(&b, n, vsync_at(n), 0), !beam_skip(&b, n); n++) CHECK(n < 40);
    CHECK(step(&b, n + 1, vsync_at(n + 1), 1) == BEAM_GO && !b.need && !b.blocked);

    /* Frames shown because of a menu or a message are never left out. */
    CHECK(!beam_skip(&b, n + 2) && !beam_skip(&b, 0));
    /* A Beam field that arrived one refresh late: complete frames until the queue is empty. */
    n = started(&b);
    CHECK(step(&b, n, vsync_at(n), 0) == BEAM_QUEUE && step(&b, n + 1, vsync_at(n + 1), 1) == BEAM_WAIT);
}

/* replace: one busy queue costs no pause, a second one in a row does. Off it changes nothing. */
static void test_replace(void)
{
    beam_state b;
    uint32_t n = started(&b);
    b.replace = 1;
    for (int k = 0; k < 5; k++) {
        CHECK(step(&b, n, vsync_at(n), 0) == BEAM_GO && b.replaced == (uint32_t)k + 1u && !beam_skip(&b, n));
        for (n++; n % 7; n++) CHECK(step(&b, n, vsync_at(n), 1) == BEAM_GO);
    }
    CHECK(step(&b, n, vsync_at(n), 0) == BEAM_GO && step(&b, n + 1, vsync_at(n + 1), 0) == BEAM_QUEUE);
    for (int i = 2; i <= BEAM_PAUSE; i++) CHECK(step(&b, n + i, vsync_at(n + i), 1) == BEAM_WAIT);
    CHECK(step(&b, n + 1 + BEAM_PAUSE, vsync_at(n + 1 + BEAM_PAUSE), 1) == BEAM_GO && !b.count[BEAM_LATE]);
    beam_report_reset(&b);
    CHECK(!b.replaced && b.replace);

    n = started(&b);                                             /* no time left: replacing does not help */
    b.replace = 1;
    CHECK(step(&b, n, 0, 0) == BEAM_PHASE && !b.replaced);
    memset(&b, 0, sizeof b);                                     /* and never to begin with */
    b.replace = 1;
    for (n = 1; n < 20; n++) CHECK(step(&b, n, vsync_at(n), 0) != BEAM_GO);
}

/* A sudden change of light: `poor` fields from number 100 on with few sync pulses on time, their ends as punctual as
 * ever. VIDEO0 as seen on the goggles: at a VSYNC it takes the newest surface that came 1.1 ms before, and gives every
 * older one back. Ultra's phase: a field ends 1.7 ms before a VSYNC, complete frames are pushed 1.15 ms after its end.
 * missed: fields from number 100 on that the display thread, held up, never drew.
 * Returns the refreshes in 2 s that showed something older than Beam shows. *lost: fields never shown. */
static int light_step(int missed, int poor, int replace, int *lost, int *pause)
{
    beam_state b;
    memset(&b, 0, sizeof b);
    b.replace = replace;
    uint32_t queue[8], shown = 0;   /* fields pushed and not on the LCD yet */
    int held = 0, late = 0;
    *lost = *pause = 0;
    for (uint32_t n = 1; n < 220; n++) {
        if (n >= 100 && n < 100u + (uint32_t)missed) { ++*pause; late++; continue; }
        const uint64_t end = T0 + n * 16683ull, vs = end + 1700, now = end - 3100;
        const int locked = !(n > 100 && n <= 100u + (uint32_t)poor);          /* of the field before this one */
        const int good = !(n >= 100 && n < 100u + (uint32_t)poor);
        uint64_t deadline;
        int early = beam_sync(&b, locked) &&
                    beam_decide(&b, n, now, vs - 16683, held == 0, &deadline) == BEAM_GO;
        if (early) {
            queue[held++] = n;
            beam_sent(&b, n);
            beam_done(&b, now, end + 1250, deadline, 1);
        }
        beam_field(&b, n, 1, good, end, end + 1150);
        if (n > 40 && !early) ++*pause;
        /* the VSYNC 1.7 ms after the end: what was pushed until 1.1 ms before it */
        if (held) {
            if (n > 40) *lost += (int)(queue[held - 1] - shown) - 1;
            shown = queue[held - 1];
            held = 0;
        }
        if (n > 40 && shown != n) late++;
        if (!early && !beam_skip(&b, n)) queue[held++] = n;                    /* 0.55 ms before the VSYNC: too late for it */
        CHECK(held < 8);
    }
    CHECK(!b.count[BEAM_LATE] && b.sent == 219);   /* and Beam runs again */
    return late;
}

static void test_light(void)
{
    int lost, pause;
    CHECK(light_step(0, 0, 1, &lost, &pause) == 0 && !lost && !pause);
    CHECK(light_step(0, 1, 1, &lost, &pause) == 0 && !lost && !pause);            /* was 20 fields, 0.33 s */
    const int three = light_step(0, 3, 1, &lost, &pause);
    printf("light step, 3 poor fields: %d refreshes late, %d fields paused, %d not shown\n", three, pause, lost);
    CHECK(three <= 15 && lost == 1);
    const int without = light_step(0, 3, 0, &lost, &pause);                       /* no_beam_replace: waits for the queue */
    printf("  without replace: %d late, %d paused, %d not shown\n", without, pause, lost);
    CHECK(without == three + BEAM_SKIP_FIRST && lost == 1);

    const int one = light_step(1, 0, 1, &lost, &pause);
    printf("one field never drawn: %d refreshes late, %d fields paused\n", one, pause);
    CHECK(one <= 4 && pause <= 4);                                             /* was 14 */

    /* Two poor fields in a row end Beam, and so does one before it has settled. */
    beam_state b;
    uint32_t n = started(&b);
    beam_field(&b, n, 1, 0, field_end(n), field_end(n) + 2100);
    CHECK(b.healthy == BEAM_HEALTHY && beam_sync(&b, 0));
    beam_field(&b, n + 1, 1, 0, field_end(n + 1), field_end(n + 1) + 2100);
    CHECK(!b.healthy && !beam_sync(&b, 0) && step(&b, n + 2, vsync_at(n + 2), 1) == BEAM_WAIT);
    /* A poor field that also ends at another time is no field to count on. */
    n = started(&b);
    beam_field(&b, n, 1, 0, field_end(n) + 5100, field_end(n) + 7200);
    CHECK(!b.healthy && !beam_sync(&b, 0));
    /* The queue stays busy: one try, then complete frames as before. */
    n = started(&b);
    b.replace = 1;
    beam_field(&b, n, 0, 1, field_end(n), field_end(n) + 2100);
    int go = 0;
    for (uint32_t k = n + 1; k < n + 50; k++) go += step(&b, k, vsync_at(k), 0) == BEAM_GO;
    CHECK(go == 1);
}

/* beam_pace(). The slack is what the LCD's place leaves (lead: us, more is earlier), less what each field comes late. */
typedef struct { int lead, most, steps, late; } paced;
static paced pace_run(beam_pacer *p, int lead, int seconds, int jitter, double drift)
{
    paced r = { lead, lead, 0, 0 };
    double at = lead;
    for (int i = 0; i < seconds * 60; i++) {
        at += drift / 3600.0;                                    /* us a minute by which the camera slows the fields */
        const int slack = 3500 - (int)at - (jitter && i % 97 == 0 ? jitter : 0);
        const int us = beam_pace(p, slack);
        CHECK(abs(us) <= BEAM_STEP_MAX_US);
        if (us) { r.steps++; at -= us; }
        r.late += slack < 0;
        if ((int)at > r.most) r.most = (int)at;
    }
    r.lead = (int)at;
    return r;
}

static void test_pace(void)
{
    beam_pacer p = {0};
    paced r = pace_run(&p, 0, 60, 0, 0);                         /* even fields: earlier until 1.3 to 2.3 ms are left, and no more */
    CHECK(r.steps == 1 && r.lead == 2000 && !r.late);
    r = pace_run(&p, r.lead, 1800, 0, 0);
    CHECK(!r.steps && !r.late);

    r = pace_run(&p, r.lead, 120, 2500, 0);                      /* a camera with uneven fields: later within a second or so */
    CHECK(r.steps >= 1 && r.steps <= 3 && r.lead <= 700 && r.late <= 5);
    r = pace_run(&p, r.lead, 1800, 2500, 0);
    CHECK(!r.steps && !r.late);
    r = pace_run(&p, r.lead, 700, 0, 0);                         /* and even again */
    CHECK(r.lead >= 1200 && !r.late);

    p = (beam_pacer){0};                                         /* a drift of 0.42 ms a minute, as measured, either way */
    r = pace_run(&p, 1500, 1800, 0, 420);
    printf("pace, 30 min of drift: %d steps, %d late\n", r.steps, r.late);
    CHECK(r.steps <= 14 && !r.late);
    p = (beam_pacer){0};
    r = pace_run(&p, 1500, 1800, 0, -420);
    CHECK(r.steps <= 14 && !r.late && r.lead > 700);

    p = (beam_pacer){0};                                         /* unevenness that comes and goes: the tries get rarer */
    int steps = 0, lead = 2200;
    for (int i = 0; i < 40; i++) {
        r = pace_run(&p, lead, 45, i % 2 ? 0 : 2500, 0);
        lead = r.lead;
        steps += r.steps;
    }
    printf("pace, uneven every other 45 s for 30 min: %d steps, wait %u s\n", steps, p.wait);
    CHECK(steps <= 40);
}

/* Ultra gives way to Standard on a weak signal: 10 ms steps, returns the time at which ultra_held() became want (0: never). */
static uint64_t hold_run(ultra_hold *h, uint64_t *now, uint64_t us, int locked, int db, int menu, int want)
{
    uint64_t at = 0;
    for (const uint64_t end = *now + us; *now < end; *now += 10000)
        if (ultra_held(h, 5, locked, db, menu, *now) == want && !at) at = *now;
    return at;
}

static void test_hold(void)
{
    enum { S = 1000000 };
    ultra_hold h = {0};
    uint64_t now = T0;
    CHECK(!hold_run(&h, &now, 10 * S, 0, -80, 0, 1));            /* never had a picture: nothing to give up */
    CHECK(!hold_run(&h, &now, 10 * S, 1, -40, 0, 1));
    CHECK(!hold_run(&h, &now, 1 * S, 0, -62, 0, 1));             /* the sync broke with enough signal */
    CHECK(!hold_run(&h, &now, 5 * S, 1, -60, 0, 1));
    CHECK(!hold_run(&h, &now, 1 * S, 0, -70, 1, 1));             /* the menu is open: perhaps another antenna */
    CHECK(!hold_run(&h, &now, 5 * S, 1, -60, 0, 1));
    uint64_t from = now;
    CHECK(hold_run(&h, &now, 10000, 0, -63, 0, 1) == from);      /* the first loss of sync */
    CHECK(hold_run(&h, &now, 60 * S, 1, -50, 0, 0) == from + 30 * S); /* good at once: after 30 s */
    from = now;
    const uint64_t weak = hold_run(&h, &now, 10 * S, 1, -65, 0, 1); /* weak with the sync still there */
    CHECK(weak > from + 1 * S && weak < from + 5 * S);
    CHECK(!hold_run(&h, &now, 120 * S, 1, -62, 0, 0));           /* not good enough to go back */
    for (int i = 0; i < 30; i++)                                  /* the sync comes and goes */
        CHECK(!hold_run(&h, &now, 2 * S, 1, -50, 0, 0) && !hold_run(&h, &now, 10000, 0, -50, 0, 0));
    from = now;
    CHECK(hold_run(&h, &now, 10 * S, 1, -50, 0, 0) == from + 3 * S);
    CHECK(!hold_run(&h, &now, 5 * S, 1, -50, 0, 1));
    for (int i = 0; i < 10; i++)                                  /* short dips, -61 dB on average */
        CHECK(!hold_run(&h, &now, S / 2, 1, -64, 0, 1) && !hold_run(&h, &now, S / 2, 1, -58, 0, 1));
    CHECK(hold_run(&h, &now, 2 * S, 1, -70, 0, 1));
    h = (ultra_hold){0};
    CHECK(!hold_run(&h, &now, 5 * S, 1, -55, 0, 1));
    uint64_t jumps = 0;                                           /* seen on the goggles: never a second below -62 dB */
    for (int i = 0; i < 20 && !jumps; i++) {
        static const int db[5] = { -68, -61, -66, -59, -70 };
        jumps = hold_run(&h, &now, S / 2, 1, db[i % 5], 0, 1);
    }
    CHECK(jumps);
    h = (ultra_hold){0};                                          /* a weak picture loses its sync for moments: the first */
    CHECK(!hold_run(&h, &now, 5 * S, 1, -55, 0, 1));              /* loss came with enough signal, then one every second */
    CHECK(!hold_run(&h, &now, 10000, 0, -60, 0, 1));
    jumps = 0;
    for (int i = 0; i < 8 && !jumps; i++) {
        jumps = hold_run(&h, &now, S, 1, -67, 0, 1);
        if (!jumps) CHECK(!hold_run(&h, &now, 10000, 0, -62, 0, 1) || i > 1);
    }
    CHECK(jumps);
    CHECK(!ultra_held(&h, 6, 1, -70, 0, now));                    /* another channel starts over */
}

#ifdef __linux__
#include <fcntl.h>
#include <signal.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
static uint64_t fake_now;
static uint64_t now_us(void) { return fake_now; }
#include "n3_lcd_phase.h"

/* The VSYNC callbacks as the N3 gives them: now and then one is stamped over 1 ms off. */
static void test_vsync_grid(void)
{
    static n3_lcd_shared s;
    CHECK(!n3_lcd_last_vsync(T0));                               /* no watcher */
    n3_lcd = &s;
    CHECK(!n3_lcd_last_vsync(T0));                               /* no VSYNC yet */
    beam_state b;
    memset(&b, 0, sizeof b);
    uint32_t sent = 0, n = 1;
    for (; n < 600; n++) {
        n3_lcd_stamp(s.vsync, &s.vs_index, vsync_at(n) - (n % 4 ? 0 : 1600));   /* as injected on the N3 */
        const uint64_t at = field_end(n) - 3100, vs = n3_lcd_last_vsync(at);
        if (n > 40) CHECK(vs > vsync_at(n) - 700 && vs < vsync_at(n) + 300);
        sent += step(&b, n, vs, 1) == BEAM_GO;
        if (n == 60) sent = 0;
    }
    CHECK(sent == 599 - 60);
    CHECK(!n3_lcd_last_vsync(vsync_at(n) + 700000));             /* the callbacks stopped */

    /* Around a timing change: not until only VSYNCs of the new timing count, and a change withdraws it. */
    CHECK(!n3_lcd_beam_ready(T0));
    s.beam_since = T0;
    CHECK(!n3_lcd_beam_ready(T0 + 600000) && n3_lcd_beam_ready(T0 + N3_LCD_SETTLE_US + 1));
    n3_lcd_req r = { 0 };
    fake_now = T0 + 5000000;
    (void)n3_lcd_apply(-1, &r);
    CHECK(!n3_lcd_beam_ready(fake_now) && n3_lcd_quiet());

    /* The phase asked for changes at once at 60 Hz, and only with the menu closed at 59.94 Hz. */
    n3_lcd_want_beam(1, 1);
    CHECK(s.beam == 1);
    s.owned = 1;
    n3_lcd_want_beam(0, 1);
    CHECK(s.beam == 1);
    n3_lcd_want_beam(0, 0);
    CHECK(s.beam == 0);
    s.good = 1;
    s.put_index = 0;
    n3_lcd_submitted(5, 7);
    s.beam = 1;
    n3_lcd_submitted(5, 7);
    CHECK(s.push[0] == 5 && s.push[1] == 7);
}
#endif

int main(void)
{
    test_entry();
    test_arrival();
    test_fallback();
    test_restart();
    test_queue();
    test_replace();
    test_pace();
    test_light();
    test_hold();
#ifdef __linux__
    test_vsync_grid();
#endif
    puts("beam: ok");
    return 0;
}
