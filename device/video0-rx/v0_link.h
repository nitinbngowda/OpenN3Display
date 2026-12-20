/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * v0_link.h — Pure, host-testable link logic shared by the N3 VIDEO0 receiver
 * (device/video0-rx/n3_video0_rx.c) and the Windows DXGI/NVENC sender
 * (host/dxgi-nvenc-sender/n3_dxgi_nvenc.cpp).
 *
 * No Android, ION, vdec or Win32 headers: everything here builds with a plain
 * host C compiler and is exercised by device/video0-rx/test_video0_rx.c.
 *
 * Wire protocol (TCP 5572, one connection at a time):
 *   sender -> receiver : unchanged, [u32 LE length][Annex-B access unit] ...
 *   receiver -> sender : optional 4-byte back-channel messages on the same socket
 *                        'N' '3' <type> <arg>
 *                          type 'H' (hello)       arg = protocol version
 *                          type 'I' (IDR request) arg = reason code
 *   An old sender never reads the socket: the few bytes sit in its receive buffer
 *   and the receiver falls back to the sender's periodic IDR. An old receiver never
 *   says hello: a new sender then keeps the periodic (legacy --gop) IDR cadence.
 *
 * License: GPL-3.0-or-later, see LICENSE.
 */
#ifndef V0_LINK_H
#define V0_LINK_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ----------------------------------------------------------- AU size limits
 * V0_MAX_AU_BYTES is the largest AU the receiver can decode: one vdec stream
 * buffer (STRM_BUF_BYTES in n3_video0_rx.c). The sender never sends a larger AU.
 * A length in (V0_MAX_AU_BYTES, V0_HARD_CAP_AU_BYTES] is drained by the receiver
 * without closing the link and answered with an IDR request. A length above the
 * hard cap is not a plausible H.264 AU: the stream is desynchronised and the
 * receiver closes the connection. */

#define V0_MAX_AU_BYTES       (1024u * 1024u)
#define V0_HARD_CAP_AU_BYTES  (16u * 1024u * 1024u)

/* ------------------------------------------------------- back-channel codec */

#define V0_BC_LEN       4
#define V0_BC_MAGIC0    0x4E /* 'N' */
#define V0_BC_MAGIC1    0x33 /* '3' */
#define V0_BC_HELLO     0x48 /* 'H' */
#define V0_BC_IDR       0x49 /* 'I' */
#define V0_BC_VERSION   1

enum {
    V0_IDR_REASON_CONNECT    = 1, /* new session and no IDR arrived in time      */
    V0_IDR_REASON_DROP       = 2, /* receiver discarded an AU (reference broken) */
    V0_IDR_REASON_DECODE_ERR = 3, /* decoder reported an error                   */
    V0_IDR_REASON_SUBMIT     = 4, /* decoder refused an AU                       */
    V0_IDR_REASON_OVERSIZE   = 5  /* AU larger than V0_MAX_AU_BYTES was drained  */
};

static inline void v0_bc_encode(uint8_t out[V0_BC_LEN], uint8_t type, uint8_t arg)
{
    out[0] = V0_BC_MAGIC0;
    out[1] = V0_BC_MAGIC1;
    out[2] = type;
    out[3] = arg;
}

typedef struct {
    uint8_t buf[V0_BC_LEN];
    unsigned n;
    unsigned hello_version;   /* 0 until a hello arrives */
    unsigned idr_requests;    /* running count of IDR requests seen */
    unsigned junk_bytes;      /* bytes skipped while resynchronising */
} v0_bc_parser_t;

static inline void v0_bc_parser_init(v0_bc_parser_t *p)
{
    p->n = 0;
    p->hello_version = 0;
    p->idr_requests = 0;
    p->junk_bytes = 0;
}

