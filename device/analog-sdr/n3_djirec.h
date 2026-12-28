/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Recording with DJI's own recorder (dji_media_server) in a process of its own: n3_analog_disp --djirec.
 *
 * A call to that recorder can block for seconds: about 5 s while the service is missing, and while it opens or closes a
 * file on a slow card. So one thread makes all the calls. The main thread never does: it keeps avc.status fresh and
 * watches avc.request, the signals, the parent and the time the other thread has left.
 *
 * DJI's recording goes on when its client dies. djirec.active says that one may be running: made before the start,
 * locked by this process as long as it lives, removed when DJI's recorder is idle. Whoever finds it without the lock
 * runs --djirec-stop. The client interface is written from what the library exports; no DJI code is included. */
#include "n3_mov_fix.h"
#include <stddef.h>
#define NO_DJIREC_PATH DVR_DIR "no_dji_rec" /* the opt-out; the launcher pauses the service then */
#define DR_STEP_US 100000u
#define DR_CONNECT_US 6000000ull
#define DR_RETRY_US 3000000ull  /* the recorder still closes the last file; or the service does not answer */
#define DR_BEGIN_US 4000000ull  /* start accepted, not recording yet (goggles: 1.1 s) */
#define DR_END_US 25000000ull   /* closing the file (goggles: 0.7 s; a slow card needs longer) */
#define DR_CALL_US 10000000ull  /* any other call */
#define DR_SPLIT_US 2000000ull  /* until DJI has closed the file before a split */
#define DR_RESTARTS 3           /* new files after a stop nobody asked for */

/* ---- DJI's interface. The service aborts on a wrong size, so the layout is pinned. ---- */
enum { DR_OFF, DR_IDLE, DR_STARTING, DR_RECORDING, DR_STOPPING }; /* status of a recorder */
enum { DR_E_BINDER = -1001, DR_E_ABSENT = -1004, DR_E_BUSY = -1005 };
typedef struct {
    uint32_t mask, id, dev_index, file_type, status, reserved0;
    int64_t total_ms, clip_ms; /* all files of this recording, the current one */
    uint8_t reserved1[0x54 - 0x28];
    char path[0x100];
    uint8_t reserved2[0x258 - 0x154];
} dr_param;
_Static_assert(sizeof(dr_param) == 0x258 && offsetof(dr_param, status) == 0x10 && offsetof(dr_param, total_ms) == 0x18 &&
                   offsetof(dr_param, clip_ms) == 0x20 && offsetof(dr_param, path) == 0x54, "N3 recorder ABI");
#define DR_GET_MASK 0x19u /* status, times, path */
typedef struct {
    void (*time)(void *user, int id, int64_t total_ms, int64_t clip_ms);
    void (*status)(void *user, int id, int status);
    void (*error)(void *user, int id, int error);
    void (*server_died)(void *user);
} dr_callbacks;
static struct {
    int (*start)(void *client, int id);
    int (*stop)(void *client, int id);
    int (*get)(void *client, dr_param *p);
} dr_api;
static uint64_t dr_client[0x78 / 8]; /* the C++ object; never destroyed, the process just ends */

/* ---- Shared by the two threads and DJI's callbacks ---- */
static struct {
    _Atomic int status;       /* of the normal recorder, -1 not known yet */
    _Atomic unsigned starts;  /* how often it began to record */
    _Atomic int died, error;
    _Atomic int stop;         /* asked for: request gone, signal, parent gone */
    _Atomic int done;         /* the calls are over: exit code + 1 */
    _Atomic uint64_t limit;   /* the calling thread is stuck after this time */
    _Atomic int recorded;
    pthread_mutex_t lock;     /* only for copying what follows */
    int active, news;
    unsigned segment, frames;
    char state[48], path[160];
} dr = {.status = -1, .lock = PTHREAD_MUTEX_INITIALIZER};

