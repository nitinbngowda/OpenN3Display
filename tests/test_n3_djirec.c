/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Host test of the client of DJI's recorder (n3_djirec.h): the real header against a model of the service.
 *
 * One fake clock. Every wait of the calling thread moves it, and each 0.1 s of it the watching thread has its turn, also
 * while a call into the service is blocked; so both threads run here in one, always in the same order. A run ends as the
 * process does, whatever the calling thread is doing then. Built and run by tests/test_n3_djirec.py. */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef _WIN32
#define O_NOFOLLOW 0
#define O_CLOEXEC 0
#endif

#define CHECK(c)                                                                  \
    do {                                                                          \
        if (!(c)) {                                                               \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); \
            exit(1);                                                              \
        }                                                                         \
    } while (0)

static uint64_t mono_us;
static uint64_t now_us(void) {
    return mono_us;
}
static int g_stop;
#define N3_AVC_TEST
#define N3_DJIREC_TEST
#include "n3_avc.h"
#include "n3_mov_fix.h"

/* ---- The goggles around the worker ---- */
#define SD "/mnt/media_rw/sdcard0/DCIM/100MEDIA/"
static struct {
    int card, room, su, opt_out, runs; /* runs: init.svc.dji_media_server */
    int request, parent;
    int feed; /* the live feed has the encoder */
    uint64_t stop_at, term_at, orphan_at, full_at, pause_at; /* the pilot's stop, SIGTERM, the renderer
                                                                   * dies, the card is full, the service is paused */
} env;
static int sd_card_present(void) {
    return env.card;
}
static int avc_claim(void) { /* the encoder is free unless the live feed has it */
    return !env.feed;
}
static int dr_room(void) {
    return env.room;
}
static int dr_is_su(void) {
    return env.su;
}
static int dr_service_runs(void) {
    return env.runs;
}
static void dr_process(int watched) {
    (void)watched;
}

/* avc.status as the renderer sees it */
static struct {
    int active, writes, was_active;
    unsigned segment, frames, fixes;
    char file[160], state[48];
    uint64_t at, first_active;
} seen;
static void avc_status_put(int active, unsigned frames, const char *file, unsigned segment, const char *state);

/* djirec.active */
#define BOOT "0f0e0d0c-boot"
static struct {
    int exists, locked, fd, other_lock; /* other_lock: another process holds it */
    int full;                           /* no room for its text */
    unsigned ino, fd_ino;
    char text[400];
} mark;
enum { FD_MARK = 50, FD_BOOT = 51 };

/* ---- The model of dji_media_server's normal recorder ---- */
typedef struct {
    void *time, *status, *error, *died;
} raw_calls;
static struct {
    int there;                    /* the service answers */
    int status, next;             /* next status at due */
    uint64_t due, began;
    int number;                   /* of the last clip; 0: none yet */
    int same_name;                /* the next clip gets the name of the last one again */
    int64_t closed_ms, clip_ms;
    int starts, stops, gets, sets;
    int start_rc, busy_starts;    /* start answers start_rc; or -1005 this many times */
    int never;                    /* an accepted start does nothing */
    uint64_t block_connect, block_start, block_stop, close_us;
    uint64_t foreign_every;       /* someone stops it this long after each start */
    uint64_t split_at, dies_at, appears_at;
    int reached_client;
} srv;
static struct {
    char path[8][80];
    long long ms[8];
    int n;
} fixed;
static int in_worker;
static jmp_buf process_end;

