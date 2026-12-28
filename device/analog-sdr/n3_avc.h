/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Isolated worker mode of n3_analog_disp. Every buffer has one owner.
 * Only this process waits on OMX and the filesystem. Three threads: avc_capture_main copies
 * pictures out of the shared memory, avc_run scales and encodes them, avc_writer_main owns the file. */
#include "n3_mp4.h"
#ifndef SHM3_FMT_FIELD /* host tests: n3_analog_disp.c defines the SHM types itself */
#define SHM3_FMT_FIELD 1u
#endif
#include <OMX_Component.h>
#include "n3_lat_stats.h"
#if !defined(N3_AVC_TEST) || defined(N3_AVC_WRITER_TEST)
#include "n3_avc_queue.h"
#endif
#ifndef N3_AVC_TEST
#include "n3_feed.h"
#include "n3_stream.h"
#include <dirent.h>
#include <spawn.h>
#include <stdatomic.h>
#include <sys/prctl.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <sys/statfs.h>
#include <sys/wait.h>
#endif
#ifndef DVR_DIR /* the tests have their own */
#define DVR_DIR "/data/local/tmp/odji/"
#endif
#define AVC_REQUEST DVR_DIR "avc.request"
#define AVC_STATUS DVR_DIR "avc.status"
#define DJIREC_ACTIVE DVR_DIR "djirec.active" /* DJI's recorder may be recording for us (n3_djirec.h) */
#define SD_ROOT "/mnt/media_rw/sdcard0"
#define SD_FOLDER SD_ROOT "/DCIM/100MEDIA"
#define BENCH_FOLDER DVR_DIR "dvr"
#define AVC_LOCK DVR_DIR "avc.lock"       /* held by the one process that uses the encoder */
#define FEED_STATUS DVR_DIR "feed.status" /* the live feed's state, for the PC */
#define FEED_IDLE_US 30000000ULL          /* nobody reads the feed: it ends by itself */
#ifndef FEED_BLANK_US
#define FEED_BLANK_US 10000000ULL         /* nothing from the receiver: the session is over */
#endif
#ifndef FEED_LOCK_US
#define FEED_LOCK_US 5000000ULL           /* the start waits this long for a camera; the app waits 10 s */
#endif
#define FEED_CHANGED 3                    /* pictures of another size in a row: another video system */
#define SHM3_LOCKED 8u                    /* sdr_shm3_t.flags: a camera's picture, not the noise shown without one */
#define FEED_BITRATE 8000000u             /* 640x480 at 60 pictures a second */

typedef OMX_BUFFERHEADERTYPE buffer;
static struct {
    _Atomic unsigned error, state, ready[4], head, tail;
    buffer *in[4], *out[6], *queue[8];
    n3_mp4 movie;
    char path[160];
} enc;

static OMX_ERRORTYPE avc_event(void *h, void *a, OMX_EVENTTYPE e, OMX_U32 cmd, OMX_U32 data, void *d) {
    (void)h;
    (void)a;
    (void)d;
    if (e == OMX_EventCmdComplete && cmd == OMX_CommandStateSet)
        enc.state = data;
    if (e == OMX_EventError)
        enc.error = cmd ? cmd : 1;
    return OMX_ErrorNone;
}
static OMX_ERRORTYPE avc_empty(void *h, void *a, buffer *b) {
    (void)h;
    (void)a;
    for (int i = 0; i < 4; i++)
        if (b == enc.in[i])
            enc.ready[i] = 1;
    return OMX_ErrorNone;
}
static OMX_ERRORTYPE avc_fill(void *h, void *a, buffer *b) {
    (void)h;
    (void)a;
    unsigned t = enc.tail;
    if (t - enc.head >= 8) {
        enc.error = 1;
        return OMX_ErrorNone;
    }
    enc.queue[t % 8] = b;
    enc.tail = t + 1;
    return OMX_ErrorNone;
}
/* Encoder timestamps are microseconds on the capture clock; the file uses 90 kHz. */
static uint32_t avc_ticks(int64_t us) {
    return (uint32_t)((uint64_t)us * 9u / 100u);
}
/* 0 written, MP4_SKIP nothing written (a new segment waits for its IDR, or no picture), -1 error. */
static int avc_write(buffer *b) {
    size_t off = b->nOffset, len = b->nFilledLen, cap = b->nAllocLen;
    if (!len || !b->pBuffer || off > cap || len > cap - off || b->nTimeStamp < 0)
        return -1;
    size_t extra = (off + len + 3) & ~(size_t)3;
    if ((b->nFlags & OMX_BUFFERFLAG_EXTRADATA) &&
        (extra > cap || mp4_extra(&enc.movie, b->pBuffer + extra, cap - extra)))
        return -1;
    return mp4_nals(&enc.movie, b->pBuffer + off, len, avc_ticks(b->nTimeStamp), 0);
}

static int space_for_sample(uint64_t blocks, uint64_t bytes) {
    return bytes && blocks >= ((260ULL << 20) + bytes - 1) / bytes;
}

/* ---- Recording policy (audit P0-10 / P1-8), host-tested ---- */
/* The encoder keeps to its bitrate. 3 Mbit/s (until 2026-12-15) left ~6 kB for a 1080p picture. */
#define AVC_BITRATE_SD 12000000u
#define AVC_BITRATE_SAFE 3000000u     /* if the encoder refuses the others */
#define AVC_CHECKPOINT_US 3000000ULL /* moov rewrite: at most 3 s of a clip lost to a cut */
#define AVC_STALL_US 5000000ULL      /* frames in the encoder and no output: encoder hung */
#define AVC_KEY_WAIT_US 10000000ULL  /* new segment with no IDR: give up */
#define AVC_ROLL_FRAMES (MP4_MAX - 1200u)
#define AVC_ROLL_BYTES (MP4_BYTES_MAX - (64u << 20))
/* PAL 50 / NTSC 59.94 output rate from the published frame size. */
typedef struct {
    uint32_t q16, ticks;
} avc_rate;
static avc_rate avc_frame_rate(unsigned h, unsigned fmt) {
    unsigned lines = (fmt & SHM3_FMT_FIELD) ? 2 * h : h;
    if (lines >= 540)
        return (avc_rate){50u << 16, MP4_TIMESCALE / 50u};
    return (avc_rate){3928227u /* 59.94 * 65536 */, 1502u};
}
/* Capture time of a frame, kept strictly increasing by at least 1 ms so a
 * repeated or reordered daemon timestamp never makes the MP4 invalid. */
