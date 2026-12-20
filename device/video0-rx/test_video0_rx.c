/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * test_video0_rx.c — Host unit test for v0_link.h (latest-frame mailbox, IDR
 * gate, back-channel codec, reconnect session policy, sender pacer and IDR
 * policy, oversize AU policy). Builds with any host C compiler; no Android
 * headers. The socket-level framing loop is tested in test_video0_rx_framing.c.
 *
 * License: GPL-3.0-or-later, see LICENSE.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "v0_link.h"

static int g_fail = 0;
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); g_fail++; } } while (0)

/* ------------------------------------------------------------ back-channel */
static void test_backchannel(void)
{
    v0_bc_parser_t p;
    v0_bc_parser_init(&p);
    uint8_t m[V0_BC_LEN];
    v0_bc_encode(m, V0_BC_HELLO, V0_BC_VERSION);
    CHECK(m[0] == 'N' && m[1] == '3' && m[2] == 'H' && m[3] == 1);
    CHECK(v0_bc_feed(&p, m, 4) == 0);
    CHECK(p.hello_version == 1);

    /* Split across reads, junk in front, a stray 'N' before a real message, an
     * unknown type in the middle. */
    const uint8_t stream[] = { 0x00, 0xFF, 'N', 'N', '3', 'I', 2, 'N', '3', 'Z', 9, 'N', '3', 'I', 3 };
    unsigned total = 0;
    for (size_t i = 0; i < sizeof stream; i++) total += v0_bc_feed(&p, &stream[i], 1);
    CHECK(total == 2);
    CHECK(p.idr_requests == 2);
    CHECK(p.junk_bytes == 3);
    CHECK(p.n == 0);

    /* Bulk feed of many requests. */
    uint8_t bulk[40];
    for (int i = 0; i < 10; i++) v0_bc_encode(bulk + 4 * i, V0_BC_IDR, V0_IDR_REASON_DROP);
    CHECK(v0_bc_feed(&p, bulk, sizeof bulk) == 10);
    CHECK(v0_bc_feed(&p, NULL, 0) == 0);
}

/* ------------------------------------------------------------- AU classifier */
static void test_au_kind(void)
{
    const uint8_t idr[] = { 0, 0, 0, 1, 0x09, 0x10, 0, 0, 0, 1, 0x67, 0x42, 0, 0, 0, 1, 0x68, 0xCE,
                            0, 0, 1, 0x65, 0x88, 0x84 };
    const uint8_t p[] = { 0, 0, 0, 1, 0x09, 0x30, 0, 0, 0, 1, 0x41, 0x9A, 0x00 };
    const uint8_t sps_only[] = { 0, 0, 0, 1, 0x67, 0x42, 0, 0, 0, 1, 0x68, 0xCE };
    const uint8_t sei_then_p[] = { 0, 0, 1, 0x06, 0x05, 0x01, 0, 0, 1, 0x21, 0x00 };
    const uint8_t trunc[] = { 0, 0, 0, 1 };
    CHECK(v0_au_kind(idr, sizeof idr) == V0_AU_IDR);
    CHECK(v0_au_kind(p, sizeof p) == V0_AU_NONIDR);
    CHECK(v0_au_kind(sps_only, sizeof sps_only) == V0_AU_UNKNOWN);
    CHECK(v0_au_kind(sei_then_p, sizeof sei_then_p) == V0_AU_NONIDR);
    CHECK(v0_au_kind(trunc, sizeof trunc) == V0_AU_UNKNOWN);
    CHECK(v0_au_kind(NULL, 100) == V0_AU_UNKNOWN);
    CHECK(v0_au_kind(idr, 0) == V0_AU_UNKNOWN);
    /* Random noise never reads out of bounds (checked under sanitizers too). */
    uint8_t noise[257];
    unsigned seed = 12345u;
    for (int round = 0; round < 2000; round++) {
        size_t n = (size_t)(seed % sizeof noise);
        for (size_t i = 0; i < n; i++) {
            seed = seed * 1103515245u + 12345u;
            noise[i] = (uint8_t)((seed >> 16) & 3u ? (seed >> 8) : 0);
        }
        int k = v0_au_kind(noise, n);
        CHECK(k == V0_AU_UNKNOWN || k == V0_AU_IDR || k == V0_AU_NONIDR);
    }
}