static void clip_name(char *out, size_t cap, int number) {
    if (number)
        snprintf(out, cap, SD "DJI_%04d.MOV", number);
    else
        snprintf(out, cap, "/blackbox/default.mov");
}
static int dr_watch(void);
static void dr_on_status(void *user, int id, int status);
static void dr_on_died(void *user);
static void srv_tell(int status) {
    srv.status = status;
    if (srv.reached_client) {
        dr_on_status(NULL, 3, 3); /* the stream's recorder never counts */
        dr_on_status(NULL, 0, status);
    }
}
static void server_step(void) {
    if (srv.appears_at && mono_us >= srv.appears_at) {
        srv.appears_at = 0;
        srv.there = srv.reached_client = 1;
        srv_tell(srv.status);
    }
    if (!srv.there)
        return;
    if (srv.dies_at && mono_us >= srv.dies_at) {
        srv.dies_at = 0;
        srv.there = srv.reached_client = 0;
        dr_on_died(NULL);
        return;
    }
    if (srv.status == 3) {
        srv.clip_ms = (int64_t)((mono_us - srv.began) / 1000);
        if (srv.split_at && mono_us >= srv.split_at) {
            srv.split_at = 0;
            srv.closed_ms += srv.clip_ms;
            srv.clip_ms = 0;
            srv.began = mono_us;
            srv.number++;
        }
        if (srv.foreign_every && !srv.due && mono_us - srv.began >= srv.foreign_every) {
            srv.next = 4;
            srv.due = mono_us;
        }
    }
    if (srv.due && mono_us >= srv.due) {
        const int now = srv.next;
        srv.due = 0;
        if (now == 2) {
            srv.next = 3;
            srv.due = mono_us + 1050000;
        } else if (now == 3) {
            srv.began = mono_us;
            srv.closed_ms = srv.clip_ms = 0;
        } else if (now == 4) {
            srv.next = 1;
            srv.due = mono_us + srv.close_us;
        }
        srv_tell(now);
    }
}
static void pass(uint64_t us) {
    for (uint64_t end = mono_us + us; mono_us < end;) {
        mono_us += 10000;
        server_step();
        if (env.stop_at && mono_us >= env.stop_at)
            env.request = 0;
        if (env.term_at && mono_us >= env.term_at)
            g_stop = 1;
        if (env.orphan_at && mono_us >= env.orphan_at)
            env.parent = 1;
        if (env.full_at && mono_us >= env.full_at)
            env.room = 0;
        if (env.pause_at && mono_us >= env.pause_at)
            env.runs = srv.there = 0;
        if (in_worker && mono_us % 100000 == 0) {
            const int code = dr_watch();
            /* Never stale, whatever the calling thread waits for: the renderer kills after 6 s. */
            CHECK(mono_us - seen.at <= 1100000);
            if (code >= 0)
                longjmp(process_end, code + 1);
        }
    }
}
static int fake_usleep(unsigned us) {
    pass(us);
    return 0;
}

static int srv_start(void *client, int id) {
    CHECK(client && id == 0);
    CHECK(mark.exists && mark.locked && !strncmp(mark.text, BOOT "\n", sizeof BOOT)); /* made before the start */
    srv.starts++;
    pass(srv.block_start);
    if (!srv.there)
        return -1004;
    if (srv.busy_starts && srv.busy_starts--)
        return -1005;
    if (srv.start_rc)
        return srv.start_rc;
    if (srv.status != 1 || srv.due)
        return -1005;
    srv.number += !srv.same_name; /* the name and the times are new before it answers */
    srv.closed_ms = srv.clip_ms = 0;
    if (!srv.never) {
        srv.next = 2;
        srv.due = mono_us + 15000;
    }
    return 0;
}
static int srv_stop(void *client, int id) {
    CHECK(client && id == 0);
    srv.stops++;
    pass(srv.block_stop);
    if (!srv.there)
        return -1004;
    if (srv.status != 3 || srv.due)
        return -1005;
    srv.next = 4;
    srv.due = mono_us + 95000;
    return 0;
}
static int srv_get(void *client, uint32_t *p) {
    char path[0x100];
    CHECK(client && p[0] == 0x19 && p[1] == 0);
    for (int i = 2; i < 0x258 / 4; i++)
        CHECK(!p[i]);
    srv.gets++;
    if (!srv.there)
        return -1004;
    p[4] = (uint32_t)srv.status;
    int64_t total = srv.closed_ms + srv.clip_ms;
    memcpy((char *)p + 0x18, &total, 8);
    memcpy((char *)p + 0x20, &srv.clip_ms, 8);
    clip_name(path, sizeof path, srv.number);
    memcpy((char *)p + 0x54, path, sizeof path);
    return 0;
}
static void srv_make(void *client, const unsigned char *name, const raw_calls *calls, void *user) {
    CHECK(client && ((uintptr_t)client & 7) == 0 && !user);
    CHECK(name[0] == 16 && !memcmp(name + 1, "odji_rec\0", 9)); /* libc++'s short string */
    CHECK(calls->time && calls->status && calls->error && calls->died);
}
static int srv_connect(void *client) {
    (void)client;
    pass(srv.block_connect);
    if (srv.there && !srv.reached_client) {
        srv.reached_client = 1;
        srv_tell(srv.status);
    }
    return 0;
}
static int no_library;
static void *fake_dlopen(const char *name) {
    CHECK(!strcmp(name, "libMediaRecorderClient.so"));
    return no_library ? NULL : (void *)&srv;
}
static void *fake_dlsym(void *lib, const char *name) {
    static const struct { const char *name; void *fn; } table[] = {
        {"_ZN3dji19MediaRecorderClientC1ERKNSt3__112basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEE20media_rec_callback_tPv", (void *)srv_make},
        {"_ZN3dji19MediaRecorderClient5startEv", (void *)srv_connect},
        {"media_recorder_start", (void *)srv_start},
        {"media_recorder_stop", (void *)srv_stop},
        {"media_recorder_get_param", (void *)srv_get},
    };
    CHECK(lib == (void *)&srv);
    for (unsigned i = 0; i < sizeof table / sizeof *table; i++)
        if (!strcmp(name, table[i].name))
            return table[i].fn;
    CHECK(!"a symbol the design does not allow");
    return NULL;
}