/* DJI's recorder waits for these: they only store. */
static void dr_on_time(void *user, int id, int64_t total_ms, int64_t clip_ms) {
    (void)user, (void)id, (void)total_ms, (void)clip_ms;
}
static void dr_on_status(void *user, int id, int status) {
    (void)user;
    if (id)
        return; /* the recorders for the background and the stream */
    dr.status = status;
    if (status == DR_RECORDING)
        dr.starts++;
}
static void dr_on_error(void *user, int id, int error) {
    (void)user;
    if (!id)
        dr.error = error;
}
static void dr_on_died(void *user) {
    (void)user;
    dr.died = 1;
}

#ifndef N3_DJIREC_TEST /* the host test has its own */
#include <sys/system_properties.h>
static void dr_process(int watched) {
    prctl(PR_SET_NAME, "n3_avc", 0, 0, 0); /* the launcher waits for this name */
    if (watched) {
        signal(SIGTERM, on_sig);
        signal(SIGINT, on_sig);
    }
    /* posix_spawn inherits the class, cores and nice value of the renderer's thread. A starved process would hold up
     * DJI's recorder, which waits for each callback. */
    struct sched_param normal = {0};
    cpu_set_t cores;
    CPU_ZERO(&cores);
    for (int i = 1; i <= 3; ++i)
        CPU_SET(i, &cores);
    (void)sched_setscheduler(0, SCHED_OTHER, &normal);
    (void)sched_setaffinity(0, sizeof cores, &cores);
    (void)setpriority(PRIO_PROCESS, 0, -4);
}
/* A session that the PC started: SELinux keeps it from the service and from the card. */
static int dr_is_su(void) {
    char context[64] = "";
    int fd = open("/proc/self/attr/current", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        (void)!read(fd, context, sizeof context - 1);
        close(fd);
    }
    return !strncmp(context, "u:r:su:", 7);
}
static int dr_service_runs(void) {
    char value[PROP_VALUE_MAX] = "";
    __system_property_get("init.svc.dji_media_server", value);
    return !strcmp(value, "running");
}
static int dr_room(void) {
    struct statfs s;
    return statfs(SD_ROOT, &s) || space_for_sample(s.f_bavail, s.f_bsize);
}
#endif

/* ---- The calling thread ---- */
static struct {
    char path[0x100]; /* the file of this recording, "" until DJI has named it */
    char old[0x100];  /* the file before a split, repaired at old_due */
    unsigned files;
    uint64_t old_due, silent;
    int64_t closed_ms; /* length of this recording's closed files */
    int mark;
} rec = {.mark = -1};

static void dr_limit(uint64_t us) {
    dr.limit = now_us() + us;
}
static void dr_say(int active, const char *state) {
    pthread_mutex_lock(&dr.lock);
    dr.active = active;
    dr.news = 1;
    snprintf(dr.state, sizeof dr.state, "%s", state);
    pthread_mutex_unlock(&dr.lock);
}
static int dr_finish(int code, const char *state) {
    fprintf(stderr, "DJI recorder: %s, exit %d\n", state, code);
    dr_say(0, state);
    return code;
}
static int dr_get(dr_param *p) {
    memset(p, 0, sizeof *p);
    p->mask = DR_GET_MASK;
    int rc = dr_api.get(dr_client, p);
    p->path[sizeof p->path - 1] = 0;
    return rc;
}
/* The service is gone, or has not answered for a while. */
static int dr_lost(int rc) {
    if (rc != DR_E_BINDER && rc != DR_E_ABSENT)
        rec.silent = 0;
    else if (!rec.silent)
        rec.silent = now_us();
    return dr.died || (rec.silent && now_us() - rec.silent > DR_RETRY_US);
}
/* A client under its own name. The library's create call knows only the name of DJI's menu, which would lose its own
 * connection to the recorder. */