static void test_au_kind_hevc(void)
{
    /* VPS + SPS + PPS + IDR_W_RADL (type 19 -> header byte 0x26). */
    const uint8_t irap[] = { 0, 0, 0, 1, 0x40, 0x01, 0, 0, 0, 1, 0x42, 0x01,
                             0, 0, 0, 1, 0x44, 0x01, 0, 0, 1, 0x26, 0x01, 0xAB };
    const uint8_t trail[] = { 0, 0, 0, 1, 0x02, 0x01, 0xAA, 0x55 };
    const uint8_t params_only[] = { 0, 0, 0, 1, 0x40, 0x01, 0, 0, 0, 1, 0x42, 0x01 };
    const uint8_t cra[] = { 0, 0, 1, 0x2A, 0x01, 0x80 };
    CHECK(v0_au_kind_hevc(irap, sizeof irap) == V0_AU_IDR);
    CHECK(v0_au_kind_hevc(cra, sizeof cra) == V0_AU_IDR);
    CHECK(v0_au_kind_hevc(trail, sizeof trail) == V0_AU_NONIDR);
    CHECK(v0_au_kind_hevc(params_only, sizeof params_only) == V0_AU_UNKNOWN);
    CHECK(v0_au_kind_hevc(NULL, 100) == V0_AU_UNKNOWN);
    CHECK(v0_au_kind_hevc(irap, 0) == V0_AU_UNKNOWN);
}

/* ------------------------------------------------------------------ IDR gate */
static void test_gate(void)
{
    const uint64_t IV = 500000;
    v0_gate_t g;
    uint64_t t = 1000000;
    v0_gate_reset(&g, t);
    /* New session: the connection is the implicit request; nothing goes out yet. */
    CHECK(v0_gate_want_request(&g, t + 1000, IV) == 0);
    CHECK(v0_gate_admit(&g, V0_AU_NONIDR) == 0);           /* P before IDR: discarded */
    CHECK(v0_gate_admit(&g, V0_AU_UNKNOWN) == 1);          /* parameter sets pass     */
    /* No IDR within the interval: explicit request, then rate limited. */
    CHECK(v0_gate_want_request(&g, t + IV, IV) == V0_IDR_REASON_CONNECT);
    CHECK(v0_gate_want_request(&g, t + IV + 10, IV) == 0);
    CHECK(v0_gate_admit(&g, V0_AU_IDR) == 1);
    CHECK(g.awaiting_idr == 0);
    CHECK(v0_gate_admit(&g, V0_AU_NONIDR) == 1);
    CHECK(v0_gate_want_request(&g, t + 10 * IV, IV) == 0);  /* healthy: silent */
    CHECK(g.discarded == 1);

    /* A dropped AU breaks the chain: request at once, discard P until IDR. */
    t += 20 * IV;
    v0_gate_on_loss(&g, V0_IDR_REASON_DROP, t, IV);
    CHECK(v0_gate_want_request(&g, t, IV) == V0_IDR_REASON_DROP);
    CHECK(v0_gate_admit(&g, V0_AU_NONIDR) == 0);
    CHECK(v0_gate_admit(&g, V0_AU_NONIDR) == 0);
    CHECK(v0_gate_want_request(&g, t + IV / 2, IV) == 0);
    /* A second loss inside the same run does not bypass the rate limit. */
    v0_gate_on_loss(&g, V0_IDR_REASON_SUBMIT, t + IV / 2, IV);
    CHECK(v0_gate_want_request(&g, t + IV / 2 + 1, IV) == 0);
    CHECK(v0_gate_want_request(&g, t + IV, IV) == V0_IDR_REASON_SUBMIT);
    CHECK(v0_gate_admit(&g, V0_AU_IDR) == 1);
    CHECK(v0_gate_admit(&g, V0_AU_NONIDR) == 1);
    CHECK(g.discarded == 3);
    CHECK(g.losses == 2);

    /* Decoder error: ask once, but keep decoding (nothing to gate). */
    t += 10 * IV;
    v0_gate_on_decode_error(&g);
    CHECK(v0_gate_want_request(&g, t, IV) == V0_IDR_REASON_DECODE_ERR);
    CHECK(v0_gate_admit(&g, V0_AU_NONIDR) == 1);
    CHECK(v0_gate_want_request(&g, t + 2 * IV, IV) == 0);
}