/* ---- Files ---- */
static int fake_open(const char *path, int flags, ...) {
    if (!strcmp(path, "/proc/sys/kernel/random/boot_id"))
        return FD_BOOT;
    CHECK(!strcmp(path, DJIREC_ACTIVE) && !mark.fd);
    if (!mark.exists && !(flags & O_CREAT)) {
        errno = ENOENT;
        return -1;
    }
    if (!mark.exists) {
        mark.exists = 1;
        mark.ino++;
        mark.text[0] = 0;
    }
    mark.fd = 1;
    mark.fd_ino = mark.ino;
    return FD_MARK;
}
static int fake_close(int fd) {
    if (fd == FD_MARK) {
        CHECK(mark.fd);
        mark.fd = mark.locked = 0;
    }
    return 0;
}
static int fake_read(int fd, void *buf, size_t n) {
    CHECK(fd == FD_BOOT && n > sizeof BOOT);
    memcpy(buf, BOOT "\n", sizeof BOOT);
    return sizeof BOOT;
}
static int fake_pread(int fd, void *buf, size_t n) {
    CHECK(fd == FD_MARK && n > strlen(mark.text));
    memcpy(buf, mark.text, strlen(mark.text));
    return (int)strlen(mark.text);
}
static int fake_pwrite(int fd, const void *buf, size_t n) {
    CHECK(fd == FD_MARK && mark.locked && n < sizeof mark.text);
    if (mark.full) {
        errno = ENOSPC;
        return -1;
    }
    memcpy(mark.text, buf, n);
    return (int)n;
}
static int fake_ftruncate(int fd, long n) {
    CHECK(fd == FD_MARK && n < (long)sizeof mark.text);
    mark.text[n] = 0;
    return 0;
}
static int fake_flock(int fd, int op) {
    CHECK(fd == FD_MARK && op == (LOCK_EX | LOCK_NB));
    if (mark.other_lock) {
        errno = EAGAIN;
        return -1;
    }
    mark.locked = 1;
    return 0;
}
static int fake_ino(unsigned ino, int there, struct stat *st) {
    memset(st, 0, sizeof *st);
    st->st_ino = (unsigned short)ino;
    return there ? 0 : -1;
}
static int fake_unlink(const char *path) {
    CHECK(!strcmp(path, DJIREC_ACTIVE) && mark.exists && mark.locked);
    CHECK(srv.status <= 1 || !srv.there); /* only when nothing records any more */
    mark.exists = 0;
    return 0;
}
static int fake_access(const char *path) {
    const int there = !strcmp(path, AVC_REQUEST) ? env.request
                    : !strcmp(path, DJIREC_ACTIVE) ? mark.exists
                    : !strcmp(path, DVR_DIR "no_dji_rec") ? env.opt_out : -1;
    CHECK(there >= 0);
    return there ? 0 : -1;
}
static int fake_mov_fix(const char *path, uint64_t ms) {
    char open_file[0x100];
    clip_name(open_file, sizeof open_file, srv.number);
    CHECK(strcmp(path, open_file) || srv.status <= 1 || !srv.there); /* closed by DJI */
    CHECK(mark.exists && mark.locked);
    CHECK(fixed.n < 8);
    snprintf(fixed.path[fixed.n], sizeof fixed.path[0], "%s", path);
    fixed.ms[fixed.n++] = (long long)ms;
    return ms ? 1 : 0;
}
static int fake_thread(void *(*run)(void *)) {
    (void)run(NULL);
    return 0;
}
static unsigned alarm_s;