/* Feed raw socket bytes. Returns the number of IDR requests found in `data`. */
static inline unsigned v0_bc_feed(v0_bc_parser_t *p, const uint8_t *data, size_t len)
{
    unsigned idr = 0;
    for (size_t i = 0; i < len; i++) {
        uint8_t b = data[i];
        if (p->n == 0) {
            if (b == V0_BC_MAGIC0) p->buf[p->n++] = b;
            else p->junk_bytes++;
            continue;
        }
        if (p->n == 1) {
            if (b == V0_BC_MAGIC1) {
                p->buf[p->n++] = b;
            } else {
                p->junk_bytes++;
                p->n = (b == V0_BC_MAGIC0) ? 1 : 0; /* resync on a fresh 'N' */
            }
            continue;
        }
        p->buf[p->n++] = b;
        if (p->n == V0_BC_LEN) {
            if (p->buf[2] == V0_BC_HELLO) {
                p->hello_version = p->buf[3] ? p->buf[3] : 1u;
            } else if (p->buf[2] == V0_BC_IDR) {
                p->idr_requests++;
                idr++;
            } /* unknown types are ignored: forward compatible */
            p->n = 0;
        }
    }
    return idr;
}

/* ---------------------------------------------------- H.264 AU classifier */

#define V0_AU_UNKNOWN  0 /* no slice NAL found (SPS/PPS/SEI-only or malformed) */
#define V0_AU_IDR      1 /* first slice is nal_unit_type 5                      */
#define V0_AU_NONIDR   2 /* first slice is nal_unit_type 1..4                    */

/* Scan Annex-B start codes up to the first VCL NAL. Bounds-safe for any input. */
static inline int v0_au_kind(const uint8_t *au, size_t len)
{
    size_t i = 0;
    while (au && i + 3 < len) {
        if (au[i] == 0 && au[i + 1] == 0 && au[i + 2] == 1) {
            unsigned t = au[i + 3] & 0x1Fu;
            if (t == 5) return V0_AU_IDR;
            if (t >= 1 && t <= 4) return V0_AU_NONIDR;
            i += 3;
            continue;
        }
        i++;
    }
    return V0_AU_UNKNOWN;
}

/* HEVC Annex-B access-unit classifier. HEVC NAL headers are two bytes and the
 * six-bit type is bits 6..1 of the first header byte. IRAP pictures
 * (BLA/IDR/CRA, types 16..21) are the HEVC equivalent of an IDR boundary for
 * the receiver's post-loss gate. */
static inline int v0_au_kind_hevc(const uint8_t *au, size_t len)
{
    size_t i = 0;
    while (au && i + 4 < len) {
        if (au[i] == 0 && au[i + 1] == 0 && au[i + 2] == 1) {
            unsigned t = (au[i + 3] >> 1) & 0x3Fu;
            if (t >= 16 && t <= 21) return V0_AU_IDR;
            if (t <= 31) return V0_AU_NONIDR;
            i += 3;
            continue;
        }
        i++;
    }
    return V0_AU_UNKNOWN;
}

/* ------------------------------------------------- receiver: IDR gate
 * Every P-frame from NVENC's IPPP stream is a reference, so once the receiver
 * drops (or the decoder refuses) one AU, every following P-frame would decode
 * against a missing reference. The gate then discards slice AUs until an IDR,
 * asks the sender for one (rate limited), and never shows the corruption.
 * Non-slice AUs (parameter sets only) are always admitted. */

typedef struct {
    int awaiting_idr;
    int err_pending;          /* decoder error seen: ask for an IDR, do not gate */
    int pending_reason;
    uint64_t last_req_us;
    unsigned requests;
    unsigned discarded;
    unsigned losses;
} v0_gate_t;

/* New session: wait for the sender's first IDR. The connection itself counts as
 * an implicit request (new senders force an IDR on connect), so an explicit
 * request only goes out if no IDR shows up within the request interval. */
static inline void v0_gate_reset(v0_gate_t *g, uint64_t now_us)
{
    g->awaiting_idr = 1;
    g->err_pending = 0;
    g->pending_reason = V0_IDR_REASON_CONNECT;
    g->last_req_us = now_us;
    g->requests = 0;
    g->discarded = 0;
    g->losses = 0;
}

/* Returns 1 to decode the AU, 0 to discard it. */
static inline int v0_gate_admit(v0_gate_t *g, int kind)
{
    if (!g->awaiting_idr) return 1;
    if (kind == V0_AU_IDR) {
        g->awaiting_idr = 0;
        return 1;
    }
    if (kind == V0_AU_UNKNOWN) return 1;
    g->discarded++;
    return 0;
}