/* ------------------------------------------ latest-frame mailbox simulation */
#define POOL 8
typedef struct {
    int owner[POOL];      /* 0 = decoder, 1 = mailbox, 2 = display FIFO */
    int fifo[POOL];
    int fifo_n;
    long frame_of[POOL];  /* decode sequence number currently in buffer */
    long last_shown;
    long shown, returned, decoded;
    v0_mbox_t mb;
    int max_queued;
} sim_t;

static void sim_return(sim_t *s, int idx)
{
    CHECK(s->owner[idx] != 0);
    s->owner[idx] = 0;
    s->returned++;
}

static void sim_drain(sim_t *s)
{
    while (v0_mbox_has(&s->mb) && v0_present_room(s->fifo_n, s->max_queued)) {
        int idx = v0_mbox_take(&s->mb);
        CHECK(s->owner[idx] == 1);
        s->owner[idx] = 2;
        s->fifo[s->fifo_n++] = idx;
    }
}

static void sim_offer(sim_t *s, int idx)
{
    CHECK(s->owner[idx] == 0);
    s->owner[idx] = 1;
    int ev = v0_mbox_put(&s->mb, idx);
    if (ev >= 0) {
        CHECK(s->frame_of[ev] < s->frame_of[idx]);  /* only older frames are superseded */
        sim_return(s, ev);
    }
    sim_drain(s);
}

static void sim_pop(sim_t *s)
{
    if (s->fifo_n == 0) return;
    int idx = s->fifo[0];
    memmove(s->fifo, s->fifo + 1, sizeof(int) * (size_t)(s->fifo_n - 1));
    s->fifo_n--;
    CHECK(s->frame_of[idx] > s->last_shown);        /* decode order preserved */
    s->last_shown = s->frame_of[idx];
    s->shown++;
    sim_return(s, idx);
    sim_drain(s);
}

static int sim_free_buf(sim_t *s)
{
    for (int i = 0; i < POOL; i++) if (s->owner[i] == 0) return i;
    return -1;
}

static void test_mailbox(void)
{
    sim_t s;
    memset(&s, 0, sizeof s);
    v0_mbox_init(&s.mb);
    s.max_queued = 2;
    s.last_shown = -1;
    CHECK(v0_mbox_take(&s.mb) == -1);

    /* Burst of 6 decoded frames while the display does not pop: FIFO takes 2,
     * the mailbox keeps only the newest of the rest. */
    for (long f = 0; f < 6; f++) {
        int b = sim_free_buf(&s);
        CHECK(b >= 0);
        s.frame_of[b] = f;
        s.decoded++;
        sim_offer(&s, b);
    }
    CHECK(s.fifo_n == 2);
    CHECK(v0_mbox_has(&s.mb));
    CHECK(s.frame_of[s.mb.idx] == 5);                 /* newest wins */
    sim_pop(&s);                                      /* shows frame 0, parks 5 into FIFO */
    sim_pop(&s);                                      /* frame 1 */
    sim_pop(&s);                                      /* frame 5: 2,3,4 were superseded */
    CHECK(s.last_shown == 5);
    CHECK(s.returned == s.decoded);                   /* nothing leaked */

    /* Long randomized run: decoder faster than display, bursts and gaps. */
    unsigned seed = 777u;
    long f = 6;
    for (int step = 0; step < 200000; step++) {
        seed = seed * 1664525u + 1013904223u;
        if ((seed >> 24) % 3 != 0) {
            int b = sim_free_buf(&s);
            if (b >= 0) {
                s.frame_of[b] = f++;
                s.decoded++;
                sim_offer(&s, b);
            }
        }
        if ((seed >> 16) % 4 == 0) sim_pop(&s);
        CHECK(s.fifo_n <= s.max_queued);
    }
    while (s.fifo_n) sim_pop(&s);
    CHECK(!v0_mbox_has(&s.mb));
    CHECK(s.returned == s.decoded);
    for (int i = 0; i < POOL; i++) CHECK(s.owner[i] == 0);
    CHECK(s.shown > 0 && s.shown < s.decoded);

    CHECK(v0_present_room(100, 0) == 1);               /* 0 = unbounded */
    CHECK(v0_present_room(3, 3) == 0);
}