static uint64_t avc_capture_us(uint64_t ts_us, uint64_t last_us) {
    return ts_us > last_us + 1000u ? ts_us : last_us + 1000u;
}
/* 0 keep going, 1 start the next file at this IDR, 2 the file is full: start
 * the next one now (it drops frames until the next IDR). */
static int avc_roll_due(const n3_mp4 *m, int key, size_t next_bytes) {
    if (!m->count)
        return 0;
    if (m->count >= MP4_MAX || m->bytes + next_bytes + 8192u > MP4_BYTES_MAX)
        return 2;
    return key && (m->count >= AVC_ROLL_FRAMES || m->bytes >= AVC_ROLL_BYTES);
}
/* A capture gap (scan, retune, radio recovery) produces no input and must not
 * end the clip; only frames stuck inside the encoder do. */
static int avc_stalled(unsigned pending, uint64_t now, uint64_t last_out) {
    return pending && now - last_out > AVC_STALL_US;
}
/* Keep every clip with at least one sample: its last checkpoint plays. */
static int avc_keep(unsigned count) {
    return count > 0;
}
/* Left by an earlier recorder and safe to delete: our own layout with no moov
 * (no checkpoint was ever written), or an empty bench file. head is the first
 * 36 bytes (n of them read). Never DJI's own clips: those have other headers. */
static int avc_orphan(const uint8_t *head, size_t n, uint64_t size, int bench) {
    static const uint8_t ours[28] = {0, 0, 0, 28, 'f', 't', 'y', 'p', 'i', 's', 'o', 'm', 0, 0, 2, 0,
                                     'i', 's', 'o', 'm', 'a', 'v', 'c', '1', 'm', 'p', '4', '1'};
    if (!size)
        return bench;
    if (n < 36 || memcmp(head, ours, sizeof ours) || memcmp(head + 32, "free", 4))
        return 0;
    return mp4_be(head + 28) == MP4_FRONT - 28; /* selector still spans the front */
}
/* Clip numbers 0001..9999. The search starts after the highest number in the folder and
 * wraps once to 0001, so a DJI_9999.MP4 never blocks recording while a lower number is
 * free (O_EXCL decides which number is free). */
#define AVC_SLOT_MAX 9999
static int avc_slot_first(int after_highest) {
    return after_highest < 1 || after_highest > AVC_SLOT_MAX ? 1 : after_highest;
}
/* The number to try after i, or 0 when every number was tried once. */
static int avc_slot_next(int first, int i) {
    const int next = i >= AVC_SLOT_MAX ? 1 : i + 1;
    return next == first ? 0 : next;
}
static unsigned avc_segment;
#if !defined(N3_AVC_TEST) || defined(N3_AVC_WRITER_TEST)
/* ---- File thread ---- */
static int avc_space(int fd);
static void avc_status(int active, const char *state);
static FILE *avc_start_file(int internal, struct stat *original, int next);
static int avc_close(FILE *f, const struct stat *original);
static struct {
    avc_ring ring;
    pthread_t thread;
    _Atomic int closing;              /* set once nothing more is queued */
    _Atomic int failed, full, want_idr;
    _Atomic uint64_t beat;            /* the encoder loop is alive */
    _Atomic unsigned written, write_max; /* pictures in the files; longest write of the log window (us) */
    const char *why;                  /* read after failed */
    FILE *file;
    struct stat original;
    int internal, quiet, kept;
} wr;

/* Bytes of the encoder's extra-data list up to the parameter sets or the end mark, 0 if malformed. */
static size_t avc_extra_size(const uint8_t *p, size_t cap) {
    for (size_t at = 0; cap - at >= 20;) {
        uint32_t size = mp4_le(p + at), type = mp4_le(p + at + 12);
        if (size < 20 || size > cap - at)
            return !type ? at + 20 : 0;
        at += size;
        if (!type || type == 0x7f000001)
            return at;
    }
    return 0;
}
#define AVC_QUEUE_EMPTY 2
/* 1 queued (the buffer can go back to the encoder), AVC_QUEUE_EMPTY nothing to write (an empty
 * buffer: it goes back to the encoder as well), 0 the file thread is behind, -1 malformed. */