static int dr_client_open(void) {
    static const _Alignas(8) char name[24] = "\x10" "odji_rec"; /* a std::string of 8 characters */
    static const dr_callbacks calls = {dr_on_time, dr_on_status, dr_on_error, dr_on_died};
    void *lib = dlopen("libMediaRecorderClient.so", RTLD_NOW);
    if (!lib) {
        fprintf(stderr, "DJI recorder: %s\n", dlerror());
        return -1;
    }
    void (*make)(void *, const void *, const dr_callbacks *, void *) = dlsym(lib,
        "_ZN3dji19MediaRecorderClientC1ERKNSt3__112basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEE20media_rec_callback_tPv");
    int (*connect)(void *) = dlsym(lib, "_ZN3dji19MediaRecorderClient5startEv");
    dr_api.start = dlsym(lib, "media_recorder_start");
    dr_api.stop = dlsym(lib, "media_recorder_stop");
    dr_api.get = dlsym(lib, "media_recorder_get_param");
    if (!make || !connect || !dr_api.start || !dr_api.stop || !dr_api.get) {
        fprintf(stderr, "DJI recorder: unknown library\n");
        return -1;
    }
    make(dr_client, name, &calls, NULL);
    connect(dr_client); /* always 0; without the service it blocks about 5 s and keeps trying by itself */
    return 0;
}
/* Until the service answers and its recorder has at least this status. */
static int dr_connect(int least, dr_param *p) {
    const uint64_t until = now_us() + DR_CONNECT_US;
    dr_limit(DR_CONNECT_US + 1000000u);
    if (dr_client_open())
        return -1;
    while (!dr.stop) {
        if (!dr_get(p)) {
            int unknown = -1; /* a callback knows better */
            atomic_compare_exchange_strong(&dr.status, &unknown, (int)p->status);
            if (dr.status >= least)
                return 0;
        }
        if (now_us() >= until || !dr_service_runs()) /* the launcher pauses a service that crashed */
            break;
        usleep(DR_STEP_US);
    }
    return -1;
}

/* ---- djirec.active: the boot's id, then the clip's path ---- */
static void dr_boot_id(char id[40]) {
    int fd = open("/proc/sys/kernel/random/boot_id", O_RDONLY | O_CLOEXEC);
    int n = fd < 0 ? 0 : (int)read(fd, id, 39);
    if (fd >= 0)
        close(fd);
    id[n > 0 ? n : 0] = 0;
    id[strcspn(id, "\n")] = 0;
}
/* 1 ours, 0 there is none, -1 another process keeps it. */
static int dr_mark_take(int make) {
    dr_limit(DR_CALL_US);
    for (uint64_t until = now_us() + DR_RETRY_US; now_us() < until; usleep(DR_STEP_US)) {
        struct stat held, now;
        int fd = open(DJIREC_ACTIVE, O_RDWR | O_CLOEXEC | O_NOFOLLOW | (make ? O_CREAT : 0), 0644);
        if (fd < 0)
            return errno == ENOENT ? 0 : -1;
        /* The menu tries the lock for a moment, and the last owner may just have removed the file. */
        if (!flock(fd, LOCK_EX | LOCK_NB) && !fstat(fd, &held) && !stat(DJIREC_ACTIVE, &now) && held.st_ino == now.st_ino) {
            (void)fchmod(fd, 0644); /* for the menu, whatever our umask */
            rec.mark = fd;
            return 1;
        }
        close(fd);
    }
    return -1;
}
/* The clip in it ("" none yet). 1: a recording of this boot. */
static int dr_mark_read(char path[0x100]) {
    char text[400] = "", boot[40];
    int n = (int)pread(rec.mark, text, sizeof text - 1, 0);
    text[n > 0 ? n : 0] = 0;
    size_t line = strcspn(text, "\n");
    const char *second = text[line] ? text + line + 1 : "";
    snprintf(path, 0x100, "%.*s", (int)strcspn(second, "\n"), second);
    dr_boot_id(boot);
    return line && strlen(boot) == line && !strncmp(text, boot, line);
}
/* In place: the lock belongs to this inode. 0 written. */
static int dr_mark_write(const char *path) {
    char text[400], boot[40];
    dr_boot_id(boot);
    int n = snprintf(text, sizeof text, "%s\n%s%s", boot, path, *path ? "\n" : "");
    if (pwrite(rec.mark, text, (unsigned)n, 0) == n && !ftruncate(rec.mark, n))
        return 0;
    fprintf(stderr, "DJI recorder: %s not written: %s\n", DJIREC_ACTIVE, strerror(errno));
    return -1;
}
static void dr_mark_drop(void) {
    if (rec.mark < 0)
        return;
    unlink(DJIREC_ACTIVE);
    close(rec.mark);
    rec.mark = -1;
}

