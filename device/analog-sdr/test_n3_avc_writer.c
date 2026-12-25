/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Host tests of the MP4 worker's picture queue, encoded-data ring and file thread (n3_avc_queue.h, n3_avc.h).
 * No device libraries: the encoder's buffers are made here, and slow or full storage is simulated. */
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define SHM3_MAX_W 16u
#define SHM3_MAX_H 12u
#define SHM3_NSLOTS 3u
#define SHM3_OVL_W 16u
#define SHM3_OVL_H 2u
#define SHM3_FMT_UI 8u
#define SHM3_FMT_YUV 16u
#define SHM3_FMT_FIELD 1u
#define SDR_SHM3_MAGIC 0x53484d33u
#define CANVAS_W 16u
typedef struct {
    volatile uint32_t gen;
    uint32_t w, h, stride, frame_h, fmt;
    uint64_t ts_us;
} sdr_shm3_slot_t;
typedef struct {
    uint32_t magic;
    volatile uint32_t commit_seq, active_slot;
    uint32_t freq_mhz;
    int32_t signal_db;
    uint32_t flags;
    sdr_shm3_slot_t slot[SHM3_NSLOTS];
    uint32_t ovl[SHM3_OVL_W * SHM3_OVL_H];
    uint32_t pixels[SHM3_NSLOTS][SHM3_MAX_W * SHM3_MAX_H];
} sdr_shm3_t;

static uint64_t now_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}
#define N3_AVC_TEST
#define N3_AVC_WRITER_TEST
#define N3_REPLAY_TEST
#include "n3_avc.h"
#include "n3_play.h"

