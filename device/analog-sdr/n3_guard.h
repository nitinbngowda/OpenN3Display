/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Symbol interposition for e3t_zv300 01.00.09.00 only. */
#include <stdint.h>
#include <string.h>
typedef struct {
    uint8_t enable, global, pre, pad;
    uint32_t alpha;
    uint8_t algorithm, order;
    uint8_t rest[14];
} ui_blend;
_Static_assert(sizeof(ui_blend) == 24, "GRAP0 blend");
static ui_blend ui_hidden(ui_blend stock) {
    stock.global = 1;
    stock.alpha = 0;
    return stock;
}
static int background_path(const void *param) {
    uint32_t words[2];
    if (!param)
        return 0;
    memcpy(words, param, sizeof words);
    return words[0] == 16 && words[1] == 1;
}
typedef void (*key_fn)(void *, void *, void *, void *);
typedef void (*touch_fn)(void *, void *, void *, void *, void *);
typedef int (*poll_fn)(void *, void *);
typedef int (*blend_fn)(void *, int8_t, ui_blend *);
typedef int (*panel_fn)(void *, const uint32_t *);
static key_fn stock_key;
static touch_fn stock_touch;
static poll_fn get_key, stock_param;
static int (*get_touch)(void *, void *, void *);
static blend_fn stock_blend;
static panel_fn stock_power, stock_brightness;
typedef void (*slot_fn)(void *, void *);
static slot_fn stock_suspend, stock_sleep_alarm, stock_sleep, stock_saver;
static _Atomic int active, seen_key, seen_touch;
static _Atomic unsigned keys, touches, queries, panels;
static _Atomic unsigned suspends, sleep_alarms, sleeps, savers, motions;
typedef void (*motion_fn)(void *, int);
static motion_fn stock_motion;

/* The menu preload also stops RecordManager::bgRecTask from asking the media
 * server to rescan every clip on the SD card.  On a card with several videos
 * that scan monopolises MediaBinderService and blocks the restarted glasses
 * UI in gs_push_product_type.  Analog keeps its original active-only policy. */
#ifndef N3_GUARD_SUPPRESS_BG_RECORD_POLL
#define N3_GUARD_SUPPRESS_BG_RECORD_POLL 0
#endif

/* Each wrapper finds the next definition itself on first use, through
 * dlsym(RTLD_NEXT). A library constructor can call these before
 * mod_n3_menu_init's guard_resolve() has run, and a symbol that failed to
 * resolve there must still reach the stock code later rather than answer -1
 * (audit P0-11). */
#ifdef N3_GUARD_TEST
static void *guard_lookup(const char *name); /* provided by the host test */
#else
#include <dlfcn.h>
#define guard_lookup(name) dlsym(RTLD_NEXT, name)
#endif
#define GUARD_NEXT(var, name) __extension__({                                  \
    __typeof__(var) next_ = __atomic_load_n(&(var), __ATOMIC_ACQUIRE);           \
    if (!next_ && (next_ = (__typeof__(var))guard_lookup(name)) != NULL)         \
        __atomic_store_n(&(var), next_, __ATOMIC_RELEASE);                       \
    next_;                                                                       \
})

void EwBspKeyEventProcess(void *a, void *b, void *c, void *d) {
    seen_key = 1;
    key_fn next = GUARD_NEXT(stock_key, "EwBspKeyEventProcess");
    poll_fn drain = active ? GUARD_NEXT(get_key, "EwBspGetKeyCommand") : NULL;
    if (!drain) {
        if (next)
            next(a, b, c, d);
        return;
    }
    for (int i = 0; i < 64 && !drain(b, c); i++)
        keys++;
}
void EwBspTouchEventProcess(void *a, void *b, void *c, void *d, void *e) {
    seen_touch = 1;
    touch_fn next = GUARD_NEXT(stock_touch, "EwBspTouchEventProcess");
    int (*drain)(void *, void *, void *) = active ? GUARD_NEXT(get_touch, "EwBspGetTouchEvent") : NULL;
    if (!drain) {
        if (next)
            next(a, b, c, d, e);
        return;
    }
    for (int i = 0; i < 64 && !drain(b, c, d); i++)
        touches++;
}
int media_recorder_get_param(void *handle, void *p) {
    if ((active || N3_GUARD_SUPPRESS_BG_RECORD_POLL) && handle && background_path(p)) {
        queries++;
        return -1;
    }
    poll_fn next = GUARD_NEXT(stock_param, "media_recorder_get_param");
    return next ? next(handle, p) : -1;
}
int duss_hal_display_panel_set_power(void *h, const uint32_t *p) {
    if (active && p && p[0] == 0x1b && !p[2]) {
        panels++;
        return 0;
    }
    panel_fn next = GUARD_NEXT(stock_power, "duss_hal_display_panel_set_power");
    return next ? next(h, p) : -1;
}
/* Embedded Wizard IdleManager timers (libew_gls.so, 01.00.0900).
 * The guard keeps every key from Embedded Wizard, so while guarded Analog is on
 * screen the IdleManager sees an idle user and, untethered, took the goggles to
 * system_power_level 6 after 60 s (2026-12-14 flight logs). The state changes
 * live in four (self, sender) timer slots; state is the word at self+0x1ac:
 *   MxPowerManagementIdleManager_onScreenSaverTimeout  state 0 -> 1
 *   MxPowerManagementIdleManager_onSleepAlarmTimeOut   state 0/1/3/4 -> 5
 *   MxPowerManagementIdleManager_onSleepTimeOut        state 5 -> 6 (deep sleep)
 *   DuPowerManagementIdleManager_onSuspendTimeOut      out of state 4
 * The three Mx slots are bound in MxPowerManagementIdleManager__Init through
 * R_AARCH64_GLOB_DAT entries (0x631a990/9a0/9a8), the Du slot through an
 * R_AARCH64_ABS64 method entry; libew_gls.so is BIND_NOW without DT_SYMBOLIC,
 * so a preloaded definition replaces all four. While active, skip the timeout;
 * otherwise, and on any other firmware, call the stock slot. */