/* ---- Clips ---- */
/* Right speed and our mark, once DJI has closed the file. ms 0: the length is not known, only the mark. */
static void dr_fix(const char *path, int64_t ms) {
    if (strncmp(path, SD_ROOT "/DCIM/", sizeof SD_ROOT "/DCIM/" - 1))
        return;
    dr_limit(DR_END_US);
    int done = mov_fix_file(path, ms > 0 ? (uint64_t)ms : 0);
    fprintf(stderr, "DJI recorder: %s %lld ms, repair %d\n", path, (long long)ms, done);
}
/* The clip before a split: its length is what the closed files have grown by. */
static void dr_fix_old(const dr_param *p) {
    if (!rec.old[0])
        return;
    dr_fix(rec.old, p->total_ms - p->clip_ms - rec.closed_ms);
    rec.closed_ms = p->total_ms - p->clip_ms;
    rec.old[0] = 0;
}
/* A new path: the first file of this recording, or DJI went on in the next one by itself. */
static void dr_note(const dr_param *p) {
    const int fresh = p->path[0] && strcmp(p->path, rec.path);
    if (fresh) {
        if (rec.path[0]) {
            snprintf(rec.old, sizeof rec.old, "%s", rec.path);
            rec.old_due = now_us() + DR_SPLIT_US;
        }
        rec.files++;
        snprintf(rec.path, sizeof rec.path, "%s", p->path);
        (void)dr_mark_write(rec.path);
        fprintf(stderr, "DJI recorder: file %s\n", rec.path);
    }
    if (!rec.path[0])
        return;
    pthread_mutex_lock(&dr.lock);
    dr.news |= fresh;
    dr.segment = rec.files - 1;
    dr.frames = (unsigned)(p->total_ms * 60 / 1001);
    snprintf(dr.path, sizeof dr.path, "%.*s", (int)sizeof dr.path - 1, rec.path);
    pthread_mutex_unlock(&dr.lock);
}