#define usleep(us) fake_usleep(us)
#define dlopen(name, how) fake_dlopen(name)
#define dlsym(lib, name) fake_dlsym(lib, name)
#define dlerror() "no such library"
#define open(...) fake_open(__VA_ARGS__, 0)
#define close(fd) fake_close(fd)
#define read(fd, buf, n) fake_read(fd, buf, n)
#define pread(fd, buf, n, at) fake_pread(fd, buf, n)
#define pwrite(fd, buf, n, at) fake_pwrite(fd, buf, n)
#define ftruncate(fd, n) fake_ftruncate(fd, n)
#define fchmod(fd, mode) 0
#define flock(fd, op) fake_flock(fd, op)
#define fstat(fd, st) fake_ino(mark.fd_ino, 1, st)
#define stat(path, st) fake_ino(mark.ino, mark.exists, st)
#define unlink(path) fake_unlink(path)
#define access(path, mode) fake_access(path)
#define getppid() (env.parent ? 1 : 4711)
#define alarm(s) ((void)(alarm_s = (s)))
#define pthread_create(t, a, f, x) ((void)(t), fake_thread(f))
#define mov_fix_file(path, ms) fake_mov_fix(path, ms)
#include "n3_djirec.h"

static void avc_status_put(int active, unsigned frames, const char *file, unsigned segment, const char *state) {
    CHECK(strlen(state) < sizeof seen.state && strlen(file) < sizeof seen.file);
    if (!seen.writes)
        CHECK(!active && !strcmp(state, "starting") && !srv.gets); /* before any call that can block */
    seen.writes++;
    seen.active = active;
    seen.segment = segment;
    seen.frames = frames;
    seen.fixes = (unsigned)fixed.n;
    seen.at = mono_us;
    if (active && !seen.was_active) {
        seen.was_active = 1;
        seen.first_active = mono_us;
        CHECK(srv.status == 3 || srv.status == 4 || !srv.there);
    }
    strcpy(seen.file, file);
    strcpy(seen.state, state);
}

/* ---- Scenarios ---- */
#define S 1000000ull
static uint64_t t0;
static void reset(void) {
    memset(&env, 0, sizeof env);
    memset(&seen, 0, sizeof seen);
    memset(&mark, 0, sizeof mark);
    memset(&srv, 0, sizeof srv);
    memset(&fixed, 0, sizeof fixed);
    env.card = env.room = env.runs = env.request = 1;
    srv.there = 1;
    srv.status = 1;
    srv.close_us = 560000;
    srv.number = 41;
    no_library = 0;
    mono_us = t0 = 5000 * S;
}
static void fresh_process(void) { /* static data as at the start of a process */
    memset(&rec, 0, sizeof rec);
    rec.mark = -1;
    memset(dr_client, 0, sizeof dr_client);
    dr.status = -1;
    dr.starts = 0;
    dr.died = dr.error = dr.stop = dr.done = dr.recorded = 0;
    dr.limit = 0;
    dr.active = dr.news = 0;
    dr.segment = dr.frames = 0;
    dr.state[0] = dr.path[0] = 0;
    dr_next_status = 0;
    g_stop = 0;
    alarm_s = 0;
    srv.reached_client = 0;
}
static void process_gone(void) { /* the kernel closes its files and drops the lock */
    in_worker = 0;
    mark.fd = mark.locked = 0;
    srv.reached_client = 0;
}
static int run_worker(void) {
    fresh_process();
    in_worker = 1;
    volatile int code = setjmp(process_end);
    code = code ? code - 1 : djirec_run();
    process_gone();
    CHECK(!seen.active || code == 1); /* the last word of a worker is never "recording" */
    CHECK(seen.fixes == (unsigned)fixed.n); /* and comes after the last repair */
    return code;
}
static int run_stop(void) {
    fresh_process();
    const int code = djirec_stop_run();
    process_gone();
    return code;
}
static int is_fixed(int i, int number, long long from, long long to) {
    char name[0x100];
    clip_name(name, sizeof name, number);
    const int ok = i < fixed.n && !strcmp(fixed.path[i], name) && fixed.ms[i] >= from && fixed.ms[i] <= to;
    if (!ok)
        fprintf(stderr, "repair %d of %d: %s %lld ms\n", i, fixed.n, fixed.path[i], fixed.ms[i]);
    return ok;
}