/* An AU never reached the decoder: the reference chain is broken. */
static inline void v0_gate_on_loss(v0_gate_t *g, int reason, uint64_t now_us, uint64_t interval_us)
{
    if (!g->awaiting_idr) {
        /* First loss of this run: let the request go out at once. */
        g->last_req_us = (now_us > interval_us) ? now_us - interval_us : 0;
    }
    g->awaiting_idr = 1;
    g->pending_reason = reason;
    g->losses++;
}

static inline void v0_gate_on_decode_error(v0_gate_t *g)
{
    g->err_pending = 1;
}

/* Returns the reason code (>0) if an IDR request should be sent now, else 0. */
static inline int v0_gate_want_request(v0_gate_t *g, uint64_t now_us, uint64_t interval_us)
{
    if (!g->awaiting_idr && !g->err_pending) return 0;
    if (now_us - g->last_req_us < interval_us) return 0;
    int reason = g->awaiting_idr ? g->pending_reason : V0_IDR_REASON_DECODE_ERR;
    g->last_req_us = now_us;
    g->err_pending = 0;
    g->requests++;
    return reason ? reason : V0_IDR_REASON_DROP;
}

/* ------------------------------------------- receiver: latest-frame mailbox
 * One parked decoded frame. A newer frame always replaces it; the replaced
 * (superseded) frame index is handed back so the caller returns it to vdec. */

typedef struct {
    int idx;   /* -1 = empty */
} v0_mbox_t;

static inline void v0_mbox_init(v0_mbox_t *m) { m->idx = -1; }
static inline int v0_mbox_has(const v0_mbox_t *m) { return m->idx >= 0; }

/* Park `idx`; returns the evicted (older) index or -1. */
static inline int v0_mbox_put(v0_mbox_t *m, int idx)
{
    int old = m->idx;
    m->idx = idx;
    return old;
}

/* Take the parked index (or -1). */
static inline int v0_mbox_take(v0_mbox_t *m)
{
    int idx = m->idx;
    m->idx = -1;
    return idx;
}

/* Display FIFO room check; max_queued <= 0 means unbounded. */
static inline int v0_present_room(int in_flight, int max_queued)
{
    return max_queued <= 0 || in_flight < max_queued;
}

/* ------------------------------------------ receiver: session / reconnect
 * The receiver keeps its display and decoder for the life of the process (DUSS
 * HAL teardown is not safe to run in-process), keeps the listening socket open,
 * and gives a vanished client a short grace period to come back. When the grace
 * period (or the initial accept window) runs out without a client, the process
 * exits and hands VIDEO0 back to the stock UI. A stop signal means the host is
 * driving the teardown and restores the UI itself. */

enum { V0_SESS_WAIT_FIRST = 0, V0_SESS_ACTIVE, V0_SESS_GRACE };
enum { V0_ACT_ACCEPT_WAIT = 0, V0_ACT_RESTORE_EXIT, V0_ACT_EXIT_NO_RESTORE };

typedef struct {
    int state;
    uint64_t deadline_us;
    unsigned sessions;
    unsigned reconnects;
} v0_sess_t;

static inline void v0_sess_init(v0_sess_t *s, uint64_t now_us, uint32_t first_wait_ms)
{
    s->state = V0_SESS_WAIT_FIRST;
    s->deadline_us = now_us + (uint64_t)first_wait_ms * 1000ULL;
    s->sessions = 0;
    s->reconnects = 0;
}

static inline void v0_sess_on_accept(v0_sess_t *s)
{
    if (s->sessions > 0) s->reconnects++;
    s->sessions++;
    s->state = V0_SESS_ACTIVE;
    s->deadline_us = 0;
}

static inline void v0_sess_on_client_gone(v0_sess_t *s, uint64_t now_us, uint32_t grace_ms)
{
    s->state = V0_SESS_GRACE;
    s->deadline_us = now_us + (uint64_t)grace_ms * 1000ULL;
}

/* What to do while no client is connected. *wait_ms receives the poll timeout
 * (capped at cap_ms so stop requests and clocks are rechecked). */
