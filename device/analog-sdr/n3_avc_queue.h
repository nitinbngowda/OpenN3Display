/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The two queues of the MP4 worker (n3_avc.h). Each has one producer and one consumer thread.
 *
 * Pictures:  shared memory -> avc_raws -> scaling and encoder
 * H.264:     encoder -> avc_ring -> file
 *
 * Without the first, a picture that took a little longer than a frame to prepare cost the next one; without the
 * second, so did every fsync. Clips from the goggles lost 8-10 % that way (docs/ANALOG_RESEARCH.md §25). */
#ifndef N3_AVC_QUEUE_H
#define N3_AVC_QUEUE_H

#include <stdatomic.h>
#include <stdint.h>
#include <string.h>

/* ---- Pictures ---- */
#define AVC_RAW_N 8u /* 133 ms; the longest gap in the 2026-12-14 clips was 117 ms */
typedef struct {
    sdr_shm3_slot_t sl;
    uint32_t freq_mhz;
    int32_t signal_db;
    uint32_t flags; /* SHM3_LOCKED and others */
    uint32_t ovl[SHM3_OVL_W * SHM3_OVL_H];
    uint32_t pixels[SHM3_MAX_W * SHM3_MAX_H];
} avc_raw;
typedef struct {
    avc_raw q[AVC_RAW_N];
    _Atomic unsigned head, tail;
    _Atomic unsigned lost, lost_full; /* pictures published but never queued; those of them while the queue was full */
    _Atomic unsigned halved, peak;    /* pictures taken with half their lines; most pictures waiting */
    unsigned seq, gen;
    int primed;            /* seq is valid; cleared when the daemon re-creates the shared memory */
    int was_full, whole;   /* whole: never take half the lines */
    int clean;             /* the live feed: all lines, and no copy of the status line */
    unsigned half_h;       /* whole frames of this height are taken with half their lines */
    unsigned behind;       /* pictures taken in a row while AVC_HALF_DEPTH or more waited */
} avc_raws;

/* A whole frame (640x480) has twice the lines of a field to widen, and scaling is most of the
 * recorder's work. When the encoder loop cannot keep up, whole frames are taken as their even lines: a complete
 * picture with half the vertical detail instead of a lost one. One slow picture is not that, the queue is there for it
 * and drains again: AVC_HALF_DEPTH or more must have waited at AVC_HALF_AFTER pictures in a row (a quarter of a second;
 * pictures and not time, or one long stall would do), and AVC_HALF_FULL must wait still.
 * Always the same lines, so nothing jumps, and for as long as the pictures keep that size: going back to try again
 * would lose pictures and change the sharpness each time. Fields (set-deinterlace bob) stay as they are. */
#define AVC_HALF_DEPTH 4u
#define AVC_HALF_FULL 6u
#define AVC_HALF_AFTER 15u

/* Copy the picture in one slot of the shared memory, published as number seq. 1 = queued, 0 = it cannot be used. */
static int avc_raw_copy(avc_raws *r, const sdr_shm3_t *s, unsigned slot, unsigned gen, unsigned seq) {
    const unsigned tail = atomic_load(&r->tail);
    const unsigned waiting = tail - atomic_load(&r->head);
    avc_raw *q = &r->q[tail % AVC_RAW_N];
    q->sl = s->slot[slot];
    if (s->magic != SDR_SHM3_MAGIC || !gen || q->sl.w != CANVAS_W || q->sl.stride != CANVAS_W || !q->sl.h ||
        q->sl.h > SHM3_MAX_H || (q->sl.fmt & SHM3_FMT_UI))
        return 0;
    q->freq_mhz = s->freq_mhz;
    q->signal_db = s->signal_db;
    q->flags = s->flags;
    if (waiting < AVC_HALF_DEPTH)
        r->behind = 0;
    else if (++r->behind > AVC_HALF_AFTER && waiting >= AVC_HALF_FULL && !r->whole && !r->clean)
        r->half_h = q->sl.h;
    const int half = q->sl.h == r->half_h && (q->sl.fmt & SHM3_FMT_YUV) && !(q->sl.fmt & SHM3_FMT_FIELD) && !(q->sl.h & 1u);
    if (half) {
        const size_t line = q->sl.stride * 2u;
        q->sl.h /= 2u;
        q->sl.fmt |= SHM3_FMT_FIELD; /* the even lines, for the scaler */
        for (uint32_t y = 0; y < q->sl.h; y++)
            memcpy((uint8_t *)q->pixels + y * line, (const uint8_t *)s->pixels[slot] + 2u * y * line, line);
    } else {
        memcpy(q->pixels, s->pixels[slot], (size_t)q->sl.h * q->sl.stride * ((q->sl.fmt & SHM3_FMT_YUV) ? 2u : 4u));
    }
    if (!r->clean)
        memcpy(q->ovl, s->ovl, sizeof q->ovl);
    atomic_thread_fence(memory_order_acquire);
    if (__atomic_load_n(&s->slot[slot].gen, __ATOMIC_ACQUIRE) != gen)
        return 0; /* overwritten while copying: a newer one is there */
    if (half)
        atomic_fetch_add(&r->halved, 1u);
    if (waiting + 1u > atomic_load(&r->peak))
        atomic_store(&r->peak, waiting + 1u);
    r->seq = seq;
    r->gen = gen;
    r->primed = 1;
    atomic_store(&r->tail, tail + 1u);
    return 1;
}
static void avc_raw_missed(avc_raws *r, unsigned n) {
    atomic_fetch_add(&r->lost, n);
    if (r->was_full)
        atomic_fetch_add(&r->lost_full, n);
    r->was_full = 0;
}
/* Copy the next picture that was not taken yet. 1 = queued: call again, a newer one may be there. A full queue
 * leaves the pictures for the next call. The daemon writes three slots in turn, so the picture before the newest
 * is whole until the one after the newest is started: a reader up to a picture late still gets every one. */