static void test_record_and_stop(void) {
    env.stop_at = t0 + 31 * S;
    CHECK(run_worker() == 0);
    CHECK(!strcmp(seen.state, "saved") && !strcmp(seen.file, SD "DJI_0042.MOV") && seen.segment == 0);
    CHECK(seen.first_active - t0 < 3 * S / 2 && seen.frames > 1750 && seen.frames < 1850);
    CHECK(srv.starts == 1 && srv.stops == 1 && srv.status == 1 && !mark.exists);
    CHECK(fixed.n == 1 && is_fixed(0, 42, 29500, 30500));
    CHECK(mono_us - env.stop_at < 3 * S / 2);
}
static void test_connects_late(void) {
    srv.there = 0; /* the service has just been started: the first look for it takes 5 s */
    srv.block_connect = 5 * S;
    srv.appears_at = t0 + 5300000;
    env.stop_at = t0 + 20 * S;
    CHECK(run_worker() == 0 && !strcmp(seen.state, "saved") && fixed.n == 1);
    CHECK(seen.first_active - t0 < 7 * S);
    reset();
    srv.status = 0; /* there, but its recorder is not loaded yet */
    srv.next = 1;
    srv.due = t0 + 2 * S;
    env.stop_at = t0 + 20 * S;
    CHECK(run_worker() == 0 && !strcmp(seen.state, "saved") && fixed.n == 1);
}
static void test_never_connects(void) {
    srv.there = 0;
    srv.block_connect = 5 * S;
    CHECK(run_worker() == 3 && !strcmp(seen.state, "error:no answer"));
    CHECK(mono_us - t0 >= 6 * S && mono_us - t0 < 7 * S && !mark.exists && !srv.starts);
    reset();
    srv.block_connect = 3600 * S;
    CHECK(run_worker() == 3 && !strcmp(seen.state, "error:recorder hangs"));
    CHECK(mono_us - t0 < 7500000 && !mark.exists);
}
static void test_not_available(void) {
    env.su = 1;
    CHECK(run_worker() == 3 && !srv.gets);
    reset();
    env.opt_out = 1;
    CHECK(run_worker() == 3 && !srv.gets);
    reset();
    env.runs = srv.there = 0;
    CHECK(run_worker() == 3 && !strcmp(seen.state, "error:service off") && mono_us == t0);
    reset();
    no_library = 1;
    CHECK(run_worker() == 3 && !mark.exists);
    reset();
    env.feed = 1; /* the live feed has the encoder: DJI's service is not even asked */
    CHECK(run_worker() == 1 && !strcmp(seen.state, "error:live feed on") && !srv.gets && !srv.starts && !mark.exists);
}
static void test_blocked_start(void) {
    srv.block_start = 5 * S; /* pass() checks that avc.status stays fresh all the time */
    env.stop_at = t0 + 30 * S;
    CHECK(run_worker() == 0 && !strcmp(seen.state, "saved"));
    reset();
    srv.block_start = 3600 * S;
    CHECK(run_worker() == 3 && !strcmp(seen.state, "error:recorder hangs"));
    CHECK(mono_us - t0 < 12 * S && mark.exists); /* it may still begin: --djirec-stop follows */
}
static void test_start_answers(void) {
    srv.busy_starts = 5;
    env.stop_at = t0 + 10 * S;
    CHECK(run_worker() == 0 && !strcmp(seen.state, "saved") && srv.starts == 6);
    reset();
    srv.busy_starts = 1000;
    CHECK(run_worker() == 3 && !mark.exists && !fixed.n && mono_us - t0 < 4 * S);
    static const struct { int rc, code; const char *state; } answers[] = {
        {-1006, 3, "error:did not start"}, {-1008, 3, "error:did not start"}, {-1012, 3, "error:did not start"},
    };
    for (unsigned i = 0; i < sizeof answers / sizeof *answers; i++) {
        reset();
        srv.start_rc = answers[i].rc;
        CHECK(run_worker() == answers[i].code && !strcmp(seen.state, answers[i].state));
        CHECK(srv.starts == 1 && !mark.exists && !fixed.n && !seen.was_active);
    }
    /* known before the start: DJI's service would abort */
    reset();
    env.card = 0;
    CHECK(run_worker() == 0 && !strcmp(seen.state, "error:no card") && !srv.starts && !mark.exists);
    reset();
    env.room = 0;
    CHECK(run_worker() == 0 && !strcmp(seen.state, "error:storage full") && !srv.starts && !mark.exists);
}
static void test_never_records(void) {
    srv.never = 1;
    CHECK(run_worker() == 3 && !strcmp(seen.state, "error:did not start"));
    CHECK(srv.stops >= 1 && !mark.exists && !fixed.n && !seen.was_active && mono_us - t0 < 6 * S);
    reset();
    srv.never = 1; /* the pilot stops meanwhile: there is no clip to name */
    env.stop_at = t0 + 2 * S;
    CHECK(run_worker() == 0 && !strcmp(seen.state, "stopped") && !seen.file[0] && !mark.exists && !fixed.n);
}
static void test_same_name_again(void) {
    srv.same_name = 1; /* another empty card, or the newest clip was deleted */
    env.stop_at = t0 + 20 * S;
    CHECK(run_worker() == 0 && !strcmp(seen.state, "saved") && !strcmp(seen.file, SD "DJI_0041.MOV"));
    CHECK(fixed.n == 1 && is_fixed(0, 41, 15000, 20000) && seen.segment == 0 && !mark.exists);
    /* also after a stop nobody asked for */
    reset();
    srv.same_name = 1;
    srv.foreign_every = 8 * S;
    env.stop_at = t0 + 14 * S;
    CHECK(run_worker() == 0 && srv.starts == 2 && fixed.n == 2 && is_fixed(0, 41, 7900, 8100) && is_fixed(1, 41, 2000, 4000));
}
static void test_no_room_for_the_marker(void) {
    mark.full = 1;
    CHECK(run_worker() == 3 && !strcmp(seen.state, "error:no mark") && !srv.starts && !mark.exists);
}
static void test_orphan_at_start(void) {
    /* left by a killed worker of this boot: ended, repaired, then the new recording */
    srv.status = 3;
    srv.number = 60;
    srv.began = t0 - 40 * S;
    mark.exists = 1;
    strcpy(mark.text, BOOT "\n" SD "DJI_0060.MOV\n");
    env.stop_at = t0 + 20 * S;
    CHECK(run_worker() == 0 && !strcmp(seen.file, SD "DJI_0061.MOV") && seen.segment == 0);
    CHECK(srv.stops == 2 && srv.starts == 1 && fixed.n == 2 && is_fixed(0, 60, 40000, 41000) && !mark.exists);
    CHECK(fixed.ms[1] > 15000 && fixed.ms[1] < 20000);
    /* somebody else's recording is ended and otherwise left alone */
    reset();
    srv.status = 3;
    srv.number = 60;
    srv.began = t0 - 40 * S;
    env.stop_at = t0 + 20 * S;
    CHECK(run_worker() == 0 && fixed.n == 1 && is_fixed(0, 61, 15000, 20000));
    /* it does not end: nothing starts, and the marker says why */
    reset();
    srv.status = 3;
    srv.began = t0;
    srv.close_us = 3600 * S;
    CHECK(run_worker() == 3 && !srv.starts && mark.exists);
    CHECK(!strcmp(mark.text, BOOT "\n")); /* of this boot: --djirec-stop and the launcher must not take it for an old one */
    srv.due = mono_us + S;
    CHECK(run_stop() == 0 && srv.status == 1 && !mark.exists);
    /* a marker from before a restart of the goggles: that clip has no known length */
    reset();
    mark.exists = 1;
    strcpy(mark.text, "other-boot\n" SD "DJI_0007.MOV\n");
    env.stop_at = t0 + 5 * S;
    CHECK(run_worker() == 0 && fixed.n == 2 && is_fixed(0, 7, 0, 0) && is_fixed(1, 42, 3000, 5000));
}
static void test_marker_kept_by_another(void) {
    mark.exists = mark.other_lock = 1;
    strcpy(mark.text, BOOT "\n");
    CHECK(run_worker() == 3 && !strcmp(seen.state, "error:busy") && !srv.starts && !srv.stops && mark.exists);
}
static void test_foreign_stop_once(void) {
    srv.foreign_every = 8 * S;
    env.stop_at = t0 + 14 * S;
    CHECK(run_worker() == 0 && !strcmp(seen.state, "saved"));
    CHECK(srv.starts == 2 && srv.stops == 1 && seen.segment == 1 && !strcmp(seen.file, SD "DJI_0043.MOV"));
    CHECK(fixed.n == 2 && is_fixed(0, 42, 7900, 8100) && is_fixed(1, 43, 2000, 4000) && !mark.exists);
}
static void test_foreign_stop_four_times(void) {
    srv.foreign_every = 5 * S;
    CHECK(run_worker() == 1 && !strcmp(seen.state, "error:stopped"));
    CHECK(srv.starts == 4 && srv.stops == 0 && fixed.n == 4 && seen.segment == 3 && !mark.exists);
    /* DJI stopped because the card is full: said as it is, no new file */
    reset();
    srv.foreign_every = 5 * S;
    env.full_at = t0 + 4 * S;
    CHECK(run_worker() == 0 && !strcmp(seen.state, "error:storage full") && srv.starts == 1 && fixed.n == 1 && !mark.exists);
}
static void test_split_by_dji(void) {
    srv.split_at = t0 + 21 * S;
    env.stop_at = t0 + 41 * S;
    CHECK(run_worker() == 0 && !strcmp(seen.state, "saved"));
    CHECK(srv.starts == 1 && srv.stops == 1 && seen.segment == 1 && !strcmp(seen.file, SD "DJI_0043.MOV"));
    CHECK(fixed.n == 2 && is_fixed(0, 42, 19500, 20500) && is_fixed(1, 43, 19500, 20500));
    /* the stop comes before the first file was looked at */
    reset();
    srv.split_at = t0 + 21 * S;
    env.stop_at = t0 + 21 * S + 200000;
    CHECK(run_worker() == 0 && fixed.n == 2 && is_fixed(0, 42, 19500, 20500) && is_fixed(1, 43, 100, 900));
    CHECK(seen.segment == 1);
}
static void test_slow_stop(void) {
    srv.close_us = 9 * S;
    env.stop_at = t0 + 10 * S;
    CHECK(run_worker() == 0 && !strcmp(seen.state, "saved") && fixed.n == 1 && srv.stops == 1);
    reset();
    srv.block_stop = 3600 * S; /* the call never comes back */
    env.stop_at = t0 + 10 * S;
    CHECK(run_worker() == 1 && !strcmp(seen.state, "error:recorder hangs") && mark.exists && !fixed.n);
    CHECK(mono_us - env.stop_at < 31 * S);
    reset();
    srv.close_us = 3600 * S; /* it says yes, but the file never closes: it may still record */
    env.stop_at = t0 + 10 * S;
    CHECK(run_worker() == 1 && !strcmp(seen.state, "error:recorder lost") && mark.exists && !fixed.n);
    CHECK(mono_us - env.stop_at < 31 * S);
}
static void test_service_lost(void) {
    srv.dies_at = t0 + 12 * S;
    CHECK(run_worker() == 1 && !strcmp(seen.state, "error:recorder lost"));
    CHECK(mono_us - (t0 + 12 * S) < S && mark.exists && strstr(mark.text, "DJI_0042.MOV") && !fixed.n);
    /* what the renderer runs next, with the service restarted: nothing records, so the marker goes */
    env.runs = srv.there = 1;
    srv.status = 1;
    srv.number = 0;
    CHECK(run_stop() == 0 && !mark.exists && !srv.stops && is_fixed(0, 42, 0, 0));
    /* gone without a word: 3 s of silence are enough */
    reset();
    env.pause_at = t0 + 12 * S;
    CHECK(run_worker() == 1 && !strcmp(seen.state, "error:recorder lost") && mark.exists);
    CHECK(mono_us - env.pause_at < 5 * S);
}
static void test_parent_gone_and_sigterm(void) {
    env.orphan_at = t0 + 15 * S;
    CHECK(run_worker() == 0 && !strcmp(seen.state, "saved") && fixed.n == 1 && !mark.exists && srv.stops == 1);
    reset();
    env.term_at = t0 + 15 * S;
    CHECK(run_worker() == 0 && !strcmp(seen.state, "saved") && fixed.n == 1 && !mark.exists && srv.stops == 1);
}
static void test_stop_while_it_starts(void) {
    env.stop_at = t0 + 100000; /* the start is under way: it is stopped as soon as DJI can */
    CHECK(run_worker() == 0 && !strcmp(seen.state, "saved") && srv.stops >= 1 && srv.status == 1 && !mark.exists);
    CHECK(mono_us - t0 < 3 * S);
    reset();
    env.request = 0; /* before anything */
    CHECK(run_worker() == 0 && !strcmp(seen.state, "stopped") && !seen.file[0] && !srv.starts && !mark.exists);
    reset();
    srv.there = 0; /* while it waits for the service */
    env.stop_at = t0 + 2 * S;
    CHECK(run_worker() == 0 && !strcmp(seen.state, "stopped") && !srv.starts && mono_us - t0 < 5 * S / 2);
    reset();
    srv.busy_starts = 1000; /* while DJI still closes something */
    env.stop_at = t0 + S;
    CHECK(run_worker() == 0 && !strcmp(seen.state, "stopped") && !mark.exists);
}
static void test_orphan_stop_run(void) {
    CHECK(run_stop() == 0 && !srv.gets); /* no marker: nothing to do */
    /* kill -9 of a recording worker, as the renderer sees it */
    srv.status = 3;
    srv.number = 42;
    srv.began = t0 - 30 * S;
    mark.exists = 1;
    strcpy(mark.text, BOOT "\n" SD "DJI_0042.MOV\n");
    CHECK(run_stop() == 0 && alarm_s == 12 && srv.stops == 1 && srv.status == 1 && !mark.exists);
    CHECK(fixed.n == 1 && is_fixed(0, 42, 30000, 31000) && mono_us - t0 < 2 * S);
    /* killed before the clip had a name, and DJI split it since */
    reset();
    srv.status = 3;
    srv.began = t0 - 30 * S;
    mark.exists = 1;
    strcpy(mark.text, BOOT "\n");
    CHECK(run_stop() == 0 && fixed.n == 1 && is_fixed(0, 41, 30000, 31000) && !mark.exists);
    reset();
    srv.status = 3;
    srv.began = t0 - 30 * S;
    mark.exists = 1;
    strcpy(mark.text, BOOT "\n" SD "DJI_0040.MOV\n");
    CHECK(run_stop() == 0 && fixed.n == 2 && is_fixed(0, 40, 0, 0) && is_fixed(1, 41, 30000, 31000));
    /* already idle */
    reset();
    srv.clip_ms = 5000;
    mark.exists = 1;
    strcpy(mark.text, BOOT "\n" SD "DJI_0041.MOV\n");
    CHECK(run_stop() == 0 && !srv.stops && fixed.n == 1 && is_fixed(0, 41, 5000, 5000) && !mark.exists);
    /* su cannot reach the service; another boot's recording is over and DJI's own one is not touched */
    reset();
    env.su = 1;
    srv.status = 3;
    mark.exists = 1;
    strcpy(mark.text, BOOT "\n");
    CHECK(run_stop() == 1 && mark.exists && !srv.gets);
    env.runs = srv.there = 0; /* a session of the PC has paused the service: nothing records, su can say so too */
    CHECK(run_stop() == 0 && !mark.exists && !srv.gets);
    env.su = 0;
    env.runs = mark.exists = 1;
    strcpy(mark.text, "other-boot\n" SD "DJI_0007.MOV\n");
    srv.there = 0; /* fake_unlink() wants an idle recorder otherwise */
    CHECK(run_stop() == 0 && !mark.exists && !srv.stops && !srv.gets && is_fixed(0, 7, 0, 0));
    /* the service is paused: nothing records */
    reset();
    env.runs = srv.there = 0;
    mark.exists = 1;
    strcpy(mark.text, BOOT "\n");
    CHECK(run_stop() == 0 && !mark.exists && !srv.gets);
    /* init restarted it, and the launcher pauses it while we look for it */
    reset();
    srv.there = 0;
    env.pause_at = t0 + S;
    mark.exists = 1;
    strcpy(mark.text, BOOT "\n" SD "DJI_0042.MOV\n");
    CHECK(run_stop() == 0 && !mark.exists && is_fixed(0, 42, 0, 0) && mono_us - t0 < 2 * S);
    /* it does not answer, or a worker still lives */
    reset();
    srv.there = 0;
    mark.exists = 1;
    strcpy(mark.text, BOOT "\n");
    CHECK(run_stop() == 1 && mark.exists);
    reset();
    mark.exists = mark.other_lock = 1;
    CHECK(run_stop() == 1 && mark.exists && !srv.stops);
}

#define RUN(test) (reset(), test(), printf("PASS " #test "\n"), count++)
int main(void) {
    int count = 0;
    RUN(test_record_and_stop);
    RUN(test_connects_late);
    RUN(test_never_connects);
    RUN(test_not_available);
    RUN(test_blocked_start);
    RUN(test_start_answers);
    RUN(test_never_records);
    RUN(test_same_name_again);
    RUN(test_no_room_for_the_marker);
    RUN(test_orphan_at_start);
    RUN(test_marker_kept_by_another);
    RUN(test_foreign_stop_once);
    RUN(test_foreign_stop_four_times);
    RUN(test_split_by_dji);
    RUN(test_slow_stop);
    RUN(test_service_lost);
    RUN(test_parent_gone_and_sigterm);
    RUN(test_stop_while_it_starts);
    RUN(test_orphan_stop_run);
    printf("n3_djirec: %d scenarios passed\n", count);
    return 0;
}