static inline int v0_sess_next(const v0_sess_t *s, uint64_t now_us, int stop, int stop_by_signal,
                               int restore_ui, uint32_t cap_ms, int *wait_ms)
{
    *wait_ms = 0;
    if (stop) return (stop_by_signal || !restore_ui) ? V0_ACT_EXIT_NO_RESTORE : V0_ACT_RESTORE_EXIT;
    if (s->state == V0_SESS_ACTIVE) {
        *wait_ms = (int)cap_ms;
        return V0_ACT_ACCEPT_WAIT;
    }
    if (now_us >= s->deadline_us) return restore_ui ? V0_ACT_RESTORE_EXIT : V0_ACT_EXIT_NO_RESTORE;
    uint64_t left_ms = (s->deadline_us - now_us + 999ULL) / 1000ULL;
    *wait_ms = (int)(left_ms < cap_ms ? left_ms : cap_ms);
    return V0_ACT_ACCEPT_WAIT;
}

/* ------------------------------------------------ sender: frame pacer
 * Caps the encode rate (e.g. 60 fps on a 144 Hz desktop) without adding a queue:
 * a frame captured too early is held and replaced by any newer capture, and is
 * encoded as soon as the minimum interval has elapsed. */

typedef struct {
    uint64_t min_interval_us; /* 0 = uncapped */
    uint64_t last_us;
    int has_last;
} v0_pace_t;

static inline void v0_pace_init(v0_pace_t *p, int max_fps)
{
    p->min_interval_us = (max_fps > 0) ? (1000000ULL / (uint64_t)max_fps) : 0;
    p->last_us = 0;
    p->has_last = 0;
}

static inline int v0_pace_ready(const v0_pace_t *p, uint64_t now_us)
{
    return !p->has_last || p->min_interval_us == 0 || now_us - p->last_us >= p->min_interval_us;
}

/* Milliseconds to wait before the pacer allows the next encode (0 = now). */
static inline uint32_t v0_pace_wait_ms(const v0_pace_t *p, uint64_t now_us)
{
    if (v0_pace_ready(p, now_us)) return 0;
    uint64_t left = p->min_interval_us - (now_us - p->last_us);
    return (uint32_t)((left + 999ULL) / 1000ULL);
}

/* now_us is when the encode was decided, not when it finished. Captures arrive on
 * the desktop's refresh grid, so an encode is normally up to one refresh period
 * late; the cadence must survive that or the rate falls to a whole divisor of the
 * refresh (144 Hz at a cap of 60 gave 50 fps, and 72 at 120). Only a real gap, two
 * intervals or more behind, restarts it, so nothing bursts after a stall. */
static inline void v0_pace_mark(v0_pace_t *p, uint64_t now_us)
{
    if (p->has_last && p->min_interval_us && now_us - p->last_us < 3 * p->min_interval_us) {
        p->last_us += p->min_interval_us;
        if (p->last_us > now_us) p->last_us = now_us;
    } else {
        p->last_us = now_us;
    }
    p->has_last = 1;
}

/* ------------------------------------------------ sender: IDR policy */

typedef struct {
    int peer_backchannel;       /* receiver said hello: on-demand IDR */
    int force_pending;
    uint32_t legacy_gop;        /* periodic IDR (frames) for receivers without back-channel */
    uint32_t refresh_frames;    /* safety refresh (frames) with back-channel, 0 = off */
    uint64_t frames_since_idr;
    unsigned forced;
} v0_idr_policy_t;

static inline void v0_idr_init(v0_idr_policy_t *p, uint32_t legacy_gop, uint32_t refresh_frames)
{
    p->peer_backchannel = 0;
    p->force_pending = 1;
    p->legacy_gop = legacy_gop;
    p->refresh_frames = refresh_frames;
    p->frames_since_idr = 0;
    p->forced = 0;
}

/* (Re)connected: the new receiver needs an IDR before anything decodes. */
static inline void v0_idr_on_connect(v0_idr_policy_t *p)
{
    p->peer_backchannel = 0;
    p->force_pending = 1;
}