static int avc_raw_take(avc_raws *r, const sdr_shm3_t *s) {
    const unsigned seq = __atomic_load_n(&s->commit_seq, __ATOMIC_ACQUIRE);
    if (!seq || (r->primed && seq == r->seq))
        return 0;
    if (atomic_load(&r->tail) - atomic_load(&r->head) >= AVC_RAW_N) {
        r->was_full = 1;
        return 0;
    }
    const unsigned slot = __atomic_load_n(&s->active_slot, __ATOMIC_ACQUIRE) % SHM3_NSLOTS;
    const unsigned gen = __atomic_load_n(&s->slot[slot].gen, __ATOMIC_ACQUIRE);
    if (r->primed && gen == r->gen) { /* taken already, between the daemon's two stores */
        r->seq = seq;
        return 0;
    }
    unsigned missed = r->primed && seq - r->seq < 1000u ? seq - r->seq - 1u : 0;
    if (r->primed) {
        const unsigned before = (slot + SHM3_NSLOTS - 1u) % SHM3_NSLOTS;
        const unsigned old = __atomic_load_n(&s->slot[before].gen, __ATOMIC_ACQUIRE);
        if (old == r->gen) {
            missed = 0; /* the one before the newest was the last one taken */
        } else if (old && (int32_t)(old - r->gen) > 0 && (int32_t)(gen - old) > 0 &&
                   avc_raw_copy(r, s, before, old, seq - 1u)) {
            avc_raw_missed(r, missed ? missed - 1u : 0);
            return 1;
        }
    }
    if (!avc_raw_copy(r, s, slot, gen, seq))
        return 0;
    avc_raw_missed(r, missed);
    return 1;
}
static avc_raw *avc_raw_head(avc_raws *r) {
    const unsigned head = atomic_load(&r->head);
    return head == atomic_load(&r->tail) ? NULL : &r->q[head % AVC_RAW_N];
}
static void avc_raw_drop(avc_raws *r) {
    atomic_fetch_add(&r->head, 1u);
}

/* ---- Encoded data ---- */
#define AVC_RING_BYTES (8u << 20) /* 5 s at 12 Mbit/s */
#define AVC_RING_N 512u
typedef struct {
    const uint8_t *p;
    uint32_t len, total; /* frame bytes; with the extra data behind it */
    int64_t ts;
    uint32_t flags;
} avc_chunk;
typedef struct {
    uint8_t data[AVC_RING_BYTES];
    avc_chunk c[AVC_RING_N];
    uint32_t take[AVC_RING_N]; /* ring bytes each chunk holds, with the unused end before a wrap */
    _Atomic unsigned head, tail;
    _Atomic uint32_t used;
    uint32_t at, peak;
} avc_ring;

/* Queue n frame bytes, and m bytes of extra data at the next multiple of 4. 0 = no room, nothing changed. */
static int avc_ring_push(avc_ring *r, const uint8_t *p, uint32_t n, const uint8_t *extra, uint32_t m,
                         int64_t ts, uint32_t flags) {
    const unsigned tail = atomic_load(&r->tail);
    const uint32_t gap = m ? ((n + 3u) & ~3u) - n : 0, total = n + gap + m;
    /* wrap when the chunk does not fit before the end, also when the last one ended exactly there (skip 0) */
    const int wrap = total > AVC_RING_BYTES - r->at;
    const uint32_t skip = wrap ? AVC_RING_BYTES - r->at : 0;
    const uint32_t used = atomic_load(&r->used);
    if (tail - atomic_load(&r->head) >= AVC_RING_N || total > AVC_RING_BYTES - used ||
        skip > AVC_RING_BYTES - used - total)
        return 0;
    const uint32_t at = wrap ? 0 : r->at;
    memcpy(r->data + at, p, n);
    if (m) {
        memset(r->data + at + n, 0, gap);
        memcpy(r->data + at + n + gap, extra, m);
    }
    r->c[tail % AVC_RING_N] = (avc_chunk){.p = r->data + at, .len = n, .total = total, .ts = ts, .flags = flags};
    r->take[tail % AVC_RING_N] = skip + total;
    r->at = at + total;
    const uint32_t now = atomic_fetch_add(&r->used, skip + total) + skip + total;
    if (now > r->peak)
        r->peak = now;
    atomic_store(&r->tail, tail + 1u);
    return 1;
}
static int avc_ring_peek(avc_ring *r, avc_chunk *c) {
    const unsigned head = atomic_load(&r->head);
    if (head == atomic_load(&r->tail))
        return 0;
    *c = r->c[head % AVC_RING_N];
    return 1;
}
static void avc_ring_pop(avc_ring *r) {
    const unsigned head = atomic_load(&r->head);
    atomic_fetch_sub(&r->used, r->take[head % AVC_RING_N]);
    atomic_store(&r->head, head + 1u);
}
#endif