#undef assert
#define assert(x)                                                                                            \
    do {                                                                                                     \
        if (!(x)) {                                                                                          \
            printf("FAIL line %d: %s\n", __LINE__, #x);                                                      \
            fflush(stdout);                                                                                  \
            exit(1);                                                                                         \
        }                                                                                                    \
    } while (0)

/* ---- 1. Picture queue ---- */
static sdr_shm3_t shm;
static avc_raws raws;
static unsigned gen;
static void publish(uint64_t ts) { /* what the daemon's shm3_begin + shm3_commit do */
    unsigned s = (shm.active_slot + 1) % SHM3_NSLOTS;
    shm.slot[s] = (sdr_shm3_slot_t){.gen = ++gen, .w = 16, .h = 12, .stride = 16, .frame_h = 12,
                                    .fmt = SHM3_FMT_YUV, .ts_us = ts};
    for (unsigned i = 0; i < 16 * 12 / 2; i++) shm.pixels[s][i] = gen * 1000 + i;
    shm.active_slot = s;
    shm.commit_seq++;
}
static void raw_reset(void) {
    memset(&shm, 0, sizeof shm);
    shm.magic = SDR_SHM3_MAGIC;
    memset(&raws, 0, sizeof raws);
    gen = 0;
}
static void raw_test(void) {
    raw_reset();
    assert(!avc_raw_take(&raws, &shm, 0) && !avc_raw_head(&raws)); /* nothing committed yet */
    publish(100);
    assert(avc_raw_take(&raws, &shm, 0) && !avc_raw_take(&raws, &shm, 0)); /* a picture is taken once */
    shm.commit_seq++; /* same picture seen under a newer number */
    assert(!avc_raw_take(&raws, &shm, 0));
    for (int i = 0; i < 40; i++) publish(200 + i), avc_raw_take(&raws, &shm, 0);
    assert(raws.tail - raws.head == AVC_RAW_N); /* full: never overwrites what waits */
    for (unsigned n = 1; n <= AVC_RAW_N; n++) {
        avc_raw *r = avc_raw_head(&raws);
        assert(r && r->sl.gen == n && r->pixels[5] == n * 1000 + 5 && r->pixels[95] == n * 1000 + 95);
        avc_raw_drop(&raws);
    }
    assert(!avc_raw_head(&raws));
    for (unsigned n = gen - 1; n <= gen; n++) { /* the last two are still whole */
        assert(avc_raw_take(&raws, &shm, 0) && avc_raw_head(&raws)->sl.gen == n);
        assert(avc_raw_head(&raws)->pixels[95] == n * 1000 + 95);
        avc_raw_drop(&raws);
    }
    assert(!avc_raw_take(&raws, &shm, 0));
    assert(raws.lost == 41 - AVC_RAW_N - 2 && raws.full == raws.lost); /* every picture is queued or counted */
    publish(1), shm.slot[shm.active_slot].fmt |= SHM3_FMT_UI;
    assert(!avc_raw_take(&raws, &shm, 0));
    publish(1), shm.slot[shm.active_slot].h = SHM3_MAX_H + 1;
    assert(!avc_raw_take(&raws, &shm, 0));
    publish(1), shm.slot[shm.active_slot].gen = 0; /* being rewritten */
    assert(!avc_raw_take(&raws, &shm, 0));
}
/* A reader that comes late. Up to one picture late nothing is lost and the order holds; later than that, only what
 * the daemon has overwritten is, and it is counted as missed and not as a full queue. */
static void late_test(void) {
    raw_reset();
    unsigned next = 1;
    for (unsigned i = 1; i <= 600; i++) {
        publish(i * 16683ull);
        if (i % 5 == 0) continue; /* 12 of 60 a second: the reader looks after the next one is out */
        while (avc_raw_take(&raws, &shm, 0)) {
            const avc_raw *r = avc_raw_head(&raws);
            assert(r->sl.gen == next && r->sl.ts_us == next * 16683ull && r->pixels[95] == next * 1000 + 95);
            next++;
            avc_raw_drop(&raws);
        }
    }
    printf("late reader: %u of 600 pictures taken, %u lost\n", raws.tail, raws.lost);
    assert(raws.tail == 599 && raws.lost == 0); /* the 600th is still waiting */
    raw_reset();
    publish(1), avc_raw_take(&raws, &shm, 0);
    for (unsigned i = 2; i <= 5; i++) publish(i);
    shm.slot[(shm.active_slot + 1) % SHM3_NSLOTS].gen = 0; /* the next one is being written */
    while (avc_raw_take(&raws, &shm, 0)) {}
    assert(raws.tail == 3 && raws.q[1].sl.gen == 4 && raws.q[2].sl.gen == 5 && raws.lost == 2 && !raws.full);
    /* The daemon's two stores seen half way: the newest slot is out, its number is not. Nothing is taken twice. */
    raw_reset();
    publish(1), avc_raw_take(&raws, &shm, 0);
    publish(2), publish(3), shm.commit_seq--;
    while (avc_raw_take(&raws, &shm, 0)) {}
    shm.commit_seq++;
    while (avc_raw_take(&raws, &shm, 0)) {}
    assert(raws.tail == 3 && raws.q[1].sl.gen == 2 && raws.q[2].sl.gen == 3);
}
/* 60 s at 59.94 pictures/s. The cost per picture is fitted so that the old loop loses what it lost on the
 * goggles (2026-12-14: 8-10 %, mostly single pictures, gaps of up to 117 ms): 12 ms, 40 ms every 12th and
 * 90 ms every 180th. */
static unsigned cost_us(unsigned n) { return n % 180 == 0 ? 90000 : n % 12 == 0 ? 40000 : 12000; }
static void jitter_test(void) {
    const unsigned total = 3596;
    unsigned done = 0, last = 0, old = 0;
    uint64_t busy = 0;
    raw_reset();
    for (unsigned i = 1; i <= total; i++) {
        uint64_t t = i * 16683ull;
        publish(t);
        /* the encoder loop, up to this moment */
        while (avc_raw_head(&raws) && busy <= t) {
            avc_raw *r = avc_raw_head(&raws);
            assert(r->sl.gen > last);
            last = r->sl.gen;
            uint64_t from = busy > r->sl.ts_us ? busy : r->sl.ts_us;
            busy = from + cost_us(++done);
            avc_raw_drop(&raws);
        }
        avc_raw_take(&raws, &shm, 0);
    }
    uint64_t free_at = 0; /* before: only the newest picture, and only when idle */
    for (unsigned i = 1; i <= total; i++) {
        uint64_t t = i * 16683ull;
        if (free_at >= t + 16683) continue; /* replaced before it was looked at */
        free_at = (free_at > t ? free_at : t) + cost_us(++old);
    }
    printf("jitter: kept %.1f of 59.94 pictures/s without a queue, %.1f with it (lost %u)\n",
           old * 59.94 / total, done * 59.94 / total, raws.lost);
    assert(raws.lost == 0 && done >= total - AVC_RAW_N && old < total * 95 / 100);
}

/* ---- 2. Encoded-data ring ---- */
static avc_ring ring;
static uint8_t payload[200000];
static unsigned rnd = 7;
static unsigned next_rnd(void) { return rnd = rnd * 1103515245u + 12345u, (rnd >> 8) & 0xffffff; }
static void ring_test(void) {
    memset(&ring, 0, sizeof ring);
    avc_chunk c;
    assert(!avc_ring_peek(&ring, &c));
    for (unsigned i = 0; i < sizeof payload; i++) payload[i] = (uint8_t)(i * 31);
    unsigned in = 0, out = 0, full = 0;
    while (out < 20000) {
        unsigned n = 1 + next_rnd() % 120000;
        if (in < 20000 && next_rnd() % 5 < 3) {
            if (avc_ring_push(&ring, payload + in % 97, n, NULL, 0, in, n)) in++;
            else full++;
        } else if (avc_ring_peek(&ring, &c)) {
            assert(c.ts == (int64_t)out && c.len == c.flags && !memcmp(c.p, payload + out % 97, c.len));
            avc_ring_pop(&ring);
            out++;
        }
        assert(ring.used <= AVC_RING_BYTES && ring.tail - ring.head <= AVC_RING_N);
    }
    assert(full > 0 && in == out && ring.used == 0);
    /* extra data follows the frame at the next 4-byte boundary, where the encoder puts it */
    assert(avc_ring_push(&ring, payload, 5, payload + 50, 9, 3, 0x40) && avc_ring_peek(&ring, &c));
    assert(c.len == 5 && c.total == 17 && !memcmp(c.p + 8, payload + 50, 9));

    /* A chunk that ends exactly at the end of the buffer: the next one wraps to the start (audit 2026-12-20,
     * F-R1: it used to read the zero-byte skip as "no wrap" and copy to data + AVC_RING_BYTES). */
    memset(&ring, 0, sizeof ring);
    static uint8_t mib[1u << 20];
    for (unsigned i = 0; i < sizeof mib; i++) mib[i] = (uint8_t)(i * 7u + 1u);
    for (unsigned k = 0; k < AVC_RING_BYTES / sizeof mib; k++) {
        assert(avc_ring_push(&ring, mib, sizeof mib, NULL, 0, k, 0));
        assert(avc_ring_peek(&ring, &c));
        avc_ring_pop(&ring);
    }
    assert(ring.at == AVC_RING_BYTES && ring.used == 0);
    for (unsigned k = 0; k < 3; k++) {
        assert(avc_ring_push(&ring, payload, 100, NULL, 0, 100 + k, 0) && avc_ring_peek(&ring, &c));
        assert(c.p >= ring.data && c.p + c.len <= ring.data + AVC_RING_BYTES);
        assert(c.ts == 100 + (int64_t)k && !memcmp(c.p, payload, 100));
        avc_ring_pop(&ring);
        assert(ring.at <= AVC_RING_BYTES && ring.used == 0);
    }
}

/* ---- 3. File thread ---- */
static unsigned space_calls, slow_every, slow_us, full_at, starts, fail_next;
static int avc_space(int fd) {
    (void)fd;
    space_calls++;
    if (slow_every && space_calls % slow_every == 0) usleep(slow_us);
    return !full_at || space_calls < full_at;
}
static void avc_status(int active, const char *state) { (void)active, (void)state; }
static FILE *avc_start_file(int internal, struct stat *original, int next) {
    (void)internal, (void)original;
    char name[32];
    if (next && fail_next) return NULL;
    snprintf(name, sizeof name, "writer%u.mp4", starts++);
    FILE *f = fopen(name, "wb+");
    assert(f && !(next ? mp4_next(&enc.movie, f) : mp4_begin(&enc.movie, f)));
    return f;
}
static int avc_close(FILE *f, const struct stat *original) {
    (void)original;
    int ok = enc.movie.count && !mp4_finish(&enc.movie);
    fclose(f);
    return ok;
}
/* One encoder output: an IDR every 30 frames, parameter sets in the extra data of the first. */
static uint8_t out_data[60000];
static buffer frame(unsigned i, unsigned size) {
    static const uint8_t extra[39] = {40, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 127, 15, 0, 0, 0,
                                      0, 0, 0, 1, 0x67, 100, 0, 52, 1, 0, 0, 0, 1, 0x68, 1};
    memset(out_data, 0x55, size);
    memcpy(out_data, (uint8_t[]){0, 0, 0, 1, i % 30 ? 0x61 : 0x65}, 5);
    buffer b = {.pBuffer = out_data, .nAllocLen = sizeof out_data, .nFilledLen = size,
                .nTimeStamp = 1000 + i * 16683ll};
    if (!i) {
        memset(out_data + ((size + 3) & ~3u), 0, 64);
        memcpy(out_data + ((size + 3) & ~3u), extra, sizeof extra);
        b.nFlags = OMX_BUFFERFLAG_EXTRADATA;
    }
    return b;
}
static unsigned clip_frames(const char *name) {
    FILE *f = fopen(name, "rb");
    replay r;
    assert(f && replay_open(&r, f));
    unsigned n = r.frames, delay, got = 0;
    static uint8_t dst[70000];
    while (replay_next(&r, dst, sizeof dst, &delay) > 0) got++;
    assert(got == n);
    free(r.meta);
    fclose(f);
    return n;
}
static void writer_begin(void) {
    memset(&wr, 0, sizeof wr);
    space_calls = slow_every = full_at = fail_next = starts = 0;
    wr.file = avc_start_file(0, &wr.original, 0);
    wr.beat = now_us();
    assert(!pthread_create(&wr.thread, NULL, avc_writer_main, NULL));
}
static void writer_end(void) {
    wr.closing = 1;
    pthread_join(wr.thread, NULL);
}
static void writer_test(void) {
    /* 4 s at 12 Mbit/s, fed eight times faster than live, with a 300 ms storage stall every 80 frames:
     * the encoder's side never waits and every frame is in the file. */
    writer_begin();
    slow_every = 80, slow_us = 300000;
    uint64_t worst = 0;
    for (unsigned i = 0; i < 240; i++) {
        buffer b = frame(i, 25000);
        uint64_t t = now_us();
        assert(avc_queue_output(&wr.ring, &b) == 1);
        t = now_us() - t;
        if (t > worst) worst = t;
        usleep(2000);
    }
    writer_end();
    printf("writer: 300 ms stalls, longest wait for the encoder %.1f ms, ring peak %u KiB\n", worst / 1e3,
           wr.ring.peak >> 10);
    assert(!wr.failed && !wr.full && wr.kept && worst < 100000);
    assert(wr.ring.peak > 25000 && clip_frames("writer0.mp4") == 240);

    /* Malformed output is reported, not queued. */
    buffer bad = frame(1, 100);
    bad.nOffset = bad.nAllocLen;
    assert(avc_queue_output(&wr.ring, &bad) < 0);
    bad = frame(1, 100);
    bad.pBuffer = NULL;
    assert(avc_queue_output(&wr.ring, &bad) < 0);

    /* Issue #27: an empty output buffer is nothing to write, not an error; nothing is queued. */
    const unsigned tail0 = atomic_load(&wr.ring.tail);
    buffer empty = frame(3, 100);
    empty.nFilledLen = 0;
    assert(avc_queue_output(&wr.ring, &empty) == AVC_QUEUE_EMPTY);
    empty.nOffset = empty.nAllocLen; /* at the very end, still in bounds */
    assert(avc_queue_output(&wr.ring, &empty) == AVC_QUEUE_EMPTY);
    empty.nFlags = OMX_BUFFERFLAG_EXTRADATA | OMX_BUFFERFLAG_EOS;
    assert(avc_queue_output(&wr.ring, &empty) == AVC_QUEUE_EMPTY);
    assert(atomic_load(&wr.ring.tail) == tail0);

    /* Issue #27: buffers without a picture (SEI, AUD, parameter sets alone) in an active
     * recording, and one before the first IDR, never end it; every picture is in the file. */
    static uint8_t sei[] = {0, 0, 0, 1, 0x06, 0x05, 0x01, 0x00, 0x80};
    static uint8_t aud[] = {0, 0, 0, 1, 0x09, 0xf0};
    static uint8_t sets[] = {0, 0, 0, 1, 0x67, 100, 0, 52, 1, 0, 0, 0, 1, 0x68, 1}; /* as in frame(0) */
    uint8_t *const extras[] = {sei, aud, sets};
    const unsigned extra_len[] = {sizeof sei, sizeof aud, sizeof sets};
    writer_begin();
    for (unsigned i = 0; i < 90; i++) {
        if (i % 10 == 0 || i == 1) {
            buffer x = {.pBuffer = extras[i / 10 % 3], .nAllocLen = extra_len[i / 10 % 3],
                        .nFilledLen = extra_len[i / 10 % 3], .nTimeStamp = 1000 + i * 16683ll};
            while (!avc_queue_output(&wr.ring, &x)) usleep(1000);
        }
        buffer b = frame(i, 500);
        while (!avc_queue_output(&wr.ring, &b)) usleep(1000);
    }
    writer_end();
    assert(!wr.failed && !wr.full && wr.kept && clip_frames("writer0.mp4") == 90);

    /* Rollover at an IDR, nothing lost between the files. */
    writer_begin();
    enc.movie.bytes = 0;
    const unsigned total = AVC_ROLL_FRAMES + 45;
    for (unsigned i = 0; i < total; i++) {
        buffer b = frame(i, 64);
        while (!avc_queue_output(&wr.ring, &b)) usleep(1000);
    }
    writer_end();
    assert(!wr.failed && wr.kept && starts == 2 && avc_segment == 1);
    assert(clip_frames("writer0.mp4") == AVC_ROLL_FRAMES && clip_frames("writer1.mp4") == 45);
    remove("writer1.mp4");

    /* Storage full: recording ends, the clip stays playable. */
    writer_begin();
    full_at = 50;
    for (unsigned i = 0; i < 100; i++) {
        buffer b = frame(i, 1000);
        assert(avc_queue_output(&wr.ring, &b) == 1);
    }
    writer_end();
    assert(wr.full && !wr.failed && wr.kept && clip_frames("writer0.mp4") == 49);

    /* The next file cannot be opened: reported as a failure, the first file is kept. */
    writer_begin();
    fail_next = 1;
    for (unsigned i = 0; i < AVC_ROLL_FRAMES + 30; i++) {
        buffer b = frame(i, 64);
        while (!avc_queue_output(&wr.ring, &b)) usleep(1000);
    }
    writer_end();
    assert(wr.failed && wr.why && !strcmp(wr.why, "error:next file"));
    assert(clip_frames("writer0.mp4") == AVC_ROLL_FRAMES);
}

/* The ring (avc_extra_size) and the writer (mp4_extra) read an encoder extra-data list the same way:
 * whatever the ring keeps, the writer takes. An end mark whose size field is 0 or garbage ended the
 * list for the ring but failed the recording in the writer (audit 2026-12-21). */
static void extra_agree_test(void) {
    static n3_mp4 m;
    static const uint32_t end_sizes[] = {0, 7, 19, 20, 0xffffffffu};
    for (unsigned i = 0; i < sizeof end_sizes / sizeof end_sizes[0]; i++) {
        uint8_t list[44] = {24, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 5, 0, 0, 0, 4, 0, 0, 0};
        for (int k = 0; k < 4; k++) list[24 + k] = (uint8_t)(end_sizes[i] >> 8 * k); /* end mark: type 0 at +12 */
        assert(avc_extra_size(list + 24, 20) == 20 && !mp4_extra(&m, list + 24, 20));
        assert(avc_extra_size(list, sizeof list) == 44 && !mp4_extra(&m, list, 44));
    }
    /* A broken entry that is not the end mark is still refused by both. */
    uint8_t bad[24] = {8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 5, 0, 0, 0};
    assert(!avc_extra_size(bad, sizeof bad) && mp4_extra(&m, bad, sizeof bad) == -1);
    assert(!m.nsps && !m.npps && !m.count);
}
int main(void) {
    raw_test();
    late_test();
    jitter_test();
    ring_test();
    extra_agree_test();
    writer_test();
    puts("n3_avc_writer: all tests passed");
    return 0;
}