/* --------------------------------------------------------- session / reconnect */
static void test_session(void)
{
    v0_sess_t s;
    int w = -1;
    uint64_t t = 5000000;
    v0_sess_init(&s, t, 60000);
    CHECK(v0_sess_next(&s, t, 0, 0, 1, 500, &w) == V0_ACT_ACCEPT_WAIT && w == 500);
    CHECK(v0_sess_next(&s, t + 59999700ULL, 0, 0, 1, 500, &w) == V0_ACT_ACCEPT_WAIT && w == 1);
    CHECK(v0_sess_next(&s, t + 60000000ULL, 0, 0, 1, 500, &w) == V0_ACT_RESTORE_EXIT);
    CHECK(v0_sess_next(&s, t + 60000000ULL, 0, 0, 0, 500, &w) == V0_ACT_EXIT_NO_RESTORE);

    v0_sess_on_accept(&s);
    CHECK(s.state == V0_SESS_ACTIVE && s.sessions == 1 && s.reconnects == 0);
    t += 1000000;
    v0_sess_on_client_gone(&s, t, 3000);
    CHECK(s.state == V0_SESS_GRACE);
    CHECK(v0_sess_next(&s, t + 2900000, 0, 0, 1, 500, &w) == V0_ACT_ACCEPT_WAIT && w == 100);
    v0_sess_on_accept(&s);                            /* came back within grace */
    CHECK(s.sessions == 2 && s.reconnects == 1);
    v0_sess_on_client_gone(&s, t, 3000);
    CHECK(v0_sess_next(&s, t + 3000000, 0, 0, 1, 500, &w) == V0_ACT_RESTORE_EXIT);
    /* Zero grace: restore immediately. */
    v0_sess_on_client_gone(&s, t, 0);
    CHECK(v0_sess_next(&s, t, 0, 0, 1, 500, &w) == V0_ACT_RESTORE_EXIT);
    /* Stop by signal: the host restores; never self-restore. */
    CHECK(v0_sess_next(&s, t, 1, 1, 1, 500, &w) == V0_ACT_EXIT_NO_RESTORE);
    CHECK(v0_sess_next(&s, t, 1, 0, 1, 500, &w) == V0_ACT_RESTORE_EXIT);
}

/* -------------------------------------------------------------- sender pacer */
static long run_pacer(int max_fps, int refresh_hz, long *stale)
{
    v0_pace_t p;
    v0_pace_init(&p, max_fps);
    const uint64_t period = 1000000ULL / (uint64_t)refresh_hz;
    uint64_t next_arrival = 0;
    long latest = -1, pending = -1, encoded = 0, frame = 0;
    *stale = 0;
    for (uint64_t t = 0; t < 1000000ULL; t += 50) {
        if (t >= next_arrival) {
            latest = frame++;
            pending = latest;                          /* newer capture replaces held one */
            next_arrival += period;
        }
        if (pending >= 0 && v0_pace_ready(&p, t)) {
            if (pending != latest) (*stale)++;
            v0_pace_mark(&p, t);
            pending = -1;
            encoded++;
        } else if (pending >= 0) {
            CHECK(v0_pace_wait_ms(&p, t) > 0);
        }
    }
    return encoded;
}

/* The sender's real loop: AcquireNextFrame wakes it only when a capture arrives
 * (its short timeouts do not fire in between), and each encode blocks it. Counts
 * encodes per second over 10 s. */
static long run_pacer_vblank(int max_fps, int refresh_hz, uint64_t encode_us, uint64_t *min_gap)
{
    v0_pace_t p;
    v0_pace_init(&p, max_fps);
    uint64_t busy_until = 0, prev = 0;
    long encoded = 0;
    *min_gap = UINT64_MAX;
    for (long i = 0; i < 10L * refresh_hz; ++i) {
        uint64_t t = (uint64_t)i * 1000000ULL / (uint64_t)refresh_hz;
        if (t < busy_until) t = busy_until;
        if (!v0_pace_ready(&p, t)) continue;
        v0_pace_mark(&p, t);
        if (encoded && t - prev < *min_gap) *min_gap = t - prev;
        prev = t;
        busy_until = t + encode_us;
        encoded++;
    }
    return encoded / 10;
}