static int avc_queue_output(avc_ring *ring, const buffer *b) {
    size_t off = b->nOffset, len = b->nFilledLen, cap = b->nAllocLen, extra = 0, more = 0;
    if (!b->pBuffer || off > cap || len > cap - off || b->nTimeStamp < 0)
        return -1;
    if (!len)
        return AVC_QUEUE_EMPTY;
    if (b->nFlags & OMX_BUFFERFLAG_EXTRADATA) {
        extra = (off + len + 3) & ~(size_t)3;
        if (extra > cap || !(more = avc_extra_size(b->pBuffer + extra, cap - extra)))
            return -1;
    }
    if (len + 4 + more > AVC_RING_BYTES)
        return -1;
    return avc_ring_push(ring, b->pBuffer + off, (uint32_t)len, b->pBuffer + extra, (uint32_t)more,
                         b->nTimeStamp, (uint32_t)b->nFlags);
}
static void avc_writer_fail(const char *why) {
    wr.why = why;
    wr.failed = 1;
}
static void *avc_writer_main(void *arg) {
    (void)arg;
    uint64_t next_status = 0, next_ckpt = now_us(), key_wait = 0;
    int idr_asked = 0;
    for (;;) {
        const int closing = wr.closing; /* before the look at the ring: nothing is queued after it */
        avc_chunk c;
        const int have = avc_ring_peek(&wr.ring, &c);
        const uint64_t now = now_us();
        if (have && !wr.failed && !wr.full) {
            buffer b = {.pBuffer = (uint8_t *)c.p, .nAllocLen = c.total, .nFilledLen = c.len,
                        .nTimeStamp = c.ts, .nFlags = c.flags};
            int key = mp4_is_key(b.pBuffer, b.nFilledLen);
            int roll = avc_roll_due(&enc.movie, key, b.nFilledLen);
            if (!avc_space(fileno(wr.file))) {
                wr.full = 1;
                roll = 0;
            }
            if (!idr_asked && (roll || enc.movie.count >= AVC_ROLL_FRAMES - 600))
                wr.want_idr = idr_asked = 1; /* so the IDR the rollover waits for comes soon */
            if (roll) {
                /* Cap reached: close this file and continue in the next one. */
                avc_close(wr.file, &wr.original);
                avc_segment++;
                if (!(wr.file = avc_start_file(wr.internal, &wr.original, 1))) {
                    avc_writer_fail("error:next file");
                } else {
                    idr_asked = 0;
                    key_wait = key ? 0 : now;
                    if (!key)
                        wr.want_idr = 1; /* hard cap mid-GOP: the new file starts at the next IDR */
                    avc_status(1, "rollover");
                    next_ckpt = now;
                    fprintf(stderr, "AVC rollover to %s\n", enc.path);
                }
            }
            if (!wr.failed && !wr.full) {
                int rc = avc_write(&b);
                const uint64_t took = now_us() - now;
                if (took > wr.write_max)
                    wr.write_max = (unsigned)took;
                wr.written += !rc;
                if (rc < 0) {
                    avc_writer_fail("error:write");
                } else if (rc == MP4_SKIP && !enc.movie.count) {
                    /* The segment still waits for its first IDR. A skip once it has
                     * samples is a buffer without a picture (SEI, AUD, parameter sets). */
                    if (!key_wait)
                        key_wait = now;
                    else if (now - key_wait > AVC_KEY_WAIT_US)
                        avc_writer_fail("error:no IDR");
                } else if (rc == 0) {
                    key_wait = 0;
                }
            }
        }
        if (have)
            avc_ring_pop(&wr.ring);
        /* First sample at once, then every 3 s: what a power cut can lose. */
        if (!wr.failed && enc.movie.count > enc.movie.saved && (enc.movie.saved == 0 || now >= next_ckpt)) {
            const uint64_t from = now_us();
            if (mp4_checkpoint(&enc.movie))
                avc_writer_fail("error:write");
            const uint64_t took = now_us() - from;
            if (took > wr.write_max)
                wr.write_max = (unsigned)took;
            next_ckpt = now + AVC_CHECKPOINT_US;
        }
        /* The renderer's watchdog ends a worker whose status is stale: let it go stale when
         * either thread hangs, this one in storage or the other in the encoder. */
        if (!wr.quiet && now >= next_status && now - wr.beat < 2000000u) {
            avc_status(1, "recording");
            next_status = now + 1000000;
        }
        if (!have) {
            if (closing)
                break;
            usleep(2000);
        }
    }
    wr.kept = wr.file ? avc_close(wr.file, &wr.original) : 0;
    return NULL;
}
#endif
#ifndef N3_AVC_TEST
static int avc_wait(unsigned state) {
    for (int i = 0; i < 1200 && !enc.error; i++) {
        if (enc.state == state)
            return 0;
        usleep(1000);
    }
    fprintf(stderr, "AVC state %u failed: %x\n", state, enc.error);
    return -1;
}
static int avc_space(int fd) {
    struct statfs s;
    return !fstatfs(fd, &s) && s.f_bsize > 0 && space_for_sample(s.f_bavail, s.f_bsize);
}
/* vold removes the folder with the card; a folder on the parent file system is not a card. */
static int sd_card_present(void) {
    struct stat root, parent;
    return !stat(SD_ROOT, &root) && !stat("/mnt/media_rw", &parent) && root.st_dev != parent.st_dev;
}
static FILE *avc_open(int bench) {
    const char *folder = bench ? BENCH_FOLDER : SD_FOLDER;
    struct stat root, parent;
    if (!bench &&
        (stat(SD_ROOT, &root) || stat("/mnt/media_rw", &parent) || root.st_dev == parent.st_dev))
        return NULL;
    if (!bench)
        mkdir(SD_ROOT "/DCIM", 0770);
    mkdir(folder, 0770);
    int dir = open(folder, O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (dir < 0)
        return NULL;
    if (!avc_space(dir) || fstat(dir, &parent) || (!bench && root.st_dev != parent.st_dev)) {
        close(dir);
        return NULL;
    }
    int first = 1;
    DIR *list = fdopendir(dup(dir));
    if (!list) {
        close(dir);
        return NULL;
    }
    struct dirent *item;
    const char *prefix = bench ? "N3_" : "DJI_";
    size_t plen = strlen(prefix);
    while ((item = readdir(list))) {
        const char *n = item->d_name;
        if (strncasecmp(n, prefix, plen) || strspn(n + plen, "0123456789") != 4 || n[plen + 4] != '.')
            continue;
        /* Orphans of an earlier crash (no moov ever written) are removed so they
         * cannot hold free space under the reserve; anything recoverable stays. */
        struct stat st;
        if (!strcasecmp(n + plen + 4, ".MP4") && !fstatat(dir, n, &st, AT_SYMLINK_NOFOLLOW) &&
            S_ISREG(st.st_mode) && time(NULL) - st.st_mtime > 30) {
            uint8_t head[36];
            ssize_t got = 0;
            int fd = openat(dir, n, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
            if (fd >= 0) {
                got = pread(fd, head, sizeof head, 0);
                close(fd);
            }
            if (fd >= 0 && got >= 0 && avc_orphan(head, (size_t)got, (uint64_t)st.st_size, bench) &&
                !unlinkat(dir, n, 0)) {
                fprintf(stderr, "AVC removed orphan %s\n", n);
                continue;
            }
        }
        int id = atoi(n + plen);
        if (id >= first)
            first = id + 1;
    }
    closedir(list);
    int fd = -1;
    first = avc_slot_first(first);
    for (int i = first; i; i = avc_slot_next(first, i)) {
        char name[32];
        snprintf(name, sizeof name, "%s%04d.MP4", prefix, i);
        fd = openat(dir, name, O_CREAT | O_WRONLY | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd >= 0) {
            snprintf(enc.path, sizeof enc.path, "%s/%s", folder, name);
            break;
        }
        if (errno != EEXIST)
            break;
    }
    close(dir);
    if (fd < 0)
        return NULL;
    FILE *f = fdopen(fd, "wb");
    if (!f) {
        close(fd);
        unlink(enc.path);
    }
    return f;
}

/* Heartbeat for the renderer's watchdog (n3_dvr.h): rewritten at least once a
 * second while the worker runs, capture gap or not. state is one of
 * recording, rollover, saved, stopped, error:<what>. */
static void avc_status_put(int active, unsigned frames, const char *file, unsigned segment, const char *state) {
    int fd = open(AVC_STATUS ".tmp", O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
    if (fd < 0)
        return;
    int ok = dprintf(fd, "recording=%d\ndvr_frames=%u\ndvr_file=%s\nsegment=%u\nstate=%s\n", active,
                     frames, file, segment, state);
    if (!close(fd) && ok > 0)
        rename(AVC_STATUS ".tmp", AVC_STATUS);
}
static void avc_status(int active, const char *state) {
    avc_status_put(active, enc.movie.count, enc.path, avc_segment, state);
}

/* ---- Picture thread ---- */
static struct {
    avc_raws raws;
    pthread_t thread;
    shm_link link; /* follows a restarted receiver, so a recording survives a radio recovery */
    _Atomic int stop;
    _Atomic uint64_t alive; /* the receiver published something: a picture, noise or its scan screen */
} cap;
static void avc_render(buffer *b, const avc_raw *r, unsigned seq, int wide, uint64_t *ts_us) {
    static uint32_t canvas[CANVAS_W * CANVAS_H];
    static ui_list ui;
    if (!r) {
        render_synth_frame(canvas, seq);
        render_nv12(canvas, CANVAS_H, CANVAS_W, NULL, NULL, b->pBuffer);
        *ts_us = now_us();
        return;
    }
    const sdr_shm3_slot_t sl = r->sl;
    /* The daemon's publish time of this frame, not the time this worker got to it. */
    *ts_us = sl.ts_us ? sl.ts_us : now_us();
    ui.areas = ui.count = 0;
    const int osd = !cap.raws.clean; /* the live feed is the camera's picture only */
    if (osd) {
        char line[64];
        snprintf(line, sizeof line, "Analog  %u MHz  %d dB", r->freq_mhz, r->signal_db);
        ui_banner(&ui, line);
    }
    if (sl.fmt & SHM3_FMT_YUV) {
        live_overlay ov = { .strip = { .canvas = canvas }, .ui = &ui };
        if (osd) {
            memcpy(canvas, r->ovl, sizeof r->ovl);
            ov.strip.rect[ov.strip.count++] = (overlay_rect){0, SHM3_OVL_H, 0, SHM3_OVL_W};
        }
        /* The helpers share their cores with the decoder's FIFO threads. With a fixed share each picture waited
         * for the one that got the least time; now every thread takes the next free rows. */
        render_yuv_finish(r->pixels, sl.h, sl.stride, sl.fmt, wide, b->pBuffer, &ov, 0, 1, !cap.raws.whole);
        return;
    }
    if (wide) {
        /* QUALITY (ARGB) 16:9: scale the native 480/576 lines straight to 1080 like the live
         * picture does, not through the 640x360 canvas (audit P1-2: 360-line recordings). */
        render_nv12(r->pixels, sl.h, sl.stride, osd ? r->ovl : NULL, &ui, b->pBuffer);
    } else {
        /* 4:3 pillarbox: same 640x360 canvas as the live 4:3 QUALITY picture. */
        resample_shm3_to_640x360(r->pixels, sl.w, sl.h, sl.stride, osd ? r->ovl : NULL, wide, 0, canvas);
        render_nv12(canvas, CANVAS_H, CANVAS_W, NULL, &ui, b->pBuffer);
    }
}
static void *avc_capture_main(void *arg) {
    (void)arg;
    /* ~0.3 ms per picture. Above the scaling (nice -4), so a picture is copied before it is replaced. */
    (void)setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), -5);
    uint64_t next_map = now_us() + 1000000;
    uint32_t seen = 0;
    while (!cap.stop) {
        const uint32_t pub = __atomic_load_n(&cap.link.shm->pub_seq, __ATOMIC_ACQUIRE);
        const uint32_t commit = __atomic_load_n(&cap.link.shm->commit_seq, __ATOMIC_ACQUIRE);
        if (commit != seen) {
            seen = commit;
            cap.alive = now_us();
        }
        if (!avc_raw_take(&cap.raws, cap.link.shm)) {
            struct timespec ts = {0, 20000000};
            syscall(SYS_futex, (uint32_t *)&cap.link.shm->pub_seq, FUTEX_WAIT, pub, &ts, NULL, 0);
        }
        if (now_us() >= next_map) {
            if (shm_attach(DEFAULT_SHM_PATH, &cap.link) > 0)
                cap.raws.primed = 0;
            next_map = now_us() + 1000000;
        }
    }
    return NULL;
}
/* Finalise or keep the current file. Returns 1 when it holds a playable clip. */
static int avc_close(FILE *f, const struct stat *original) {
    int ok = enc.movie.count && !mp4_finish(&enc.movie);
    if (ok)
        ok = !ftruncate(fileno(f), MP4_FRONT + 8 + enc.movie.bytes);
    if (ok)
        ok = !fsync(fileno(f));
    if (fclose(f))
        ok = 0;
    if (avc_keep(enc.movie.count))
        return 1; /* not finalised: its last checkpoint still plays */
    struct stat current;
    if (!lstat(enc.path, &current) && current.st_dev == original->st_dev &&
        current.st_ino == original->st_ino)
        unlink(enc.path);
    return ok;
}
static FILE *avc_start_file(int internal, struct stat *original, int next) {
    FILE *f = avc_open(internal);
    if (!f)
        return NULL;
    if (fstat(fileno(f), original) || (next ? mp4_next(&enc.movie, f) : mp4_begin(&enc.movie, f))) {
        fclose(f);
        unlink(enc.path);
        return NULL;
    }
    return f;
}
/* Best effort. The N3 encoder answers OMX_ErrorNotImplemented (bench 2026-12-14) and
 * keeps its own IDR every 30 frames, which is what rollover actually waits for. */
static void avc_request_idr(void *h) {
    OMX_CONFIG_INTRAREFRESHVOPTYPE idr = {.nSize = sizeof idr, .nVersion.nVersion = 1, .nPortIndex = 1,
                                          .IntraRefreshVOP = OMX_TRUE};
    if (OMX_SetConfig(h, OMX_IndexConfigVideoIntraVOPRefresh, &idr))
        fprintf(stderr, "AVC IDR request not supported; rolling over at the next IDR\n");
}
/* A line every 2 s while recording. lost: never taken, because all 8 places were in use (full) or the copy came too
 * late (late). scale_us is wall time, cpu the whole worker in % of one core: a long scale_us with a low cpu means the
 * other threads left it no time. */
#define AVC_LOG_US 2000000u
static struct {
    uint64_t at, cpu_us;
    unsigned taken, submitted, written, lost, full, halved;
    uint64_t submit_us, wait_us;
    n3_lat_stats scale;
} avc_seen;
static uint64_t avc_cpu_us(void) {
    struct rusage u;
    if (getrusage(RUSAGE_SELF, &u))
        return 0;
    return (uint64_t)(u.ru_utime.tv_sec + u.ru_stime.tv_sec) * 1000000u + (uint64_t)(u.ru_utime.tv_usec + u.ru_stime.tv_usec);
}
static void avc_log(uint64_t now, unsigned submitted) {
    if (now - avc_seen.at < AVC_LOG_US)
        return;
    const unsigned taken = cap.raws.tail, written = wr.written, lost = cap.raws.lost, full = cap.raws.lost_full,
                   halved = cap.raws.halved, sent = submitted - avc_seen.submitted;
    const uint64_t cpu = avc_cpu_us();
    uint32_t p50, p95;
    n3_lat_report(&avc_seen.scale, &p50, &p95);
    fprintf(stderr,
            "AVC: taken=%u submitted=%u written=%u lost=%u full=%u late=%u half=%u queue=%u queue_max=%u scale_us=%u/%u "
            "submit_us=%u cpu=%u%% enc_wait_ms=%u write_max_us=%u ring_kb=%u\n",
            taken - avc_seen.taken, sent, written - avc_seen.written, lost - avc_seen.lost, full - avc_seen.full,
            lost - avc_seen.lost - (full - avc_seen.full), halved - avc_seen.halved, taken - cap.raws.head,
            atomic_exchange(&cap.raws.peak, 0u), p50, p95, sent ? (unsigned)(avc_seen.submit_us / sent) : 0u,
            (unsigned)((cpu - avc_seen.cpu_us) * 100u / (now - avc_seen.at)), (unsigned)(avc_seen.wait_us / 1000u),
            atomic_exchange(&wr.write_max, 0u), (unsigned)(wr.ring.used / 1024u));
    avc_seen.at = now;
    avc_seen.cpu_us = cpu;
    avc_seen.taken = taken;
    avc_seen.submitted = submitted;
    avc_seen.written = written;
    avc_seen.lost = lost;
    avc_seen.full = full;
    avc_seen.halved = halved;
    avc_seen.submit_us = avc_seen.wait_us = 0;
}
/* Live stream mode: an encoder buffer goes to the PC instead of a file. The parameter sets can come in
 * the extra data behind the picture, as for the MP4. */
static void avc_stream_output(n3_stream *st, const buffer *b) {
    const size_t off = b->nOffset, len = b->nFilledLen, cap = b->nAllocLen;
    if (!len || !b->pBuffer || off > cap || len > cap - off)
        return;
    if (b->nFlags & OMX_BUFFERFLAG_EXTRADATA) {
        const uint8_t *p = b->pBuffer + ((off + len + 3) & ~(size_t)3);
        for (size_t n = (off + len + 3) & ~(size_t)3; n <= cap && cap - n >= 20;) {
            const uint32_t size = mp4_le(p), type = mp4_le(p + 12), bytes = mp4_le(p + 16);
            if (!type || size < 20 || size > cap - n || bytes > size - 20)
                break;
            if (type == 0x7f000001)
                stream_config(st, p + 20, bytes);
            p += size;
            n += size;
        }
    }
    (void)stream_push(st, b->pBuffer + off, len);
}
/* The goggles have one H.264 encoder session to give: recording to MP4 and the live feed take turns.
 * 0 when the other one has it. The lock is the open file, so it ends with the process, however it ends. */
static int avc_claim(void) {
    const int fd = open(AVC_LOCK, O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0666);
    if (fd < 0)
        return 1; /* cannot tell: go on as before the lock existed */
    if (flock(fd, LOCK_EX | LOCK_NB)) {
        close(fd);
        return 0;
    }
    return 1;
}
/* What the live feed is doing, for the PC app: rewritten every second while it runs. taken: pictures copied from
 * the receiver; missed: published but not taken, queue_full of them because the encoder loop was behind.
 * state is starting, live, stopped, ended:<why> or error:<what>. */
static n3_stream feed;
static const char *feed_end = "error:encoder"; /* how avc_run ended, when it ran as the live feed */
static void feed_status(const char *state) {
    int fd = open(FEED_STATUS ".tmp", O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
    if (fd < 0)
        return;
    int ok = dprintf(fd, "feed_pid=%d\nfeed_state=%s\nfeed_reader=%d\nfeed_sent=%u\nfeed_dropped=%u\nfeed_bytes=%llu\n"
                     "feed_taken=%u\nfeed_missed=%u\nfeed_queue_full=%u\n",
                     (int)getpid(), state, feed.q && feed.client >= 0, feed.sent, feed.dropped,
                     (unsigned long long)feed.bytes, cap.raws.tail, cap.raws.lost, cap.raws.lost_full);
    if (!close(fd) && ok > 0)
        rename(FEED_STATUS ".tmp", FEED_STATUS);
}
/* port 0: record to a file. Otherwise the live feed: no file, the H.264 goes to a PC that connects to
 * this TCP port (n3_stream.h). It ends on SIGTERM, after seconds (when not 0), when nobody has read it
 * for FEED_IDLE_US or when the receiver has published nothing for FEED_BLANK_US.
 * Negative port: also on the USB network. */
static int avc_run(int synth, int wide, int port, unsigned seconds) {
    prctl(PR_SET_NAME, port ? "n3_feed" : "n3_avc", 0, 0, 0); /* the launcher waits for n3_avc when it stops */
    signal(SIGTERM, on_sig);
    signal(SIGINT, on_sig);
    /* posix_spawn inherits VIDEO0 FIFO priority and CPU affinity. */
    struct sched_param normal = {0};
    cpu_set_t allowed;
    CPU_ZERO(&allowed);
    for (int i = 1; i <= 3; ++i)
        CPU_SET(i, &allowed);
    if (sched_setscheduler(0, SCHED_OTHER, &normal) || sched_setaffinity(0, sizeof allowed, &allowed))
        return 1;
    /* Ahead of DJI's programs, behind the live picture (its helpers have nice -10, the decoder and the rows ahead of the
     * scan are real time). With nice 8 three clips from the menu lost 19 to 21 % of their pictures (goggles, 2026-12-26).
     * NatasFX measured 16 to 19 % there, 3.5 % with 0 and 0.1 % with -4, and the same live picture; with
     * the menu open still 21 % (pull request 74). */
    if (setpriority(PRIO_PROCESS, 0, -4))
        fprintf(stderr, "AVC: priority not raised, errno=%d\n", errno); /* slower, but it records */
    if (port)
        (void)setpriority(PRIO_PROCESS, 0, 8); /* the live feed gives way to DJI's programs */
    /* Scaling one 1080p frame on this thread alone kept up with 41 of 59.94 fps
     * next to the live pipeline (bench, 2026-12-14). Split it like the live
     * renderer does; the helpers inherit the priority set above. */
    render_background = 1;
    yuv_geom[0].vlinear = yuv_geom[1].vlinear = 1;
    render_helpers_start();
    avc_rate rate = {60u << 16, MP4_TIMESCALE / 60u};
    /* DJI's recorder may go on without its worker, so its marker counts too. */
    if ((port || !synth) && (!avc_claim() || (port && !access(DJIREC_ACTIVE, F_OK)))) {
        fprintf(stderr, "AVC encoder in use by %s\n", port ? "a recording" : "the live feed");
        feed_end = "error:recording";
        if (!port)
            avc_status(0, "error:live feed on");
        return 1;
    }
    if (!synth) {
        if (shm_attach(DEFAULT_SHM_PATH, &cap.link) < 0) {
            feed_end = "error:no session";
            return 1;
        }
        /* Without a camera the receiver shows noise, and its size says nothing about the camera to come. It sets
         * the flag just before it switches the slot, so the flag has to be there twice. */
        const uint64_t limit = now_us() + FEED_LOCK_US;
        int locked = 0;
        while (port && locked < 2 && !g_stop && now_us() < limit) {
            (void)shm_attach(DEFAULT_SHM_PATH, &cap.link);
            locked = (cap.link.shm->flags & SHM3_LOCKED) ? locked + 1 : 0;
            usleep(20000);
        }
        if (port && locked < 2) {
            feed_end = g_stop ? "stopped" : "error:no picture";
            return 1;
        }
        unsigned slot = __atomic_load_n(&cap.link.shm->active_slot, __ATOMIC_ACQUIRE) % SHM3_NSLOTS;
        rate = avc_frame_rate(cap.link.shm->slot[slot].h, cap.link.shm->slot[slot].fmt);
    }
    int internal = synth; /* only the colour-bar bench writes to /data: no card, no recording */
    unsigned bitrate = port ? FEED_BITRATE : AVC_BITRATE_SD;
    /* The encoder's picture. A recording is always the screen's size; the feed asks for the receiver's
     * own (n3_feed.h) and takes the screen's size if the encoder refuses. */
    unsigned pic_w = DISP_W, pic_h = DISP_H, pic_stride = DISP_STRIDE, pic_slice = DISP_H;
    int native = port && !getenv("N3_FEED_1080");
    if (native) {
        pic_w = pic_stride = FEED_W;
        pic_h = pic_slice = 480;
        if (!synth) {
            const unsigned slot = __atomic_load_n(&cap.link.shm->active_slot, __ATOMIC_ACQUIRE) % SHM3_NSLOTS;
            const unsigned fmt = cap.link.shm->slot[slot].fmt;
            const unsigned lines = feed_lines(cap.link.shm->slot[slot].h, fmt & SHM3_FMT_FIELD);
            if (lines >= 240 && lines <= SHM3_MAX_H)
                pic_h = pic_slice = lines;
        }
    }
    if (port && !native)
        bitrate = AVC_BITRATE_SD;
    void *hal = dlopen("libduml_hal.so", RTLD_NOW | RTLD_GLOBAL);
    void *core = dlopen("libOmxCore.so", RTLD_NOW);
    if (!hal || !core)
        return 1;
    fn_hal_init_t hal_init = dlsym(hal, "duss_hal_initialize");
    static duss_hal_dev_desc_t devices[1];
    __typeof__(&OMX_Init) init = dlsym(core, "OMX_Init");
    __typeof__(&OMX_Deinit) deinit = dlsym(core, "OMX_Deinit");
    __typeof__(&OMX_GetHandle) get = dlsym(core, "OMX_GetHandle");
    __typeof__(&OMX_FreeHandle) release = dlsym(core, "OMX_FreeHandle");
    OMX_CALLBACKTYPE cb = {avc_event, avc_empty, avc_fill};
    void *h = NULL;
    if (!hal_init || !init || !get || !release || !deinit || hal_init(devices) || init() ||
        get(&h, "OMX.dji.video_encoder.avc.vc8000e", NULL, &cb))
        return 1;
    _Static_assert(sizeof(OMX_PARAM_PORTDEFINITIONTYPE) == 112, "N3 OMX ABI");
    for (unsigned i = 0; i < 2; i++) {
        OMX_PARAM_PORTDEFINITIONTYPE p = {.nSize = sizeof p, .nVersion.nVersion = 1, .nPortIndex = i};
        if (OMX_GetParameter(h, OMX_IndexParamPortDefinition, &p))
            return 1;
        unsigned count = i ? 6 : 4;
        const OMX_PARAM_PORTDEFINITIONTYPE stock = p;
        p.nBufferCountActual = count;
        p.format.video.nBitrate = bitrate;
        p.format.video.xFramerate = rate.q16; /* PAL 50, NTSC 59.94 (audit P1-8) */
        if (native) {
            p.format.video.nFrameWidth = pic_w;
            p.format.video.nFrameHeight = pic_h;
            if (!i) {
                p.format.video.nStride = (OMX_S32)pic_stride;
                p.format.video.nSliceHeight = pic_slice;
            }
        }
        int refused = OMX_SetParameter(h, OMX_IndexParamPortDefinition, &p);
        if (native && !i && (refused || OMX_GetParameter(h, OMX_IndexParamPortDefinition, &p) ||
                             p.format.video.nFrameWidth != pic_w || p.format.video.nFrameHeight != pic_h ||
                             p.format.video.nStride < (OMX_S32)pic_w || p.format.video.nSliceHeight < pic_h)) {
            fprintf(stderr, "AVC feed: encoder refuses %ux%u, sending %ux%u\n", pic_w, pic_h, DISP_W, DISP_H);
            native = 0;
            pic_w = DISP_W, pic_h = DISP_H, pic_stride = DISP_STRIDE, pic_slice = DISP_H;
            bitrate = AVC_BITRATE_SD;
            p = stock;
            p.nBufferCountActual = count;
            p.format.video.nBitrate = bitrate;
            p.format.video.xFramerate = rate.q16;
            refused = OMX_SetParameter(h, OMX_IndexParamPortDefinition, &p);
        }
        if (refused && bitrate != AVC_BITRATE_SAFE) {
            p.format.video.nBitrate = bitrate = AVC_BITRATE_SAFE;
            refused = OMX_SetParameter(h, OMX_IndexParamPortDefinition, &p);
        }
        if (refused ||
            OMX_GetParameter(h, OMX_IndexParamPortDefinition, &p))
            return 1;
        OMX_VIDEO_PORTDEFINITIONTYPE v = p.format.video;
        if (native && !i) { /* the encoder may round them up */
            pic_stride = (unsigned)v.nStride;
            pic_slice = v.nSliceHeight;
        }
        if (p.nBufferCountActual != count || p.eDir != i || v.nFrameWidth != pic_w ||
            v.nFrameHeight != pic_h ||
            (i ? v.eCompressionFormat != OMX_VIDEO_CodingAVC
               : (v.eColorFormat != OMX_COLOR_FormatYUV420SemiPlanar || (unsigned)v.nStride != pic_stride ||
                  v.nSliceHeight != pic_slice)))
            return 1;
        for (unsigned j = 0; j < count; j++) {
            buffer **b = i ? &enc.out[j] : &enc.in[j];
            if (OMX_AllocateBuffer(h, b, i, NULL, p.nBufferSize) || !*b || !(*b)->pBuffer ||
                (!i && (*b)->nAllocLen < pic_stride * pic_slice + pic_stride * (pic_h / 2)))
                return 1;
            if (!i)
                enc.ready[j] = 1;
        }
        fprintf(stderr, "AVC port %u: %ux%u stride %u slice %u, %u bit/s, %u buffers of %u bytes\n", i, pic_w, pic_h,
                i ? 0 : pic_stride, i ? 0 : pic_slice, (unsigned)v.nBitrate, count,
                (unsigned)p.nBufferSize);
    }
    if (OMX_SendCommand(h, OMX_CommandStateSet, OMX_StateIdle, NULL) || avc_wait(OMX_StateIdle) ||
        OMX_SendCommand(h, OMX_CommandStateSet, OMX_StateExecuting, NULL) ||
        avc_wait(OMX_StateExecuting))
        return 1;
    for (int i = 0; i < 6; i++)
        if (OMX_FillThisBuffer(h, enc.out[i]))
            return 1;
    if (port && stream_open(&feed, (unsigned)abs(port), port < 0)) {
        fprintf(stderr, "AVC stream: port %d not available: %s\n", abs(port), strerror(errno));
        feed_end = "error:port";
        return 1;
    }
    errno = 0;
    FILE *f = port ? NULL : avc_start_file(internal, &wr.original, 0);
    if (!f && !port) {
        /* SELinux keeps a session that the PC started (su) off the SD card. */
        const char *why = errno == EACCES || errno == EPERM ? "error:no access" : "error:storage";
        fprintf(stderr, "AVC storage unavailable: %s\n", strerror(errno));
        avc_status(0, why);
        return 1;
    }
    enc.movie.frame_ticks = rate.ticks;
    if (!synth && !port)
        avc_status(1, "recording");
    wr.file = f;
    wr.internal = internal;
    wr.quiet = synth;
    wr.beat = now_us();
    cap.raws.whole = access(DVR_DIR "no_avc_light", F_OK) == 0; /* for the bench: scale as before */
    avc_seen.at = wr.beat;
    avc_seen.cpu_us = avc_cpu_us();
    cap.raws.clean = port != 0;
    if (!port && pthread_create(&wr.thread, NULL, avc_writer_main, NULL)) {
        avc_close(f, &wr.original);
        avc_status(0, "error:thread");
        return 1;
    }
    const char *why = "saved";
    unsigned seq = 0, submitted = 0, outputs = 0;
    uint64_t start = now_us(), last_out = start, drain = 0, first_us = 0, last_us = 0;
    uint64_t last_reader = start, next_feed = 0;
    int other = 0;
    cap.alive = start;
    int failed = 0, capturing = !synth && !pthread_create(&cap.thread, NULL, avc_capture_main, NULL);
    if (!synth && !capturing)
        failed = 1, why = "error:thread";
    while (!failed && !enc.error) {
        uint64_t now = now_us();
        wr.beat = now;
        if (!synth && !port)
            avc_log(now, submitted);
        if (wr.failed)
            break;
        if (port) {
            stream_poll(&feed);
            if (feed.client >= 0)
                last_reader = now;
            if (!drain) {
                if (g_stop || (seconds && now - start > seconds * 1000000ULL))
                    why = "stopped";
                else if (!synth && now - last_reader > FEED_IDLE_US)
                    why = "ended:no reader";
                else if (!synth && now > cap.alive + FEED_BLANK_US)
                    why = "ended:no picture";
                if (strcmp(why, "saved"))
                    drain = now;
            }
            if (now >= next_feed) {
                feed_status(outputs ? "live" : "starting");
                next_feed = now + 1000000;
            }
        } else if (!drain && (wr.full || g_stop || (!synth && getppid() == 1) ||
                              (synth ? submitted >= 120 : access(AVC_REQUEST, F_OK) != 0)))
            drain = now;
        if (wr.want_idr) {
            wr.want_idr = 0;
            avc_request_idr(h);
        }
        while (enc.head != enc.tail) {
            buffer *b = enc.queue[enc.head % 8];
            int rc = port ? 1 : avc_queue_output(&wr.ring, b);
            if (port)
                avc_stream_output(&feed, b);
            if (!rc)
                break; /* storage is far behind: the encoder waits, and pictures are dropped whole */
            /* AVC_QUEUE_EMPTY (nothing to write) counts as an output too: an encoder that answers a
             * picture with an empty buffer must not leave it pending and trip the stall check. */
            enc.head++;
            outputs++;
            last_out = now;
            if (rc < 0) {
                failed = 1, why = "error:write";
                break;
            }
            b->nFilledLen = 0;
            b->nFlags = 0;
            b->nOffset = 0;
            if (OMX_FillThisBuffer(h, b)) {
                failed = 1, why = "error:encoder";
                break;
            }
        }
        if (failed)
            break;
        /* outputs can run ahead by a codec-config buffer: never let pending wrap. */
        if (avc_stalled(submitted > outputs ? submitted - outputs : 0, now, last_out)) {
            failed = 1, why = enc.head != enc.tail ? "error:storage stalled" : "error:encoder stalled";
            break;
        }
        if (drain) {
            if (outputs >= submitted || now - drain > 500000)
                break;
            usleep(1000);
            continue;
        }
        const avc_raw *raw = synth ? NULL : avc_raw_head(&cap.raws);
        int i = 0;
        while (i < 4 && !enc.ready[i])
            i++;
        if (i == 4 || (synth ? now - start < submitted * 16667ULL : !raw)) {
            usleep(1000);
            if (raw)
                avc_seen.wait_us += now_us() - now; /* pictures wait, but the encoder has no free buffer */
            continue;
        }
        buffer *b = enc.in[i];
        uint64_t ts = 0;
        if (native) {
            static uint8_t made[SHM3_MAX_H * FEED_ROW];
            const int noise = raw && !(raw->sl.fmt & SHM3_FMT_YUV) && !(raw->flags & SHM3_LOCKED); /* always ARGB */
            unsigned rows = raw ? raw->sl.h : 480;
            const int field = raw && (raw->sl.fmt & SHM3_FMT_FIELD);
            /* NTSC became PAL or the other way round: the encoder's picture no longer fits */
            if (!noise && feed_lines(rows, field) != pic_h) {
                if (++other >= FEED_CHANGED) {
                    why = "ended:picture changed";
                    drain = now;
                }
                avc_raw_drop(&cap.raws);
                continue;
            }
            other = 0;
            const uint8_t *from = made;
            if (!raw) {
                feed_bars(made, 480, ++seq);
            } else if (raw->sl.fmt & SHM3_FMT_YUV) {
                from = (const uint8_t *)raw->pixels;
            } else {
                rows = field ? pic_h / 2u : pic_h;
                feed_from_argb(raw->pixels, raw->sl.h, made, rows);
            }
            feed_picture(from, rows, field,
                         raw && (raw->sl.fmt & SHM3_FMT_PARITY), b->pBuffer, pic_stride, pic_slice);
            ts = raw && raw->sl.ts_us ? raw->sl.ts_us : now_us();
        } else {
            const uint64_t scale = now_us();
            avc_render(b, raw, ++seq, wide, &ts);
            n3_lat_add(&avc_seen.scale, scale, now_us());
        }
        if (raw)
            avc_raw_drop(&cap.raws);
        if (!first_us)
            first_us = last_us = ts - 1000;
        last_us = avc_capture_us(ts, last_us);
        enc.ready[i] = 0;
        b->nFilledLen = b->nAllocLen;
        b->nOffset = 0;
        b->nFlags = OMX_BUFFERFLAG_ENDOFFRAME;
        b->nTimeStamp = (OMX_TICKS)(last_us - first_us);
        const uint64_t submit = now_us();
        if (OMX_EmptyThisBuffer(h, b)) {
            failed = 1, why = "error:encoder";
            break;
        }
        avc_seen.submit_us += now_us() - submit;
        if (submitted == outputs)
            last_out = now; /* the stall clock starts with the first frame in flight */
        submitted++;
    }
    if (enc.error && !failed)
        failed = 1, why = "error:encoder";
    cap.stop = 1;
    wr.closing = 1;
    if (capturing)
        pthread_join(cap.thread, NULL);
    if (port) {
        fprintf(stderr, "AVC stream port=%d readers=%u sent=%u dropped=%u bytes=%llu taken=%u lost=%u full=%u end=%s\n", abs(port),
                feed.clients, feed.sent, feed.dropped, (unsigned long long)feed.bytes, cap.raws.tail,
                cap.raws.lost, cap.raws.lost_full, why);
        feed_end = !strcmp(why, "saved") ? "stopped" : why;
        feed_status(feed_end); /* before the PC sees the end: closing the encoder takes a while */
        stream_close(&feed);
    } else {
        pthread_join(wr.thread, NULL);
    }
    if (wr.failed && !failed)
        failed = 1, why = wr.why;
    if (wr.full && !failed)
        why = "error:storage full";
    fprintf(stderr, "AVC wall_us=%llu cpu_us=%llu\n", (unsigned long long)(now_us() - start), (unsigned long long)avc_cpu_us());
    const int kept = wr.kept;
    const char *state = !strncmp(why, "error", 5) ? why : kept ? "saved" : "stopped";
    if (!synth && !port)
        avc_status(0, state);
    fprintf(stderr, "AVC %s submitted=%u frames=%u lost=%u full=%u half=%u bitrate=%u ring_peak=%u segments=%u kept=%d "
            "state=%s error=%x\n", enc.path, submitted, enc.movie.count, cap.raws.lost, cap.raws.lost_full, cap.raws.halved, bitrate, wr.ring.peak,
            avc_segment + 1, kept, state, enc.error);
    if (!OMX_SendCommand(h, OMX_CommandStateSet, OMX_StateIdle, NULL) && !avc_wait(OMX_StateIdle) &&
        !OMX_SendCommand(h, OMX_CommandStateSet, OMX_StateLoaded, NULL)) {
        for (int i = 0; i < 4; i++)
            OMX_FreeBuffer(h, 0, enc.in[i]);
        for (int i = 0; i < 6; i++)
            OMX_FreeBuffer(h, 1, enc.out[i]);
        if (!avc_wait(OMX_StateLoaded)) {
            release(h);
            deinit();
        }
    }
    return failed ? 1 : 0;
}

#endif