#define IDLE_SLOT(fn, stock, count)                                            \
    void fn(void *self, void *sender) {                                        \
        if (active) {                                                          \
            count++;                                                           \
            return;                                                            \
        }                                                                      \
        slot_fn next = GUARD_NEXT(stock, #fn);                                 \
        if (next)                                                              \
            next(self, sender);                                                \
    }
IDLE_SLOT(DuPowerManagementIdleManager_onSuspendTimeOut, stock_suspend, suspends)
IDLE_SLOT(MxPowerManagementIdleManager_onSleepAlarmTimeOut, stock_sleep_alarm, sleep_alarms)
IDLE_SLOT(MxPowerManagementIdleManager_onSleepTimeOut, stock_sleep, sleeps)
IDLE_SLOT(MxPowerManagementIdleManager_onScreenSaverTimeout, stock_saver, savers)
#undef IDLE_SLOT
/* Glass-motion property setter (2026-12-14 post-Wave-2 flight logs):
 *   GlassMotionDetector.onIdleTimeout -> IdleManager.onUpdateGlassMotionState
 *   -> MxPowerManagementIdleManager_OnSetGlassMotionState(self, 1 or 2)
 * stores the value at self+0x1a8 and, with onKeepStatic / onKeepShaky inlined,
 * goes to state 2 (value 1, "keep static": scene gs_Suspend, power level 3,
 * PM: suspend, black screen) or state 5 (value 2, "keep shaky": deep-sleep
 * warning). All five callers in libew_gls.so reach it through its
 * R_AARCH64_JUMP_SLOT (0x6326630), so a preloaded definition replaces it; the
 * standalone onKeepStatic/onKeepShaky symbols have no reference at all. While
 * active, drop the non-zero values (0 = no motion verdict, no transition);
 * otherwise call the stock setter. */
void MxPowerManagementIdleManager_OnSetGlassMotionState(void *self, int value) {
    if (active && value != 0) {
        motions++;
        return;
    }
    motion_fn next = GUARD_NEXT(stock_motion, "MxPowerManagementIdleManager_OnSetGlassMotionState");
    if (next)
        next(self, value);
}
int duss_hal_display_panel_set_brightness(void *h, const uint32_t *p) {
    if (active && p && p[0] == 0x1b) {
        panels++;
        return 0;
    }
    panel_fn next = GUARD_NEXT(stock_brightness, "duss_hal_display_panel_set_brightness");
    return next ? next(h, p) : -1;
}
#include <fcntl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#ifdef N3_GUARD_TEST /* host builds (MinGW) lack these; Android has all three */
#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif
#ifndef O_NOFOLLOW
#define O_NOFOLLOW 0
#endif
#ifndef O_NONBLOCK
#define O_NONBLOCK 0
#endif
#endif
#ifndef N3_GUARD_ACK
#define N3_GUARD_ACK "/data/local/tmp/odji/analog-ack"
#endif
#define ACK N3_GUARD_ACK
#define LEASE "/data/local/tmp/odji/analog-on"

/* One tick is 50 ms while active. A lease that is missing, stale or owned
 * by another session must stay that way for GUARD_MISSES ticks before the
 * UI comes back, so one failed read cannot end a session. Losing the GRAP0
 * handle releases at once: without it nothing is hidden anyway. */
#define GUARD_MISSES 3u
enum { GUARD_KEEP, GUARD_RELEASE, GUARD_ACTIVATE };
static int guard_decide(int active, int want, int same_owner, int has_display, int ready,
                        unsigned *misses) {
    if (active) {
        if (!has_display)
            return GUARD_RELEASE;
        if (want && same_owner) {
            *misses = 0;
            return GUARD_KEEP;
        }
        return ++*misses >= GUARD_MISSES ? GUARD_RELEASE : GUARD_KEEP;
    }
    *misses = 0;
    return want && has_display && ready ? GUARD_ACTIVATE : GUARD_KEEP;
}

/* Remove the acknowledgement only if this process wrote it. A duplicate
 * dji_glasses, or one that never owned GRAP0, must not end another
 * process's session. */
static int guard_drop_ack(const char *owner) {
    char cur[96];
    int fd = open(ACK, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return 0;
    ssize_t n = read(fd, cur, sizeof cur);
    close(fd);
    if (n < 0 || (size_t)n != strlen(owner) || memcmp(cur, owner, (size_t)n))
        return 0;
    return !unlink(ACK);
}

/* An acknowledgement refreshed within the last 2 s belongs to a live
 * guard; a second guard must not claim the session alongside it. */
static int guard_ack_busy(void) {
    struct stat st;
    if (stat(ACK, &st))
        return 0;
    time_t age = time(NULL) - st.st_mtime;
    return age >= -1 && age <= 2;
}

#ifndef N3_GUARD_TEST
#include <pthread.h>
#include <sys/system_properties.h>
static pthread_mutex_t ui_lock = PTHREAD_MUTEX_INITIALIZER;
#else
#define pthread_mutex_lock(x) ((void)0)
#define pthread_mutex_unlock(x) ((void)0)
#endif
static void *display;
static ui_blend saved;
static int (*stock_release)(void *, int8_t);
static _Atomic int armed;
int duss_hal_display_plane_blending_set(void *h, int8_t plane, ui_blend *p) {
    if (!GUARD_NEXT(stock_blend, "duss_hal_display_plane_blending_set"))
        return -1;
    if (!armed || plane != 5 || !p)
        return stock_blend(h, plane, p);
    pthread_mutex_lock(&ui_lock);
    ui_blend copy = active ? ui_hidden(*p) : *p;
    int rc = stock_blend(h, plane, &copy);
    if (!rc) {
        display = h;
        saved = *p;
    }
    pthread_mutex_unlock(&ui_lock);
    return rc;
}
int duss_hal_display_release_plane(void *h, int8_t plane) {
    if (!GUARD_NEXT(stock_release, "duss_hal_display_release_plane"))
        return -1;
    if (plane == 5) {
        pthread_mutex_lock(&ui_lock);
        if (h == display)
            display = NULL;
        pthread_mutex_unlock(&ui_lock);
    }
    return stock_release(h, plane);
}

/* Lease liveness. n3_analog_disp holds a shared flock on the lease for its
 * whole life, so its exit (crash included) frees the lock at once. Once this
 * guard has seen a token's lease locked, a free lock means the renderer is gone
 * and the UI comes back within GUARD_MISSES ticks instead of when the 70 s
 * mtime window runs out (audit P0-11). A lock that cannot be probed (e.g. the
 * SELinux policy lacks the lock permission) keeps the mtime rule alone. */
enum { LEASE_FREE = 0, LEASE_HELD = 1, LEASE_UNKNOWN = -1 };
typedef struct {
    char token[96];
    unsigned long long ino; /* guard_enter replaces the lease file: same token, new inode */
} lease_seen;
static int lease_want(int lock_state, time_t age, const char *token, unsigned long long ino,
                      lease_seen *seen) {
    if (age < 0 || age >= 70)
        return 0;
    if (lock_state == LEASE_HELD) {
        strncpy(seen->token, token, sizeof seen->token - 1);
        seen->token[sizeof seen->token - 1] = '\0';
        seen->ino = ino;
        return 1;
    }
    if (lock_state == LEASE_FREE && seen->ino == ino && !strcmp(seen->token, token))
        return 0;
    return 1;
}

#ifndef N3_GUARD_TEST
#include <errno.h>
#include <sys/file.h>
static int lease_lock_state(int fd) {
    if (!flock(fd, LOCK_EX | LOCK_NB)) {
        flock(fd, LOCK_UN);
        return LEASE_FREE;
    }
    return errno == EWOULDBLOCK ? LEASE_HELD : LEASE_UNKNOWN;
}
static int read_lease(char token[96]) {
    static lease_seen seen;
    int fd = open(LEASE, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return 0;
    struct stat st;
    ssize_t n = read(fd, token, 95);
    int ok = n > 0 && n < 95 && !fstat(fd, &st) && S_ISREG(st.st_mode);
    int lock_state = ok ? lease_lock_state(fd) : LEASE_UNKNOWN;
    close(fd);
    if (!ok)
        return 0;
    time_t age = time(NULL) - st.st_mtime;
    token[n] = '\0';
    return lease_want(lock_state, age, token, (unsigned long long)st.st_ino, &seen) &&
           access(PATH_NO_MENU, F_OK) != 0;
}

static void *guard_loop(void *unused) {
    (void)unused;
    char token[96], owner[96] = {0};
    unsigned tick = 0, misses = 0;
    while (1) {
        int want = read_lease(token);
        pthread_mutex_lock(&ui_lock);
        int ready = seen_key && seen_touch && saved.enable && saved.order == 2 && !guard_ack_busy();
        int step = guard_decide(active, want, want && !strcmp(owner, token), display != NULL, ready,
                                &misses);
        if (step == GUARD_RELEASE) {
            if (!display || !stock_blend(display, 5, &saved)) {
                active = 0;
                guard_drop_ack(owner);
                owner[0] = '\0';
                char msg[224];
                snprintf(msg, sizeof msg,
                         "Analog released (lease=%d display=%d): keys=%u touch=%u clip=%u panel=%u "
                         "idle(suspend/alarm/sleep/saver)=%u/%u/%u/%u motion=%u",
                         want, display != NULL, keys, touches, queries, panels, suspends,
                         sleep_alarms, sleeps, savers, motions);
                mlog(msg);
            }
        } else if (step == GUARD_ACTIVATE) {
            keys = touches = queries = panels = 0;
            suspends = sleep_alarms = sleeps = savers = motions = 0;
            ui_blend hidden = ui_hidden(saved);
            if (!stock_blend(display, 5, &hidden)) {
                strcpy(owner, token);
                active = 1;
                tick = 0;
            }
        }
        if (active && !(tick++ % 10)) {
            int fd = open(ACK ".tmp", O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0600);
            if (fd >= 0) {
                ssize_t n = write(fd, owner, strlen(owner));
                close(fd);
                if (n == (ssize_t)strlen(owner))
                    rename(ACK ".tmp", ACK);
            }
        }
        pthread_mutex_unlock(&ui_lock);
        usleep(active ? 50000 : 100000);
    }
    return NULL;
}
static int guard_resolve(void) {
    /* Every symbol must exist before the guard arms; the wrappers also
     * resolve lazily, so a miss here only keeps guarded mode off. */
    int ok = GUARD_NEXT(stock_key, "EwBspKeyEventProcess") != NULL;
    ok &= GUARD_NEXT(stock_touch, "EwBspTouchEventProcess") != NULL;
    ok &= GUARD_NEXT(get_key, "EwBspGetKeyCommand") != NULL;
    ok &= GUARD_NEXT(get_touch, "EwBspGetTouchEvent") != NULL;
    ok &= GUARD_NEXT(stock_param, "media_recorder_get_param") != NULL;
    ok &= GUARD_NEXT(stock_blend, "duss_hal_display_plane_blending_set") != NULL;
    ok &= GUARD_NEXT(stock_release, "duss_hal_display_release_plane") != NULL;
    ok &= GUARD_NEXT(stock_power, "duss_hal_display_panel_set_power") != NULL;
    ok &= GUARD_NEXT(stock_brightness, "duss_hal_display_panel_set_brightness") != NULL;
    ok &= GUARD_NEXT(stock_suspend, "DuPowerManagementIdleManager_onSuspendTimeOut") != NULL;
    ok &= GUARD_NEXT(stock_sleep_alarm, "MxPowerManagementIdleManager_onSleepAlarmTimeOut") != NULL;
    ok &= GUARD_NEXT(stock_sleep, "MxPowerManagementIdleManager_onSleepTimeOut") != NULL;
    ok &= GUARD_NEXT(stock_saver, "MxPowerManagementIdleManager_onScreenSaverTimeout") != NULL;
    ok &= GUARD_NEXT(stock_motion, "MxPowerManagementIdleManager_OnSetGlassMotionState") != NULL;
    return ok;
}
static void guard_arm(void) {
    char model[PROP_VALUE_MAX], fw[PROP_VALUE_MAX];
    __system_property_get("ro.product.device", model);
    __system_property_get("dji.prop.external_version", fw);
    if (strcmp(model, "e3t_zv300") || strcmp(fw, "01.00.09.00"))
        return;
    pthread_t thread;
    if (!pthread_create(&thread, NULL, guard_loop, NULL)) {
        pthread_detach(thread);
        armed = 1;
        mlog("N3 guard ready");
    }
}
#endif