static void test_pacer(void)
{
    long stale = 0;
    long n = run_pacer(60, 144, &stale);
    CHECK(n >= 57 && n <= 61);
    CHECK(stale == 0);                                 /* always the newest capture */
    n = run_pacer(60, 60, &stale);
    CHECK(n >= 58 && n <= 61);
    n = run_pacer(0, 144, &stale);                     /* uncapped */
    CHECK(n >= 143 && n <= 145);
    n = run_pacer(120, 240, &stale);
    CHECK(n >= 117 && n <= 121);
    /* Bench, 2026-12-14: a 144 Hz desktop gave 50 fps at --max-fps 60 and 72 at 120,
     * because ordinary capture lateness restarted the cadence. */
    static const int hz[] = { 60, 75, 120, 144, 165, 240 };
    static const int caps[] = { 30, 60, 90, 120 };
    static const uint64_t enc[] = { 0, 1500, 4000 };
    for (unsigned h = 0; h < sizeof hz / sizeof *hz; ++h)
        for (unsigned k = 0; k < sizeof caps / sizeof *caps; ++k)
            for (unsigned e = 0; e < sizeof enc / sizeof *enc; ++e) {
                uint64_t gap;
                long want = caps[k] < hz[h] ? caps[k] : hz[h];
                n = run_pacer_vblank(caps[k], hz[h], enc[e], &gap);
                if (n < want - 2 || n > want + 1)
                    fprintf(stderr, "pacer: %d Hz cap %d encode %u us -> %ld fps\n",
                            hz[h], caps[k], (unsigned)enc[e], n);
                CHECK(n >= want - 2 && n <= want + 1);
            }
    /* A real gap restarts the cadence: no catch-up burst. */
    v0_pace_t g;
    v0_pace_init(&g, 60);
    v0_pace_mark(&g, 1000000);
    v0_pace_mark(&g, 2000000);
    CHECK(!v0_pace_ready(&g, 2010000) && v0_pace_ready(&g, 2016700));
    fprintf(stderr, "pacer: caps hold on 60-240 Hz desktops\n");
}

/* ---------------------------------------------------------- sender IDR policy */
static void encode_n(v0_idr_policy_t *p, int n, int *idrs)
{
    for (int i = 0; i < n; i++) {
        int f = v0_idr_should_force(p);
        v0_idr_on_encoded(p, f, f);   /* NVENC emits an IDR exactly when forced */
        *idrs += f;
    }
}

static void test_idr_policy(void)
{
    v0_idr_policy_t p;
    int idrs = 0;
    v0_idr_init(&p, 120, 0);
    CHECK(v0_idr_should_force(&p));                    /* first frame */
    encode_n(&p, 360, &idrs);
    CHECK(idrs == 3);                                  /* legacy receiver: every 120 */

    v0_idr_on_hello(&p);
    idrs = 0;
    encode_n(&p, 5000, &idrs);
    CHECK(idrs == 0);                                  /* back-channel: on demand only */
    v0_idr_on_request(&p);
    encode_n(&p, 10, &idrs);
    CHECK(idrs == 1);
    v0_idr_on_request(&p);
    v0_idr_on_request(&p);                             /* coalesced */
    encode_n(&p, 10, &idrs);
    CHECK(idrs == 2);

    v0_idr_on_connect(&p);                             /* reconnect */
    CHECK(p.peer_backchannel == 0);
    CHECK(v0_idr_should_force(&p));
    idrs = 0;
    encode_n(&p, 1, &idrs);
    CHECK(idrs == 1);

    v0_idr_init(&p, 120, 1800);                        /* safety refresh with back-channel */
    v0_idr_on_hello(&p);
    idrs = 0;
    encode_n(&p, 3601, &idrs);
    CHECK(idrs == 3);                                  /* frames 0, 1800, 3600 */
}