/* ---- One recording ---- */
enum { DR_BEGUN, DR_NO_CARD, DR_FULL, DR_FAILED };
static int dr_begin(void) {
    const unsigned before = dr.starts;
    uint64_t from = now_us();
    int rc;
    /* Asked here as well: DJI's service aborts when the card fails it. */
    if (!sd_card_present())
        return DR_NO_CARD;
    if (!dr_room())
        return DR_FULL;
    dr_limit(DR_RETRY_US + DR_BEGIN_US + 3000000u);
    while ((rc = dr_api.start(dr_client, 0)) == DR_E_BUSY && now_us() - from < DR_RETRY_US && !dr.stop)
        usleep(DR_STEP_US);
    if (rc) {
        fprintf(stderr, "DJI recorder: start refused: %d\n", rc);
        return DR_FAILED; /* also when it does not like the card or the room, which are there: ours can still try */
    }
    /* Also after the user's stop: a stop between the two would be refused and the recording would begin. */
    for (from = now_us(); now_us() - from < DR_BEGIN_US && !dr.died; usleep(DR_STEP_US))
        if (dr.starts != before)
            return DR_BEGUN;
    return DR_FAILED;
}
/* While it records. 0 a stop was asked for, 1 it stopped by itself, -1 lost. */
static int dr_follow(void) {
    for (uint64_t next = 0;; usleep(DR_STEP_US)) {
        dr_param p;
        int rc = 0;
        if (dr.stop)
            return 0;
        if (dr.status != DR_RECORDING)
            return 1;
        dr_limit(DR_CALL_US);
        if (now_us() >= next) {
            next = now_us() + 1000000u;
            if (!(rc = dr_get(&p))) {
                dr_note(&p);
                if (now_us() >= rec.old_due)
                    dr_fix_old(&p);
            }
            if (dr_lost(rc))
                return -1;
        } else if (dr.died)
            return -1;
    }
}
/* Until DJI's recorder has closed the file; ask: tell it to stop first. 0 idle, 1 it records again, -1 lost or too slow. */
static int dr_end(int ask, dr_param *p) {
    int asked = 0, rc = 0;
    dr_limit(DR_END_US + 5000000u);
    for (uint64_t start = now_us(), from = start; now_us() - start < DR_END_US; usleep(DR_STEP_US)) {
        if (ask && !asked) {
            rc = dr_api.stop(dr_client, 0);
            if (!rc) {
                asked = 1;
                from = now_us();
            }
        }
        if (!ask && dr.status == DR_RECORDING)
            return 1;
        /* The status follows an accepted call by up to 0.1 s, so an early "idle" is an old one. */
        if (dr.status <= DR_IDLE && now_us() - from >= 300000u && (!ask || asked || rc == DR_E_BUSY)) {
            rc = dr_get(p);
            if (!rc && p->status <= DR_IDLE)
                return 0;
        }
        if (dr_lost(rc))
            return -1;
    }
    return -1;
}
/* What an earlier worker left: end its recording, repair its clips. Someone else's recording is only ended. */
static int dr_settle(dr_param *p, const char *left, int ours) {
    const int running = dr.status > DR_IDLE;
    if (running)
        fprintf(stderr, "DJI recorder: a recording is still running, stopping it\n");
    if (running && dr_end(1, p))
        return -1;
    const int same = left[0] && !strcmp(left, p->path);
    if (left[0] && !same)
        dr_fix(left, 0);
    if (same || (running && ours))
        dr_fix(p->path, p->clip_ms);
    return 0;
}
static int dr_record(void) {
    dr_param p;
    char left[0x100];
    if (!access(NO_DJIREC_PATH, F_OK) || dr_is_su())
        return dr_finish(3, "error:not allowed");
    if (!dr_service_runs())
        return dr_finish(3, "error:service off");
    if (dr_connect(DR_IDLE, &p))
        return dr.stop ? dr_finish(0, "stopped") : dr_finish(3, "error:no answer");
    if (dr_mark_take(1) <= 0)
        return dr_finish(3, "error:busy");
    const int ours = dr_mark_read(left);
    if (!ours) /* a mark without this boot's id counts as an old one, and what runs now may not end */
        (void)dr_mark_write("");
    if (dr_settle(&p, left, ours))
        return dr_finish(3, "error:recorder busy");
    if (dr_mark_write("")) { /* /data is full: nobody would know of the recording */
        dr_mark_drop();
        return dr_finish(3, "error:no mark");
    }
    const char *state = NULL;
    int gave_up = 0; /* DJI's side ended every file: our own recorder follows */
    for (int stops = 0; !dr.stop && !state && !gave_up;) {
        const unsigned before = dr.starts;
        rec.path[0] = 0; /* the new file can have the name of the last one: another card, or that clip was deleted */
        rec.closed_ms = 0;
        const int begun = dr_begin();
        if (begun == DR_NO_CARD || begun == DR_FULL) {
            state = begun == DR_FULL ? "error:storage full" : "error:no card";
            break;
        }
        int ask = begun != DR_BEGUN, end;
        if (!ask) {
            dr.recorded = 1;
            dr_say(1, "recording");
        }
        do {
            if (!ask) {
                const int how = dr_follow();
                if (how < 0)
                    return dr_finish(1, "error:recorder lost");
                ask = !how;
            }
            end = dr_end(ask, &p);
        } while (end > 0);
        if (end < 0) /* the marker stays: --djirec-stop */
            return dr_finish(dr.recorded ? 1 : 3, "error:recorder lost");
        if (dr.starts != before) { /* else there is a name but no file */
            dr_note(&p);
            dr_fix_old(&p);
            dr_fix(rec.path, p.clip_ms);
        }
        if (!dr.stop && !dr.recorded) {
            dr_mark_drop();
            return dr_finish(3, "error:did not start");
        }
        if (!dr.stop) {
            fprintf(stderr, "DJI recorder: stopped by itself, error %d\n", atomic_exchange(&dr.error, 0));
            if (++stops > DR_RESTARTS)
                gave_up = 1;
            else
                dr_say(0, "starting");
        }
    }
    dr_mark_drop();
    if (gave_up)
        return dr_finish(1, "error:stopped");
    return dr_finish(0, state ? state : rec.files ? "saved" : "stopped");
}
static void *dr_thread(void *arg) {
    (void)arg;
    const int code = dr_record();
    dr.done = code + 1;
    return NULL;
}