static inline void v0_idr_on_hello(v0_idr_policy_t *p) { p->peer_backchannel = 1; }
static inline void v0_idr_on_request(v0_idr_policy_t *p) { p->force_pending = 1; }

static inline int v0_idr_should_force(const v0_idr_policy_t *p)
{
    if (p->force_pending) return 1;
    uint32_t period = p->peer_backchannel ? p->refresh_frames : p->legacy_gop;
    return period > 0 && p->frames_since_idr + 1 >= period;
}

static inline void v0_idr_on_encoded(v0_idr_policy_t *p, int forced, int is_idr)
{
    if (forced) p->forced++;
    if (is_idr) {
        p->frames_since_idr = 0;
        p->force_pending = 0;
    } else {
        p->frames_since_idr++;
    }
}

/* ------------------------------------------- sender: oversize AU policy
 * An AU above V0_MAX_AU_BYTES is never sent (the receiver could only drain it).
 * The receiver's reference chain then misses that frame, so the caller forces an
 * IDR next. Each oversize AU also raises the encoder's QP floor by one step, so
 * the recovery IDR is smaller and the skip cannot repeat forever: at the top
 * floor (QP 51) no 4K picture comes near 1 MiB. After V0_QP_RELAX_FRAMES frames
 * that all fit, the floor drops back one step towards the normal minimum. */

#define V0_QP_FLOOR_BASE    12  /* the encoder's normal minQP */
#define V0_QP_FLOOR_STEP    6
#define V0_QP_FLOOR_MAX     51
#define V0_QP_RELAX_FRAMES  600 /* ~10 s at 60 fps */

typedef struct {
    int qp_floor;           /* current minimum QP; V0_QP_FLOOR_BASE = normal */
    uint32_t clean_frames;  /* AUs that fit since the last floor change */
    unsigned skipped;       /* oversize AUs never sent */
} v0_oversize_t;

static inline void v0_oversize_init(v0_oversize_t *o)
{
    o->qp_floor = V0_QP_FLOOR_BASE;
    o->clean_frames = 0;
    o->skipped = 0;
}

/* Returns 1 to send the AU, 0 to skip it (the caller must then force an IDR on
 * the next frame). *floor_changed is set when the caller must apply o->qp_floor
 * to the encoder. */
static inline int v0_oversize_check(v0_oversize_t *o, size_t au_bytes, int *floor_changed)
{
    *floor_changed = 0;
    if (au_bytes <= V0_MAX_AU_BYTES) {
        if (o->qp_floor > V0_QP_FLOOR_BASE && ++o->clean_frames >= V0_QP_RELAX_FRAMES) {
            o->qp_floor -= V0_QP_FLOOR_STEP;
            if (o->qp_floor < V0_QP_FLOOR_BASE) o->qp_floor = V0_QP_FLOOR_BASE;
            o->clean_frames = 0;
            *floor_changed = 1;
        }
        return 1;
    }
    o->skipped++;
    o->clean_frames = 0;
    if (o->qp_floor < V0_QP_FLOOR_MAX) {
        o->qp_floor += V0_QP_FLOOR_STEP;
        if (o->qp_floor > V0_QP_FLOOR_MAX) o->qp_floor = V0_QP_FLOOR_MAX;
        *floor_changed = 1;
    }
    return 0;
}

/* --------------------------------------------- rate-limited warning helper
 * Returns 1 when a warning may be printed now (first event, then at most once
 * per interval); events in between are only counted in *suppressed. */

typedef struct {
    uint64_t last_us;
    int has_last;
    unsigned suppressed;
} v0_ratelog_t;

static inline void v0_ratelog_init(v0_ratelog_t *r)
{
    r->last_us = 0;
    r->has_last = 0;
    r->suppressed = 0;
}

static inline int v0_ratelog_ok(v0_ratelog_t *r, uint64_t now_us, uint64_t interval_us)
{
    if (r->has_last && now_us - r->last_us < interval_us) {
        r->suppressed++;
        return 0;
    }
    r->last_us = now_us;
    r->has_last = 1;
    return 1;
}

#ifdef __cplusplus
}
#endif

#endif /* V0_LINK_H */