/* --------------------------------------------- sender oversize AU policy */
static void test_oversize_policy(void)
{
    CHECK(V0_MAX_AU_BYTES == 1048576u);
    CHECK(V0_HARD_CAP_AU_BYTES == 16u * 1048576u);
    CHECK(V0_HARD_CAP_AU_BYTES > V0_MAX_AU_BYTES);

    v0_oversize_t o;
    v0_oversize_init(&o);
    int changed = -1;
    CHECK(o.qp_floor == V0_QP_FLOOR_BASE);
    CHECK(v0_oversize_check(&o, 0, &changed) == 1 && changed == 0);
    CHECK(v0_oversize_check(&o, V0_MAX_AU_BYTES, &changed) == 1 && changed == 0);
    for (int i = 0; i < 5000; i++) v0_oversize_check(&o, 1000, &changed);
    CHECK(o.qp_floor == V0_QP_FLOOR_BASE && o.skipped == 0); /* never relaxes below base */

    /* Each oversize AU is skipped and raises the floor one step. */
    CHECK(v0_oversize_check(&o, V0_MAX_AU_BYTES + 1, &changed) == 0 && changed == 1);
    CHECK(o.qp_floor == V0_QP_FLOOR_BASE + V0_QP_FLOOR_STEP);
    CHECK(o.skipped == 1);

    /* A run of oversize AUs ends at the top floor: no endless escalation. */
    int steps = 0;
    while (o.qp_floor < V0_QP_FLOOR_MAX && steps < 100) {
        v0_oversize_check(&o, 5u * V0_MAX_AU_BYTES, &changed);
        steps++;
    }
    CHECK(o.qp_floor == V0_QP_FLOOR_MAX);
    CHECK(steps <= (V0_QP_FLOOR_MAX - V0_QP_FLOOR_BASE) / V0_QP_FLOOR_STEP + 1);
    CHECK(v0_oversize_check(&o, 5u * V0_MAX_AU_BYTES, &changed) == 0 && changed == 0);

    /* The floor relaxes one step per V0_QP_RELAX_FRAMES clean frames. */
    for (uint32_t i = 1; i < V0_QP_RELAX_FRAMES; i++) {
        CHECK(v0_oversize_check(&o, 2000, &changed) == 1);
        if (changed) break;
    }
    CHECK(o.qp_floor == V0_QP_FLOOR_MAX);
    CHECK(v0_oversize_check(&o, 2000, &changed) == 1 && changed == 1);
    CHECK(o.qp_floor == V0_QP_FLOOR_MAX - V0_QP_FLOOR_STEP);

    /* An oversize AU in the middle restarts the clean count. */
    for (uint32_t i = 0; i < V0_QP_RELAX_FRAMES - 1; i++) v0_oversize_check(&o, 2000, &changed);
    int before = o.qp_floor;
    v0_oversize_check(&o, V0_MAX_AU_BYTES + 1, &changed);
    CHECK(o.qp_floor == (before + V0_QP_FLOOR_STEP > V0_QP_FLOOR_MAX ? V0_QP_FLOOR_MAX : before + V0_QP_FLOOR_STEP));
    CHECK(o.clean_frames == 0);

    /* Relaxing all the way back stops at the base. */
    for (int i = 0; i < 20 * V0_QP_RELAX_FRAMES; i++) v0_oversize_check(&o, 10, &changed);
    CHECK(o.qp_floor == V0_QP_FLOOR_BASE);
}

static void test_ratelog(void)
{
    v0_ratelog_t r;
    v0_ratelog_init(&r);
    CHECK(v0_ratelog_ok(&r, 5, 1000000));          /* first event always logs */
    CHECK(!v0_ratelog_ok(&r, 10, 1000000));
    CHECK(!v0_ratelog_ok(&r, 999999, 1000000));
    CHECK(r.suppressed == 2);
    CHECK(v0_ratelog_ok(&r, 1000005, 1000000));
    CHECK(!v0_ratelog_ok(&r, 1000006, 1000000));
}

int main(void)
{
    test_oversize_policy();
    test_ratelog();
    test_backchannel();
    test_au_kind();
    test_au_kind_hevc();
    test_gate();
    test_mailbox();
    test_session();
    test_pacer();
    test_idr_policy();
    if (g_fail) {
        fprintf(stderr, "test_video0_rx: %d failure(s)\n", g_fail);
        return 1;
    }
    printf("test_video0_rx: all checks passed\n");
    return 0;
}