/* ---- The main thread ---- */
static void dr_status_write(void) {
    char state[sizeof dr.state], path[sizeof dr.path];
    pthread_mutex_lock(&dr.lock);
    const int active = dr.active;
    const unsigned segment = dr.segment, frames = dr.frames;
    memcpy(state, dr.state, sizeof state);
    memcpy(path, dr.path, sizeof path);
    dr.news = 0;
    pthread_mutex_unlock(&dr.lock);
    avc_status_put(active, frames, path, segment, state);
}
/* Every 0.1 s: the exit code, or -1 to go on. */
static uint64_t dr_next_status;
static int dr_watch(void) {
    const uint64_t now = now_us();
    if (!dr.stop && (g_stop || getppid() == 1 || access(AVC_REQUEST, F_OK)))
        dr.stop = 1;
    int code = dr.done - 1;
    if (code < 0 && now > dr.limit) {
        code = dr.recorded ? 1 : 3;
        (void)dr_finish(code, "error:recorder hangs");
    }
    if (code >= 0 || dr.news || now >= dr_next_status) {
        dr_status_write();
        dr_next_status = now + 1000000u;
    }
    return code;
}
static int djirec_run(void) {
    pthread_t thread;
    int code;
    dr_process(1);
    dr_say(0, "starting");
    dr_limit(DR_CALL_US);
    (void)dr_watch(); /* the first avc.status before anything that can block: the renderer waits for it */
    if (!avc_claim()) {
        code = dr_finish(1, "error:live feed on");
        (void)dr_watch();
        return code;
    }
    if (pthread_create(&thread, NULL, dr_thread, NULL))
        return 3;
    while ((code = dr_watch()) < 0)
        usleep(DR_STEP_US);
    return code;
}
/* --djirec-stop: 0 DJI's recorder is idle and the marker gone. Its own alarm ends it, blocked call or not. */
static int djirec_stop_run(void) {
    dr_param p;
    char left[0x100];
    if (access(DJIREC_ACTIVE, F_OK))
        return 0;
    dr_process(0);
    alarm(12);
    const int have = dr_mark_take(0);
    if (have <= 0)
        return have < 0;
    const int ours = dr_mark_read(left);
    if (ours && dr_service_runs() && dr_is_su()) { /* SELinux keeps su from the service and from the card */
        fprintf(stderr, "DJI recorder: may still be recording; su cannot stop it, restart the goggles\n");
        return 1;
    }
    if (!ours || !dr_service_runs() || dr_connect(DR_OFF, &p) || dr_settle(&p, left, 1)) {
        if (ours && dr_service_runs())
            return 1;
        dr_fix(left, 0); /* the goggles have restarted, or the service is off: nothing records */
    }
    dr_mark_drop();
    return 0;
}
