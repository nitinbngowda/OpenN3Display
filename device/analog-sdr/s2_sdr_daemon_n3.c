/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * s2_sdr_daemon.c — Freestanding aarch64 Sparrow2 Internal SDR Engine for DJI Goggles N3.
 *
 * Runs natively on N3 E3T Linux (ARM64, zero libc/libusb dependencies).
 * Bridges Sparrow2 USB 3.0 SuperSpeed (2ca3:1020 iface 10 / usb0bulk10, ep 0x0b/0x8b)
 * to the ODJI UI ecosystem:
 *   - /data/local/tmp/odji/menu.cmd       (native "ODJI" sidebar entry via mod_menu_inject)
 *   - /data/local/tmp/odji/analog.cmd     (mode/channel/scan/antenna/gain/capture from analog-menu)
 *   - /data/local/tmp/odji/analog.status  (atomic status: signal_db, scan_mask[88b], temp_c, frames, die)
 *   - /data/local/tmp/odji/scan-results.txt (per-channel live RF RSSI/peak table)
 *   - /data/local/tmp/odji/sdr-canvas.bin (640x360 ARGB live RF spectrum + waterfall + scanner + FM scope)
 *
 * Strictly receive-only on own hardware. Instant <100 ms DIGITAL <-> ANALOG switching
 * without rebooting Sparrow2 (toggles L1C BW 20/10 MHz + scan slots).
 *
 * Build with device/analog-sdr/build_userspace.ps1 (includes CVBS objects).
 */

typedef unsigned char      u8;
typedef signed char        s8;
typedef unsigned short     u16;
typedef short              s16;
typedef unsigned int       u32;
typedef int                s32;
typedef unsigned long long u64;
typedef long long          s64;
typedef unsigned long      size_t;
#define NULL ((void *)0)

#include "cvbs/cvbs.h"
#include "cvbs/channel.h"
#ifdef N3_FAST_GAIN_BENCH
#include "n3_fast_gain.h"
static int fast_fault, fast_active;
#endif
#include "sdr_gain.h"
#include "n3_gain_map.h"
#include "n3_mem_guard.h"   /* readmem/w32 never touch L1C ITCM */
#include "video_lock.h"
#include "n3_agc_step.h"
#include "n3_rt_budget.h"
#include "n3_log_ring.h"
#include "n3_freeze.h"
#include "n3_field_clock.h"
#include "n3_lat_stats.h"   /* n3_lat_capture_us: slot.ts_us = field arrival (renderer lat_us=) */
#include "sdr_shm3.h"
#include "analg3n_version.h"
#include "n3_iq_demod.h"    /* FM_FLG_IQ_OUT: A55 6 MHz complex IF LPF + FM discriminator (daemon only) */
#include "n3_parfor_plan.h"  /* parfor helper count / slices / decode CPU mask (host-tested) */
#include "n3_path_align.h"  /* PA_TABLE/PA_RESULT/PA_WORDS: daemon aligns 4-ant QUAD path modes via CMD_R32/W32 (0 hook bytes) */

/* ---- Linux aarch64 syscall numbers ---- */
#define SYS_mkdirat       34
#define SYS_unlinkat      35
#define SYS_renameat      38
#define SYS_statfs        43
#define SYS_ftruncate     46
#define SYS_openat        56
#define SYS_close         57
#define SYS_getdents64    61
#define SYS_lseek         62
#define SYS_read          63
#define SYS_write         64
#define SYS_ppoll         73
#define SYS_ioctl         29
#define SYS_futex         98
#define SYS_nanosleep     101
#define SYS_clock_gettime 113
#define SYS_setpriority   140
#define SYS_sched_setscheduler 119
#define SYS_sched_setaffinity  122
#define FUTEX_WAKE         1u
#define FUTEX_WAIT_PRIVATE 128u
#define FUTEX_WAKE_PRIVATE 129u
#define SYS_exit_group    94
#define SYS_munmap        215
#define SYS_socket        198
#define SYS_bind          200
#define SYS_listen        201
#define SYS_accept4       242
#define SYS_sendmsg       211
#define SYS_getrusage     165
#define SYS_gettid        178
#define SYS_munlock       229
#define SYS_mlockall      230
#define SYS_mlock2        284
#define MCL_CURRENT       1
#define MCL_ONFAULT       4
#define MLOCK_ONFAULT     1
#define SYS_clone         220
#define SYS_execve        221
#define SYS_mmap          222
#define CLONE_THREAD_FLAGS (0x00000100u | 0x00000200u | 0x00000400u | 0x00000800u | 0x00010000u)
#define SYS_wait4         260
#define SIGCHLD           17

#define PROT_READ         1
#define PROT_WRITE        2
#define MAP_SHARED        1

#define AT_FDCWD          (-100)
#define O_RDONLY          0
#define O_WRONLY          1
#define O_RDWR            2
#define O_CREAT           0100
#define O_EXCL            0200
#define O_TRUNC           01000
#define O_DIRECTORY       040000
#define O_CLOEXEC         02000000
#define SEEK_SET          0
#define SEEK_END          2
#define CLOCK_MONOTONIC   1
#define CLOCK_THREAD_CPUTIME_ID 3

/* usbfs ioctls (verified ARM64 LP64 sizes: usbdevfs_urb = 56 B = 0x38) */
#define USBDEVFS_BULK             0xc0185502UL
#define USBDEVFS_SUBMITURB        0x8038550aUL
#define USBDEVFS_DISCARDURB       0x0000550bUL
#define USBDEVFS_REAPURB          0x4008550cUL
#define USBDEVFS_REAPURBNDELAY    0x4008550dUL
#define USBDEVFS_CLAIMINTERFACE   0x8004550fUL
#define USBDEVFS_RELEASEINTERFACE 0x80045510UL
#define USBDEVFS_CLEAR_HALT       0x80045515UL /* _IOR('U', 21, unsigned int) */
static u32 g_usb_halt_clears; /* bulk IN halts cleared in place (site=16 -EPROTO/-EPIPE) */
#define USBDEVFS_URB_TYPE_BULK    3u

struct usbdevfs_bulktransfer {
    u32 ep;
    u32 len;
    u32 timeout;
    u32 _pad;
    void *data;
};

struct usbdevfs_urb {
    u8   type;
    u8   endpoint;
    s32  status;
    u32  flags;
    void *buffer;
    s32  buffer_length;
    s32  actual_length;
    s32  start_frame;
    u32  number_of_packets;
    s32  error_count;
    u32  signr;
    void *usercontext;
};
_Static_assert(sizeof(struct usbdevfs_urb) == 56, "usbdevfs_urb size mismatch");

struct timespec {
    s64 tv_sec;
    s64 tv_nsec;
};

struct pollfd {
    s32 fd;
    s16 events;
    s16 revents;
};
#define POLLOUT 0x0004
#define POLLERR 0x0008
#define POLLHUP 0x0010

struct linux_dirent64 {
    u64 d_ino;
    s64 d_off;
    u16 d_reclen;
    u8  d_type;
    char d_name[];
};

/* ---- ODJI Sparrow2 USB 3.0 protocol ---- */
#define VID_DJI          0x2ca3u
#define PID_SPARROW2     0x1020u
#define IFACE_BULK10     10u
#define EP_OUT           0x0bu
#define EP_IN            0x8bu

#define ODJI_MAGIC       0x494a444fu
#define CMD_PING         1u
#define CMD_R32          2u
#define CMD_W32          3u
#define CMD_READ_MEM     4u
#define CMD_IQ_CAPTURE   5u
#define CMD_TUNE_5G      9u
#define CMD_SET_BW       10u
#define CMD_SCAN_CH      11u
#define CMD_IQ_STREAM_I8     12u
#define CMD_IQ_FIELD_FM      15u
#define CMD_SET_RX_GAIN      16u
#define CP_CTRL_ADDR         0x611ff000u  /* Sparrow2 AP<->CP control block (s2_cp_offload.h) */
#define ODJI_CAP_BW5         (1u << 0)    /* CMD_PING status: the hooks support 20 MHz (s2_cp_offload.h) */
#define ODJI_CAP_DCFIT       (1u << 1)    /* ... and the DC tracker that keeps V-sync intact */
#define ODJI_CAP_GAIN_V2     (1u << 2)    /* ... and a gain in a2 of CMD_IQ_FIELD_FM (sdr/n3_gain_map.h) */
#define ODJI_CAP_BW5_V2      (1u << 3)    /* ... and the 20 MHz read-loop rules (s2_bw5_v2.h, no_bw5_v2) */
#define ODJI_CAP_PA_PREARM   (1u << 4)    /* ... and CMD_TUNE_5G a1 ODJI_TUNE_PA_PREARM (no_pa_prearm) */
#define ODJI_CAP_QUAD        (1u << 5)    /* ... and 4-antenna i8x4 QuadFusion (mask 0x0f) */
#define ODJI_CAP_IQ_MRC      (1u << 6)    /* ... and int8 I/Q for 10 MHz QUAD (FM_FLG_IQ_OUT, no_iq_mrc) */
#define ODJI_CAP_IQ_PAIR     (1u << 7)    /* ... and FM_FLG_IQ_OUT for one antenna at 20 MHz (with bit 6) */
#define ODJI_CAP_MRC4_30M    (1u << 8)    /* ... and for mask 0x0f at 20 MHz: 2 or 4 chains combined (with bit 6) */
#define ODJI_CAP_CHAIN_DROP  (1u << 9)    /* ... and FM_FLG_DROP_SHIFT: chains of mask 0x0f left out, for DUAL and one antenna */
#define ODJI_TUNE_PA_PREARM  (1u << 0)    /* CMD_TUNE_5G a1: arm the DUAL path alignment before the tune */
#define ODJI_TUNE_QUAD4R     (1u << 1)    /* CMD_TUNE_5G a1: L1C maps all 4 RX chains (QUAD; 20 MHz: MRC4_30M hooks) */
#define CP_READY_MAGIC       0x59445243u  /* 'CRDY' — Sparrow2 CP 624 MHz Cortex-M7 DSP active */

struct __attribute__((packed)) odji_req {
    u32 magic, cmd, a0, a1, a2, a3;
};
struct __attribute__((packed)) odji_rsp {
    u32 magic, cmd, status, len;
};

/* ---- IPC file paths (100% compatible with analog-menu v0.3.0 & menu-inject) ---- */
#define ODJI_DIR         "/data/local/tmp/odji"
/* ODJI_DIR "/analog-on" is the UI guard lease: launcher-owned, never touched here. */
#define PATH_ANALOG_CMD  ODJI_DIR "/analog.cmd"
#define PATH_ANALOG_ST   ODJI_DIR "/analog.status"
#define PATH_ANALOG_TMP  ODJI_DIR "/analog.status.tmp"
#define PATH_MENU_CMD    ODJI_DIR "/menu.cmd"
#define PATH_SCAN_TXT    ODJI_DIR "/scan-results.txt"
#define PATH_ANALOG_CONF ODJI_DIR "/analog.conf"
#define PATH_RF_SWITCH   ODJI_DIR "/s2_rf_switch.sh"
#define PATH_RF_SWITCH_V "/vendor/odji/s2_rf_switch.sh"
#define PATH_CANVAS_BIN  "/data/local/tmp/odji/sdr-canvas.bin"
#define PATH_CANVAS_TMP  "/data/local/tmp/odji/sdr-canvas.bin.tmp"
#define PATH_SHM_BIN     "/data/local/tmp/odji/sdr-shm.bin"

/* Shared live canvas header (legacy fallback + analog_menu sentinel) */
#define SDR_CANVAS_MAGIC 0x5244534fu /* "OSDR" */
#define CANVAS_W         640u
#define CANVAS_H         360u

struct sdr_canvas_hdr {
    u32 magic;
    u32 w;
    u32 h;
    u32 seq;
    u32 mode;        /* 0=digital, 1=analog, 2=scanning */
    u32 freq_mhz;
    s32 signal_db;
    u32 ant_sel;     /* 0=AUTO, 1=ANT2, 2=ANT3, 3=RX0, 4=RX1 */
    u32 hsync_score; /* 0..100 analog video sync confidence */
    u32 reserved[7];
};

/* SHM v3 layout: ../mods/mods/sdr-view/sdr_shm3.h (native-resolution 3-slot ring + overlay band) */

/* ---- Syscall wrappers ---- */
static inline s64 sc6(u64 nr, u64 a0, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5)
{
    register u64 x8 __asm__("x8") = nr;
    register u64 x0 __asm__("x0") = a0;
    register u64 x1 __asm__("x1") = a1;
    register u64 x2 __asm__("x2") = a2;
    register u64 x3 __asm__("x3") = a3;
    register u64 x4 __asm__("x4") = a4;
    register u64 x5 __asm__("x5") = a5;
    __asm__ volatile("svc #0"
                     : "+r"(x0)
                     : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5)
                     : "memory");
    return (s64)x0;
}

static s64 sys_open(const char *p, int f, int m) { return sc6(SYS_openat, (u64)AT_FDCWD, (u64)p, (u64)f, (u64)m, 0, 0); }
static s64 sys_close(int fd) { return sc6(SYS_close, (u64)fd, 0, 0, 0, 0, 0); }
static s64 sys_lseek(int fd, s64 off, int whence) { return sc6(SYS_lseek, (u64)fd, (u64)off, (u64)whence, 0, 0, 0); }
static s64 sys_read(int fd, void *b, size_t n) { return sc6(SYS_read, (u64)fd, (u64)b, (u64)n, 0, 0, 0); }
#include "sdr_command_reader.h"
static s64 sys_write(int fd, const void *b, size_t n) { return sc6(SYS_write, (u64)fd, (u64)b, (u64)n, 0, 0, 0); }
static s64 sys_ioctl(int fd, u64 req, void *a) { return sc6(SYS_ioctl, (u64)fd, req, (u64)a, 0, 0, 0); }
static s64 sys_getdents64(int fd, void *b, size_t n) { return sc6(SYS_getdents64, (u64)fd, (u64)b, (u64)n, 0, 0, 0); }
static s64 sys_rename(const char *o, const char *n) { return sc6(SYS_renameat, (u64)AT_FDCWD, (u64)o, (u64)AT_FDCWD, (u64)n, 0, 0); }
static s64 sys_unlink(const char *p) { return sc6(SYS_unlinkat, (u64)AT_FDCWD, (u64)p, 0, 0, 0, 0); }
static s64 sys_mkdir(const char *p, int m) { return sc6(SYS_mkdirat, (u64)AT_FDCWD, (u64)p, (u64)m, 0, 0, 0); }
static s64 sys_ftruncate(int fd, u64 len) { return sc6(SYS_ftruncate, (u64)fd, len, 0, 0, 0, 0); }
static void *sys_mmap(void *addr, size_t len, int prot, int flags, int fd, u64 off)
{
    s64 r = sc6(SYS_mmap, (u64)addr, (u64)len, (u64)prot, (u64)flags, (u64)fd, off);
    return (r < 0 && r > -4096) ? (void *)-1 : (void *)r;
}
static s64 sys_munmap(void *addr, size_t len) { return sc6(SYS_munmap, (u64)addr, (u64)len, 0, 0, 0, 0); }

static void sleep_ms(u32 ms)
{
    struct timespec ts;
    ts.tv_sec  = (s64)(ms / 1000u);
    ts.tv_nsec = (s64)((ms % 1000u) * 1000000u);
    sc6(SYS_nanosleep, (u64)&ts, 0, 0, 0, 0, 0);
}

static u64 now_us(void)
{
    struct timespec ts = {0, 0};
    sc6(SYS_clock_gettime, CLOCK_MONOTONIC, (u64)&ts, 0, 0, 0, 0);
    return (u64)ts.tv_sec * 1000000ULL + (u64)ts.tv_nsec / 1000ULL;
}

/* ---- Minimal freestanding string/format helpers ---- */
static size_t slen(const char *s) { size_t n = 0; while (s[n]) n++; return n; }
static int streq(const char *a, const char *b) { while (*a && *a == *b) { a++; b++; } return *a == 0 && *b == 0; }
static int starts_with(const char *s, const char *p) { while (*p) { if (*s++ != *p++) return 0; } return 1; }
static int has_char(const char *s, char c) { while (*s) { if (*s++ == c) return 1; } return 0; }
static void scpy(char *d, const char *s) { while ((*d++ = *s++) != 0); }
static void scat(char *d, const char *s) { while (*d) d++; scpy(d, s); }
static void mset(void *d, u8 v, size_t n) { u8 *p = (u8 *)d; while (n--) *p++ = v; }

/* ---- Log. The video and the USB thread never write it themselves, because a write to /data can wait for
 * the disk: their lines go through a ring each, and aux_worker_main writes them. Other threads write directly. */
static n3_log_ring  g_log_video, g_log_usb;
static volatile s64 g_log_video_tid = 0, g_log_usb_tid = 0;
static u64          g_log_max_us = 0ULL;    /* longest write since the last [mem] line; aux_worker_main only */
static volatile int g_aux_ok;
static volatile u32 g_aux_seq;

static void aux_kick(void)
{
    __atomic_fetch_add(&g_aux_seq, 1u, __ATOMIC_RELEASE);
    sc6(SYS_futex, (u64)&g_aux_seq, (u64)FUTEX_WAKE_PRIVATE, 1u, 0, 0, 0);
}

/* From now on the calling thread logs through r. */
static void log_use_ring(n3_log_ring *r)
{
    __atomic_store_n(r == &g_log_video ? &g_log_video_tid : &g_log_usb_tid,
                     sc6(SYS_gettid, 0, 0, 0, 0, 0, 0), __ATOMIC_RELEASE);
}

static __attribute__((noinline)) void log_write(int fd, const char *s, size_t n)
{
    if (__atomic_load_n(&g_aux_ok, __ATOMIC_ACQUIRE)) {
        const s64 tid = sc6(SYS_gettid, 0, 0, 0, 0, 0, 0);
        n3_log_ring *r = tid == __atomic_load_n(&g_log_video_tid, __ATOMIC_ACQUIRE) ? &g_log_video
                       : tid == __atomic_load_n(&g_log_usb_tid, __ATOMIC_ACQUIRE)   ? &g_log_usb : NULL;
        if (r) {
            n3_log_put(r, s, (unsigned)n);
            aux_kick();
            return;
        }
    }
    sys_write(fd, s, n);
}

/* aux_worker_main only. A failed write loses its bytes, as a direct one would. */
static __attribute__((noinline)) void log_drain(n3_log_ring *r)
{
    const char *p;
    unsigned n;
    while ((n = n3_log_peek(r, &p)) != 0u) {
        const u64 t0 = now_us();
        sys_write(1, p, n);
        const u64 dt = now_us() - t0;
        if (dt > g_log_max_us) g_log_max_us = dt;
        n3_log_take(r, n);
    }
}

static void out_str(const char *s) { log_write(1, s, slen(s)); }
static void err_str(const char *s) { log_write(2, s, slen(s)); }

/* SCHED_FIFO for the deadline-bound threads (calling thread only). A nice value only biases
 * the CFS share, so a busy UI or kernel thread can still push a strip past its deadline
 * (skip -> dropped field -> one extra field of latency). These priorities stay below kernel
 * IRQ threads (50), and RT throttling still leaves CPU for everything else. If the call
 * fails, the nice value set before it still applies. */
static void set_rt_fifo(int prio)
{
    int p = prio;
    /* SCHED_RESET_ON_FORK: threads and the rf-switch shell spawned later start as normal
     * tasks; the demod threads raise themselves. */
    sc6(SYS_sched_setscheduler, 0, 1u /* SCHED_FIFO */ | 0x40000000u /* SCHED_RESET_ON_FORK */,
        (u64)&p, 0, 0, 0);
}

static u64 thread_cpu_us(void)
{
    struct { s64 sec, nsec; } ts = { 0, 0 };
    sc6(SYS_clock_gettime, CLOCK_THREAD_CPUTIME_ID, (u64)&ts, 0, 0, 0, 0);
    return (u64)ts.sec * 1000000ULL + (u64)ts.nsec / 1000ULL;
}

/* Once per loop of a FIFO decoder thread: normal scheduling (at its nice value) while it is over its
 * real-time budget. See sdr/n3_rt_budget.h. */
static volatile u32 g_rt_drops = 0u;
static u32 g_rt_drops_of[N3_RT_IDS];   /* the same per thread, [perf] rtd= */
static u64 g_rt_cpu_us[N3_RT_IDS];     /* CPU time of each thread at its last check, [perf] cpu%= */
static void rt_check(n3_rt_budget *b, int prio)
{
    const u64 t = now_us();
    if (!n3_rt_budget_due(b, t)) return;
    const u64 cpu = thread_cpu_us();
    __atomic_store_n(&g_rt_cpu_us[b->id], cpu, __ATOMIC_RELAXED);
    const int r = n3_rt_budget_tick(b, t, cpu);
    if (r > 0) set_rt_fifo(prio);
    if (r < 0) {
        int p = 0;
        sc6(SYS_sched_setscheduler, 0, 0u /* SCHED_OTHER */ | 0x40000000u, (u64)&p, 0, 0, 0);
        __atomic_add_fetch(&g_rt_drops, 1u, __ATOMIC_RELAXED);
        __atomic_add_fetch(&g_rt_drops_of[b->id], 1u, __ATOMIC_RELAXED);
    }
}

static void set_cpu_affinity(u64 cpu_mask)
{
    u64 m = cpu_mask;
    sc6(SYS_sched_setaffinity, 0, sizeof(m), (u64)&m, 0, 0, 0);
}

static char *buf_str(char *p, const char *s) { while (*s) *p++ = *s++; *p = 0; return p; }
static char *buf_u64(char *p, u64 v)
{
    char t[24]; int i = 0;
    if (v == 0) { *p++ = '0'; *p = 0; return p; }
    while (v) { t[i++] = (char)('0' + (v % 10u)); v /= 10u; }
    while (i--) *p++ = t[i];
    *p = 0;
    return p;
}
static char *buf_s64(char *p, s64 v) { if (v < 0) { *p++ = '-'; v = -v; } return buf_u64(p, (u64)v); }
static char *buf_hex16(char *p, u32 v)
{
    static const char H[] = "0123456789abcdef";
    for (int i = 3; i >= 0; i--) *p++ = H[(v >> (i * 4)) & 0xf];
    *p = 0;
    return p;
}
static char *buf_hex32(char *p, u32 v) { return buf_hex16(buf_hex16(p, v >> 16), v & 0xffffu); }

static u32 parse_hex(const char *s)
{
    u32 v = 0;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
    while (*s) {
        char c = *s++; u32 d;
        if (c >= '0' && c <= '9') d = (u32)(c - '0');
        else if (c >= 'a' && c <= 'f') d = (u32)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') d = (u32)(c - 'A' + 10);
        else break;
        v = (v << 4) | d;
    }
    return v;
}

static s32 parse_dec(const char *s)
{
    while (*s == ' ' || *s == '\t') s++;
    int neg = 0;
    if (*s == '-') { neg = 1; s++; }
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) return (s32)parse_hex(s);
    s32 v = 0;
    while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0');
    return neg ? -v : v;
}

static u32 isqrt32(u32 x)
{
    u32 r = 0u, bit = 1u << 30;
    while (bit > x) bit >>= 2;
    while (bit != 0u) {
        if (x >= r + bit) { x -= r + bit; r = (r >> 1) + bit; }
        else r >>= 1;
        bit >>= 2;
    }
    return r;
}

/* Approximate 20*log10(x) in dB for x >= 1 using 6.02 dB/bit + linear mantissa interpolation */
static s32 approx_20log10(u32 x)
{
    if (x <= 1u) return 0;
    u32 bit = 0;
    u32 t = x;
    while (t > 1u) { t >>= 1; bit++; }
    /* frac in [0, 1024): (x - (1<<bit)) / (1<<bit) */
    u32 base = 1u << bit;
    u32 frac = (bit >= 10u) ? ((x - base) >> (bit - 10u)) : ((x - base) << (10u - bit));
    /* 20*log10(2) = 6.0206 dB; scaled x10 -> 60.2 */
    u32 db_x10 = bit * 60u + (frac * 60u) / 1024u;
    return (s32)(db_x10 / 10u);
}

/* ---- Standard 11x8 FPV Band Table (exact match with mods/mods/analog-menu/analog_menu.c) ---- */
static const char *const BAND_NAMES[11] = {
    "A", "B", "E", "F", "R", "L", "D", "U", "O", "H", "X"
};

static const u16 BAND_FREQ[11][8] = {
    {5865,5845,5825,5805,5785,5765,5745,5725}, /* 0: A (Boscam A) */
    {5733,5752,5771,5790,5809,5828,5847,5866}, /* 1: B (Boscam B) */
    {5705,5685,5665,5645,5885,5905,5925,5945}, /* 2: E (Boscam E) */
    {5740,5760,5780,5800,5820,5840,5860,5880}, /* 3: F (Fatshark) */
    {5658,5695,5732,5769,5806,5843,5880,5917}, /* 4: R (Raceband) */
    {5333,5373,5413,5453,5493,5533,5573,5613}, /* 5: L (Lowband)  */
    {5362,5399,5436,5473,5510,5547,5584,5621}, /* 6: D */
    {5325,5348,5371,5394,5417,5440,5463,5486}, /* 7: U */
    {5474,5492,5510,5528,5546,5564,5582,5600}, /* 8: O */
    {5653,5703,5753,5803,5853,5903,5953,6003}, /* 9: H */
    {4990,5020,5050,5080,5110,5140,5170,5200}  /* 10: X */
};

/* Map frequency MHz -> Sparrow2 NF channel (returns 0 if outside calibrated N3 5 GHz ranges) */
static u32 mhz_to_nf(u32 mhz)
{
    if (mhz >= 5130u && mhz <= 5249u) return 2064u + (mhz - 5130u); /* Band 1: 0x0810..0x0887 */
    if (mhz >= 5470u && mhz <= 5969u) return 2284u + (mhz - 5470u); /* Expanded Band 4: 0x08ec..0x0adf */
    return 0u;
}

/* ---- USB 3.0 usbfs transport to 2ca3:1020 iface 10 ---- */
static int read_sys_str(const char *path, char *buf, size_t max)
{
    s64 fd = sys_open(path, O_RDONLY, 0);
    if (fd < 0) return -1;
    s64 n = sys_read((int)fd, buf, max - 1);
    sys_close((int)fd);
    if (n <= 0) return -1;
    buf[n] = 0;
    return 0;
}

static void fmt_3dec(char *dst, u32 v)
{
    dst[0] = (char)('0' + (v / 100u) % 10u);
    dst[1] = (char)('0' + (v / 10u) % 10u);
    dst[2] = (char)('0' + v % 10u);
    dst[3] = 0;
}

static int open_sparrow2_bulk10(void)
{
    s64 dfd = sys_open("/sys/bus/usb/devices", O_RDONLY | O_DIRECTORY, 0);
    if (dfd < 0) return -1;
    static u8 dbuf[8192];
    char devpath[64]; devpath[0] = 0;
    for (;;) {
        s64 n = sys_getdents64((int)dfd, dbuf, sizeof(dbuf));
        if (n <= 0) break;
        s64 pos = 0;
        while (pos < n) {
            struct linux_dirent64 *de = (struct linux_dirent64 *)(dbuf + pos);
            pos += de->d_reclen;
            const char *name = de->d_name;
            if (name[0] == '.' || has_char(name, ':')) continue;
            char p[160], tmp[32];
            scpy(p, "/sys/bus/usb/devices/"); scat(p, name); scat(p, "/idVendor");
            if (read_sys_str(p, tmp, sizeof(tmp)) != 0 || parse_hex(tmp) != VID_DJI) continue;
            scpy(p, "/sys/bus/usb/devices/"); scat(p, name); scat(p, "/idProduct");
            if (read_sys_str(p, tmp, sizeof(tmp)) != 0 || parse_hex(tmp) != PID_SPARROW2) continue;
            scpy(p, "/sys/bus/usb/devices/"); scat(p, name); scat(p, "/busnum");
            if (read_sys_str(p, tmp, sizeof(tmp)) != 0) continue;
            u32 bus = (u32)parse_dec(tmp);
            scpy(p, "/sys/bus/usb/devices/"); scat(p, name); scat(p, "/devnum");
            if (read_sys_str(p, tmp, sizeof(tmp)) != 0) continue;
            u32 dev = (u32)parse_dec(tmp);
            char b3[4], d3[4]; fmt_3dec(b3, bus); fmt_3dec(d3, dev);
            scpy(devpath, "/dev/bus/usb/"); scat(devpath, b3); scat(devpath, "/"); scat(devpath, d3);
            break;
        }
        if (devpath[0]) break;
    }
    sys_close((int)dfd);
    if (!devpath[0]) return -1;
    s64 fd = sys_open(devpath, O_RDWR, 0);
    if (fd < 0) return -1;
    u32 iface = IFACE_BULK10;
    if (sys_ioctl((int)fd, USBDEVFS_CLAIMINTERFACE, &iface) < 0) {
        sys_close((int)fd);
        return -1;
    }
    return (int)fd;
}

/* Epoch pipelining (latency): the next CMD_IQ_FIELD_FM request is queued as an async OUT URB
 * while the tail of the current epoch is still arriving, so the M7 starts the next epoch as
 * soon as it finishes this one instead of waiting for the host's turnaround (command files,
 * AGC, request/response). With warm DMA every host-side gap turned into M7 backlog: latency
 * that only drained as fast as the M7 out-ran real time, else ended in a 6 ms snap.
 * Rule: anything else that talks to the M7 first consumes the queued epoch (s2_cmd does). */
static struct usbdevfs_urb g_spec_urb;
static struct odji_req     g_spec_req;
static int g_spec_pending  = 0; /* request queued at the M7; its header + data not read yet */
static int g_spec_urb_live = 0; /* OUT URB submitted, not reaped yet */
static int g_spec_disabled = 0; /* set if a queued request never reached the M7 */
/* A request that never reached the M7 turns L2 off only for a while: on again after 10 s, then after 20 s, then
 * off until the link reopens; a minute without another miss starts the count again. A miss stalls the stream for
 * SPEC_HDR_TMO_MS and is resent (spec_read_hdr), so the protocol stays in step whichever way it goes, and the
 * worst case is two more of those stalls a session, against L2 lost for the whole session before. */
#define SPEC_RETRY_MAX     2u
#define SPEC_RETRY_BASE_US 10000000ULL
#define SPEC_RETRY_QUIET_US 60000000ULL
static u32 g_spec_miss_n;        /* misses in the current run of them */
static u64 g_spec_miss_us;       /* the last miss (0: L2 is not off for a miss) */
static int g_spec_sent_ok  = 0; /* the queued request's OUT transfer completed in full */
#define SPEC_HDR_TMO_MS 500u     /* a queued epoch's header normally follows within a few ms */

/* Returns 1 if `u` is the pipelined OUT URB (accounted for here, not an IN packet). */
static int spec_urb_reaped(struct usbdevfs_urb *u)
{
    if (u != &g_spec_urb) return 0;
    g_spec_urb_live = 0;
    g_spec_sent_ok  = (u->status == 0 && u->actual_length == (s32)sizeof(g_spec_req));
    if (!g_spec_sent_ok) g_spec_pending = 0; /* never reached the M7 */
    return 1;
}

/* a2 is left out: it only carries the gain (0 for older hooks). A request queued with the previous gain
 * is still the next epoch, so a gain step does not break the pipelining. */
static int req_eq(const struct odji_req *a, const struct odji_req *b)
{
    return a->magic == b->magic && a->cmd == b->cmd && a->a0 == b->a0 &&
           a->a1 == b->a1 && a->a3 == b->a3;
}

static int spec_consume(int fd, u32 tmo);
static void spec_discard(int fd);
static void spec_reap_out(int fd);

static volatile u32 g_cp_ready = 0u;  /* 1 = Sparrow2 CP 624 MHz DSP offload active (15.36 MSPS!) */

static void close_sparrow2_bulk10(int fd)
{
    /* A queued request the M7 already accepted would run a full epoch nobody reads and
     * leave its header/data in the IN FIFO for whoever opens the device next: read it. */
    if (fd >= 0 && g_spec_pending) {
        spec_reap_out(fd);                        /* cancel it if the M7 has not taken it */
        if (g_spec_sent_ok) spec_discard(fd);
    }
    g_spec_pending  = 0;
    g_spec_urb_live = 0; /* closing the fd kills any in-flight URB */
    __atomic_store_n(&g_cp_ready, 0u, __ATOMIC_RELEASE);
    if (fd < 0) return;
    u32 iface = IFACE_BULK10;
    sys_ioctl(fd, USBDEVFS_RELEASEINTERFACE, &iface);
    sys_close(fd);
}

static s64 bulk_xfer(int fd, u32 ep, void *buf, u32 len, u32 timeout_ms)
{
    struct usbdevfs_bulktransfer bt = { ep, len, timeout_ms, 0, buf };
    return sys_ioctl(fd, USBDEVFS_BULK, &bt);
}

#define ASYNC_URB_N   32u
#define ASYNC_URB_LEN 3072u /* >2048 B to absorb Sparrow2's 2 KiB+ZLP bulk IN packets, exact 3x1024 B SS MPS */
static struct usbdevfs_urb g_async_urbs[ASYNC_URB_N];
static u8                  g_async_buf[ASYNC_URB_N][ASYNC_URB_LEN];

static int bulk_read_exact(int fd, u8 *dst, u32 total, u32 timeout_ms)
{
    u32 got = 0u;

    /* Pipelined async URB bulk IN for full-field payloads (>= 32 KiB, 2 KiB-aligned):
     * Sparrow2 G3's usbd_bulk sends 2048 B + ZLP transfers; probing the first packet
     * detects 2048 B framing and queues 16 x 3 KiB async URBs (~28 MB/s vs ~16 MB/s sync!). */
    if (total >= 32768u && (total & 2047u) == 0u) {
        s64 n0 = bulk_xfer(fd, EP_IN, dst, 65536u, timeout_ms);
        if (n0 < 0) return -1;
        got = (u32)n0;
        if (got >= total) return 0;

        if (n0 == 2048) {
            u32 rem_pkts = (total - got) >> 11;
            u32 pkts_sub = 0u, queued = 0u;
            int ok = 1;
            for (u32 i = 0u; i < ASYNC_URB_N && pkts_sub < rem_pkts; i++) {
                mset(&g_async_urbs[i], 0, sizeof(g_async_urbs[i]));
                g_async_urbs[i].type          = USBDEVFS_URB_TYPE_BULK;
                g_async_urbs[i].endpoint      = EP_IN;
                g_async_urbs[i].buffer        = g_async_buf[i];
                g_async_urbs[i].buffer_length = (s32)ASYNC_URB_LEN;
                if (sys_ioctl(fd, USBDEVFS_SUBMITURB, &g_async_urbs[i]) < 0) {
                    ok = 0;
                    break;
                }
                pkts_sub++;
                queued++;
            }
            int stop_sub = !ok;
            while (queued > 0u) {
                struct usbdevfs_urb *reaped = NULL;
                s64 rr = sys_ioctl(fd, USBDEVFS_REAPURBNDELAY, &reaped);
                if (rr == -11) { /* EAGAIN: wait for next URB completion with timeout */
                    struct pollfd pfd = { fd, POLLOUT, 0 };
                    struct timespec ts = { (s64)(timeout_ms / 1000u), (s64)((timeout_ms % 1000u) * 1000000u) };
                    s64 pr = sc6(SYS_ppoll, (u64)&pfd, 1u, (u64)&ts, 0u, 8u, 0u);
                    if (pr == -4) continue; /* EINTR */
                    if (pr <= 0 || (pfd.revents & (POLLERR | POLLHUP))) { ok = 0; break; }
                    continue;
                }
                if (rr < 0 || !reaped) { ok = 0; break; }
                if (spec_urb_reaped(reaped)) continue;
                queued--;
                if (reaped->status < 0) { ok = 0; break; }
                u32 alen = (u32)reaped->actual_length;
                if (alen > total - got) alen = total - got;
                if (alen > 0u) {
                    const u8 *s = (const u8 *)reaped->buffer;
                    u8 *d = dst + got;
                    /* 64-bit word copy (dst+got & g_async_buf are 8-byte aligned for 2048 B packets) */
                    u32 k = 0u;
                    for (; k + 8u <= alen; k += 8u) *(u64 *)(d + k) = *(const u64 *)(s + k);
                    for (; k < alen; k++) d[k] = s[k];
                    got += alen;
                }
                if (alen != 2048u) stop_sub = 1;
                if (!stop_sub && pkts_sub < rem_pkts) {
                    reaped->status        = 0;
                    reaped->actual_length = 0;
                    reaped->buffer_length = (s32)ASYNC_URB_LEN;
                    if (sys_ioctl(fd, USBDEVFS_SUBMITURB, reaped) < 0) {
                        stop_sub = 1;
                    } else {
                        pkts_sub++;
                        queued++;
                    }
                }
            }
            if (queued > 0u) {
                for (u32 i = 0u; i < ASYNC_URB_N; i++) sys_ioctl(fd, USBDEVFS_DISCARDURB, &g_async_urbs[i]);
                while (queued > 0u) {
                    struct usbdevfs_urb *reaped = NULL;
                    if (sys_ioctl(fd, USBDEVFS_REAPURB, &reaped) < 0) break;
                    if (spec_urb_reaped(reaped)) continue;
                    queued--;
                }
            }
            if (!ok) return -1;
            if (got == total) return 0;
        }
    }

    while (got < total) {
        u32 rem = total - got;
        u32 chunk = rem > 65536u ? 65536u : rem;
        s64 n = bulk_xfer(fd, EP_IN, dst + got, chunk, timeout_ms);
        if (n < 0) return -1;
        if (n == 0) continue;
        got += (u32)n;
    }
    return 0;
}

static int s2_cmd(int fd, u32 cmd, u32 a0, u32 a1, u32 a2, u32 a3,
                  struct odji_rsp *rsp, void *payload, u32 max_len, u32 tmo)
{
    if (g_spec_pending && spec_consume(fd, tmo) != 0) return -1;
    struct odji_req req = { ODJI_MAGIC, cmd, a0, a1, a2, a3 };
    if (bulk_xfer(fd, EP_OUT, &req, sizeof(req), 2000) != (s64)sizeof(req)) return -1;
    if (bulk_read_exact(fd, (u8 *)rsp, sizeof(*rsp), tmo) != 0) return -1;
    if (rsp->magic != ODJI_MAGIC || rsp->cmd != cmd) return -1;
    if (rsp->len > 0) {
        if (!payload || rsp->len > max_len) return -1;
        if (bulk_read_exact(fd, (u8 *)payload, rsp->len, tmo) != 0) return -1;
    }
    return 0;
}

/* RX bandwidth code: 4u = 10 MHz, 5u = 20 MHz (the default where the hooks can). It is chosen
 * once, when Analog starts (pick_startup_bw), and never changed while streaming.
 * There is deliberately no "toggle through the other bw" helper any more: a bw
 * write is a live L1C switch, the 2026-12-14 site=5 trigger, and toggling never
 * fixed the DUAL 16 B/sample layout (AG/AN3 night report 2026-12-10 section 5).
 * A re-clock happens only through n3_tune_and_clock on a known channel. */
static u32 g_rf_bw = 4u;

/* Where the bandwidth comes from, checked in this order at each fresh Analog start:
 *  1. analog.cmd set-bw 4|5 (the goggles menu's Bandwidth row sends it when changed): for the next start;
 *  2. the bench flag file bw5_experimental: unguarded sessions only, as before (the launcher never attaches
 *     the guard while it exists);
 *  3. the renderer's analog.conf, where the menu keeps its Bandwidth choice: 20 MHz unless 10 was picked.
 * A menu request (1 or 3) also runs in a guarded (Settings > Analog) session. That is safe for the order of
 * operations between radio reset and live UI guard: the bandwidth is written once, at the radio setup of a
 * fresh start, before attach_guard_async brings the UI back; a 20 MHz failure later (bw5_ladder) goes through
 * run_rf_switch, which never resets Sparrow2 under a bound UI (guard_reset handoff), and g_rf_bw changes only
 * after that reset has run (radio_started_over). */
#define PATH_BW5_EXPERIMENTAL ODJI_DIR "/bw5_experimental"
#define PATH_BW5_ACTIVE       ODJI_DIR "/bw5_active"   /* for the renderer's Bandwidth row */
#define PATH_NO_IQ_MRC        ODJI_DIR "/no_iq_mrc"    /* opt-out: QUAD on the CP's FM detector, 10 MHz only (A/B) */
#define PATH_NO_GAIN_V2       ODJI_DIR "/no_gain_v2"   /* opt-out: gain by command and the old steps, as with older hooks */
#define PATH_GUARD_ACK        ODJI_DIR "/analog-ack"
#define PATH_MENU_CONF        "/data/dji/analog/analog.conf"   /* n3_analog_disp.c ANALOG_CONF_PATH */
#define MENU_CONF_VERSION     4                                /* n3_analog_disp.c ANALOG_CONF_VERSION */
static int path_exists(const char *p)
{
    s64 fd = sys_open(p, O_RDONLY, 0);
    if (fd < 0) return 0;
    sys_close((int)fd);
    return 1;
}

/* 4 if 10 MHz was picked in the menu, else 5, also without a conf. A conf older than MENU_CONF_VERSION has rf_bw=4
 * because that was the default, not because somebody picked it. */
static u32 menu_conf_rf_bw(void)
{
    static char buf[4096];
    s64 fd = sys_open(PATH_MENU_CONF, O_RDONLY, 0);
    if (fd < 0) return 5u;
    s64 n = sys_read((int)fd, buf, sizeof(buf) - 1);
    sys_close((int)fd);
    if (n <= 0) return 5u;
    buf[n] = 0;
    s32 conf_v = 0, rf_bw = 0;
    for (const char *line = buf; *line; ) {
        if (starts_with(line, "conf_v=")) conf_v = parse_dec(line + 7);
        else if (starts_with(line, "rf_bw=")) rf_bw = parse_dec(line + 6);
        while (*line && *line != '\n') line++;
        if (*line) line++;
    }
    return conf_v >= MENU_CONF_VERSION && rf_bw == 4 ? 4u : 5u;
}

/* PING status of the AP hook (ODJI_CAP_*, 0 from hooks without the 20 MHz ring and
 * rate check: those would put the capture ring on L1C's own buffers at bw=5). */
static u32 g_hook_caps;
static int g_bw5_refused;   /* 1 = stay at 10 MHz: 20 MHz did not start this session */
static u32 g_bw_next;       /* set-bw 4|5 for the next start; 0 = none, use the flag file or the menu's conf */
static int g_bw5_drop;      /* 1 = 20 MHz ends with the next radio reset that really runs (bw5_ladder, run_rf_switch) */
static u32 g_bw5_tries;     /* bw5_ladder retunes in a row */
static int g_bw5_say;       /* 1 = log the ring rate with the next good epoch at 20 MHz */
static int g_bw_pick_due;   /* 1 = the hook had not answered yet: pick_startup_bw() once it has */
static int g_radio_new = 1; /* 1 = no tune sent since the radio setup. 0: this daemon has tuned the radio, so its
                             * bandwidth stays, and at 20 MHz its number of RX chains too */
static int g_rf_hooked;     /* 0 = stock O4 digital, 1 = volatile analog RX hook active */
static const char *g_bw_note = "ok";   /* why 10 MHz runs although 20 MHz was picked (analog.status bw_note=) */

/* 20 MHz on more than one antenna: whenever the hooks can (ODJI_CAP_MRC4_30M, as I/Q) and the CPU has FP16 for the
 * detector of sdr/n3_iq_dc.h. The first tune then asks for all 4 chains whatever antenna is set, and QUAD, DUAL and one
 * antenna differ only in the request. Opt-out for comparisons, read at each fresh Analog start: one antenna for every
 * setting, on the older detector. */
#define PATH_NO_BW5_MULTI ODJI_DIR "/no_bw5_multi"
static u32 g_bw5_multi;     /* 1: this start may combine antennas at 20 MHz */
static int g_iq_dc_ok;      /* the CPU has FP16: sdr/n3_iq_dc.h can run */
/* Hooks with ODJI_CAP_MRC4_30M stream 20 MHz as I/Q only, so no_iq_mrc (which masks ODJI_CAP_IQ_MRC) keeps them at
 * 10 MHz. Older hooks still have their FM detector for 20 MHz. */
static int bw5_hook_ok(void)
{
    return (g_hook_caps & ODJI_CAP_BW5) &&
           (!(g_hook_caps & ODJI_CAP_MRC4_30M) || (g_hook_caps & ODJI_CAP_IQ_MRC));
}

/* Where the request for 20 MHz comes from: 0 none (10 MHz), 1 bench flag, 2 the goggles menu or its default. */
static int bw5_request(void)
{
    if (g_bw_next) return g_bw_next == 5u ? 2 : 0;
    if (path_exists(PATH_BW5_EXPERIMENTAL)) return 1;
    return menu_conf_rf_bw() == 5u ? 2 : 0;
}
static int bw5_allowed(int request)
{
    return request == 2 || (request == 1 && !path_exists(PATH_GUARD_ACK));
}

/* Called once per fresh Analog entry, before the first bandwidth write. When the radio setup failed the hook's
 * capabilities are not known yet: g_bw_pick_due asks for this call again once the hook answers. */
static void pick_startup_bw(void)
{
    g_bw_pick_due = !g_rf_hooked;
    if (!g_radio_new) return;   /* a radio this daemon has tuned and nobody has set up again: never a live switch */
    g_rf_bw = 4u;
    g_bw5_drop = 0;
    g_bw5_tries = 0u;
    g_bw_note = "ok";
    sys_unlink(PATH_BW5_ACTIVE);
    if (g_bw_pick_due) return;
    const int request = bw5_request();
    g_bw_next = 0u;             /* used up: the menu keeps its choice in the conf */
    const u32 multi = ODJI_CAP_MRC4_30M | ODJI_CAP_IQ_MRC;
    g_bw5_multi = g_iq_dc_ok && (g_hook_caps & multi) == multi && !path_exists(PATH_NO_BW5_MULTI) ? 1u : 0u;
    if (!request) return;
    if (bw5_allowed(request) && !g_bw5_refused && bw5_hook_ok()) {
        s64 fd = sys_open(PATH_BW5_ACTIVE, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) sys_close((int)fd);
        g_rf_bw = 5u;
        out_str(request == 2 ? "[sdr] RF bandwidth: 20 MHz (bw=5)\n"
                             : "[sdr] RF bandwidth: 20 MHz (bw=5, bench flag)\n");
        out_str(g_bw5_multi ? "[sdr] 20 MHz on up to four antennas\n"
                : (g_hook_caps & multi) != multi ? "[sdr] 20 MHz on one antenna (these radio hooks combine none there)\n"
                : !g_iq_dc_ok ? "[sdr] 20 MHz on one antenna (no half-precision vectors)\n"
                              : "[sdr] " PATH_NO_BW5_MULTI ": 20 MHz on one antenna\n");
    } else {
        g_bw_note = !bw5_hook_ok() ? "no_hook" : g_bw5_refused ? "refused" : "bench_guarded";
        out_str(!bw5_hook_ok()
                ? ((g_hook_caps & ODJI_CAP_BW5)
                   ? "[sdr] RF bandwidth: 10 MHz (no_iq_mrc: these radio hooks have 20 MHz as I/Q only)\n"
                   : "[sdr] RF bandwidth: 10 MHz (these radio hooks have no 20 MHz support)\n")
                : g_bw5_refused ? "[sdr] RF bandwidth: 10 MHz (20 MHz did not start)\n"
                                : "[sdr] RF bandwidth: 10 MHz (bench flag refused in guarded mode)\n");
    }
}

/* L1C 0xc001 message queue (AP 0x712070a0, L1C DTCM, readable at runtime like
 * `readmem 712070a0 8`; never the 0x710xxxxx ITCM): u16 produced at +2, consumed
 * at +4. AR section 20.3: in a bad state the consumer stops for good and only a
 * Sparrow2 reset recovers; in-place re-clocks never do (FV TRIED.md section 1).
 * Returns 1 = consumer frozen, 2 = L1C stopped (nothing produced either), 0 = consumer
 * moving, -1 = could not read. Case 2 is the start failure of issues 14-16 (produced=1064
 * consumed=1064 for seconds); it used to read as "moving" and got an in-place re-arm. */
static int l1c_c001_queue_frozen(int fd)
{
    struct odji_rsp rsp;
    u32 a[2] = {0}, b[2] = {0};
    if (fd < 0) return -1;
    if (s2_cmd(fd, CMD_R32, 0x712070a0u, 2u, 0, 0, &rsp, a, sizeof(a), 1000) != 0 || rsp.len != 8u) return -1;
    sleep_ms(20);
    if (s2_cmd(fd, CMD_R32, 0x712070a0u, 2u, 0, 0, &rsp, b, sizeof(b), 1000) != 0 || rsp.len != 8u) return -1;
    u32 prod_a = a[0] >> 16, cons_a = a[1] & 0xffffu;
    u32 prod_b = b[0] >> 16, cons_b = b[1] & 0xffffu;
    u32 backlog = (prod_b - cons_b) & 0xffffu;
    char qb[128], *qp = qb;
    qp = buf_str(qp, "[sdr] L1C 0xc001 queue: produced=");
    qp = buf_u64(qp, prod_b);
    qp = buf_str(qp, " consumed=");
    qp = buf_u64(qp, cons_b);
    qp = buf_str(qp, " backlog=");
    qp = buf_u64(qp, backlog);
    *qp++ = '\n';
    log_write(1, qb, (size_t)(qp - qb));
    if (backlog > 100u) return 1;
    if (cons_b == cons_a && prod_b != prod_a) return 1;
    if (prod_b == prod_a && cons_b == cons_a) {
        /* A running L1C produces about 40 messages in 20 ms. Look once more over a longer
         * span before calling it stopped, so that a short pause is not taken for a stop. */
        u32 c[2] = {0};
        sleep_ms(100);
        if (s2_cmd(fd, CMD_R32, 0x712070a0u, 2u, 0, 0, &rsp, c, sizeof(c), 1000) != 0 || rsp.len != 8u) return -1;
        if ((c[0] >> 16) == prod_a && (c[1] & 0xffffu) == cons_a) {
            out_str("[sdr] L1C has stopped: 0xc001 counters unchanged for 120 ms\n");
            return 2;
        }
    }
    return 0;
}

/* Start trace (GitHub issues 14-16: L1C stopped about 0.5 s after the radio booted, while
 * the first tune after a setup ran). One line per step of that tune, on the radio's own
 * clock: the PING tick is the millisecond count of DJI's SDRUART log, where a stopped L1C
 * shows as an ssfn that no longer moves, and where DJI's own commands show as phy_arg_*.
 * Each line also has the L1C 0xc001 counters (about 2 per ms while L1C runs), the current
 * channel word, the two scan slots, the bandwidth word and the L1C2 slot hold.
 * Reads only, of words the hook already reads at runtime: L1C DTCM 0x712xxxxx and L1C2
 * 0x73029db0, never the 0x710xxxxx ITCM. Each line costs about 6 commands (a few ms). */
static int g_start_trace;
static void start_trace(int fd, const char *step)
{
    if (!g_start_trace || fd < 0) return;
    struct odji_rsp rsp;
    u32 ping[8] = {0}, q[2] = {0}, scan[4] = {0}, cur = 0u, hold = 0u;
    char lb[256], *p = lb;
    p = buf_str(p, "[sdr] start ");
    p = buf_str(p, step);
    if (s2_cmd(fd, CMD_PING, 0, 0, 0, 0, &rsp, ping, sizeof(ping), 500) != 0 || rsp.len < 4u ||
        s2_cmd(fd, CMD_R32, 0x712070a0u, 2u, 0, 0, &rsp, q, sizeof(q), 500) != 0 ||
        s2_cmd(fd, CMD_R32, 0x7125331cu, 4u, 0, 0, &rsp, scan, sizeof(scan), 500) != 0 ||
        s2_cmd(fd, CMD_R32, 0x71238dacu, 1u, 0, 0, &rsp, &cur, 4u, 500) != 0 ||
        s2_cmd(fd, CMD_R32, 0x73029db0u, 1u, 0, 0, &rsp, &hold, 4u, 500) != 0) {
        p = buf_str(p, ": the radio did not answer\n");
        log_write(1, lb, (size_t)(p - lb));
        return;
    }
    p = buf_str(p, ": radio_ms=");  p = buf_u64(p, ping[0]);
    p = buf_str(p, " c001=");       p = buf_u64(p, q[0] >> 16);
    p = buf_str(p, "/");            p = buf_u64(p, q[1] & 0xffffu);
    p = buf_str(p, " cur=0x");      p = buf_hex32(p, cur);
    p = buf_str(p, " slots=0x");    p = buf_hex32(p, scan[2]);
    p = buf_str(p, "/0x");          p = buf_hex32(p, scan[3]);
    p = buf_str(p, " bw=0x");       p = buf_hex32(p, scan[0]);
    p = buf_str(p, " hold=0x");     p = buf_hex32(p, hold);
    *p++ = '\n';
    log_write(1, lb, (size_t)(p - lb));
}

/* "tune 0x0a3d -> 0x0a3d in 40 ms": the channel asked for, where L1C was when the hook
 * answered, and how long it took (0 = no switch seen). */
static void trace_tune(int fd, u32 want, int trc, const u32 *tres)
{
    if (!g_start_trace) return;
    char sb[64], *p = sb;
    p = buf_str(p, "tune 0x"); p = buf_hex16(p, want);
    if (trc != 0) {
        p = buf_str(p, " failed (USB)");
    } else {
        p = buf_str(p, " -> 0x"); p = buf_hex16(p, tres[0] & 0xffffu);
        p = buf_str(p, " in ");   p = buf_u64(p, tres[1]);
        p = buf_str(p, " ms");
    }
    start_trace(fd, sb);
}

/* ---- When the first tune after a radio setup opens the slot hold (GitHub issues 14-16) ----
 * DJI's own radio configuration runs about every 640 ms after each radio boot: phy_arg_2,
 * then phy_arg_1 about 195 ms later (DJI's SDRUART log). In issue 15 every stop of L1C came
 * 18-81 ms after a phy_arg_1 that fell while our first tune had the slot hold released, and
 * the stop moved with our timing, not the radio's (AR section 35.2). v0.4.1 opened the hold at
 * a time set only by Android, for two hops (0.5-1.0 s, often longer than the period), and
 * the setups after the first ran with no dwell, so they met the same phy_arg_1 every time.
 * Times of phy_arg_1 on the radio clock (the PING tick, the milliseconds of SDRUART) in the
 * passing log of issue 15; the first one was the same in every log of that report: */
static const u32 k_phy_arg1_ms[] = { 2032u, 2672u, 3312u, 3966u, 4593u };
#define PHY_ARG1_PERIOD_MS 640u   /* 627-658 ms seen; used for at most one period past the table */
#define PHY_ARG1_KNOWN_MS  5300u  /* later than this the schedule is not known well enough: no wait */
#define FIRST_TUNE_LO_MS   40u    /* open the hold 40-70 ms after a phy_arg_1: one hop (<= 480 ms */
#define FIRST_TUNE_HI_MS   70u    /* to the next slot change + 35 ms settle, ~15 commands with the */
#define FIRST_TUNE_AT_MS   45u    /* start trace) and the re-hold end >= 15 ms before the next one */

/* The i-th phy_arg_1 after a radio boot on the radio clock; 0 when not known well enough. */
static u32 phy_arg1_ms(u32 i)
{
    const u32 n = (u32)(sizeof(k_phy_arg1_ms) / sizeof(k_phy_arg1_ms[0]));
    if (i > n + 8u) return 0u;
    const u32 t = i < n ? k_phy_arg1_ms[i] : k_phy_arg1_ms[n - 1u] + (i - n + 1u) * PHY_ARG1_PERIOD_MS;
    return t <= PHY_ARG1_KNOWN_MS ? t : 0u;
}

/* How long to wait at radio time radio_ms before the first tune opens the hold (0 = now).
 * skip lets that many safe windows pass first. Each one moves L1C2's own 480 ms slot schedule
 * by 160 ms against the window (640 mod 480), so the three setups of a start meet that
 * schedule at three different points instead of at the same one. A radio that has been up
 * longer than the schedule is known (no setup ran, or a late start) is not waited for. */
static u32 first_tune_wait_ms(u32 radio_ms, u32 skip)
{
    u32 i = 0u, a;
    for (;; i++) {
        a = phy_arg1_ms(i);
        if (a == 0u) return 0u;
        if (radio_ms <= a + FIRST_TUNE_HI_MS) break;
    }
    while (skip && phy_arg1_ms(i + skip) == 0u) skip--;   /* only windows of the known schedule */
    if (skip == 0u && radio_ms >= a + FIRST_TUNE_LO_MS) return 0u;
    return phy_arg1_ms(i + skip) + FIRST_TUNE_AT_MS - radio_ms;
}

/* 0: an ordinary retune. n > 0: the first tune after radio setup n of this start (the caller
 * sets it around that one n3_tune_and_clock call). */
static u32 g_first_tune;
/* 1: this n3_tune_and_clock call sends ODJI_TUNE_PA_PREARM with its tunes (the caller sets it with g_first_tune,
 * from pa_prearm_on()). */
static u32 g_tune_prearm;
/* The antenna setting (cur_ant in c_main), for the 4R request below. */
static u32 g_ant_set;
/* 1: the last n3_tune_and_clock asked the hook for L1C's 4 RX chains (ODJI_TUNE_QUAD4R). */
static u32 g_tune_quad4r;
static u32 quad4r_wanted(void);
static int bw5_multi_on(void);
static int ant_iq_ok(void);
static int radio_runs_4r(int fd);
/* QUAD path modes (sdr/n3_path_align.h): the radio stores each chain's delay as path mode 2 or 3 in byte 2 of
 * PA_TABLE(ant) word 0 (0 RX0, 1 RX1, 2 ANT2, 3 ANT3). Before a QUAD4R tune (and once after it when the table held
 * no modes yet, issue 62), quad_path_align() moves any mode-3 chains to mode 2 via CMD_R32/CMD_W32 using the same
 * tap-shift and guardrails as sdr/n3_path_align.h (0 hook bytes), and quad_path_align_restore() restores the
 * originals on revert. quad_path_mode_check() stays as the safety net: if a chain's taps cannot be moved safely,
 * QUAD falls back to DUAL (at 20 MHz to one antenna). Both flags cleared by n3_tune_and_clock and set-antenna quad.
 * At 20 MHz only the chains that L1C runs are judged and moved (pa_chains): all four with 4R, else ANT2 and ANT3.
 * The table holds modes for RX0 and RX1 with two chains too (24 of 24 radio boots), but they do not shape the ring
 * then: all 23 logged boots had mixed modes over the four, while DUAL met the 16-byte ring in 18 of 30 starts. */
static u32 pa_chains(void) { return (g_rf_bw == 5u && !g_tune_quad4r) ? 0x0cu : 0x0fu; }
static int g_quad_pa_fallback = 0;
static int g_quad_pa_checked = 0;
static u32 g_quad_pa_moved_mask = 0u;
static u32 g_quad_pa_old[4][PA_WORDS];
static u32 g_quad_pa_now[4][PA_WORDS];
/* quad_path_align(): 1 = chains moved 3 -> 2, 0 = nothing to do (aligned, refused, or a failed read/write), and
 * PA_ALIGN_UNSET = fewer than two chains hold a path mode yet (issue 62: 4,4,4,4 before the first 10 MHz tune). */
#define PA_ALIGN_UNSET (-1)
static int quad_path_align(int fd);
/* 1 when at least two chains hold a path mode (2 or 3). A radio that has not been tuned at 10 MHz since its boot can
 * read 4,4,4,4: the first tune measures the chains and fills the table (issue 62). */
static int quad_path_modes_populated(const u32 tab_w0[4])
{
    u32 n = 0u;
    for (u32 i = 0u; i < 4u; i++) {
        const u32 m = (tab_w0[i] >> 16) & 0xffu;
        if (m == 2u || m == 3u) n++;
    }
    return n >= 2u;
}
/* 1 when every chain with a valid mode (2 or 3) has the same one; fewer than two valid modes are not judged. */
static int quad_path_modes_aligned(const u32 tab_w0[4])
{
    u32 seen = 0u;
    for (u32 i = 0u; i < 4u; i++) {
        const u32 m = (tab_w0[i] >> 16) & 0xffu;
        if (m != 2u && m != 3u) continue;           /* not calibrated, or unknown: not judged */
        if (seen && seen != m) return 0;
        seen = m;
    }
    return 1;
}
/* Plan a mode-3 -> mode-2 shift for one chain (same guardrails as sdr/n3_path_align.h pa_plan). */
static u32 quad_pa_plan_one(const u32 old_w[PA_WORDS], u32 res_valid, u32 now_w[PA_WORDS])
{
    if ((old_w[0] & 0xffffu) != 0u || ((old_w[0] >> 16) & 0xffu) != 3u) return PA_BAD_ENTRY;
    s32 tap[4], sum = 0;
    for (u32 i = 0u; i < 4u; i++) {
        tap[i] = (s16)(old_w[1u + (i >> 1)] >> ((i & 1u) * 16u));
        sum += tap[i];
        if ((s32)old_w[PA_TABLE_WORDS + 1u + i] != tap[i]) return PA_BAD_COPY;
    }
    if ((old_w[PA_TABLE_WORDS] & 0xffu) != 3u || res_valid == 0u) return PA_BAD_COPY;
    const s32 last = tap[2] + tap[3], d = tap[3] < 0 ? -tap[3] : tap[3];
    if (sum < 128 || d * 32 > sum || last > PA_TAP_MAX || last < -PA_TAP_MAX) return PA_BAD_TAPS;
    now_w[0] = (old_w[0] & 0xff00ffffu) | 0x00020000u;
    now_w[1] = pa_pack(0, tap[0]);
    now_w[2] = pa_pack(tap[1], last);
    now_w[PA_TABLE_WORDS] = (old_w[PA_TABLE_WORDS] & 0xffffff00u) | 2u;
    now_w[PA_TABLE_WORDS + 1u] = 0u;
    now_w[PA_TABLE_WORDS + 2u] = (u32)tap[0];
    now_w[PA_TABLE_WORDS + 3u] = (u32)tap[1];
    now_w[PA_TABLE_WORDS + 4u] = (u32)last;
    return PA_MOVED;
}

/* Wait on the radio's own clock until the hold may open (above). Each wait is checked again
 * against a fresh PING, so a late wake-up on Android moves on to the next window. skip: the
 * windows to let pass first ((g_first_tune - 1) % 3 for the tune itself, 0 for a follow-up hop). */
static void first_tune_gate(int fd, u32 skip)
{
    struct odji_rsp rsp;
    for (u32 k = 0u; k < 3u; k++) {
        u32 ping[8] = {0};
        if (s2_cmd(fd, CMD_PING, 0, 0, 0, 0, &rsp, ping, sizeof(ping), 500) != 0 || rsp.len < 4u) return;
        const u32 w = first_tune_wait_ms(ping[0], skip);
        char lb[128], *p = lb;
        p = buf_str(p, "[sdr] first tune after setup ");
        p = buf_u64(p, g_first_tune);
        p = buf_str(p, ": radio_ms=");
        p = buf_u64(p, ping[0]);
        p = buf_str(p, w ? ", waiting " : ", hold opens now\n");
        if (w) { p = buf_u64(p, w); p = buf_str(p, " ms for DJI's radio schedule\n"); }
        log_write(1, lb, (size_t)(p - lb));
        if (w == 0u) return;
        sleep_ms(w);
        skip = 0u;               /* the chosen window is now the next one */
    }
}

/* Release/re-apply the N3 (01.00.0900) L1C2 slot hold (0x73029db0: b 0x73029e34 <-> beq 0x73029e34).
 * Only writes if the word matches one of the two known values. */
static void n3_set_slot_hold(int fd, int hold)
{
    struct odji_rsp rsp;
    u32 cur = 0u, rb = 0u;
    if (fd < 0) return;
    if (s2_cmd(fd, CMD_R32, 0x73029db0u, 1u, 0, 0, &rsp, &cur, 4u, 500) != 0) return;
    if (cur != 0x7320e040u && cur != 0x7320d040u) return;
    u32 want = hold ? 0x7320e040u : 0x7320d040u;
    if (cur != want) {
        s2_cmd(fd, CMD_W32, 0x73029db0u, want, 0, 0, &rsp, &rb, 4u, 1000);
    }
}

/* Tune to nf and re-clock the L1C RXDFE at g_rf_bw, then re-apply the slot hold.
 * While the hold is released L1C2 switches slots on its own 480 ms schedule, and a
 * hold written mid-switch freezes the L1C 0xc001 message consumer for good (backlog
 * assert 0x232/0x2123 -> stream site=5 -> Sparrow2 reset, 2026-12-14). So the hold
 * is re-applied only straight after a tune that saw a real channel switch: the AP
 * hook's CMD_TUNE_5G returns 35 ms after CUR_NF reaches the target (lock ms > 0),
 * the same point the hook itself re-holds at. Tuning to the channel already in use
 * returns at once (ms = 0) without a switch, hence the hop through a neighbour.
 * The bw write goes in while released: L1C applies a new bw only on a slot switch,
 * and the hop provides two (the first tune after a setup needs only one, see the loop).
 * No toggle through the other bw first: L1C can latch it. */
/* Returns 0 only when a hop to nf was confirmed (CUR_NF == nf and lock ms > 0) and
 * the hold was re-applied. Otherwise the hold stays released (L1C2 keeps switching
 * slots on its own schedule, which is safe) and a non-zero value is returned so the
 * caller escalates: a hold written blind, at an unknown slot phase, is exactly the
 * write that froze the 0xc001 consumer (AR section 20.3, audit P0-4).
 *   -1  USB transport failure
 *   -2  no confirmed switch after three hops
 *   -3  no confirmed switch, and L1C has stopped (its 0xc001 producer stands still):
 *       hopping on cannot help, and only a Sparrow2 reset brings it back (issues 14-16)
 * QUAD path modes (issue 62): aligned before the tune, since L1C reads PA_TABLE at the switch.
 * A radio not yet tuned at 10 MHz since its boot can hold no modes (4,4,4,4); the tune measures
 * them (e.g. 3,3,2,3), so they are aligned once more after it, and if a chain moved, one more
 * retune lets L1C take the new modes. That retune keeps every rule above: each hop re-holds only
 * after its own confirmed switch. After a setup it is two single hops (nf -> aux, aux -> nf), each
 * in its own first_tune_gate window, so the hold is never open across a phy_arg_1; otherwise it
 * is an ordinary retune (aux, nf). At most one such retune a call. */
static int n3_tune_and_clock(int fd, u32 nf)
{
    struct odji_rsp rsp;
    u32 tres[2] = {0};
    u32 rb = 0u;
    u32 aux = (nf + 1u <= 0x0adfu) ? nf + 1u : nf - 1u;
    int trc = -1;
    const int first = g_first_tune != 0u;
    /* A new tune: QUAD again (4R asked for below), and its path modes checked again before the next QUAD stream. */
    g_quad_pa_fallback = 0;
    g_quad_pa_checked = 0;
    /* 20 MHz on a radio that an earlier daemon left with 4 chains: they stay (quad4r_wanted). */
    if (g_rf_bw == 5u && g_radio_new && radio_runs_4r(fd)) { g_tune_quad4r = 1u; g_radio_new = 0; }
    /* pa_prearm: 0 unless DUAL at 10 MHz. QUAD4R on every tune from the first QUAD tune on (quad4r_wanted): L1C maps its
     * chains at the switch, and the hook writes the request word before it (and keeps its ring above L1C's). */
    const u32 ta1 = (g_tune_prearm ? ODJI_TUNE_PA_PREARM : 0u) | (quad4r_wanted() ? ODJI_TUNE_QUAD4R : 0u);
    g_tune_quad4r = (ta1 & ODJI_TUNE_QUAD4R) ? 1u : 0u;
    g_radio_new = 0;
    g_bw5_say = g_rf_bw == 5u;
    /* At 20 MHz also for a radio that stays on two chains: DUAL and QUAD combine them. */
    int pa_recheck = ((ta1 & ODJI_TUNE_QUAD4R) || bw5_multi_on()) && quad_path_align(fd) == PA_ALIGN_UNSET;
    if (ta1 & ODJI_TUNE_PA_PREARM) out_str("[sdr] exp_pa_prearm: path alignment armed with the first tune (DUAL, 10 MHz)\n");
    /* to: this pass's channel, via: the neighbour hop. Pass 0 is the tune; any later pass is the one retune above. */
    u32 to = nf, passes_left = 0u;
    for (u32 pass = 0u; ; pass++) {
        const u32 via = (to == nf) ? aux : nf;
        int switched = 0;
        int halted = 0;
        if (first) first_tune_gate(fd, pass ? 0u : (g_first_tune - 1u) % 3u);
        start_trace(fd, "before tune");
        n3_set_slot_hold(fd, 0);
        start_trace(fd, "hold released");
        s2_cmd(fd, CMD_SET_BW, g_rf_bw, 0, 0, 0, &rsp, &rb, 4u, 3000);
        start_trace(fd, "bandwidth sent");
        for (u32 k = 0u; k < 3u; k++) {
            /* The first tune after a setup hops straight to nf when L1C is on another channel: that
             * tune is itself a real slot switch (lock ms > 0, the re-hold condition below), and the
             * one switch applies the new bandwidth, which both slots carry at 10 MHz (at 20 MHz the
             * hook parks slot 0 on a neighbour, so the switch can only land on slot 1). One hop
             * keeps the hold open for at most one 480 ms slot change + 35 ms instead of two, which
             * fits between two of DJI's phy_arg_1 (first_tune_gate). Only when L1C is already on
             * this pass's channel (to), or its channel can't be read, does it go through the neighbour
             * (via) as before (a tune to the channel in use returns at once, ms = 0). Ordinary
             * retunes are unchanged. */
            u32 curw = 0u;
            const int hop_via = !first ||
                s2_cmd(fd, CMD_R32, 0x71238dacu, 1u, 0, 0, &rsp, &curw, 4u, 500) != 0 || rsp.len < 4u ||
                ((curw >> 16) & 0xffffu) == to;
            if (hop_via) {
                tres[0] = 0u; tres[1] = 0u;
                int arc = s2_cmd(fd, CMD_TUNE_5G, via, ta1, 0, 0, &rsp, tres, sizeof(tres), 3000);
                trace_tune(fd, via, arc, tres);
            }
            tres[0] = 0u; tres[1] = 0u;
            trc = s2_cmd(fd, CMD_TUNE_5G, to, ta1, 0, 0, &rsp, tres, sizeof(tres), 3000);
            if (trc == 0 && rsp.status == 0u && (tres[0] & 0xffffu) == to && tres[1] > 0u) {
                switched = 1;
                break;
            }
            trace_tune(fd, to, trc, tres);
            if (trc != 0) break; /* USB gone: the caller's recovery takes over */
            if (l1c_c001_queue_frozen(fd) == 2) { halted = 1; break; }
        }
        if (!switched) {
            out_str("[sdr] tune: no confirmed channel switch; slot hold left released\n");
            if (halted) {
                out_str("[sdr] tune: L1C has stopped (0xc001 counters stand still) -> needs a Sparrow2 reset\n");
                return -3;
            }
            return trc != 0 ? -1 : -2;
        }
        n3_set_slot_hold(fd, 1);
        trace_tune(fd, to, trc, tres);
        start_trace(fd, "held");
        if (passes_left) { passes_left--; to = nf; continue; }
        if (!pa_recheck) return 0;
        pa_recheck = 0;                          /* at most one post-tune alignment a call */
        if (quad_path_align(fd) != 1) return 0;
        out_str(first ? "[quad] path modes moved after the tune: one more hop pair (nf -> aux -> nf)\n"
                      : "[quad] path modes moved after the tune: one more retune\n");
        to = first ? aux : nf;
        passes_left = first ? 1u : 0u;
    }
}

/* ---- Read E3T CPU/SoC temperature in Celsius ---- */
static s32 read_soc_temp_c(void)
{
    char tmp[32];
    if (read_sys_str("/sys/class/thermal/thermal_zone0/temp", tmp, sizeof(tmp)) == 0) {
        s32 v = parse_dec(tmp);
        if (v > 1000) v /= 1000;
        if (v >= 0 && v <= 125) return v;
    }
    return 42;
}

/* ---- Atomic file writer ---- */
static int write_file_atomic(const char *tmp_path, const char *final_path, const void *buf, size_t len)
{
    s64 fd = sys_open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return -1;
    size_t off = 0;
    const u8 *p = (const u8 *)buf;
    while (off < len) {
        s64 n = sys_write((int)fd, p + off, len - off);
        if (n <= 0) { sys_close((int)fd); return -1; }
        off += (size_t)n;
    }
    sys_close((int)fd);
    sys_rename(tmp_path, final_path);
    return 0;
}

/* ---- Fixed-point 256-point Radix-2 FFT + FM Discriminator ---- */
/* Q15 sin table for angles 0..64 (0..pi/2), generated with round(32767*sin(k*pi/128)) */
static const s16 SIN_Q15[65] = {
        0,   804,  1608,  2410,  3212,  4011,  4808,  5602,
     6393,  7179,  7962,  8739,  9512, 10278, 11039, 11793,
    12539, 13279, 14010, 14732, 15446, 16151, 16846, 17530,
    18204, 18868, 19519, 20159, 20787, 21403, 22005, 22594,
    23170, 23731, 24279, 24811, 25329, 25832, 26319, 26790,
    27245, 27683, 28105, 28510, 28898, 29268, 29621, 29956,
    30273, 30571, 30852, 31113, 31356, 31580, 31785, 31971,
    32137, 32285, 32412, 32521, 32609, 32678, 32728, 32757,
    32767
};

static s16 lut_sin(u32 idx256)
{
    idx256 &= 255u;
    if (idx256 <= 64u)  return SIN_Q15[idx256];
    if (idx256 <= 128u) return SIN_Q15[128u - idx256];
    if (idx256 <= 192u) return (s16)(-SIN_Q15[idx256 - 128u]);
    return (s16)(-SIN_Q15[256u - idx256]);
}
static s16 lut_cos(u32 idx256) { return lut_sin(idx256 + 64u); }

static void fft256(s32 *re, s32 *im)
{
    /* Bit-reversal permutation */
    for (u32 i = 1u, j = 0u; i < 256u; i++) {
        u32 bit = 128u;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) {
            s32 tr = re[i]; re[i] = re[j]; re[j] = tr;
            s32 ti = im[i]; im[i] = im[j]; im[j] = ti;
        }
    }
    /* Radix-2 DIT stages */
    for (u32 len = 2u; len <= 256u; len <<= 1) {
        u32 half = len >> 1;
        u32 step = 256u / len;
        for (u32 i = 0u; i < 256u; i += len) {
            u32 ang = 0u;
            for (u32 j = 0u; j < half; j++) {
                s32 wr = lut_cos(ang);
                s32 wi = -lut_sin(ang);
                u32 u = i + j, v = u + half;
                s32 tr = (s32)(((s64)re[v] * wr - (s64)im[v] * wi) >> 15);
                s32 ti = (s32)(((s64)re[v] * wi + (s64)im[v] * wr) >> 15);
                re[v] = (re[u] - tr) >> 1;
                im[v] = (im[u] - ti) >> 1;
                re[u] = (re[u] + tr) >> 1;
                im[u] = (im[u] + ti) >> 1;
                ang += step;
            }
        }
    }
}

/* Fast integer FM phase discriminator: returns instantaneous freq in [-127, +127] */
static inline s32 fast_fm_discrim(s32 i0, s32 q0, s32 i1, s32 q1)
{
    /* z1 * conj(z0) = (i1*i0 + q1*q0) + j*(q1*i0 - i1*q0) */
    s32 dot   = i1 * i0 + q1 * q0;
    s32 cross = q1 * i0 - i1 * q0;
    s32 ad = dot < 0 ? -dot : dot;
    s32 ac = cross < 0 ? -cross : cross;
    s32 denom = ad + ac + 1;
    /* Octant-approximate atan2 scaled to [-127, +127] */
    s32 r;
    if (dot >= 0) {
        r = (cross * 64) / denom;
    } else {
        s32 sgn = (cross >= 0) ? 1 : -1;
        r = sgn * (127 - (ad * 64) / denom);
    }
    return r;
}

/* ---- Global daemon & DSP state (static BSS) ---- */
#define ANALOG_IQ_BYTES  0x00140000u  /* 1,310,720 B (uncontested G3 SHARERAM max) */
static u8  g_iq_buf[ANALOG_IQ_BYTES]; /* I/Q or int8 FM baseband receive buffer */
/* the composite decoder (sdr/cvbs), static storage: the daemon has no allocator */
static u8  g_cvbs_mem[CVBS_STATE_BYTES] __attribute__((aligned(64)));
#define g_cv ((cvbs_t *)g_cvbs_mem)
static int g_cv_inited;
static u32 g_cv_fs;
static int g_sat_pct = 100;           /* analog.cmd set-sat: colour saturation, % of the standard level */
static int g_auto_level = 0;          /* analog.cmd set-auto-level 0|1: OpenGoggles 32-bin p2/p98 stretch */
/* Picture tuning (cvbs.h, Phase 1A). The streak filter and the mono comb are on by default (live A/B bench,
 * ANALOG_RESEARCH.md section 36: 60 fps, rtdrop=0, dec_us <= 8.5 ms with every option on, about 2 ms under the
 * 10.5 ms RT ceiling); the four levels stay neutral. Clamped here to the ranges cvbs.h documents (it clamps again). */
static int g_despike    = 1;          /* analog.cmd set-despike 0|1: remove one-line FM streaks */
static int g_mono_comb  = 1;          /* analog.cmd set-mono-comb 0|1: adaptive luma line comb when colour is off */
static int g_contrast   = 0;          /* analog.cmd set-contrast -20..20 (percent about mid grey) */
static int g_brightness = 0;          /* analog.cmd set-brightness -20..20 (video-range codes) */
static int g_gamma      = 0;          /* analog.cmd set-gamma -20..20 (HYBRID native rows) */
static int g_sharpness  = 0;          /* analog.cmd set-sharpness 0..3: 0 = [1 4 1] / 6 soften, 1..3 = peaking */
/* Weak-signal filters (overnight Goal 4; ANALOG_RESEARCH.md section 37.4): weak_adapt is on by default (opt-out
 * via no_weak_adapt or set-weak-adapt 0); chroma_smooth starts off here (opt-in via exp_chroma_smooth), and the
 * renderer sends set-chroma-smooth 1 at its start: on by default in the goggles menu since 2026-12-27.
 * weak_adapt: ADAPTIVE motion test, grain filter and comb match follow the measured picture noise.
 * chroma_smooth: vertical chroma average and noise-power coring on weak colour (HYBRID).
 * The decoder library's own default stays off (cvbs_cfg_t), and with both off its output is byte-identical
 * (test_cvbs_quality.c). */
#define PATH_NO_WEAK_ADAPT     ODJI_DIR "/no_weak_adapt"
#define PATH_EXP_CHROMA_SMOOTH ODJI_DIR "/exp_chroma_smooth"
static int g_weak_adapt    = 1;       /* analog.cmd set-weak-adapt 0|1 */
static int g_chroma_smooth = 0;       /* analog.cmd set-chroma-smooth 0|1 */
/* Colour strength over brightness at 10 MHz (cvbs.h sideband), bench command set-sideband: 0 = off, 1 = corrected in
 * every antenna mode, 2 = only QUAD, to the colours of DUAL / AUTO.
 * At 20 MHz the filter cuts nothing and the colours come out 0.6 to 0.7 times as strong (ANALOG_RESEARCH.md section 50):
 * 0 gives them the strength they have at 10 MHz, 1 and 2 leave them as received. */
static int g_sideband  = 0;
/* analog.cmd set-fix-off <bits>: run a step as before 2026-12-23, to compare at the same spot. 1 / 2 / 4 / 8 =
 * CVBS_OLD_* (cvbs.h), 16 = gain rules (n3_agc_step.h). 0 = everything new. Not kept over a restart.
 * Changing bit 16 in auto gain restarts the gain at FIX_OFF_GAIN_START: the old rules accept every level the new
 * ones rest at, so without it nothing would change. Wait for the gain to settle (gi= in [perf], up to ~20 s).
 * Compare with auto level off (its changes have no bit). Bit 1 is for the picture only: the faster edge search stays,
 * so di_us with bit 1 is not that of the earlier daemon. */
#define FIX_OFF_GAIN 16u
#define FIX_OFF_GAIN_START 2
static u32 g_fix_off = 0u;
static u32 g_fm_on_a55 = 0u;          /* 1 = the stream is I/Q, FM is made on the A55 (n3_iq_demod.h) */
/* NTSC: the rows of the last strip go to the renderer while the strip is drawn (cfg.rows_done), so it scales them
 * meanwhile instead of after the commit. Same bytes. Off: the file no_tail_overlap, or set-tail-overlap 0. */
#define PATH_NO_TAIL_OVERLAP   ODJI_DIR "/no_tail_overlap"
static volatile u32 g_tail_overlap = 1u;
/* Bench opt-ins, read once at start (no analog.cmd command: they change thread placement or the strip grid).
 * exp_strips8: 8 decoder strips per field instead of 4 (CVBS_STRIPS). Not byte-identical to 4 strips (the H grid is
 * refitted per strip, sdr/cvbs/test_cvbs.c test_strips). NTSC has 8 without it.
 * exp_dec_cores12: decode thread + parfor helpers on Cores 1-2 (N3_DEC_CPUS_CORES12) instead of 0-2; parfor then
 * splits in two, never three (§11.5, §40.1).
 * no_rows_ahead: the renderer's (n3_analog_disp.c), whole pictures for comparisons. Without it eight strips on NTSC, for a push
 * after the first 30 lines (n3_scan.h).
 * exp_old_rt: the decode thread's limits of before for comparison (65 % / 200 ms, no limit on its shared rows). */
#define PATH_EXP_STRIPS8       ODJI_DIR "/exp_strips8"
#define PATH_EXP_DEC_CORES12   ODJI_DIR "/exp_dec_cores12"
#define PATH_EXP_OLD_RT        ODJI_DIR "/exp_old_rt"
#define PATH_NO_ROWS_AHEAD     ODJI_DIR "/no_rows_ahead"
/* no_iq_dc (opt-out): 10 MHz QUAD on the FM detector of v0.6.3 (n3_iq_demod.h) instead of the one with DC tracking
 * (n3_iq_dc.h), which needs half-precision vectors. At 20 MHz this file changes nothing: the new detector runs there
 * always, except with no_bw5_multi (IQ_DC_ACTIVE). */
#define PATH_NO_IQ_DC          ODJI_DIR "/no_iq_dc"
static int g_strips8       = 0;
static int g_rows_ahead    = 0;       /* the renderer draws the rows just ahead of the LCD's scan (the normal way) */
static int g_di_par        = 0;       /* the decode threads share the deinterlacer's rows (demod_ensure_config) */
static int g_old_rt        = 0;
static int g_iq_dc         = 0;       /* the CPU has FP16 and no_iq_dc is not there */
static int g_iq_lift       = 0;       /* exp_iq_lift is there */
/* no_ant_iq (opt-out, for comparisons): DUAL, AUTO and single antennas as before the round of 2026-12-24, on the CP's
 * FM detector at 10 MHz and with the old choice of chains at 20 MHz. See ant_iq_ok(). */
#define PATH_NO_ANT_IQ         ODJI_DIR "/no_ant_iq"
static int g_no_ant_iq     = 0;
static u32 g_dec_cpus      = N3_DEC_CPUS_DEFAULT;   /* CPU mask of the decode thread and the parfor helpers */
/* L2 epoch pipelining on the sync N3 path: on by default (section 36, m7lag_us 1250-2000 -> 250-1000). Off for
 * this session: set-pipe-epoch 0; off for good: the file no_pipe_epoch. A failed read turns it off until the
 * link reopens (pipe_epoch_fallback). */
#define PATH_NO_PIPE_EPOCH ODJI_DIR "/no_pipe_epoch"
static int g_pipe_epoch = 1;          /* analog.cmd set-pipe-epoch 0|1 */
static u64 g_di_us_acc  = 0ULL;       /* decode worker and its slices: cvbs_render_native_rows time since the last [perf] */

static int clamp_int(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }
/* Legacy renderers use ARGB. The YUV-capable renderer advertises support. */
static int g_renderer_yuv;
static int g_cvbs_preset = CVBS_PRESET_HYBRID; /* matches the renderer default (audit P1-2) */
static int g_fp16_on = 1;             /* analog.cmd set-fp16 0|1: half-precision decode where the CPU has it (A/B) */
static int g_ntsc_vflip = 1;          /* analog.cmd set-ntsc-vflip: 1 = +1 (SMPTE 170M), 0 = -1 */
static int g_aspect_16_9  = 0;        /* 0 = 4:3 native FPV (480x360), 1 = 16:9 widescreen (640x360) */
static volatile int g_show_banner = 0; /* 0 = hide top debug bar (default), 1 = show top 16 px OSD bar */
static volatile int g_hud_side    = 1; /* 0 = OFF, 1 = RIGHT (default), 2 = LEFT */
static volatile int g_hud_layout  = 0; /* 0 = ORIGINAL G3 BAR (default), 1 = SIDE MIDDLE (4:3) */
static volatile int g_hud_font    = 0; /* 0 = DJI ITALIC, 1 = CLEAN SANS, 2 = TACTICAL, 3 = RETRO PIXEL */
static volatile int g_hud_size    = 1; /* 0 = SMALL, 1 = MEDIUM (default), 2 = LARGE, 3 = XLARGE */
static volatile int g_hud_color   = 0; /* 0 = AUTO SIGNAL, 1..7 = fixed color palette */
static int g_invert_fm    = 0;        /* 0 = standard FPV FM polarity, 1 = inverted */
static int g_std_override = 0;        /* 0 = AUTO, 1 = NTSC, 2 = PAL */
static volatile int g_video_mode  = 0; /* 0 = COLOR, 1 = B/W long range (7.68 MSPS); v9 RAW CLR (2) maps to 0 */
/* 0 = BOB (Fast), 1 = ELA (Sharp), 2 = WEAVE (640x480@60), 3 = ADAPTIVE (NEON motion-adaptive, N3 default:
 * no 16.7 ms WEAVE staleness on motion at a solid 60 fps, ANALOG_RESEARCH.md section 36) */
static volatile int g_deinterlace = 3;
/* NTSC pictures are worked on so that they are complete early: six strips, the last one's rows handed over while it is
 * drawn. Not in Quality (set-preset 0). PAL never. */
static int fast_ntsc(void)
{
    return g_cvbs_preset == CVBS_PRESET_HYBRID;
}
static u32 g_nf_override  = 0;        /* optional explicit NF hex override */
static u32 g_psd_db[256];             /* latest 256-bin FFT PSD (0..100 dB) */
static u32 g_psd_peak[256];       /* peak-hold PSD */
static u8  g_waterfall[120][256]; /* 120-row scrolling waterfall */
static u32 g_wf_row;
static s8  g_fm_scope[512];       /* demodulated FM baseband waveform preview */
static u32 g_scan_rms[11][8];     /* x100 RMS from last channel scan */
static s32 g_scan_db[11][8];      /* estimated dBm from last channel scan */
static u8  g_scan_hit[11][8];     /* 1 = active carrier above noise floor */
static char g_scan_mask_hex[24] = "0000000000000000000000";

static struct {
    struct sdr_canvas_hdr hdr;
    u32 pixels[CANVAS_W * CANVAS_H];
} g_canvas;

static sdr_shm3_t *g_shm = NULL;
static sdr_shm3_t *g_shm_mem = NULL; /* the picture in memory, for as long as the daemon runs; NULL: in the file */
static int g_shm_mem_fd = -1;
static int g_shm_sock   = -1;
static u8  g_shm_stack[16384u] __attribute__((aligned(16)));
static u32 g_shm_gen = 0u;           /* field id written into slot.gen (never 0) */
static volatile s32 g_scale_native = 0; /* 0 = FULL 1080 (smooth NEON 2.25x), 1 = NATIVE 2X (NTSC 1280x960 crisp) */
static u32 g_field_seq = 0u;         /* strip-path field counter: staged SHM rows belong to one field */
static int g_on_time_ref = 0;        /* committed field ended on natural schedule */

/* The picture goes to the renderer and the recorder through memory. In a file on /data, one write
 * in a few thousand waited 74-104 ms for the disk and the picture froze (docs/ANALOG_RESEARCH.md 31.1).
 * The memory has no name in the file system, so a socket hands it out; sdr-shm.bin then only says that
 * it is ready. ashmem because SELinux refuses memfd here, and an abstract name because it refuses
 * sockets in /data/local/tmp. Without it everything works as before, through the file. */
#define SHM_SOCKET_NAME       "n3-sdr-shm"    /* also in n3_shm.h */
#define ASHMEM_SET_SIZE       0x40087703UL    /* _IOW(0x77, 3, size_t) */
#define ASHMEM_SET_PROT_MASK  0x40087705UL    /* _IOW(0x77, 5, unsigned long) */
#define AF_UNIX               1
#define SOCK_STREAM           1
#define SOL_SOCKET            1
#define SCM_RIGHTS            1
#define MSG_NOSIGNAL          0x4000

static s64 spawn_worker_thread(void (*fn)(void), void *stack_top, u64 flags);

/* Gives everyone who connects the memory, read-only. */
static void shm_share_main(void)
{
    for (;;) {
        s64 c = sc6(SYS_accept4, (u64)g_shm_sock, 0, 0, O_CLOEXEC, 0, 0);
        if (c < 0) { sleep_ms(100); continue; }
        char byte = 'S';
        struct { void *base; u64 len; } io = { &byte, 1u };
        struct { u64 len; s32 level, type, fd, pad; } ctl = { 20u, SOL_SOCKET, SCM_RIGHTS, g_shm_mem_fd, 0 };
        struct { void *name; u32 namelen, pad0; void *iov; u64 iovlen; void *control; u64 controllen; u32 flags, pad1; }
            msg = { NULL, 0u, 0u, &io, 1u, &ctl, sizeof(ctl), 0u, 0u };
        sc6(SYS_sendmsg, (u64)c, (u64)&msg, MSG_NOSIGNAL, 0, 0, 0);
        sys_close((int)c);
    }
}

/* Once, before the video starts. */
static void shm_share_start(void)
{
    const char *why = "ashmem";
    s64 sock = -1;
    void *m = (void *)-1;
    s64 fd = sys_open("/dev/ashmem", O_RDWR | O_CLOEXEC, 0);
    if (fd >= 0 && sys_ioctl((int)fd, ASHMEM_SET_SIZE, (void *)sizeof(sdr_shm3_t)) == 0)
        m = sys_mmap(NULL, sizeof(sdr_shm3_t), PROT_READ | PROT_WRITE, MAP_SHARED, (int)fd, 0);
    if (m != (void *)-1 && sys_ioctl((int)fd, ASHMEM_SET_PROT_MASK, (void *)(u64)PROT_READ) == 0) {
        struct { u16 family; char path[sizeof(SHM_SOCKET_NAME)]; } a = { AF_UNIX, "" };
        for (u32 i = 0u; i + 1u < sizeof(SHM_SOCKET_NAME); i++) a.path[i + 1u] = SHM_SOCKET_NAME[i];
        why = "socket";
        sock = sc6(SYS_socket, AF_UNIX, SOCK_STREAM | O_CLOEXEC, 0, 0, 0, 0);
        s64 rc = -1;
        /* A daemon that is just ending still has the name. */
        for (int i = 0; sock >= 0 && i < 20 && rc != 0; i++) {
            if (i) sleep_ms(50);
            rc = sc6(SYS_bind, (u64)sock, (u64)&a, 2u + sizeof(a.path), 0, 0, 0);
        }
        if (rc == 0 && sc6(SYS_listen, (u64)sock, 8, 0, 0, 0, 0) == 0) {
            mset(m, 0, sizeof(sdr_shm3_t));   /* every page is there before the first picture */
            g_shm_mem_fd = (int)fd;
            g_shm_sock   = (int)sock;
            if (spawn_worker_thread(shm_share_main, g_shm_stack + sizeof(g_shm_stack), CLONE_THREAD_FLAGS) > 0) {
                g_shm_mem = (sdr_shm3_t *)m;
                out_str("[shm] picture in memory\n");
                return;
            }
        }
    }
    if (sock >= 0) sys_close((int)sock);
    if (m != (void *)-1) sys_munmap(m, sizeof(sdr_shm3_t));
    if (fd >= 0) sys_close((int)fd);
    out_str("[shm] picture in the file: no ");
    out_str(why);
    out_str("\n");
}

static sdr_shm3_t *shm_map_file(void)
{
    s64 fd = sys_open(PATH_SHM_BIN, O_RDWR | O_CREAT, 0666);
    if (fd < 0) return NULL;
    if (sys_ftruncate((int)fd, sizeof(sdr_shm3_t)) < 0) {
        sys_close((int)fd);
        return NULL;
    }
    void *m = sys_mmap(NULL, sizeof(sdr_shm3_t), PROT_READ | PROT_WRITE, MAP_SHARED, (int)fd, 0);
    sys_close((int)fd);
    if (m == (void *)-1 || !m) return NULL;
    sc6(SYS_mlock2, (u64)m, sizeof(sdr_shm3_t), MLOCK_ONFAULT, 0, 0, 0);   /* see lock_hot_memory */
    return (sdr_shm3_t *)m;
}

static int shm_ensure_mapped(void)
{
    if (g_shm) return 0;
    sdr_shm3_t *m = g_shm_mem ? g_shm_mem : shm_map_file();
    if (!m) return -1;
    g_shm = m;
    __atomic_store_n(&g_shm->magic, 0u, __ATOMIC_RELEASE); /* readers ignore until fully set up */
    g_shm->version      = SDR_SHM3_VERSION;
    g_shm->hdr_size     = (u32)__builtin_offsetof(sdr_shm3_t, ovl);
    g_shm->nslots       = SHM3_NSLOTS;
    g_shm->max_w        = SHM3_MAX_W;
    g_shm->max_h        = SHM3_MAX_H;
    g_shm->ovl_w        = SHM3_OVL_W;
    g_shm->ovl_h        = SHM3_OVL_H;
    g_shm->mode         = 1u;
    g_shm->flags        = g_aspect_16_9 ? 0u : 1u;
    g_shm->present_mode = SHM3_PRESENT_FIELD;
    g_shm->scaler_mode  = __atomic_load_n(&g_scale_native, __ATOMIC_RELAXED) ? SHM3_SCALER_NATIVE2X
                                                                             : SHM3_SCALER_SMOOTH;
    g_shm->active_slot  = 0u;
    g_shm->build_slot   = 1u;
    for (u32 i = 0u; i < SHM3_NSLOTS; i++) {
        g_shm->slot[i].gen = 0u;
        g_shm->slot[i].rows_ready = 0u;
        g_shm->slot[i].h = 0u;
    }
    for (u32 i = 0u; i < SHM3_OVL_W * SHM3_OVL_H; i++) g_shm->ovl[i] = 0u;
    __atomic_store_n(&g_shm->magic, SDR_SHM3_MAGIC, __ATOMIC_RELEASE);
    if (g_shm_mem)
        write_file_atomic(PATH_SHM_BIN ".tmp", PATH_SHM_BIN, SHM_SOCKET_NAME "\n", sizeof(SHM_SOCKET_NAME));
    /* Tiny 64-byte sentinel for analog_menu's am_live_analog_active() & switch-aircraft check */
    struct sdr_canvas_hdr sentinel;
    mset(&sentinel, 0, sizeof(sentinel));
    sentinel.magic = SDR_CANVAS_MAGIC;
    sentinel.w     = CANVAS_W;
    sentinel.h     = CANVAS_H;
    sentinel.mode  = 1u;
    write_file_atomic(PATH_CANVAS_TMP, PATH_CANVAS_BIN, &sentinel, sizeof(sentinel));
    return 0;
}

static void shm_wake(void)
{
    u32 ps = __atomic_load_n(&g_shm->pub_seq, __ATOMIC_RELAXED) + 1u;
    if (ps == 0u) ps = 1u;
    __atomic_store_n(&g_shm->pub_seq, ps, __ATOMIC_RELEASE);
    /* Cross-process FUTEX_WAKE (not _PRIVATE!) wakes mod_sdr_view in < 30 us */
    sc6(SYS_futex, (u64)&g_shm->pub_seq, (u64)FUTEX_WAKE, 4u, 0, 0, 0);
}

static void shm_close_digital(void)
{
    if (g_shm) {
        g_shm->mode = 0u;
        __atomic_store_n(&g_shm->commit_seq, g_shm->commit_seq + 1u, __ATOMIC_RELEASE);
        shm_wake();
        if (g_shm != g_shm_mem) sys_munmap(g_shm, sizeof(sdr_shm3_t));
        g_shm = NULL;
    }
    sys_unlink(PATH_SHM_BIN);
    sys_unlink(PATH_CANVAS_BIN);
}

/* Start a new frame in the build slot (two commits old): zero gen while geometry changes so a
 * reader never pairs a new gen with old dimensions/format, then publish the new gen. */
static u32 shm3_begin(u32 w, u32 h, u32 frame_h, u32 fmt)
{
    u32 s = sdr_shm3_next_slot(__atomic_load_n(&g_shm->active_slot, __ATOMIC_RELAXED));
    sdr_shm3_slot_t *sl = &g_shm->slot[s];
    if (++g_shm_gen == 0u) g_shm_gen = 1u;
    __atomic_store_n(&sl->gen, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&sl->rows_ready, 0u, __ATOMIC_RELAXED);
    __asm__ volatile("dmb ish" ::: "memory");
    sl->w        = w;
    sl->h        = h;
    sl->stride   = SHM3_MAX_W;
    sl->frame_h  = frame_h;
    sl->fmt      = fmt;
    __asm__ volatile("dmb ish" ::: "memory");
    __atomic_store_n(&sl->gen, g_shm_gen, __ATOMIC_RELEASE);
    __atomic_store_n(&g_shm->build_slot, s, __ATOMIC_RELEASE);
    return s;
}

/* Publish stored rows [0..rows) of the build slot as final so sdr-view can pre-scale to back buffer. */
static void shm3_stage(u32 s, u32 rows)
{
    sdr_shm3_slot_t *sl = &g_shm->slot[s];
    sl->ts_us = now_us();
    __atomic_store_n(&sl->rows_ready, rows, __ATOMIC_RELEASE);
    shm_wake();
}

/* cap_us: CLOCK_MONOTONIC arrival of the field's last samples ([perf] arr2buf_us origin), 0 if unknown (UI
 * screens, static, a field closed late): then the commit time. The renderer's lat_us= is push - this. */
static void shm3_commit(u32 s, u32 mode, u32 freq_mhz, s32 sig_db, u32 ant_sel,
                        u32 hsync_score, u32 flags, u32 hud_meta, u64 cap_us)
{
    sdr_shm3_slot_t *sl = &g_shm->slot[s];
    const u64 t = n3_lat_capture_us(cap_us, now_us());
    sl->ts_us = t;
    g_shm->mode         = mode;
    g_shm->freq_mhz     = freq_mhz;
    g_shm->signal_db    = sig_db;
    g_shm->ant_sel      = ant_sel;
    g_shm->hsync_score  = hsync_score;
    g_shm->flags        = flags;
    g_shm->hud_meta     = hud_meta;
    g_shm->present_mode = SHM3_PRESENT_FIELD;
    g_shm->scaler_mode  = __atomic_load_n(&g_scale_native, __ATOMIC_RELAXED) ? SHM3_SCALER_NATIVE2X
                                                                             : SHM3_SCALER_SMOOTH;
    g_shm->frame_ts_us  = t;
    __atomic_store_n(&sl->rows_ready, sl->h, __ATOMIC_RELEASE);
    __atomic_store_n(&g_shm->active_slot, s, __ATOMIC_RELEASE);
    __atomic_store_n(&g_shm->commit_seq, g_shm->commit_seq + 1u, __ATOMIC_RELEASE);
    shm_wake();
}

/* 640x360 UI screens (scan card): exact legacy 3x path on the presenter. */
static u32 *shm_acquire_draw_buf(u32 *out_slot)
{
    if (shm_ensure_mapped() == 0 && g_shm) {
        u32 s = shm3_begin(SHM3_UI_W, SHM3_UI_H, SHM3_UI_H, SHM3_FMT_UI | SHM3_FMT_NEAREST);
        if (out_slot) *out_slot = s;
        return g_shm->pixels[s];
    }
    if (out_slot) *out_slot = 0xffffffffu;
    return g_canvas.pixels;
}

static void shm_commit_draw_buf(u32 slot, u32 mode, u32 freq_mhz, s32 sig_db,
                                u32 ant_sel, u32 hsync_score, u32 seq)
{
    if (g_shm && slot < SHM3_NSLOTS) {
        for (u32 i = 0u; i < SHM3_OVL_W * SHM3_OVL_H; i++) g_shm->ovl[i] = 0u;
        shm3_commit(slot, mode, freq_mhz, sig_db, ant_sel, hsync_score, 0u, 0u, 0ULL);
        return;
    }
    g_canvas.hdr.magic       = SDR_CANVAS_MAGIC;
    g_canvas.hdr.w           = CANVAS_W;
    g_canvas.hdr.h           = CANVAS_H;
    g_canvas.hdr.seq         = seq;
    g_canvas.hdr.mode        = mode;
    g_canvas.hdr.freq_mhz    = freq_mhz;
    g_canvas.hdr.signal_db   = sig_db;
    g_canvas.hdr.ant_sel     = ant_sel;
    g_canvas.hdr.hsync_score = hsync_score;
    write_file_atomic(PATH_CANVAS_TMP, PATH_CANVAS_BIN, &g_canvas, sizeof(g_canvas));
}

/* Tiny 5x7 ASCII bitmap font (mixed-case + digits + symbols) for canvas HUD */
static u8 font5x7_row(char c, int r)
{
    static const u8 DIG[10][7] = {
        {0x0e,0x11,0x13,0x15,0x19,0x11,0x0e}, {0x04,0x0c,0x04,0x04,0x04,0x04,0x0e},
        {0x0e,0x11,0x01,0x06,0x08,0x10,0x1f}, {0x1e,0x01,0x01,0x0e,0x01,0x01,0x1e},
        {0x02,0x06,0x0a,0x12,0x1f,0x02,0x02}, {0x1f,0x10,0x1e,0x01,0x01,0x11,0x0e},
        {0x06,0x08,0x10,0x1e,0x11,0x11,0x0e}, {0x1f,0x01,0x02,0x04,0x08,0x08,0x08},
        {0x0e,0x11,0x11,0x0e,0x11,0x11,0x0e}, {0x0e,0x11,0x11,0x0f,0x01,0x02,0x0c}
    };
    static const u8 LET[26][7] = {
        {0x0e,0x11,0x11,0x1f,0x11,0x11,0x11}, {0x1e,0x11,0x11,0x1e,0x11,0x11,0x1e},
        {0x0e,0x11,0x10,0x10,0x10,0x11,0x0e}, {0x1c,0x12,0x11,0x11,0x11,0x12,0x1c},
        {0x1f,0x10,0x10,0x1e,0x10,0x10,0x1f}, {0x1f,0x10,0x10,0x1e,0x10,0x10,0x10},
        {0x0e,0x11,0x10,0x17,0x11,0x11,0x0f}, {0x11,0x11,0x11,0x1f,0x11,0x11,0x11},
        {0x0e,0x04,0x04,0x04,0x04,0x04,0x0e}, {0x07,0x02,0x02,0x02,0x02,0x12,0x0c},
        {0x11,0x12,0x14,0x18,0x14,0x12,0x11}, {0x10,0x10,0x10,0x10,0x10,0x10,0x1f},
        {0x11,0x1b,0x15,0x15,0x11,0x11,0x11}, {0x11,0x19,0x15,0x13,0x11,0x11,0x11},
        {0x0e,0x11,0x11,0x11,0x11,0x11,0x0e}, {0x1e,0x11,0x11,0x1e,0x10,0x10,0x10},
        {0x0e,0x11,0x11,0x11,0x15,0x12,0x0d}, {0x1e,0x11,0x11,0x1e,0x14,0x12,0x11},
        {0x0f,0x10,0x10,0x0e,0x01,0x01,0x1e}, {0x1f,0x04,0x04,0x04,0x04,0x04,0x04},
        {0x11,0x11,0x11,0x11,0x11,0x11,0x0e}, {0x11,0x11,0x11,0x11,0x11,0x0a,0x04},
        {0x11,0x11,0x11,0x15,0x15,0x1b,0x11}, {0x11,0x11,0x0a,0x04,0x0a,0x11,0x11},
        {0x11,0x11,0x0a,0x04,0x04,0x04,0x04}, {0x1f,0x01,0x02,0x04,0x08,0x10,0x1f}
    };
    static const u8 LOW[26][7] = {
        {0x00,0x00,0x0e,0x01,0x0f,0x11,0x0f}, {0x10,0x10,0x1e,0x11,0x11,0x11,0x1e},
        {0x00,0x00,0x0e,0x10,0x10,0x10,0x0e}, {0x01,0x01,0x0f,0x11,0x11,0x11,0x0f},
        {0x00,0x00,0x0e,0x11,0x1f,0x10,0x0e}, {0x06,0x08,0x1e,0x08,0x08,0x08,0x08},
        {0x00,0x0f,0x11,0x11,0x0f,0x01,0x0e}, {0x10,0x10,0x1e,0x11,0x11,0x11,0x11},
        {0x04,0x00,0x0c,0x04,0x04,0x04,0x0e}, {0x02,0x00,0x06,0x02,0x02,0x12,0x0c},
        {0x10,0x10,0x12,0x14,0x18,0x14,0x12}, {0x0c,0x04,0x04,0x04,0x04,0x04,0x06},
        {0x00,0x00,0x1a,0x15,0x15,0x15,0x11}, {0x00,0x00,0x16,0x19,0x11,0x11,0x11},
        {0x00,0x00,0x0e,0x11,0x11,0x11,0x0e}, {0x00,0x1e,0x11,0x11,0x1e,0x10,0x10},
        {0x00,0x0f,0x11,0x11,0x0f,0x01,0x01}, {0x00,0x00,0x16,0x19,0x10,0x10,0x10},
        {0x00,0x00,0x0f,0x10,0x0e,0x01,0x1e}, {0x08,0x08,0x1e,0x08,0x08,0x09,0x06},
        {0x00,0x00,0x11,0x11,0x11,0x13,0x0d}, {0x00,0x00,0x11,0x11,0x11,0x0a,0x04},
        {0x00,0x00,0x11,0x11,0x15,0x15,0x0a}, {0x00,0x00,0x11,0x0a,0x04,0x0a,0x11},
        {0x00,0x11,0x11,0x0f,0x01,0x02,0x0c}, {0x00,0x00,0x1f,0x02,0x04,0x08,0x1f}
    };
    if (r < 0 || r >= 7) return 0;
    if (c >= '0' && c <= '9') return DIG[c - '0'][r];
    if (c >= 'A' && c <= 'Z') return LET[c - 'A'][r];
    if (c >= 'a' && c <= 'z') return LOW[c - 'a'][r];
    if (c == '-') return (r == 3) ? 0x1f : 0;
    if (c == '+') return (r == 3) ? 0x1f : (r >= 1 && r <= 5) ? 0x04 : 0;
    if (c == '.') return (r == 6) ? 0x04 : 0;
    if (c == ':') return (r == 2 || r == 5) ? 0x04 : 0;
    if (c == '|') return 0x04;
    if (c == '/') return (r >= 1 && r <= 5) ? (u8)(1u << (r - 1)) : 0;
    return 0;
}

static void px_fill_buf(u32 *dst, u32 x, u32 y, u32 w, u32 h, u32 col)
{
    for (u32 j = 0; j < h && (y + j) < CANVAS_H; j++) {
        u32 *row = &dst[(y + j) * CANVAS_W];
        for (u32 i = 0; i < w && (x + i) < CANVAS_W; i++) row[x + i] = col;
    }
}

static void px_text_buf(u32 *dst, u32 x, u32 y, const char *s, u32 col)
{
    while (*s && x + 6 < CANVAS_W) {
        for (int r = 0; r < 7; r++) {
            u8 bits = font5x7_row(*s, r);
            for (int c = 0; c < 5; c++) {
                if (bits & (0x10u >> c)) {
                    if (y + (u32)r < CANVAS_H && x + (u32)c < CANVAS_W)
                        dst[(y + (u32)r) * CANVAS_W + (x + (u32)c)] = col;
                }
            }
        }
        x += 6;
        s++;
    }
}

static u32 band_lbl_to_idx(const char *lbl)
{
    if (!lbl || !lbl[0]) return 4u; /* R default */
    switch (lbl[0]) {
    case 'A': return 0u;
    case 'B': return 1u;
    case 'E': return 2u;
    case 'F': return 3u;
    case 'R': return 4u;
    case 'L': return 5u;
    case 'X': return 6u;
    case 'H': return 7u;
    case 'U': return 8u;
    case 'O': return 9u;
    case 'D': return 10u;
    default:  return 4u;
    }
}

static void px_fill(u32 x, u32 y, u32 w, u32 h, u32 col)
{
    px_fill_buf(g_canvas.pixels, x, y, w, h, col);
}

static void px_text(u32 x, u32 y, const char *s, u32 col)
{
    px_text_buf(g_canvas.pixels, x, y, s, col);
}

static u32 thermal_color(u8 v)
{
    /* Dark blue -> cyan -> green -> yellow -> bright red */
    u32 r, g, b;
    if (v < 64u)       { r = 4; g = v * 2u; b = 32u + v * 3u; }
    else if (v < 128u) { u32 t = v - 64u; r = 4; g = 128u + t * 2u; b = 224u - t * 3u; }
    else if (v < 192u) { u32 t = v - 128u; r = t * 4u; g = 255u; b = 32u - (t >> 1); }
    else               { u32 t = v - 192u; r = 255u; g = 255u - t * 4u; b = t * 2u; }
    return 0xff000000u | (r << 16) | (g << 8) | b;
}

static const char *ant_chain_name(u32 idx)
{
    switch (idx) {
    case 0u: return "ANT2";
    case 1u: return "ANT3";
    case 2u: return "RX0";
    case 3u: return "RX1";
    case 4u: return "DUAL2+3";
    case 15u: return "QUAD4R";
    default: return "ANT2";
    }
}

static u32 g_live_fps = 0u;
static u64 g_fps_win_us = 0ULL;
static u32 g_fps_win_cnt = 0u;
static u32 g_auto_ant_idx = 0u;  /* AUTO starts on ANT2 and probes on lock; the N3 hook measures ANT2 and ANT3 only */
static s32 g_finetune_nf = 0;
static volatile int g_locked_ntsc = 0;

/* ---- Live analog video publish (SHM v3) ----
 * The demod's native frame (640x480 NTSC / 640x576 PAL deinterlaced, or one field tagged
 * FIELD|parity for BOB/RAW) goes into the build slot and sdr-view scales it ONCE into the
 * 1080p OLED back buffer. Strips 0..2 are staged as they finish (video_stage_rows) and the
 * last strip commits the complete field atomically (0% tearing, low tail latency). */
static int g_stage_open = 0;
static u32 g_stage_slot = 0u, g_stage_rows = 0u, g_stage_total = 0u, g_stage_fmt = 0u;
static u32 g_stage_vsc  = 0u;

/* native geometry of the current field and its SHM3 format bits */
static void native_geom(int *rows, int *frame_h, unsigned *fmt)
{
    int full = 0, par = 0;
    cvbs_native_geometry(g_cv, rows, frame_h, &full);
    cvbs_field(g_cv, NULL, &par);
    *fmt = full ? 0u : (SHM3_FMT_FIELD | (par ? SHM3_FMT_PARITY : 0u));
    if (cvbs_is_yuv(g_cv)) *fmt |= SHM3_FMT_YUV;
}

/* cvbs_render_native_rows, timed: the deinterlace (weave / adaptive / ELA / bob) and copy of finished field rows
 * into the SHM3 slot. Summed into g_di_us_acc for the [perf] line (di_us, per field). Decode worker, or one of its
 * slices at a time (video_tail_rows). */
static void parfor_dispatch(int, cvbs_slice_fn, void *);
typedef struct { u32 *dst; int r0; } native_job_t;
/* Rows [i0, i1) of the job, any thread: a row reads finished fields only and writes itself only. */
static void native_slice(int i0, int i1, int slice, void *ctx)
{
    const native_job_t *j = (const native_job_t *)ctx;
    (void)slice;
    cvbs_render_native_rows(g_cv, j->dst, (int)SHM3_MAX_W, j->r0 + i0, j->r0 + i1);
}
static void render_native_timed(u32 *dst, int r0, int r1)
{
    const u64 t0 = now_us();
    native_job_t j = { dst, r0 };
    if (g_di_par && r1 > r0) parfor_dispatch(r1 - r0, native_slice, &j);   /* same bytes; returns when every row is written */
    else                     native_slice(0, r1 - r0, 0, &j);
    g_di_us_acc += now_us() - t0;
}

/* publish the finished rows of the open field (rows are final once a strip is done: concealed in place) */
static void video_stage_rows(int field_rows_done)
{
    if (shm_ensure_mapped() != 0 || !g_shm) return;
    int rows = 0, frame_h = 0;
    unsigned fmt = 0u;
    native_geom(&rows, &frame_h, &fmt);
    if (rows <= 0 || rows > (int)SHM3_MAX_H) return;
    if (g_stage_open && (g_stage_vsc != g_field_seq || g_stage_total != (u32)rows ||
                         g_stage_fmt != (u32)fmt)) {
        g_stage_open = 0;
    }
    if (!g_stage_open) {
        g_stage_slot  = shm3_begin(CVBS_W, (u32)rows, (u32)frame_h, (u32)fmt);
        g_stage_rows  = 0u;
        g_stage_total = (u32)rows;
        g_stage_fmt   = (u32)fmt;
        g_stage_vsc   = g_field_seq;
        g_stage_open  = 1;
    }
    int ready = cvbs_native_rows_ready(g_cv, field_rows_done);
    if (ready > (int)g_stage_rows) {
        render_native_timed(g_shm->pixels[g_stage_slot], (int)g_stage_rows, ready);
        g_stage_rows = (u32)ready;
        shm3_stage(g_stage_slot, g_stage_rows);
    }
}

/* cfg.rows_done: more rows of the open field, during its last strip. On a decode thread, one call at a time; the
 * commit, after the step, sends what is left. */
static void video_tail_rows(int field_rows_done)
{
    if (!g_stage_open || g_stage_vsc != g_field_seq || !g_shm) return;
    const int ready = cvbs_native_rows_ready(g_cv, field_rows_done);
    if (ready <= (int)g_stage_rows || ready > (int)g_stage_total) return;
    /* Not render_native_timed(): that starts a parfor job, and this runs inside one. */
    const u64 t0 = now_us();
    native_job_t j = { g_shm->pixels[g_stage_slot], (int)g_stage_rows };
    native_slice(0, ready - (int)g_stage_rows, 0, &j);
    g_di_us_acc += now_us() - t0;
    g_stage_rows = (u32)ready;
    shm3_stage(g_stage_slot, g_stage_rows);
}

/* FM-demodulated analog static over columns [x0..x1) of rows [y0..y1) (black outside). */
static void draw_static_rows(u32 *dst, u32 stride, u32 w, u32 x0, u32 x1, u32 y0, u32 y1,
                             u32 seq, const s8 *bb, u32 nbytes)
{
    u32 mask = 0u;
    if (nbytes >= 262144u) mask = 262143u;
    else if (nbytes >= 131072u) mask = 131071u;
    else if (nbytes >= 65536u) mask = 65535u;
    else if (nbytes >= 32768u) mask = 32767u;
    u32 base_off = (seq * 9973u) & mask;
    for (u32 y = y0; y < y1; y++) {
        u32 *row = dst + y * stride;
        for (u32 x = 0; x < x0; x++) row[x] = 0xff000000u;
        u32 row_off = (base_off + y * 983u) & mask;
        if (bb && mask) {
            for (u32 x = x0; x < x1; x++) {
                s32 s = (s32)bb[(row_off + x) & mask];
                s32 v = 128 + ((s * 3) >> 1);
                if (v < 0) v = 0; else if (v > 255) v = 255;
                u32 g = (u32)v;
                row[x] = 0xff000000u | (g << 16) | (g << 8) | g;
            }
        } else {
            for (u32 x = x0; x < x1; x++) row[x] = 0xff101010u;
        }
        for (u32 x = x1; x < w; x++) row[x] = 0xff000000u;
    }
}

/* Top debug OSD strip (16 px, OFF by default). */
static void draw_osd_640(u32 *dst, int cvbs_ok, const char *band_lbl, u32 ch_num, u32 freq_mhz,
                         s32 sig_db, u32 ant_sel, int show_banner)
{
    if (show_banner) {
        px_fill_buf(dst, 0, 0, CANVAS_W, 16, 0xff08121c);
        char hud[128], *p = hud;
        p = buf_str(p, "ANALOG ");
        p = buf_str(p, band_lbl); p = buf_u64(p, ch_num);
        p = buf_str(p, " "); p = buf_u64(p, freq_mhz);
        if (g_finetune_nf != 0) {
            p = buf_str(p, g_finetune_nf > 0 ? "+" : "");
            p = buf_s64(p, g_finetune_nf);
        }
        p = buf_str(p, "M ");
        p = buf_s64(p, sig_db); p = buf_str(p, "dBm ");
        if (ant_sel == 0u) {
            p = buf_str(p, "AUTO:"); p = buf_str(p, ant_chain_name(g_auto_ant_idx));
        } else if (ant_sel >= 5u) {
            p = buf_str(p, ant_sel == 6u ? "MRC:4ANT" : "MRC:2+3");
        } else {
            p = buf_str(p, ant_chain_name(ant_sel - 1u));
        }
        p = buf_str(p, g_aspect_16_9 ? " 16:9 " : " 4:3 ");
        if (cvbs_ok) {
            const cvbs_stats_t *st = cvbs_stats(g_cv);
            p = buf_str(p, st->std == CVBS_PAL ? "PAL " : "NTSC ");
            p = buf_str(p, g_video_mode == 1 && g_rf_bw != 5u ? "FAST " : st->color ? "CLR " : "BW ");
            {
                static const char *const dtag[4] = { "BOB ", "ELA ", "WVE ", "ADP " };
                u32 dm = (u32)__atomic_load_n(&g_deinterlace, __ATOMIC_RELAXED);
                if (dm < 4u) p = buf_str(p, dtag[dm]);
            }
            if (g_live_fps > 0u) { p = buf_u64(p, g_live_fps); p = buf_str(p, "FPS"); }
        } else {
            if (g_video_mode == 1) p = buf_str(p, g_rf_bw != 5u ? "FAST " : "BW ");
            if (g_live_fps > 0u) { p = buf_u64(p, g_live_fps); p = buf_str(p, "FPS | "); }
            p = buf_str(p, "NO SIGNAL | HOLD UP: MENU");
        }
        *p = 0;
        px_text_buf(dst, 8, 5, hud, cvbs_ok ? 0xffe8f7ff : 0xff9ec0d8);
    }
}

#if N3_CVBS_SYNC_DIAGNOSTICS
static void sync_log_end(char *log, char *p)
{
    *p++ = '\n';
    *p = 0;
    out_str(log);
}

static void log_hsync_step(u64 now, u32 epoch)
{
    static u32 last_reset, last_acq, last_vertical, last_bar, last_fit;
    static u64 last_bar_us, last_clock_us;
    const cvbs_timing_t timing = cvbs_timing(g_cv);
    const u32 acq = cvbs_stats(g_cv)->reacq;
    const int reset = timing.resets != last_reset;
    const int vertical = timing.vertical_realigns != last_vertical;
    const int bar = timing.blanking_corrections != last_bar && now - last_bar_us >= 500000ULL;
    if (reset || acq != last_acq || vertical || bar) {
        char log[384], *p = log;
        p = buf_u64(buf_str(p, "[hsync] us="), now);
        p = buf_u64(buf_str(p, " epoch="), epoch);
        p = buf_u64(buf_str(p, " acq="), acq);
        p = buf_u64(buf_str(p, " reset="), timing.resets);
        if (reset) {
            static const char *const reason[] = {"external", "new_grid", "ring"};
            p = buf_str(p, " cause="); p = buf_str(p, reason[timing.reset_reason]);
        }
        if (vertical) {
            p = buf_s64(buf_str(p, " V_shift_lines="), timing.vertical_shift_lines);
        }
        if (bar) {
            p = buf_s64(buf_str(p, " bar_phase_ns="), timing.blanking_phase_ns);
            p = buf_s64(buf_str(p, " bar_delta_ns="), timing.blanking_delta_ns);
            p = buf_u64(buf_str(p, " coast_clock="), timing.stable_clock_used);
            last_bar = timing.blanking_corrections;
            last_bar_us = now;
        }
        sync_log_end(log, p);
    }
    const cvbs_clock_fit_t *fit = &timing.clock_fit;
    if (timing.has_grid && fit->inliers && fit->sequence != last_fit &&
        now - last_clock_us >= 2000000ULL) {
        char log[208], *p = log;
        p = buf_u64(buf_str(p, "[hsync-clock] us="), now);
        p = buf_u64(buf_str(p, " epoch="), epoch);
        p = buf_s64(buf_str(p, " observed_ppb="), fit->observed_ppb);
        p = buf_s64(buf_str(p, " applied_ppb="), fit->applied_ppb);
        p = buf_s64(buf_str(p, " trusted_ppb="), timing.trusted_ppb);
        p = buf_u64(buf_str(p, " residual_rms_ns="), fit->residual_rms_ns);
        sync_log_end(log, p);
        last_clock_us = now;
        last_fit = fit->sequence;
    }
    last_reset = timing.resets;
    last_acq = acq;
    last_vertical = timing.vertical_realigns;
}

static void log_abnormal_field(const cvbs_out_t *o, u64 now, u32 epoch, u32 seq, int late)
{
    static u64 last_report;
    static int was_late;
    const int close_changed = late != was_late;
    was_late = late;
    if ((!late && !o->mono_rows && o->hsync_on_time >= 70) ||
        (!close_changed && now - last_report < 500000ULL))
        return;
    char log[320], *p = log;
    p = buf_u64(buf_str(p, "[hsync-field] us="), now);
    p = buf_u64(buf_str(p, " epoch="), epoch);
    p = buf_u64(buf_str(p, " display_seq="), seq);
    p = buf_u64(buf_str(p, " start_sample="), o->field_start_sample);
    p = buf_u64(buf_str(p, " end_sample="), o->field_end_sample);
    p = buf_u64(buf_str(p, " parity="), o->field_parity);
    p = buf_u64(buf_str(p, " H_pct="), o->hsync_on_time);
    p = buf_u64(buf_str(p, " mono_rows="), o->mono_rows);
    if (late) p = buf_str(p, " deadline");
    sync_log_end(log, p);
    last_report = now;
}
#endif /* N3_CVBS_SYNC_DIAGNOSTICS */

static volatile u32 g_st_on_time = 0u;   /* % of sync pulses on time in the last field */
static void render_live_video_band(u32 freq_mhz, const char *band_lbl, u32 ch_num,
                                   s32 sig_db, u32 ant_sel, u32 hsync_score,
                                   u32 seq, int cvbs_ok, const s8 *bb, u32 nbytes, u64 cap_us)
{
    u64 tnow = now_us();
    if (g_fps_win_us == 0ULL) {
        g_fps_win_us = tnow;
        g_fps_win_cnt = 1u;
    } else {
        g_fps_win_cnt++;
        u64 dt = tnow - g_fps_win_us;
        if (dt >= 1000000ULL) {
            g_live_fps = (u32)((g_fps_win_cnt * 1000000ULL + (dt >> 1)) / dt);
            g_fps_win_us = tnow;
            g_fps_win_cnt = 0u;
        }
    }

    const int show_banner = __atomic_load_n(&g_show_banner, __ATOMIC_RELAXED) ? 1 : 0;
    int hud_side          = __atomic_load_n(&g_hud_side, __ATOMIC_RELAXED);
    int hud_layout        = __atomic_load_n(&g_hud_layout, __ATOMIC_RELAXED);
    int hud_font          = __atomic_load_n(&g_hud_font, __ATOMIC_RELAXED);
    int hud_size          = __atomic_load_n(&g_hud_size, __ATOMIC_RELAXED);
    int hud_color         = __atomic_load_n(&g_hud_color, __ATOMIC_RELAXED);
    if (hud_side < 0 || hud_side > 2) hud_side = 1;
    hud_layout = hud_layout ? 1 : 0;
    if (hud_font < 0 || hud_font > 3) hud_font = 0;
    if (hud_size < 0 || hud_size > 3) hud_size = 1;
    if (hud_color < 0 || hud_color > 7) hud_color = 0;

    /* SHM flags:
     *   bit 0     : 4:3 pillarboxed
     *   bit 2     : live signal is 59.94 Hz NTSC
     *   bit 3     : locked field-complete marker
     *   bit 4     : left 4:3 pillarbox hosts SIDE MIDDLE HUD
     *   bit 5     : right 4:3 pillarbox hosts SIDE MIDDLE HUD
     *   bit 6     : native 1080p G3 Analog HUD enabled (hud_side != 0)
     *   bits 8..9 : hud_font (0..3)
     *   bits 10..11: hud_size (0..3)
     *   bits 12..14: hud_color (0..7)
     *   bit 15    : hud_layout (0=G3 BAR, 1=SIDE MIDDLE)
     *   bits 16..17: hud_side (0=OFF, 1=RIGHT, 2=LEFT)
     *   bit 18    : field ended on natural schedule
     *   bit 19    : bit 18 is meaningful
     *   bit 21    : SHM3_FLAG_TAIL
     *   bit 20    : sync pulses arrive on time. hsync_score only counts concealed rows, and
     *               without a transmitter none are concealed: it stays at 100 */
    int std_ntsc = cvbs_ok ? (cvbs_stats(g_cv)->std == CVBS_NTSC) : (g_locked_ntsc ? 1 : 0);
    int left_mid  = (!g_aspect_16_9 && hud_side == 2 && hud_layout == 1) ? 1 : 0;
    int right_mid = (!g_aspect_16_9 && hud_side == 1 && hud_layout == 1) ? 1 : 0;
    u32 sflags = (g_aspect_16_9 ? 0u : 1u) |
                 (std_ntsc ? 4u : 0u) |
                 (cvbs_ok ? 8u : 0u) |
                 (left_mid  ? 16u : 0u) |
                 (right_mid ? 32u : 0u) |
                 ((hud_side != 0) ? 64u : 0u) |
                 (((u32)hud_font   & 3u) << 8)  |
                 (((u32)hud_size   & 3u) << 10) |
                 (((u32)hud_color  & 7u) << 12) |
                 (((u32)hud_layout & 1u) << 15) |
                 (((u32)hud_side   & 3u) << 16) |
                 ((cvbs_ok && g_on_time_ref) ? (1u << 18) : 0u) |
                 (1u << 19) |
                 (std_ntsc && fast_ntsc() && __atomic_load_n(&g_tail_overlap, __ATOMIC_RELAXED) ? SHM3_FLAG_TAIL : 0u) |
                 (__atomic_load_n(&g_st_on_time, __ATOMIC_RELAXED) >= 50u ? (1u << 20) : 0u);
    u32 ch_m1     = (ch_num >= 1u && ch_num <= 8u) ? (ch_num - 1u) : 0u;
    u32 hud_meta  = (g_auto_ant_idx & 3u) |
                    ((band_lbl_to_idx(band_lbl) & 0xfu) << 2) |
                    ((ch_m1 & 7u) << 6) |
                    ((cvbs_ok ? 1u : 0u) << 9) |
                    (((u32)hud_side & 3u) << 24) |
                    ((show_banner ? 1u : 0u) << 26) |
                    (1u << 27);  /* G3H_META_VALID_BIT */

    if (shm_ensure_mapped() != 0 || !g_shm) {
        if (cvbs_ok) {
            cvbs_blit_640x360(g_cv, g_canvas.pixels, g_aspect_16_9);
        } else {
            draw_static_rows(g_canvas.pixels, CANVAS_W, CANVAS_W, g_aspect_16_9 ? 0u : 80u,
                             g_aspect_16_9 ? CANVAS_W : (CANVAS_W - 80u), 0u, CANVAS_H, seq, bb, nbytes);
        }
        draw_osd_640(g_canvas.pixels, cvbs_ok, band_lbl, ch_num, freq_mhz, sig_db, ant_sel,
                     show_banner);
        shm_commit_draw_buf(0xffffffffu, 1u, freq_mhz, sig_db, ant_sel, hsync_score, seq);
        g_stage_open = 0;
        return;
    }

    u32 slot;
    if (cvbs_ok) {
        int rows = 0, frame_h = 0;
        unsigned fmt = 0u;
        native_geom(&rows, &frame_h, &fmt);
        if (rows > (int)SHM3_MAX_H) rows = (int)SHM3_MAX_H;
        if (!(g_stage_open && g_stage_vsc == g_field_seq &&
              g_stage_total == (u32)rows && g_stage_fmt == (u32)fmt)) {
            g_stage_slot = shm3_begin(CVBS_W, (u32)rows, (u32)frame_h, (u32)fmt);
            g_stage_rows = 0u;
        }
        slot = g_stage_slot;
        if ((int)g_stage_rows < rows) {
            render_native_timed(g_shm->pixels[slot], (int)g_stage_rows, rows);
        }
    } else {
        u32 fh = g_locked_ntsc ? 480u : 576u;
        slot = shm3_begin(CVBS_W, fh, fh, 0u);
        draw_static_rows(g_shm->pixels[slot], SHM3_MAX_W, CVBS_W, 0u, CVBS_W, 0u, fh,
                         seq, bb, nbytes);
    }
    g_stage_open = 0;

    {
        u32 *ovl = g_shm->ovl;
        for (u32 i = 0u; i < SHM3_OVL_W * SHM3_OVL_H; i++) ovl[i] = 0u;
        if (show_banner) draw_osd_640(ovl, cvbs_ok, band_lbl, ch_num, freq_mhz, sig_db, ant_sel, show_banner);
    }
    shm3_commit(slot, 1u, freq_mhz, sig_db, ant_sel, hsync_score, sflags, hud_meta, cap_us);
}

static void render_live_video_canvas(u32 freq_mhz, const char *band_lbl, u32 ch_num,
                                     s32 sig_db, u32 ant_sel, u32 hsync_score,
                                     u32 seq, int cvbs_ok, const s8 *bb, u32 nbytes, u64 cap_us)
{
    render_live_video_band(freq_mhz, band_lbl, ch_num, sig_db, ant_sel, hsync_score,
                           seq, cvbs_ok, bb, nbytes, cap_us);
}

static void render_canvas(u32 mode, u32 freq_mhz, const char *band_lbl, u32 ch_num,
                          s32 sig_db, u32 ant_sel, u32 hsync_score, u32 seq)
{
    g_canvas.hdr.magic       = SDR_CANVAS_MAGIC;
    g_canvas.hdr.w           = CANVAS_W;
    g_canvas.hdr.h           = CANVAS_H;
    g_canvas.hdr.seq         = seq;
    g_canvas.hdr.mode        = mode;
    g_canvas.hdr.freq_mhz    = freq_mhz;
    g_canvas.hdr.signal_db   = sig_db;
    g_canvas.hdr.ant_sel     = ant_sel;
    g_canvas.hdr.hsync_score = hsync_score;

    /* Background */
    px_fill(0, 0, CANVAS_W, CANVAS_H, 0xff08121a);

    /* Top HUD bar (24 px) */
    px_fill(0, 0, CANVAS_W, 24, 0xff102434);
    px_fill(0, 23, CANVAS_W, 1, 0xff2fd3c8);
    char hud[128], *p = hud;
    p = buf_str(p, "ODJI SPARROW2 SDR | ");
    p = buf_str(p, mode == 2 ? "SCANNING " : (mode == 1 ? "ANALOG " : "DIGITAL "));
    p = buf_str(p, band_lbl); p = buf_u64(p, ch_num);
    p = buf_str(p, " "); p = buf_u64(p, freq_mhz); p = buf_str(p, " MHZ | ");
    p = buf_s64(p, sig_db); p = buf_str(p, " DBM | ");
    p = buf_str(p, ant_sel == 2 ? "ANT3" : (ant_sel == 1 ? "ANT2" : "AUTO"));
    p = buf_str(p, " | SYNC "); p = buf_u64(p, hsync_score);
    px_text(8, 8, hud, 0xffe8f7ff);

    /* Left top: 256-bin live RF Spectrum (x=12..524, y=32..148 -> 512x116) */
    px_fill(12, 32, 512, 116, 0xff050c12);
    for (u32 gy = 48; gy < 148; gy += 24) px_fill(12, gy, 512, 1, 0xff142636);
    px_fill(12 + 256, 32, 1, 116, 0xff244056); /* center freq marker */
    for (u32 i = 0; i < 256; i++) {
        u32 v = g_psd_db[i]; if (v > 100u) v = 100u;
        u32 pk = g_psd_peak[i]; if (pk > 100u) pk = 100u;
        u32 h  = (v * 110u) / 100u;
        u32 hp = (pk * 110u) / 100u;
        u32 x  = 12u + i * 2u;
        if (h > 0) px_fill(x, 146u - h, 2, h, 0xff2fd3c8);
        px_fill(x, 146u - hp, 2, 2, 0xffb6ff3b);
    }
    px_text(16, 35, "LIVE 15.36 MSPS RF SPECTRUM (ANT2/3)", 0xff7de3ff);

    /* Left bottom: 120-row scrolling RF Waterfall (x=12..524, y=156..276) */
    for (u32 r = 0; r < 120u; r++) {
        u32 src_r = (g_wf_row + 120u - 1u - r) % 120u;
        u32 *dst = &g_canvas.pixels[(156u + r) * CANVAS_W + 12u];
        for (u32 i = 0; i < 256u; i++) {
            u32 col = thermal_color(g_waterfall[src_r][i]);
            dst[i * 2u] = col;
            dst[i * 2u + 1u] = col;
        }
    }
    px_text(16, 159, "WATERFALL", 0xffe8f7ff);

    /* Bottom strip: Demodulated FM Baseband Scope (x=12..524, y=284..352) */
    px_fill(12, 284, 512, 68, 0xff050c12);
    px_fill(12, 318, 512, 1, 0xff142636);
    for (u32 i = 0; i < 512u; i++) {
        s32 y = 318 - ((s32)g_fm_scope[i] * 28) / 128;
        if (y < 286) y = 286;
        if (y > 350) y = 350;
        g_canvas.pixels[(u32)y * CANVAS_W + 12u + i] = 0xffb6ff3b;
    }
    px_text(16, 287, "FM VIDEO DISCRIMINATOR BASEBAND", 0xff7c93a3);

    /* Right column: 5.8 GHz Raceband R1-R8 Live Channel Scanner Bars (x=532..632, y=32..352) */
    px_fill(532, 32, 100, 320, 0xff0c1a26);
    px_text(538, 38, "RACEBAND R1-R8", 0xffb6ff3b);
    for (u32 c = 0; c < 8u; c++) {
        u32 y = 56u + c * 36u;
        char lbl[16], *lp = lbl;
        lp = buf_str(lp, "R"); lp = buf_u64(lp, c + 1u);
        lp = buf_str(lp, " "); lp = buf_u64(lp, BAND_FREQ[4][c]);
        u32 col_txt = (BAND_FREQ[4][c] == freq_mhz) ? 0xffb6ff3b : 0xffe8f7ff;
        px_text(538, y, lbl, col_txt);
        /* Signal bar */
        s32 db = g_scan_db[4][c];
        if (db == 0) db = -105;
        s32 norm = db + 110;
        if (norm < 2) norm = 2;
        if (norm > 80) norm = 80;
        u32 bw = (u32)((norm * 86) / 80);
        u32 bcol = g_scan_hit[4][c] ? 0xffb6ff3b : 0xff2fd3c8;
        px_fill(538, y + 12u, 86, 10, 0xff142838);
        px_fill(538, y + 12u, bw, 10, bcol);
    }

    write_file_atomic(PATH_CANVAS_TMP, PATH_CANVAS_BIN, &g_canvas, sizeof(g_canvas));
}

static void save_canvas_ppm(const char *path)
{
    s64 fd = sys_open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return;
    const char *hdr = "P6\n640 360\n255\n";
    sys_write((int)fd, hdr, slen(hdr));
    static u8 row_rgb[CANVAS_W * 3u];
    for (u32 y = 0; y < CANVAS_H; y++) {
        for (u32 x = 0; x < CANVAS_W; x++) {
            u32 p = g_canvas.pixels[y * CANVAS_W + x];
            row_rgb[x * 3u + 0u] = (u8)((p >> 16) & 0xffu);
            row_rgb[x * 3u + 1u] = (u8)((p >> 8)  & 0xffu);
            row_rgb[x * 3u + 2u] = (u8)(p & 0xffu);
        }
        sys_write((int)fd, row_rgb, sizeof(row_rgb));
    }
    sys_close((int)fd);
}

/* ---- Build 88-bit hex scan_mask matching analog_menu.c (11 bands x 8 channels) ---- */
static void update_scan_mask_hex(void)
{
    static const char H[] = "0123456789abcdef";
    /* analog_menu.c checks bit (b*8 + c) from LSB of the hex string (22 hex digits = 88 bits) */
    for (int nib = 21; nib >= 0; nib--) {
        u32 v = 0;
        for (int k = 0; k < 4; k++) {
            int bit = nib * 4 + k;
            int b = bit / 8;
            int c = bit % 8;
            if (b < 11 && c < 8 && g_scan_hit[b][c]) v |= (1u << k);
        }
        g_scan_mask_hex[21 - nib] = H[v & 0xfu];
    }
    g_scan_mask_hex[22] = 0;
}

/* ---- Background status worker: keeps sysfs thermal read + /data rename off RT paths ---- */
static u8           g_aux_stack[32768u] __attribute__((aligned(16)));
static volatile int g_aux_ok      = 0;
static volatile u32 g_aux_seq     = 0u;
static volatile u32 g_aux_pending = 0u;
static volatile s32 g_aux_link    = 0;
static volatile s32 g_aux_dbm     = -110;
static volatile u32 g_aux_frames  = 0u;
static volatile u32 g_aux_uptime  = 0u;

static volatile u32   g_bb_band           = 4u;
static volatile u32   g_bb_ch             = 5u;
/* O05: publish the committed channel so analog.status (tuned_band/tuned_ch, which the
 * menu adopts on open) matches it even before the next stream epoch stores g_bb_*. */
#define PUBLISH_TUNED_CH() do { \
        __atomic_store_n(&g_bb_band, cur_band, __ATOMIC_RELAXED); \
        __atomic_store_n(&g_bb_ch,   cur_ch,   __ATOMIC_RELAXED); \
    } while (0)

/* Live decoder numbers for analog.status (the menu's LIVE STATS and ANTENNA rows), set once per perf window. */
static volatile u32 g_st_dec_us = 0u, g_st_conc_pct = 0u, g_st_fp16 = 0u, g_st_chain = 0u, g_st_dual_fb = 0u;
static volatile u32 g_st_valid = 0u;
static volatile u32 g_st_run = 0u;   /* ant_chain_name() index + 1 of the running stream request, 0 = none yet */
static const char *bw_note(void);
static volatile s32 g_st_carrier_khz = 0; /* the transmitter beside the tuned channel; means something while on_time > 0 */
static volatile u32 g_st_freezes = 0u, g_st_freeze_max = 0u;   /* n3_freeze.h: since the daemon started */

static void write_analog_status_now(int link, s32 signal_db, u32 frames, u32 uptime_s)
{
    char buf[928], *p = buf;
    s32 tc = read_soc_temp_c();
    int rf_hk = __atomic_load_n(&g_rf_hooked, __ATOMIC_RELAXED);
    p = buf_str(p, "link=");      p = buf_u64(p, (u64)(link ? 1 : 0)); p = buf_str(p, "\n");
    p = buf_str(p, "armed=0\n");
    p = buf_str(p, "signal_db="); p = buf_s64(p, signal_db);           p = buf_str(p, "\n");
    p = buf_str(p, "temp_c=");    p = buf_s64(p, tc);                  p = buf_str(p, "\n");
    p = buf_str(p, "frames=");    p = buf_u64(p, frames);              p = buf_str(p, "\n");
    p = buf_str(p, "uptime_s=");  p = buf_u64(p, uptime_s);            p = buf_str(p, "\n");
    p = buf_str(p, "usb_halt_clears="); p = buf_u64(p, (u64)g_usb_halt_clears); p = buf_str(p, "\n");
    p = buf_str(p, "die=");       p = buf_str(p, rf_hk ? "Sparrow2-Analog-RX\n" : "Stock-O4-Digital\n");
    p = buf_str(p, "air_model=Sparrow2-Internal-SDR\n");
    p = buf_str(p, "air_sw=");    p = buf_str(p, rf_hk ? "s2-volatile-rx\n" : "stock-o4\n");
    p = buf_str(p, "air_hw=Sparrow2-RXDFE\n");
    p = buf_str(p, "scan_mask="); p = buf_str(p, g_scan_mask_hex);     p = buf_str(p, "\n");
    p = buf_str(p, "tuned_band="); p = buf_u64(p, __atomic_load_n(&g_bb_band, __ATOMIC_RELAXED)); p = buf_str(p, "\n");
    p = buf_str(p, "tuned_ch=");   p = buf_u64(p, __atomic_load_n(&g_bb_ch, __ATOMIC_RELAXED));   p = buf_str(p, "\n");
    p = buf_str(p, "version=" ANALG3N_VERSION "\n");
    const u32 run = __atomic_load_n(&g_st_run, __ATOMIC_RELAXED);
    const char *const ant_now = ant_chain_name(run ? run - 1u : __atomic_load_n(&g_st_chain, __ATOMIC_RELAXED));
    if (rf_hk) {   /* what runs, and why it is not what was picked: the menu's Bandwidth and Antenna rows */
        p = buf_str(p, "bw=");      p = buf_str(p, g_rf_bw == 5u ? "20\n" : "10\n");
        p = buf_str(p, "bw_note="); p = buf_str(p, bw_note()); p = buf_str(p, "\n");
    }
    if (run && !__atomic_load_n(&g_st_valid, __ATOMIC_RELAXED)) {   /* before the first perf window (~2 s) */
        p = buf_str(p, "ant_active="); p = buf_str(p, ant_now); p = buf_str(p, "\n");
    }
    if (__atomic_load_n(&g_st_valid, __ATOMIC_RELAXED)) {
        const u32 on_time = __atomic_load_n(&g_st_on_time, __ATOMIC_RELAXED);
        p = buf_str(p, "hsync_on_time="); p = buf_u64(p, on_time); p = buf_str(p, "\n");
        if (on_time) {
            p = buf_str(p, "carrier_khz="); p = buf_s64(p, __atomic_load_n(&g_st_carrier_khz, __ATOMIC_RELAXED)); p = buf_str(p, "\n");
        }
        p = buf_str(p, "fps=");        p = buf_u64(p, (u64)g_live_fps);                                        p = buf_str(p, "\n");
        p = buf_str(p, "dec_us=");     p = buf_u64(p, (u64)__atomic_load_n(&g_st_dec_us, __ATOMIC_RELAXED));   p = buf_str(p, "\n");
        p = buf_str(p, "conc_pct=");   p = buf_u64(p, (u64)__atomic_load_n(&g_st_conc_pct, __ATOMIC_RELAXED)); p = buf_str(p, "\n");
        p = buf_str(p, "fp16=");       p = buf_u64(p, (u64)__atomic_load_n(&g_st_fp16, __ATOMIC_RELAXED));    p = buf_str(p, "\n");
        p = buf_str(p, "ant_active="); p = buf_str(p, ant_now); p = buf_str(p, "\n");
        p = buf_str(p, "dual_fallback="); p = buf_u64(p, (u64)__atomic_load_n(&g_st_dual_fb, __ATOMIC_RELAXED)); p = buf_str(p, "\n");
        p = buf_str(p, "rt_drops=");      p = buf_u64(p, (u64)__atomic_load_n(&g_rt_drops, __ATOMIC_RELAXED)); p = buf_str(p, "\n");
        p = buf_str(p, "freezes=");       p = buf_u64(p, (u64)__atomic_load_n(&g_st_freezes, __ATOMIC_RELAXED)); p = buf_str(p, "\n");
        p = buf_str(p, "freeze_max_ms="); p = buf_u64(p, (u64)__atomic_load_n(&g_st_freeze_max, __ATOMIC_RELAXED)); p = buf_str(p, "\n");
    }
    write_file_atomic(PATH_ANALOG_TMP, PATH_ANALOG_ST, buf, (size_t)(p - buf));
}

static void write_analog_status(int link, s32 signal_db, u32 frames, u32 uptime_s)
{
    if (!__atomic_load_n(&g_aux_ok, __ATOMIC_ACQUIRE)) {
        write_analog_status_now(link, signal_db, frames, uptime_s);
        return;
    }
    __atomic_store_n(&g_aux_link,   link,      __ATOMIC_RELAXED);
    __atomic_store_n(&g_aux_dbm,    signal_db, __ATOMIC_RELAXED);
    __atomic_store_n(&g_aux_frames, frames,    __ATOMIC_RELAXED);
    __atomic_store_n(&g_aux_uptime, uptime_s,  __ATOMIC_RELAXED);
    __atomic_store_n(&g_aux_pending, 1u, __ATOMIC_RELEASE);
    aux_kick();
}

/* Keep the memory the video needs in RAM: a page that was thrown out is read back from the disk while the
 * video thread waits. Only pages that are in use are locked. Locking everything up front took 22 MB on
 * analog-n3, and the goggles died in that test (a7239d4). The buffers of the spectrum page and
 * the capture command stay unlocked, also while they are in use. */
static void lock_hot_memory(void)
{
    const s64 rc = sc6(SYS_mlockall, MCL_CURRENT | MCL_ONFAULT, 0, 0, 0, 0, 0);
#define UNLOCK(buf) do { \
        const u64 from = ((u64)&(buf) + 4095u) & ~4095ULL, to = ((u64)&(buf) + sizeof(buf)) & ~4095ULL; \
        if (to > from) sc6(SYS_munlock, from, to - from, 0, 0, 0, 0); \
    } while (0)
    UNLOCK(g_canvas);
    UNLOCK(g_iq_buf);
#undef UNLOCK
    char m[64], *mp = m;
    mp = buf_str(mp, "[mem] lock rc="); mp = buf_s64(mp, rc); *mp++ = '\n';
    log_write(1, m, (size_t)(mp - m));
}

/* Copy "<key>   123 kB" from /proc/self/status as " <key>123kB". */
static char *mem_field(char *out, const char *st, const char *key)
{
    while (*st && !starts_with(st, key)) {
        while (*st && *st != '\n') st++;
        if (*st) st++;
    }
    if (!*st) return out;
    *out++ = ' ';
    for (int i = 0; i < 40 && *st && *st != '\n'; st++) {
        if (*st != ' ' && *st != '\t') { *out++ = *st; i++; }
    }
    return out;
}

/* Once a minute, aux_worker_main only: how much memory is locked, and how slow the log was. */
static void log_mem_line(void)
{
    char st[2048], m[256], *mp = m;
    s64 n = 0;
    const s64 fd = sys_open("/proc/self/status", O_RDONLY, 0);
    if (fd >= 0) {
        n = sys_read((int)fd, st, sizeof(st) - 1u);
        sys_close((int)fd);
    }
    st[n > 0 ? n : 0] = 0;
    mp = buf_str(mp, "[mem]");
    mp = mem_field(mp, st, "VmRSS:");
    mp = mem_field(mp, st, "VmLck:");
    mp = buf_str(mp, " log_max_ms="); mp = buf_u64(mp, g_log_max_us / 1000ULL);
    mp = buf_str(mp, " log_drops=");
    mp = buf_u64(mp, (u64)__atomic_load_n(&g_log_video.drops, __ATOMIC_RELAXED) +
                     (u64)__atomic_load_n(&g_log_usb.drops, __ATOMIC_RELAXED));
    *mp++ = '\n';
    log_write(1, m, (size_t)(mp - m));
    g_log_max_us = 0ULL;
}

static void aux_worker_main(void)
{
    sc6(SYS_setpriority, 0, 0, (u64)(s64)4, 0, 0, 0); /* background: never preempt USB3/demod */
    u64 mem_us = now_us();
    for (;;) {
        /* Read before looking for work: work that arrives later changes it, and the wait returns at once. */
        const u32 seq = __atomic_load_n(&g_aux_seq, __ATOMIC_ACQUIRE);
        log_drain(&g_log_video);
        log_drain(&g_log_usb);
        if (__atomic_exchange_n(&g_aux_pending, 0u, __ATOMIC_ACQ_REL)) {
            write_analog_status_now(__atomic_load_n(&g_aux_link,   __ATOMIC_RELAXED),
                                    __atomic_load_n(&g_aux_dbm,    __ATOMIC_RELAXED),
                                    __atomic_load_n(&g_aux_frames, __ATOMIC_RELAXED),
                                    __atomic_load_n(&g_aux_uptime, __ATOMIC_RELAXED));
        }
        if (now_us() - mem_us >= 60000000ULL) {
            mem_us = now_us();
            log_mem_line();
        }
        sc6(SYS_futex, (u64)&g_aux_seq, (u64)FUTEX_WAIT_PRIVATE, (u64)seq, 0, 0, 0);
    }
}

/* ---- Process raw auto-shifted int8 I/Q field 100% on E3T Cortex-A55 (ZERO M7 FM math!) ---- */
static u32 g_nolock_streak = 0;
static u32 g_poor_streak   = 0;
static volatile s32 g_rf_gain_mode = 0;  /* 0=AUTO, 1=LOW, 2=MED, 3=HIGH, 4=MAX, 100..113=exact idx */
static volatile s32 g_rf_gain_idx  = 12; /* 0..13 (12 = stock 0 dB: r21=0x7c, r25=0x16) */
static int          g_rfic_gain_unsupported = 0; /* N3: tpls=0 rb=0x0000 -> disable no-op USB AGC stalls */
static struct n3_agc g_agc;
static int g_gain_v2;   /* 1 = the gain travels with every stream request (ODJI_CAP_GAIN_V2) */

/* a2 of a stream request. 0 is what every hook before ODJI_CAP_GAIN_V2 has always been sent. */
static u32 gain_word(void) { return g_gain_v2 ? n3_gain_pack(g_rf_gain_idx) : 0u; }

static void apply_rf_gain_idx_ex(int fd, s32 idx, int force)
{
    if (g_rfic_gain_unsupported) return;
    if (idx < 0) idx = 0;
    if (idx > 13) idx = 13;
    /* OpenGoggles e9cc748: suppress repeated same-value writes, except after a tune
     * or a radio reset, where the radio's copy of the gain is no longer ours. */
    if (idx == g_rf_gain_idx && !force) return;
    if (g_gain_v2 && !force) {   /* the next stream request carries it: no USB round trip, no lost epoch */
        g_rf_gain_idx = idx;
        char gbuf[96], *gp = gbuf;
        gp = buf_str(gp, "[sdr] HW RFIC gain -> idx="); gp = buf_u64(gp, (u64)idx);
        gp = buf_str(gp, " r25=0x"); gp = buf_hex16(gp, n3_gain_code(idx));
        gp = buf_str(gp, " in-band\n");
        log_write(1, gbuf, (size_t)(gp - gbuf));
        return;
    }
    if (fd >= 0) {
        struct odji_rsp rsp;
        u32 res[4] = {0};
        if (s2_cmd(fd, CMD_SET_RX_GAIN, g_gain_v2 ? n3_gain_usb_arg(idx) : (u32)idx, 0u, 0u, 0u,
                   &rsp, res, sizeof(res), 1000) == 0) {
            g_rf_gain_idx = idx;
            if (res[2] == 0u && res[3] == 0u) {
                g_rfic_gain_unsupported = 1; /* N3 has no G3 RFIC gain table; stop no-op AGC writes */
            }
            char lbuf[128], *lp = lbuf;
            lp = buf_str(lp, "[sdr] HW RFIC gain -> idx="); lp = buf_u64(lp, (u64)idx);
            lp = buf_str(lp, " r21=0x"); lp = buf_hex16(lp, res[0]);
            lp = buf_str(lp, " r25=0x"); lp = buf_hex16(lp, res[1]);
            lp = buf_str(lp, " tpls=");  lp = buf_u64(lp, res[2]);
            lp = buf_str(lp, " rb=0x");  lp = buf_hex16(lp, res[3]);
            *lp++ = '\n';
            log_write(1, lbuf, (size_t)(lp - lbuf));
        }
    }
}
static void apply_rf_gain_idx(int fd, s32 idx) { apply_rf_gain_idx_ex(fd, idx, 0); }
/* Re-apply the current gain after a tune or reset (audit P0-7: the plain call
 * returned early because the index had not changed, so the gain was lost). */
static void reapply_rf_gain(int fd) { apply_rf_gain_idx_ex(fd, g_rf_gain_idx, 1); }

static int g_pol_locked    = 0;
static u64 g_last_good_us  = 0;
static s32 g_ant_scores[4] = { -1000, -1000, -1000, -1000 };
static volatile u32 g_ant_probe_rem = 1u; /* Single 4 ms 4-chain blitz probe on fresh lock */
/* OpenGoggles e9cc748: Frozen-scan guard against diversity probe/AGC spin loops */
static u64 g_div_stale_until_us = 0;
static u32 g_div_stale_cnt      = 0;
static u32 g_div_prev_res[8]    = {0};
static int div_res_eq(const u32 *a, const u32 *b, u32 n)
{
    for (u32 i = 0u; i < n; i++) if (a[i] != b[i]) return 0;
    return 1;
}
static void div_res_copy(u32 *d, const u32 *s, u32 n)
{
    for (u32 i = 0u; i < n; i++) d[i] = s[i];
}
/* DUAL (0x0c) stuck in dup=1 even after the bw re-clock: the 16 B/sample MRC loop runs below
 * real time on the M7 (measured ~6-11 overruns per 82 ms epoch, usb_ms ~120), so every field
 * has a 3 ms hole and lock never holds (black/white flashes, torn frames). Use the best
 * single chain (AUTO) instead until the antenna setting or analog mode is changed. */
static int g_dual_fallback = 0;
/* DUAL dropped the radio off USB: stay on one antenna (across re-entry too) until the user
 * actually changes the antenna setting. */
static int g_dual_crashed = 0;
/* Antenna setting: 0 AUTO, 1 ANT2, 2 ANT3, 3 RX0, 4 RX1, 5 DUAL = ANT2 + ANT3 combined, 6 QUAD = all 4 chains, the
 * default. DUAL costs the CP no more than one antenna, and it rides through spells where either antenna alone fails
 * (AR section 28); QUAD adds RX0 and RX1 (AR section 37.4). The setting is never overwritten by a fallback:
 * ant_in_use() maps it to what can run now, so 10 MHz after a 20 MHz start brings QUAD (or DUAL) back. */
#define ANT_DUAL    5u
#define ANT_QUAD    6u
#define ANT_DEFAULT ANT_QUAD
/* 20 MHz combines antennas with a hook that can (ODJI_CAP_MRC4_30M, as I/Q), unless no_bw5_multi. */
static int bw5_multi_on(void)
{
    const u32 need = ODJI_CAP_MRC4_30M | ODJI_CAP_IQ_MRC;
    return g_rf_bw == 5u && g_bw5_multi && (g_hook_caps & need) == need &&
           __atomic_load_n(&g_cp_ready, __ATOMIC_ACQUIRE);
}
static int ant_iq_on(void);
/* What DUAL and QUAD run as at 20 MHz. The mask there is always 0x0f, every chain L1C runs (0x0c is refused): DUAL is
 * two antennas when RX0 and RX1 can be left out (ant_iq_on), or when L1C runs only two; else it is all four. AUTO when
 * they cannot be combined. In aligned path modes that is 8 bytes a sample, 245.76 MB/s, as with one antenna; 16 bytes
 * (mixed modes) would lap the ring, and the hook refuses them. */
static u32 bw5_ant(u32 ant)
{
    if (!bw5_multi_on() || g_dual_fallback || g_quad_pa_fallback) return 0u;
    return !g_tune_quad4r || (ant == ANT_DUAL && ant_iq_on()) ? ANT_DUAL : ANT_QUAD;
}
/* The setting as it can run now. DUAL becomes AUTO after its fallback; at 20 MHz bw5_ant() decides, and an older hook
 * refuses two antennas there (0xe0000006). QUAD runs at 10 MHz when the hook advertises ODJI_CAP_QUAD, else DUAL. */
static u32 ant_in_use(u32 ant)
{
    if (ant >= ANT_DUAL && g_rf_bw == 5u) return bw5_ant(ant);
    if (ant == ANT_QUAD) {
        if (g_dual_fallback) return 0u;
        /* The hook streams QUAD only through the CP at full rate: 0xe0000006 for B/W FAST or without the CP.
         * Chains in different path modes (g_quad_pa_fallback): DUAL. */
        const int quad_ok = (g_hook_caps & ODJI_CAP_QUAD) && g_video_mode != 1 && !g_quad_pa_fallback &&
                            __atomic_load_n(&g_cp_ready, __ATOMIC_ACQUIRE);
        return quad_ok ? ANT_QUAD : ANT_DUAL;
    }
    return (ant >= ANT_DUAL && g_dual_fallback) ? 0u : ant;
}
/* DUAL, AUTO and single antennas on QUAD's path: L1C runs all 4 chains, the request is QUAD's (mask 0x0f, int8 I/Q) and
 * names the chains that the hook leaves out (FM_FLG_DROP_SHIFT). The picture then comes from n3_iq_dc.h, which follows
 * the DC steps of the radio (one a ms) sample by sample. The CP's own detector takes one DC value for 512 samples: a
 * step inside them leaves up to 33 us of a line too bright or too dark (docs/ANALOG_RESEARCH.md section 41.1). Switching
 * between the settings changes only the request: no retune, no new DMA start.
 * Needs a hook with ODJI_CAP_CHAIN_DROP and a CPU with FP16. Everything runs as before without them, with no_ant_iq or
 * no_iq_dc, in B/W FAST at 10 MHz, on a radio with 2 chains, in mixed path modes, and after a fallback.
 * g_ant_iq_off: the ring for it was refused, or the radio left USB with it. Until a new channel, antenna or start. */
static int g_ant_iq_off;
static int ant_iq_ok(void)
{
    const u32 need = ODJI_CAP_QUAD | ODJI_CAP_IQ_MRC | ODJI_CAP_CHAIN_DROP;
    if (g_no_ant_iq || g_ant_iq_off || g_dual_fallback || (g_hook_caps & need) != need) return 0;
    if (g_rf_bw == 5u) return bw5_multi_on();
    return g_rf_bw == 4u && g_iq_dc && g_video_mode != 1 && __atomic_load_n(&g_cp_ready, __ATOMIC_ACQUIRE);
}
/* ... and L1C has the 4 chains now. */
static int ant_iq_on(void) { return g_tune_quad4r && !g_quad_pa_fallback && ant_iq_ok(); }
/* Chains to leave out for what ant_chain_name() calls `chain` (ring order RX0, RX1, ANT2, ANT3); 0 = QUAD. */
static u32 ant_drop_mask(u32 chain)
{
    static const u8 run[5] = { 0x4u, 0x8u, 0x1u, 0x2u, 0xcu };   /* ANT2, ANT3, RX0, RX1, DUAL */
    return chain < 5u ? 0x0fu & ~(u32)run[chain] : 0u;
}
/* QUAD at 10 MHz asks for L1C's 4 RX chains, and so does every setting that runs on QUAD's path (ant_iq_ok). Once L1C
 * is in 4R during a 10 MHz session, keep 4R latched on: live-verified on N3 that tearing down 4R -> 2R on a mid-session retune halts L1C (0xc001 stops). Keeping 4R
 * latched keeps the AP hook's g_l1c_4r ring at 0x73280000..0x73309fff (above L1C's 4R buffers 0x73200000..0x73277fff),
 * so QUAD, DUAL and AUTO all run with zero SHARERAM overlap and instant switching.
 * At 20 MHz the first tune after a radio setup fixes the number of chains (4 when they can be combined), and no
 * later tune changes it in either direction: 4R -> 2R is known to stop L1C, 2R -> 4R at 20 MHz was never tried. */
static u32 quad4r_wanted(void)
{
    if (g_rf_bw == 5u) {
        if (!g_radio_new) return g_tune_quad4r;
        return bw5_multi_on() && !g_dual_fallback ? 1u : 0u;
    }
    if (g_rf_bw != 4u || !(g_hook_caps & ODJI_CAP_QUAD)) return 0u;
    return (g_tune_quad4r || ant_in_use(g_ant_set) == ANT_QUAD || ant_iq_ok()) ? 1u : 0u;
}
/* The 4R request word (L1C DTCM 0x7124fff4: cleared at every radio boot, written by the hook before each tune).
 * Not 0 = the last tune of this radio boot asked for 4 chains. Asked only of hooks that take 4R at 20 MHz. */
static int radio_runs_4r(int fd)
{
    struct odji_rsp rsp;
    u32 q4 = 0u;
    return (g_hook_caps & ODJI_CAP_MRC4_30M) &&
           s2_cmd(fd, CMD_R32, 0x7124fff4u, 1u, 0, 0, &rsp, &q4, 4u, 500) == 0 && rsp.len >= 4u && q4 - 1u < 3u;
}
/* Why the running bandwidth or number of antennas is not what was picked, for analog.status (bw_note=): one word,
 * "ok" when it is. n3_menu.h knows the same words. */
static const char *bw_note(void)
{
    if (g_rf_bw != 5u) return g_bw_note;
    if (g_bw5_drop) return "refused";                    /* 10 MHz follows with the reset */
    if (g_ant_set < ANT_DUAL) return "ok";
    const u32 run = bw5_ant(g_ant_set);
    if (run == g_ant_set) return "ok";
    if (run == 0u) return bw5_multi_on() ? "ant_refused" : "one_antenna";
    return run == ANT_QUAD ? "four_antennas" : "two_antennas";
}
static int quad_pa_read_chain(int fd, u32 ant, u32 w[PA_WORDS], u32 *res_valid)
{
    struct odji_rsp rsp;
    u32 res9[9] = {0};
    if (s2_cmd(fd, CMD_R32, PA_TABLE(ant), PA_TABLE_WORDS, 0, 0, &rsp, w, PA_TABLE_WORDS * 4u, 500) != 0 ||
        rsp.len < PA_TABLE_WORDS * 4u)
        return -1;
    if (s2_cmd(fd, CMD_R32, PA_RESULT(ant), 9u, 0, 0, &rsp, res9, sizeof(res9), 500) != 0 ||
        rsp.len < sizeof(res9))
        return -1;
    for (u32 i = 0u; i < PA_WORDS - PA_TABLE_WORDS; i++) w[PA_TABLE_WORDS + i] = res9[i];
    if (res_valid) *res_valid = res9[8];
    return 0;
}
/* Write words [from, to) last-word first (taps before mode, matching sdr/n3_path_align.h pa_put). */
static void quad_pa_write_words(int fd, u32 ant, const u32 w[PA_WORDS], u32 from, u32 to)
{
    struct odji_rsp rsp;
    u32 rb = 0u;
    for (u32 i = to; i-- > from; ) {
        (void)s2_cmd(fd, CMD_W32, pa_addr(ant, i), w[i], 0, 0, &rsp, &rb, 4u, 500);
    }
}
static int quad_pa_holds(int fd, u32 ant, const u32 w[PA_WORDS], u32 from, u32 to)
{
    u32 cur[PA_WORDS] = {0};
    if (quad_pa_read_chain(fd, ant, cur, NULL) != 0) return 0;
    for (u32 i = from; i < to; i++) {
        if (cur[i] != w[i]) return 0;
    }
    return 1;
}
/* Before CMD_TUNE_5G for a QUAD4R tune, or any 20 MHz tune that may combine antennas: align the chains L1C runs (pa_chains) to
 * path mode 2 if they landed on mixed modes (2 vs 3) at radio boot. Plans all mode-3 chains before writing any; rolls
 * back on readback mismatch.
 * Returns 1 when chains moved, PA_ALIGN_UNSET when the table holds no modes yet (n3_tune_and_clock checks
 * again after the tune, issue 62), else 0. */
static int quad_path_align(int fd)
{
    struct odji_rsp rsp;
    u32 tab[4] = {0};
    for (u32 i = 0u; i < 4u; i++) {
        if (s2_cmd(fd, CMD_R32, PA_TABLE(i), 1u, 0, 0, &rsp, &tab[i], 4u, 500) != 0 || rsp.len < 4u) return 0;
    }
    const u32 chains = pa_chains();
    u32 run_tab[4];
    for (u32 i = 0u; i < 4u; i++) run_tab[i] = (chains >> i) & 1u ? tab[i] : 0u;   /* 0: no mode, not judged */
    const int populated = quad_path_modes_populated(run_tab);
    if (!populated || quad_path_modes_aligned(run_tab)) {
        char lb[96], *lp = lb;
        lp = buf_str(lp, populated ? "[quad] path modes aligned (m0..m3=" : "[quad] path modes not set yet (m0..m3=");
        for (u32 i = 0u; i < 4u; i++) {
            if (i > 0u) *lp++ = ',';
            lp = buf_s64(lp, (s64)((tab[i] >> 16) & 0xffu));
        }
        lp = buf_str(lp, ")\n");
        out_str(lb);
        return populated ? 0 : PA_ALIGN_UNSET;
    }
    u32 old_w[4][PA_WORDS], now_w[4][PA_WORDS];
    u32 want_mask = 0u;
    for (u32 i = 0u; i < 4u; i++) {
        const u32 m = (run_tab[i] >> 16) & 0xffu;
        if (m != 3u) continue;
        u32 res_valid = 0u;
        if (quad_pa_read_chain(fd, i, old_w[i], &res_valid) != 0) return 0;
        const u32 code = quad_pa_plan_one(old_w[i], res_valid, now_w[i]);
        if (code != PA_MOVED) {
            char lb[96], *lp = lb;
            lp = buf_str(lp, "[quad] path align refused ant=");
            lp = buf_u64(lp, i);
            lp = buf_str(lp, " code=");
            lp = buf_u64(lp, code);
            lp = buf_str(lp, "\n");
            out_str(lb);
            return 0;
        }
        want_mask |= (1u << i);
    }
    if (!want_mask) return 0;
    u32 written_mask = 0u;
    for (u32 i = 0u; i < 4u; i++) {
        if (!(want_mask & (1u << i))) continue;
        quad_pa_write_words(fd, i, now_w[i], 0u, PA_WORDS);
        if (!quad_pa_holds(fd, i, now_w[i], 0u, PA_WORDS)) {
            written_mask |= (1u << i);
            for (u32 j = 0u; j < 4u; j++) {
                if (written_mask & (1u << j)) quad_pa_write_words(fd, j, old_w[j], 0u, PA_WORDS);
            }
            char lb[96], *lp = lb;
            lp = buf_str(lp, "[quad] path align write failed ant=");
            lp = buf_u64(lp, i);
            lp = buf_str(lp, ", rolled back\n");
            out_str(lb);
            return 0;
        }
        written_mask |= (1u << i);
    }
    for (u32 i = 0u; i < 4u; i++) {
        if (!(written_mask & (1u << i))) continue;
        for (u32 k = 0u; k < PA_WORDS; k++) {
            g_quad_pa_old[i][k] = old_w[i][k];
            g_quad_pa_now[i][k] = now_w[i][k];
        }
    }
    g_quad_pa_moved_mask |= written_mask;
    char lb[112], *lp = lb;
    lp = buf_str(lp, "[quad] aligned path modes 3->2 (mask=0x");
    *lp++ = "0123456789abcdef"[written_mask & 0xfu];
    lp = buf_str(lp, ", was m0..m3=");
    for (u32 i = 0u; i < 4u; i++) {
        if (i > 0u) *lp++ = ',';
        lp = buf_s64(lp, (s64)((tab[i] >> 16) & 0xffu));
    }
    lp = buf_str(lp, ")\n");
    out_str(lb);
    return 1;
}
/* Restore any chains moved by quad_path_align() before handing Sparrow2 back to stock DJI digital. */
static void quad_path_align_restore(int fd)
{
    if (fd >= 0 && g_quad_pa_moved_mask) {
        for (u32 i = 0u; i < 4u; i++) {
            if (!(g_quad_pa_moved_mask & (1u << i))) continue;
            if (quad_pa_holds(fd, i, g_quad_pa_now[i], 0u, PA_TABLE_WORDS))
                quad_pa_write_words(fd, i, g_quad_pa_old[i], 0u, PA_TABLE_WORDS);
            if (quad_pa_holds(fd, i, g_quad_pa_now[i], PA_TABLE_WORDS, PA_WORDS))
                quad_pa_write_words(fd, i, g_quad_pa_old[i], PA_TABLE_WORDS, PA_WORDS);
        }
    }
    g_quad_pa_moved_mask = 0u;
}
/* Before the first QUAD stream request of a tune: word 0 of PA_TABLE(0..3) over CMD_R32 (radio RAM, never the
 * L1C ITCM). Running chains in different path modes: g_quad_pa_fallback, so ant_in_use() runs QUAD as DUAL, or at
 * 20 MHz one antenna. A failed read keeps QUAD (fail-open). Reads only, no radio write. */
static void quad_path_mode_check(int fd)
{
    struct odji_rsp rsp;
    u32 tab[4];
    g_quad_pa_checked = 1;
    for (u32 i = 0u; i < 4u; i++) {
        tab[i] = 0u;
        if (s2_cmd(fd, CMD_R32, PA_TABLE(i), 1u, 0, 0, &rsp, &tab[i], 4u, 500) != 0 || rsp.len < 4u) {
            out_str("[quad] path mode read failed, keeping QUAD4R\n");
            return;
        }
    }
    u32 run_tab[4];
    for (u32 i = 0u; i < 4u; i++) run_tab[i] = (pa_chains() >> i) & 1u ? tab[i] : 0u;
    if (quad_path_modes_aligned(run_tab)) return;
    g_quad_pa_fallback = 1;
    char lb[96], *lp = lb;
    lp = buf_str(lp, "[quad] path mode mismatch (m0..m3=");
    for (u32 i = 0u; i < 4u; i++) {
        if (i > 0u) *lp++ = ',';
        lp = buf_s64(lp, (s64)((tab[i] >> 16) & 0xffu));
    }
    lp = buf_str(lp, g_rf_bw == 5u ? "), one antenna at 20 MHz\n" : g_ant_set == ANT_QUAD ? "), falling back to DUAL\n"
                                   : "), this antenna setting on the CP detector\n");
    out_str(lb);
}
/* 10 MHz QUAD4R refused at a cold start for its ring rate (stream site 5, 0xe0000006): the hook probes the rate and
 * found something other than 15.36 MSPS at 8 B a sample (meas ~206,489). ~412,978 is the 16 B ring of chains in mixed
 * path modes, 0 a ring that does not flow. A retune in place aligns the path modes again (quad_path_align) and re-arms
 * the DMA cold, so retune up to QUAD_RATE_RETRIES times in a row (a good epoch resets the count), then fall back to
 * one antenna (g_dual_fallback). 0 = not this case, 1 = retune now, 2 = fall back. bw=5 has its own branch.
 * The "7.68 MSPS" starts of older hooks (meas ~206k, 488 samples a line, hsync 0 %) were this 8 B ring, read at 16 B. */
#define QUAD_RATE_RETRIES 2u
static int quad_rate_action(u32 site, s64 rc, u32 sel_ant, u32 rf_bw, u32 tries)
{
    if (site != 5u || (u32)rc != 0xe0000006u || sel_ant != ANT_QUAD || rf_bw == 5u) return 0;
    return (tries < QUAD_RATE_RETRIES) ? 1 : 2;
}
static volatile u32 g_ant_probe_idx = 0u;

/* 20 MHz: the same check before the first request of a tune on several antennas. Mixed modes that could not be aligned
 * go to one antenna at once: the hook would refuse the ring, and a retune would not change it. */
static void bw5_path_check(int fd, u32 ant)
{
    if (g_rf_bw != 5u || g_quad_pa_checked || (ant_in_use(ant) < ANT_DUAL && !ant_iq_on())) return;
    quad_path_mode_check(fd);
    if (ant >= ANT_DUAL && ant_in_use(ant) == 0u) { g_ant_probe_idx = 0u; g_ant_probe_rem = 1u; }
}

/* 20 MHz: a cold start that the hook refused for its ring rate (stream site 5, 0xe0000006; measured rate at
 * 0x6118001c). The hook stopped its DMA, so nothing streams until something is done:
 *   1. retune in place, up to BW5_RETUNES times: it aligns the path modes again and re-arms cold;
 *   2. several antennas with a picture before: one antenna, still at 20 MHz, on the chains L1C runs, because a reset takes
 *      the picture away for longer. Before the first picture step 3 comes at once: 20 MHz is only the default, and all
 *      antennas at 10 MHz are worth more than one at 20. Not QUAD -> DUAL: with 4 chains running
 *      DUAL would be the same request (mask 0x0f), and going back to 2 chains stops L1C;
 *   3. 10 MHz, through a radio reset. The bandwidth never changes on the running radio (g_bw5_drop).
 * Under a bound UI (guarded) step 3 is asked for, not done: run_rf_switch hands it to the launcher, and ends the
 * session after GUARD_RESET_WAIT_US if nobody takes the UI down. A start that has used all its radio setups ends.
 * tries: refusals answered with a retune; 0 again after step 2 and after BW5_GOOD_US without a refusal. So a row of
 * refusals is at most 3 with several antennas and 3 with one, with 2 + 2 retunes, and then one reset. */
#define BW5_RETUNES 2u
#define BW5_GOOD_US 10000000ULL
enum { BW5_NONE, BW5_RETUNE, BW5_ONE_ANT, BW5_RESET_10, BW5_ASK_RESET_10, BW5_END };
static u64 g_bw5_refused_us;   /* the last refusal */
static int bw5_ladder(u32 rf_bw, u32 site, s64 rc, u32 sel_ant, u32 tries, int in_flight, int guarded, u32 setups,
                      u32 setups_max)
{
    if (rf_bw != 5u || site != 5u || (u32)rc != 0xe0000006u) return BW5_NONE;
    if (tries < BW5_RETUNES) return BW5_RETUNE;
    if (sel_ant >= ANT_DUAL && (in_flight || setups >= setups_max)) return BW5_ONE_ANT;
    if (!in_flight && setups >= setups_max) return BW5_END;
    return guarded ? BW5_ASK_RESET_10 : BW5_RESET_10;
}
static const char *ant_count_text(u32 sel_ant)
{
    return sel_ant == ANT_QUAD ? "4 antennas" : sel_ant == ANT_DUAL ? "2 antennas" : "1 antenna";
}
static u32 ring_rate_word(int fd)   /* the hook's last rate probe: ring words a CPU cycle, Q20 */
{
    struct odji_rsp rsp;
    u32 meas = 0u;
    return s2_cmd(fd, CMD_R32, 0x6118001cu, 1u, 0, 0, &rsp, &meas, 4u, 500) == 0 && rsp.len >= 4u ? meas : 0u;
}
/* Once a tune at 20 MHz: what streams. ~412978 with dup=0 is 30.72 MSPS at 8 B a sample; with dup=1 the same word
 * would be 15.36 MSPS at 16 B. */
static void bw5_log_start(int fd, u32 sel_ant, u32 dup)
{
    char lb[128], *lp = lb;
    lp = buf_str(lp, "[sdr] 20 MHz: streaming on ");
    lp = buf_str(lp, ant_count_text(sel_ant));
    lp = buf_str(lp, ", ring rate meas=");
    lp = buf_u64(lp, ring_rate_word(fd));
    lp = buf_str(lp, " dup=");
    lp = buf_u64(lp, dup);
    *lp++ = '\n'; *lp = 0;
    out_str(lb);
}
static void bw5_log(u32 sel_ant, u32 meas, int act)
{
    static const char *const what[] = {
        "", " -> retune in place", " -> one antenna, still 20 MHz", " -> radio reset, then 10 MHz",
        " -> asking for a radio reset, then 10 MHz", " -> no radio setups left, ending Analog" };
    char lb[160], *lp = lb;
    lp = buf_str(lp, "[sdr] 20 MHz: ring rate refused (");
    lp = buf_str(lp, ant_count_text(sel_ant));
    lp = buf_str(lp, ", meas=");
    lp = buf_u64(lp, meas);
    lp = buf_str(lp, ", wants ~412978, retunes=");
    lp = buf_u64(lp, g_bw5_tries);
    lp = buf_str(lp, ")");
    lp = buf_str(lp, what[act]);
    *lp++ = '\n'; *lp = 0;
    out_str(lb);
}

/* Fast Raceband R1-R8 scan (~0.35 s) used on initial Analog entry when default channel is empty */
static int quick_scan_raceband(int fd, u32 *io_band, u32 *io_ch, u32 *io_freq)
{
    struct odji_rsp rsp;
    u32 rms_vals[8] = {0};
    u32 best_rms = 0, best_c = 0;
    for (u32 c = 0; c < 8u; c++) {
        u32 nf = mhz_to_nf(BAND_FREQ[4][c]);
        if (!nf) continue;
        u32 res[8] = {0};
        if (s2_cmd(fd, CMD_SCAN_CH, nf, 0x0003c000u, 0, 0, &rsp, res, sizeof(res), 2500) == 0) {
            u32 r = res[4] > res[6] ? res[4] : res[6]; /* max(ANT2, ANT3) x100 */
            rms_vals[c] = r;
            if (r > best_rms) { best_rms = r; best_c = c; }
        }
    }
    /* Compute median noise floor across R1..R8 */
    u32 sorted[8];
    for (u32 i = 0; i < 8u; i++) sorted[i] = rms_vals[i];
    for (u32 i = 0; i < 8u; i++) {
        for (u32 j = i + 1u; j < 8u; j++) {
            if (sorted[j] < sorted[i]) { u32 t = sorted[i]; sorted[i] = sorted[j]; sorted[j] = t; }
        }
    }
    u32 med = sorted[4];
    if (best_rms >= med * 2u + 450u) {
        *io_band = 4u;
        *io_ch   = best_c + 1u;
        *io_freq = BAND_FREQ[4][best_c];
        char msg[128], *mp = msg;
        mp = buf_str(mp, "s2_sdr_daemon: auto-locked active VTX on R");
        mp = buf_u64(mp, best_c + 1u);
        mp = buf_str(mp, " ("); mp = buf_u64(mp, *io_freq);
        mp = buf_str(mp, " MHz, rms="); mp = buf_u64(mp, best_rms / 100u);
        mp = buf_str(mp, " vs med="); mp = buf_u64(mp, med / 100u);
        mp = buf_str(mp, ")\n");
        out_str(msg);
        return 1;
    }
    return 0;
}

/* ---- Process live I/Q buffer: FFT + Waterfall + FM Discriminator + FM-CVBS Video + RSSI ---- */
static s32 process_iq_frame(const u8 *raw, u32 nbytes, u32 ant_sel, int single_ant,
                            u32 *out_hsync, int *out_cvbs_ok)
{
    u32 npairs = nbytes / 8u;
    if (npairs < 512u) {
        if (out_hsync) *out_hsync = 0;
        if (out_cvbs_ok) *out_cvbs_ok = 0;
        return -110;
    }
    const s16 *s = (const s16 *)raw;

    /* Measure RMS & DC on first 4096 samples */
    u32 n_meas = npairs < 4096u ? npairs : 4096u;
    s64 si2 = 0, sq2 = 0, si3 = 0, sq3 = 0;
    for (u32 k = 0; k < n_meas; k++) {
        si2 += s[4u * k + 0u]; sq2 += s[4u * k + 1u];
        si3 += s[4u * k + 2u]; sq3 += s[4u * k + 3u];
    }
    s32 mi2 = (s32)(si2 / (s64)n_meas), mq2 = (s32)(sq2 / (s64)n_meas);
    s32 mi3 = (s32)(si3 / (s64)n_meas), mq3 = (s32)(sq3 / (s64)n_meas);
    u64 e2 = 0, e3 = 0;
    for (u32 k = 0; k < n_meas; k++) {
        s32 di2 = s[4u * k + 0u] - mi2, dq2 = s[4u * k + 1u] - mq2;
        s32 di3 = s[4u * k + 2u] - mi3, dq3 = s[4u * k + 3u] - mq3;
        e2 += (u64)(di2 * di2 + dq2 * dq2);
        e3 += (u64)(di3 * di3 + dq3 * dq3);
    }
    u32 rms2 = isqrt32((u32)((e2 * 100ULL) / n_meas)); /* x10 */
    u32 rms3 = isqrt32((u32)((e3 * 100ULL) / n_meas));
    u32 use_a3 = single_ant ? 0u : ((ant_sel == 2u) || (ant_sel == 0u && rms3 > rms2));
    u32 off = use_a3 ? 2u : 0u;
    s32 mi = use_a3 ? mi3 : mi2, mq = use_a3 ? mq3 : mq2;
    u32 rms_x10 = use_a3 ? rms3 : rms2;

    if (out_cvbs_ok) *out_cvbs_ok = 0;

    /* Averaged 256-point FFT across up to 16 non-overlapping blocks */
    u32 nblks = npairs / 256u;
    if (nblks > 16u) nblks = 16u;
    u64 psd_acc[256];
    mset(psd_acc, 0, sizeof(psd_acc));
    for (u32 b = 0; b < nblks; b++) {
        s32 re[256], im[256];
        for (u32 k = 0; k < 256u; k++) {
            u32 idx = b * 256u + k;
            /* Hann window: (1 - cos(2*pi*k/256))/2 */
            s32 w = (32768 - (s32)lut_cos(k)) >> 1; /* 0..32767 */
            re[k] = (((s32)s[4u * idx + off]     - mi) * w) >> 11;
            im[k] = (((s32)s[4u * idx + off + 1] - mq) * w) >> 11;
        }
        fft256(re, im);
        for (u32 k = 0; k < 256u; k++) {
            u32 sk = (k + 128u) & 255u; /* fftshift */
            psd_acc[sk] += (u64)((s64)re[k] * re[k] + (s64)im[k] * im[k]);
        }
    }
    for (u32 k = 0; k < 256u; k++) {
        u32 pavg = (u32)(psd_acc[k] / (nblks ? nblks : 1u));
        u32 mag  = isqrt32(pavg);
        u32 db   = (u32)approx_20log10(mag + 1u);
        if (db > 100u) db = 100u;
        g_psd_db[k] = db;
        if (db > g_psd_peak[k]) g_psd_peak[k] = db;
        else if (g_psd_peak[k] > 0) g_psd_peak[k]--;
        u32 wf = (db * 255u) / 85u;
        g_waterfall[g_wf_row][k] = (u8)(wf > 255u ? 255u : wf);
    }
    g_wf_row = (g_wf_row + 1u) % 120u;

    /* Fast FM discriminator over 2048 samples -> 512-pt decimated baseband scope + H-sync score */
    u32 n_fm = npairs < 2048u ? npairs : 2048u;
    s32 pi = channel_fir(s + 32 + off, 4) - mi;
    s32 pq = channel_fir(s + 33 + off, 4) - mq;
    u32 sync_dips = 0;
    for (u32 k = 9u; k + 8u < n_fm; k++) {
        s32 ci = channel_fir(s + 4u * k + off, 4) - mi;
        s32 cq = channel_fir(s + 4u * k + off + 1u, 4) - mq;
        s32 f  = fast_fm_discrim(pi, pq, ci, cq);
        pi = ci; pq = cq;
        if (f < -75) sync_dips++;
        if ((k & 3u) == 0u && (k >> 2) < 512u) g_fm_scope[k >> 2] = (s8)f;
    }
    if (out_hsync) {
        u32 sc = (sync_dips * 100u) / 160u;
        *out_hsync = sc > 100u ? 100u : sc;
    }

    /* Calibrated dBm estimate: rms_x10=30 (rms=3.0 noise floor) -> ~-102 dBm, rms=1000 -> -52 dBm */
    s32 dbm = -112 + approx_20log10(rms_x10 + 1u) - 10;
    if (dbm < -115) dbm = -115;
    if (dbm > -20)  dbm = -20;
    return dbm;
}

/* Live scan progress card rendered directly into zero-copy SHM so the screen never freezes! */
static u32 g_scan_seq = 1u;
static void render_scan_progress(u32 done, u32 total, u32 cur_b, u32 cur_c, u32 cur_mhz,
                                 u32 best_b, u32 best_c, s32 best_db)
{
    u32 slot = 0u;
    u32 *dst = shm_acquire_draw_buf(&slot);

    px_fill_buf(dst, 0, 0, CANVAS_W, CANVAS_H, 0xff08121c);
    px_fill_buf(dst, 110, 112, 420, 136, 0xff102436);
    px_fill_buf(dst, 110, 112, 420, 2, 0xff2fd3c8);
    px_fill_buf(dst, 110, 246, 420, 2, 0xff2fd3c8);
    px_fill_buf(dst, 110, 112, 2, 136, 0xff2fd3c8);
    px_fill_buf(dst, 528, 112, 2, 136, 0xff2fd3c8);

    px_text_buf(dst, 132, 128, "AUTO SCANNING 5.8 GHZ ANALOG CHANNELS", 0xffe8f7ff);
    char l1[96], *p = l1;
    p = buf_str(p, "CHECKING ");
    p = buf_str(p, BAND_NAMES[cur_b]); p = buf_u64(p, cur_c + 1u);
    p = buf_str(p, " "); p = buf_u64(p, cur_mhz); p = buf_str(p, " MHZ   (");
    p = buf_u64(p, done); p = buf_str(p, " / "); p = buf_u64(p, total); p = buf_str(p, ")");
    px_text_buf(dst, 132, 152, l1, 0xff7de3ff);

    /* Progress bar */
    px_fill_buf(dst, 132, 174, 376, 16, 0xff061018);
    u32 pw = total ? (done * 372u) / total : 0u;
    if (pw > 372u) pw = 372u;
    if (pw > 0u) px_fill_buf(dst, 134, 176, pw, 12, 0xff2fd3c8);

    char l2[96], *q = l2;
    q = buf_str(q, "STRONGEST: ");
    q = buf_str(q, BAND_NAMES[best_b]); q = buf_u64(q, best_c + 1u);
    q = buf_str(q, " "); q = buf_u64(q, BAND_FREQ[best_b][best_c]);
    q = buf_str(q, " MHZ  "); q = buf_s64(q, best_db); q = buf_str(q, " DBM");
    px_text_buf(dst, 132, 206, l2, 0xffb6ff3b);
    px_text_buf(dst, 132, 224, "TUNING AUTOMATICALLY WHEN DONE...", 0xff9ec0d8);

    shm_commit_draw_buf(slot, 2u, cur_mhz, best_db, 0u, 0u, ++g_scan_seq);
}

/* ---- Live hardware 5.8 GHz channel scan (common=A,B,E,F,R,H | all=all 11 bands) ---- */
static u32 run_live_scan(int fd, int scan_all, u32 *out_best_b, u32 *out_best_c, s32 *out_best_db)
{
    struct odji_rsp rsp;
    u32 rb = 0;
    /* The session's bandwidth (10 MHz unless the 20 MHz bench flag is set), never another one:
     * the scan's first tune would make it a live L1C bandwidth switch, and the tune after the
     * scan a second one. */
    s2_cmd(fd, CMD_SET_BW, g_rf_bw, 0, 0, 0, &rsp, &rb, 4u, 3000);

    mset(g_scan_rms, 0, sizeof(g_scan_rms));
    mset(g_scan_db,  0, sizeof(g_scan_db));
    mset(g_scan_hit, 0, sizeof(g_scan_hit));

    static char report[8192];
    char *rp = report;
    rp = buf_str(rp, "# ODJI Sparrow2 Live 5 GHz Hardware Channel Scan\n");
    rp = buf_str(rp, "# band ch freq_mhz nf_hex rms2 rms3 pk2 pk3 est_dbm hit\n");

    u32 total_ch = 0u;
    for (u32 b = 0; b < 11u; b++) {
        if (!scan_all && b >= 5u && b != 9u) continue;
        for (u32 c = 0; c < 8u; c++) {
            if (mhz_to_nf(BAND_FREQ[b][c]) != 0u) total_ch++;
        }
    }

    u32 scanned = 0;
    u32 rms_list[88];
    u32 best_rms = 0, best_b = 4, best_c = 0;
    s32 best_db = -110;

    for (u32 b = 0; b < 11u; b++) {
        if (!scan_all && b >= 5u && b != 9u) continue; /* common: A,B,E,F,R + H */
        for (u32 c = 0; c < 8u; c++) {
            u32 mhz = BAND_FREQ[b][c];
            u32 nf  = mhz_to_nf(mhz);
            if (nf == 0u) continue;
            u32 res[8] = {0};
            if (s2_cmd(fd, CMD_SCAN_CH, nf, 0x0003c000u, 0, 0, &rsp, res, sizeof(res), 4000) != 0)
                continue;
            u32 rms = res[4] > res[6] ? res[4] : res[6]; /* max(ANT2, ANT3) x100 */
            s32 dbm = -112 + approx_20log10((rms / 10u) + 1u) - 10;
            if (dbm < -115) dbm = -115;
            if (dbm > -20)  dbm = -20;
            g_scan_rms[b][c] = rms;
            g_scan_db[b][c]  = dbm;
            if (scanned < 88u) rms_list[scanned] = rms;
            scanned++;
            if (rms > best_rms) { best_rms = rms; best_b = b; best_c = c; best_db = dbm; }
            if (scanned == 1u || (scanned & 1u) == 0u || scanned == total_ch) {
                render_scan_progress(scanned, total_ch, b, c, mhz, best_b, best_c, best_db);
            }
        }
    }

    /* Simple bubble sort to find median noise floor RMS */
    for (u32 i = 0; i < scanned; i++) {
        for (u32 j = i + 1; j < scanned; j++) {
            if (rms_list[j] < rms_list[i]) {
                u32 t = rms_list[i]; rms_list[i] = rms_list[j]; rms_list[j] = t;
            }
        }
    }
    u32 med_rms = scanned ? rms_list[scanned / 2u] : 350u;
    u32 thresh  = med_rms * 2u + 400u; /* > +6 dB over median noise floor */

    u32 hits = 0;
    for (u32 b = 0; b < 11u; b++) {
        for (u32 c = 0; c < 8u; c++) {
            if (g_scan_rms[b][c] == 0u) continue;
            if (g_scan_rms[b][c] >= thresh) { g_scan_hit[b][c] = 1u; hits++; }
            u32 nf = mhz_to_nf(BAND_FREQ[b][c]);
            rp = buf_str(rp, BAND_NAMES[b]); rp = buf_str(rp, " ");
            rp = buf_u64(rp, c + 1u);        rp = buf_str(rp, " ");
            rp = buf_u64(rp, BAND_FREQ[b][c]); rp = buf_str(rp, " 0x");
            rp = buf_hex16(rp, nf);          rp = buf_str(rp, " ");
            rp = buf_u64(rp, g_scan_rms[b][c] / 100u); rp = buf_str(rp, ".");
            if ((g_scan_rms[b][c] % 100u) < 10u) rp = buf_str(rp, "0");
            rp = buf_u64(rp, g_scan_rms[b][c] % 100u); rp = buf_str(rp, " ");
            rp = buf_s64(rp, g_scan_db[b][c]); rp = buf_str(rp, " ");
            rp = buf_u64(rp, g_scan_hit[b][c]); rp = buf_str(rp, "\n");
        }
    }
    update_scan_mask_hex();
    write_file_atomic(ODJI_DIR "/scan-results.txt.tmp", PATH_SCAN_TXT, report, (size_t)(rp - report));

    if (out_best_b) *out_best_b = best_b;
    if (out_best_c) *out_best_c = best_c;
    if (out_best_db) *out_best_db = best_db;

    char summary[160], *sp = summary;
    sp = buf_str(sp, "SCAN DONE: ch="); sp = buf_u64(sp, scanned);
    sp = buf_str(sp, " hits="); sp = buf_u64(sp, hits);
    sp = buf_str(sp, " med_rms="); sp = buf_u64(sp, med_rms / 100u);
    sp = buf_str(sp, " best="); sp = buf_str(sp, BAND_NAMES[best_b]); sp = buf_u64(sp, best_c + 1u);
    sp = buf_str(sp, "("); sp = buf_u64(sp, BAND_FREQ[best_b][best_c]); sp = buf_str(sp, "MHz ");
    sp = buf_s64(sp, best_db); sp = buf_str(sp, "dBm) mask="); sp = buf_str(sp, g_scan_mask_hex);
    sp = buf_str(sp, "\n");
    out_str(summary);
    /* Always run one immediate diversity blitz after SCAN DONE so we lock onto the stronger antenna */
    g_div_stale_until_us = 0ULL;
    g_div_stale_cnt = 0u;
    g_ant_probe_rem = 1u;
    return scanned;
}

/* True while dji_glasses holds @/duss/mb/0x1c00. A Sparrow2 reset in that
 * state set off DJI's crash collectors and a ddr_trace_0 kernel panic
 * (2026-12-13), so the daemon never resets the radio then. The launcher
 * stops the UI first and owns every such reset. */
static int ui_bound(void)
{
    static char buf[4096 + 8];
    static const char needle[] = "0x1c00";
    const u32 nl = sizeof(needle) - 1u;
    s64 fd = sys_open("/proc/net/unix", O_RDONLY, 0);
    if (fd < 0) return 1; /* unknown: fail closed */
    u32 keep = 0u;
    int found = 0;
    for (;;) {
        s64 n = sys_read((int)fd, buf + keep, 4096u);
        if (n <= 0) break;
        u32 len = keep + (u32)n;
        for (u32 i = 0u; i + nl <= len && !found; i++) {
            u32 k = 0u;
            while (k < nl && buf[i + k] == needle[k]) k++;
            found = (k == nl);
        }
        if (found) break;
        keep = len < nl - 1u ? len : nl - 1u;
        for (u32 i = 0u; i < keep; i++) buf[i] = buf[len - keep + i];
    }
    sys_close((int)fd);
    return found;
}

/* ---- Run on-device volatile RF switcher script (/vendor/odji or /data/local/tmp/odji) ---- */
/* Guarded reset handoff. A Sparrow2 reset is never run while dji_glasses is bound
 * (AGENT_KT rule 6). In guarded mode the daemon asks the launcher's attach watcher
 * to take the UI down (guard_reset); the renderer stays up meanwhile. Once the UI
 * is unbound the next recovery attempt resets, and the watcher re-attaches the UI
 * when the stream is healthy again. If nobody takes the UI down within
 * GUARD_RESET_WAIT_US, fall back to ending the session (disp_stop) as before. */
#define PATH_GUARD_RESET    ODJI_DIR "/guard_reset"
#define GUARD_RESET_WAIT_US 30000000ULL
static u64 g_guard_reset_us;
static void touch_file(const char *path)
{
    s64 fd = sys_open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd >= 0) sys_close((int)fd);
}

/* ---- A start without a picture ----
 * Until the first picture the pilot sees only the renderer's wait screen, and nothing ends a
 * session started from Settings > Analog. So a start may set up the radio START_TRIES_MAX times;
 * then it ends and the goggles go back to O4. After the first picture there is no limit: in
 * flight the receiver tries for as long as the session lives. */
#define PATH_RF_STATUS  ODJI_DIR "/rf-popup.txt"   /* STATE|PCT|LINE1|LINE2, as in s2_rf_switch.sh */
#define START_TRIES_MAX 3u
static u32 g_start_tries;   /* radio setups run since set-mode analog, while there is no picture */

/* g_first_tune for the first tune after a radio setup: the number of that setup, at least 1. */
static u32 first_tune_no(void) { return g_start_tries ? g_start_tries : 1u; }
/* At 20 MHz the first tune after a radio setup fixes the number of chains (quad4r_wanted), and the tunes of a scan
 * (CMD_SCAN_CH) ask for none. A scan that would come first gets a tune before it: without it the tune after the scan
 * takes the running radio from 2 to 4 chains. */
static void bw5_tune_before_scan(int fd, u32 nf)
{
    if (g_rf_bw != 5u || !g_radio_new || !nf) return;
    g_first_tune = first_tune_no();
    (void)n3_tune_and_clock(fd, nf);
    g_first_tune = 0u;
}

static void start_status(const char *state, const char *text)
{
    char b[160], *p = b;
    p = buf_str(p, state);
    p = buf_str(p, "|0|");
    p = buf_str(p, text);
    p = buf_str(p, "|\n");
    write_file_atomic(ODJI_DIR "/rf-popup.daemon.tmp", PATH_RF_STATUS, b, (size_t)(p - b));
}

/* s2_rf_switch.sh removes its own message when it ends. */
static void start_retry_note(void)
{
    if (g_start_tries == 0u || g_start_tries >= START_TRIES_MAX) return;
    char b[96], *p = b;
    p = buf_str(p, "Radio setup failed, trying again (");
    p = buf_u64(p, g_start_tries + 1u);
    p = buf_str(p, " of ");
    p = buf_u64(p, START_TRIES_MAX);
    buf_str(p, ")");
    start_status("SETUP", b);
}

/* The radio channel of a start, with the fine tuning. 0: mhz can't be tuned. */
static u32 start_nf(u32 mhz)
{
    u32 nf = g_nf_override ? g_nf_override : mhz_to_nf(mhz);
    if (nf && !g_nf_override && g_finetune_nf != 0) {
        u32 fnf = (u32)((s32)nf + g_finetune_nf);
        if (fnf >= 0x08ecu && fnf <= 0x0adfu) nf = fnf;
    }
    return nf;
}

/* The renderer shows the message and exits on disp_stop; the launcher then restores the stock
 * radio and the UI. The radio is not reverted here: that is the launcher's, and the script
 * would remove the message. */
static void start_give_up(void)
{
    err_str("s2_sdr_daemon: ERROR: no picture after 3 radio setups; ending Analog, back to O4\n");
    start_status("ERROR", "Radio did not start after 3 tries - returning to O4");
    touch_file(ODJI_DIR "/disp_stop");
}
_Static_assert(START_TRIES_MAX == 3u, "start_give_up() names the number");

/* A radio setup, reset or revert ran to its end: L1C starts over with its 2 stock chains at 10 MHz. The only place
 * where a session leaves 20 MHz. */
static void radio_started_over(void)
{
    g_radio_new = 1;
    if (!g_bw5_drop) return;
    g_bw5_drop = 0;
    g_bw5_refused = 1;
    g_rf_bw = 4u;
    g_bw_note = "refused";
    sys_unlink(PATH_BW5_ACTIVE);
    g_dual_fallback = g_dual_crashed;   /* the antenna setting runs again at 10 MHz */
    out_str("[sdr] RF bandwidth: 10 MHz (20 MHz did not start)\n");
}

#define RF_SWITCH_REFUSED (-2)   /* the UI is bound: the radio was not touched */
static int run_rf_switch(const char *action)
{
    const int revert = (action[0] == 'r' && action[1] == 'e' && action[2] == 'v');
    if (ui_bound()) {
        err_str("s2_sdr_daemon: refusing Sparrow2 ");
        err_str(action);
        err_str(" while dji_glasses is bound\n");
        if (revert) return RF_SWITCH_REFUSED;
        u64 tnow = now_us();
        if (g_guard_reset_us == 0ULL) {
            g_guard_reset_us = tnow;
            touch_file(PATH_GUARD_RESET);
            err_str("s2_sdr_daemon: asking the launcher to take the UI down for a reset\n");
        } else if (tnow - g_guard_reset_us >= GUARD_RESET_WAIT_US) {
            /* The renderer exits on disp_stop and its supervisor runs the launcher's recovery. */
            err_str("s2_sdr_daemon: UI still bound after the handoff wait; requesting Analog stop\n");
            touch_file(ODJI_DIR "/disp_stop");
        }
        return RF_SWITCH_REFUSED;
    }
    g_guard_reset_us = 0ULL;
    const char *script = PATH_RF_SWITCH;
    s64 vfd = sys_open(PATH_RF_SWITCH_V, O_RDONLY, 0);
    if (vfd >= 0) {
        sys_close((int)vfd);
        script = PATH_RF_SWITCH_V;
    }
    /* Two setups at 20 MHz without a picture, whatever stopped them: the next one runs at 10. 20 MHz is the default, so
     * goggles that cannot run it must not end every start without a picture. */
    if (!revert && g_rf_bw == 5u && g_start_tries >= START_TRIES_MAX - 1u) g_bw5_drop = 1;
    if (!revert) g_start_tries++;   /* only here: a refusal above is not a try */
    s64 pid = sc6(SYS_clone, (u64)SIGCHLD, 0, 0, 0, 0, 0);
    if (pid < 0) return -1;
    if (pid == 0) {
        const char *argv[4];
        argv[0] = "/system/bin/sh";
        argv[1] = script;
        argv[2] = action;
        argv[3] = NULL;
        const char *envp[2];
        envp[0] = "PATH=/system/bin:/vendor/bin:/vendor/odji:/data/local/tmp";
        envp[1] = NULL;
        sc6(SYS_execve, (u64)argv[0], (u64)argv, (u64)envp, 0, 0, 0);
        sc6(SYS_exit_group, 127, 0, 0, 0, 0, 0);
    }
    int status = 0;
    for (;;) {
        s64 w = sc6(SYS_wait4, (u64)pid, (u64)&status, 0, 0, 0, 0);
        if (w == -4) continue; /* EINTR */
        if (w < 0) return -1;
        break;
    }
    const int rc = ((status & 0x7f) == 0) ? ((status >> 8) & 0xff) : -1;
    if (rc == 0) radio_started_over();
    return rc;
}

static int probe_hook_live(int *fdp)
{
    struct odji_rsp rsp;
    u32 pinfo[8] = {0};
    if (*fdp < 0) *fdp = open_sparrow2_bulk10();
    if (*fdp < 0) return 0;
    /* A pipelined epoch still queued at the M7 (retune while streaming): read it the normal
     * way. Drained raw below, s2_cmd(PING) would then wait for it again, time out and send
     * every channel change through a full radio setup (2026-12-10). */
    if (g_spec_pending) spec_consume(*fdp, 3000);
    /* After a failed stream the M7 may still be sending the abandoned epoch; its data would
     * land in the PING's 24-byte header read. Drop it (<= 256 x 64 KiB, stops at 100 ms idle). */
    for (u32 i = 0u; i < 256u; i++) {
        if (bulk_xfer(*fdp, EP_IN, g_async_buf[0], 65536u, 100u) <= 0) break;
    }
    if (s2_cmd(*fdp, CMD_PING, 0, 0, 0, 0, &rsp, pinfo, sizeof(pinfo), 1000) == 0) {
        g_rf_hooked = 1;
        g_hook_caps = rsp.status;
        /* Read at every (re)connect, so an A/B switch takes effect on the next Analog entry. Masked here, every user
         * of the cap (ant_in_use, the stream request) sees the same choice. */
        if ((g_hook_caps & ODJI_CAP_IQ_MRC) && path_exists(PATH_NO_IQ_MRC)) {
            g_hook_caps &= ~ODJI_CAP_IQ_MRC;
            out_str((g_hook_caps & ODJI_CAP_MRC4_30M)
                    ? "[sdr] " PATH_NO_IQ_MRC ": QUAD on the CP FM detector (10 MHz), no 20 MHz\n"
                    : "[sdr] " PATH_NO_IQ_MRC ": QUAD on the CP FM detector (10 MHz), 20 MHz one antenna, lag-2 FM\n");
        } else if (g_hook_caps & ODJI_CAP_IQ_MRC) {
            out_str((g_hook_caps & ODJI_CAP_IQ_PAIR)
                    ? "[sdr] I/Q on the A55: coherent MRC at 10 and 20 MHz, one antenna at 20 MHz pair-averaged\n"
                    : "[sdr] I/Q on the A55: 10 MHz QUAD coherent MRC (hook without 20 MHz I/Q: lag-2 FM)\n");
        }
        g_gain_v2 = (g_hook_caps & ODJI_CAP_GAIN_V2) && !path_exists(PATH_NO_GAIN_V2);
        if (g_gain_v2) out_str("[sdr] RF gain: in-band with every stream request\n");
        u32 cp_rdy = 0u;
        if (s2_cmd(*fdp, CMD_R32, CP_CTRL_ADDR, 1u, 0, 0, &rsp, &cp_rdy, 4u, 500) == 0 &&
            rsp.len >= 4u && cp_rdy == CP_READY_MAGIC) {
            __atomic_store_n(&g_cp_ready, 1u, __ATOMIC_RELEASE);
            out_str("s2_sdr_daemon: Sparrow2 CP 624MHz DSP offload ACTIVE (15.36 MSPS 360-MRC + IF filter)\n");
        } else {
            __atomic_store_n(&g_cp_ready, 0u, __ATOMIC_RELEASE);
        }
        return 1;
    }
    close_sparrow2_bulk10(*fdp);
    *fdp = -1;
    g_rf_hooked = 0;
    __atomic_store_n(&g_cp_ready, 0u, __ATOMIC_RELEASE);
    return 0;
}

static int ensure_analog_rf(int *fdp)
{
    if (probe_hook_live(fdp)) return 0;
    out_str("s2_sdr_daemon: running on-device volatile Analog RF setup...\n");
    /* "setup" returns 0 without a reset when the script gets an answer from a hook that did not answer here. At
     * 20 MHz radio_started_over() would then change the bandwidth or the chains of a running radio. */
    int rc = run_rf_switch(g_rf_bw == 5u ? "reset-setup" : "setup");
    if (rc != 0) {
        err_str("s2_sdr_daemon: volatile Analog RF setup failed\n");
        g_rf_hooked = 0;
        return -1;
    }
    if (probe_hook_live(fdp)) {
        out_str("s2_sdr_daemon: volatile Analog RF online\n");
        return 0;
    }
    err_str("s2_sdr_daemon: post-setup ping failed\n");
    g_rf_hooked = 0;
    return -1;
}

static void revert_to_stock_digital(int *fdp)
{
    shm_close_digital();
    if (*fdp >= 0) {
        quad_path_align_restore(*fdp);
        close_sparrow2_bulk10(*fdp);
        *fdp = -1;
    } else {
        g_quad_pa_moved_mask = 0u;
    }
    out_str("s2_sdr_daemon: reverting Sparrow2 to stock DJI O4 digital RF...\n");
    run_rf_switch("revert");
    g_rf_hooked = 0;
}

static void load_analog_conf(u32 *band, u32 *ch, u32 *freq)
{
    static char buf[2048];
    s64 fd = sys_open(PATH_ANALOG_CONF, O_RDONLY, 0);
    if (fd < 0) return;
    s64 n = sys_read((int)fd, buf, sizeof(buf) - 1);
    sys_close((int)fd);
    if (n <= 0) return;
    buf[n] = 0;
    /* O09: band= / channel= are parsed into locals and committed only as a tunable
     * pair, so a legacy conf holding an untunable channel keeps the prior tunable one. */
    int cf_b = -1, cf_c = -1;
    const u32 e_band = *band, e_ch = *ch;
    char *line = buf;
    while (*line) {
        char *nl = line;
        while (*nl && *nl != '\n' && *nl != '\r') nl++;
        char saved = *nl; *nl = 0;
        if (starts_with(line, "aspect=")) {
            int v = parse_dec(line + 7);
            g_aspect_16_9 = (v == 1 || v == 2) ? 1 : 0;
        } else if (starts_with(line, "banner=")) {
            int v = parse_dec(line + 7);
            __atomic_store_n(&g_show_banner, v ? 1 : 0, __ATOMIC_RELAXED);
        } else if (starts_with(line, "hud_side=")) {
            int v = parse_dec(line + 9);
            if (v < 0) v = 0;
            if (v > 2) v = 2;
            __atomic_store_n(&g_hud_side, v, __ATOMIC_RELAXED);
        } else if (starts_with(line, "hud_layout=")) {
            int v = parse_dec(line + 11) ? 1 : 0;
            __atomic_store_n(&g_hud_layout, v, __ATOMIC_RELAXED);
        } else if (starts_with(line, "hud_font=")) {
            int v = parse_dec(line + 9);
            if (v < 0) v = 0;
            if (v > 3) v = 3;
            __atomic_store_n(&g_hud_font, v, __ATOMIC_RELAXED);
        } else if (starts_with(line, "hud_size=")) {
            int v = parse_dec(line + 9);
            if (v < 0) v = 0;
            if (v > 3) v = 3;
            __atomic_store_n(&g_hud_size, v, __ATOMIC_RELAXED);
        } else if (starts_with(line, "hud_color=")) {
            int v = parse_dec(line + 10);
            if (v < 0) v = 0;
            if (v > 7) v = 7;
            __atomic_store_n(&g_hud_color, v, __ATOMIC_RELAXED);
        } else if (starts_with(line, "ant_hud=")) {
            int v = parse_dec(line + 8);
            if (v == 0)      { __atomic_store_n(&g_hud_side, 0, __ATOMIC_RELAXED); __atomic_store_n(&g_hud_layout, 0, __ATOMIC_RELAXED); }
            else if (v == 1) { __atomic_store_n(&g_hud_side, 1, __ATOMIC_RELAXED); __atomic_store_n(&g_hud_layout, 0, __ATOMIC_RELAXED); }
            else if (v == 2) { __atomic_store_n(&g_hud_side, 2, __ATOMIC_RELAXED); __atomic_store_n(&g_hud_layout, 1, __ATOMIC_RELAXED); }
            else if (v == 3) { __atomic_store_n(&g_hud_side, 1, __ATOMIC_RELAXED); __atomic_store_n(&g_hud_layout, 1, __ATOMIC_RELAXED); }
        } else if (starts_with(line, "standard=")) {
            g_std_override = parse_dec(line + 9);
        } else if (starts_with(line, "video_mode=")) {
            const char *vv = line + 11;
            if (starts_with(vv, "fast") || starts_with(vv, "bw")) g_video_mode = 1;
            else if (starts_with(vv, "raw")) g_video_mode = 0;       /* v9 RAW CLR: v10 decodes it as QUALITY */
            else if (starts_with(vv, "quality")) g_video_mode = 0;
            else {
                int v = parse_dec(vv);
                if (v >= 0 && v <= 2) g_video_mode = (v == 1) ? 1 : 0;
            }
        } else if (starts_with(line, "deinterlace=")) {
            const char *dv = line + 12;
            if (starts_with(dv, "bob")) __atomic_store_n(&g_deinterlace, 0, __ATOMIC_RELAXED);
            else if (starts_with(dv, "ela")) __atomic_store_n(&g_deinterlace, 1, __ATOMIC_RELAXED);
            else if (starts_with(dv, "weave")) __atomic_store_n(&g_deinterlace, 2, __ATOMIC_RELAXED);
            else if (starts_with(dv, "adaptive") || starts_with(dv, "auto") || starts_with(dv, "yadif")) __atomic_store_n(&g_deinterlace, 3, __ATOMIC_RELAXED);
            else {
                int v = parse_dec(dv);
                if (v >= 0 && v <= 3) __atomic_store_n(&g_deinterlace, v, __ATOMIC_RELAXED);
            }
        } else if (starts_with(line, "color_sat=")) {
            s32 sp = parse_dec(line + 10);
            g_sat_pct = sp < 0 ? 0 : sp > 200 ? 200 : sp;
        } else if (starts_with(line, "auto_level=")) {
            g_auto_level = parse_dec(line + 11) ? 1 : 0;
        } else if (starts_with(line, "scale_mode=")) {
            __atomic_store_n(&g_scale_native, parse_dec(line + 11) ? 1 : 0, __ATOMIC_RELAXED);
        } else if (starts_with(line, "gain=")) {
            int gidx = -1;
            if (sdr_gain_parse(line + 5, &gidx)) {
                g_rf_gain_mode = (gidx < 0) ? 0 : (100 + gidx);
                if (gidx >= 0) g_rf_gain_idx = gidx;
            }
        } else if (starts_with(line, "fine_tune=") || starts_with(line, "finetune=")) {
            /* The menu saves "fine_tune=" (auto | -3..3 MHz); "finetune=" is the old key. AUTO is
             * the nominal channel for now (no carrier tracking yet). 1 nf step = 1 MHz. */
            const char *fv = line + (line[4] == '_' ? 10 : 9);
            int v = starts_with(fv, "auto") ? 0 : parse_dec(fv);
            if (v >= -3 && v <= 3) g_finetune_nf = v;
        } else if (starts_with(line, "band=")) {
            for (u32 bi = 0; bi < 11u; bi++)
                if (BAND_NAMES[bi][0] == line[5]) cf_b = (int)bi;
        } else if (starts_with(line, "channel=")) {
            int v = parse_dec(line + 8);
            if (v >= 0 && v < 8) cf_c = v + 1;
        } else if (starts_with(line, "freq_mhz=")) {
            int v = parse_dec(line + 9);
            if (mhz_to_nf((u32)v)) *freq = (u32)v;
        }
        if (!saved) break;
        line = nl + 1;
        while (*line == '\n' || *line == '\r') line++;
    }
    if (cf_b >= 0 || cf_c >= 0) {
        u32 vb = (cf_b >= 0) ? (u32)cf_b : e_band;
        u32 vc = (cf_c >= 0) ? (u32)cf_c : e_ch;
        if (vc >= 1u && vc <= 8u && mhz_to_nf(BAND_FREQ[vb][vc - 1u])) {
            *band = vb; *ch = vc;
        } else {   /* untunable pair (legacy conf): keep the prior tunable channel */
            *band = e_band; *ch = e_ch;
        }
    }
}

/* ---- Load persisted scan-results.txt so Raceband R1-R8 bars show immediately ---- */
static void load_saved_scan_results(void)
{
    static char buf[8192];
    s64 fd = sys_open(PATH_SCAN_TXT, O_RDONLY, 0);
    if (fd < 0) return;
    s64 n = sys_read((int)fd, buf, sizeof(buf) - 1);
    sys_close((int)fd);
    if (n <= 0) return;
    buf[n] = 0;
    char *line = buf;
    while (*line) {
        char *nl = line;
        while (*nl && *nl != '\n' && *nl != '\r') nl++;
        char saved = *nl; *nl = 0;
        if (line[0] && line[0] != '#') {
            int bi = -1;
            for (int b = 0; b < 11; b++) if (BAND_NAMES[b][0] == line[0]) { bi = b; break; }
            if (bi >= 0 && line[1] == ' ') {
                const char *p = line + 2;
                int ch = parse_dec(p);
                /* skip ch, freq, nf, rms -> parse est_dbm & hit */
                for (int f = 0; f < 4 && *p; f++) {
                    while (*p && *p != ' ') p++;
                    while (*p == ' ') p++;
                }
                s32 dbm = parse_dec(p);
                while (*p && *p != ' ') p++;
                while (*p == ' ') p++;
                int hit = parse_dec(p);
                if (ch >= 1 && ch <= 8) {
                    g_scan_db[bi][ch - 1] = dbm;
                    g_scan_hit[bi][ch - 1] = (u8)(hit ? 1 : 0);
                }
            }
        }
        if (!saved) break;
        line = nl + 1;
        while (*line == '\n' || *line == '\r') line++;
    }
    update_scan_mask_hex();
}

/* ---- Zero-Queue Lock-Free Streaming Ring + Rolling Half-Field Beam-Racing Pipeline (v9.0) ----
 * Sparrow2 streams continuous 8 KiB (0.53 ms!) FM-S8 chunks over USB 3.0 in ~41 ms warm epochs
 * (0 inter-field drain stalls, 0 command roundtrips inside an epoch, 0 CherryUSB deadlock risk).
 * USB thread writes every 2048 B (133 us!) async URB directly into a 1 MiB circular ring (g_bb_ring)
 * and wakes demod_worker_main at the EXACT packet completing each half-field (~10 ms PAL / ~8.3 ms NTSC).
 * ZERO 2-slot blocking FIFO -> ZERO stale queued fields -> ~25-35 ms glass-to-glass latency! */
#define FM_FIELD_PAL_B       315392u              /* 20.53 ms @ 15.36M (>>1 = 157,696 B @ 7.68M) */
#define FM_FIELD_NTSC_B      278528u              /* 17.07 ms @ 15.36M (>>1 = 131,072 B @ 7.68M) */
#define FM_FIELD_PAL_10M_B   212992u              /* 20.80 ms @ 10.24M = 26x8192 B = 325.0 PAL lines */
#define FM_FIELD_NTSC_10M_B  180224u              /* 17.60 ms @ 10.24M = 22x8192 B = 276.9 NTSC lines */
#define FM_EPOCH_PAL_B       1261568u             /* 82.13 ms @ 15.36M */
#define FM_EPOCH_NTSC_B      1048576u             /* 68.27 ms @ 15.36M */
#define FM_EPOCH_PAL_10M_B   843776u              /* 82.40 ms @ 10.24M = 103x8192 B (4 PAL fields, ovr=0!) */
#define FM_EPOCH_NTSC_10M_B  704512u              /* 68.80 ms @ 10.24M = 86x8192 B  (4 NTSC fields, ovr=0!) */
#define RAW_IQ8_FIELD_BYTES 614400u
#define BB_RING_SZ          1048576u              /* 1 MiB = 68.3 ms @ 15.36 MSPS (> 3.3 PAL fields) */
#define BB_RING_MASK        (BB_RING_SZ - 1u)

static u8             g_bb_ring[BB_RING_SZ]       __attribute__((aligned(64)));
static volatile u64   g_bb_wr             = 0ULL;
static volatile u64   g_bb_epoch_start_wr = 0ULL;
static volatile u64   g_bb_wake_target    = ~0ULL;
static volatile u32   g_bb_wake_seq       = 0u;
static volatile u32   g_bb_epoch          = 0u;
static volatile u32   g_bb_pk_iq          = 0u;
static volatile u32   g_bb_overruns       = 0u;
static volatile u32   g_bb_tx_diag        = 0u; /* bits 0..5=M7 start lag (0.25 ms), 6..8=tx_full_waits, 9=dup2 */
static volatile u32   g_bb_usb_ms         = 0u;
static volatile u32   g_bb_iq_pref        = 0u;
static int g_filter_override = -1; /* USB thread only: -1 auto, 0 off, 1 on */
static volatile u32   g_pipe_click_x1000  = 0u;
static volatile u64   g_last_div_probe_us = 0ULL;
static volatile u64   g_probe_gap_us      = 2500000ULL; /* AUTO re-probe cooldown: doubles to max 10 s while the same chain keeps winning; reset to 2.5 s on lock loss or retune */
static volatile u32   g_bb_freq           = 5806u;
static volatile u32   g_bb_ant            = 0u;
static volatile u32   g_bb_chain          = 3u;
static volatile u32   g_bb_vmode          = 0u;
static volatile u32   g_bb_mono           = 0u;   /* black and white at the full rate (fast mode at 20 MHz) */
static volatile u32   g_bb_reset_epoch    = 0u;
static volatile int   g_bb_active         = 0;
static volatile int   g_bb_pause_req      = 0;
static volatile u32   g_bb_paused         = 1u;
static int            g_usb_2k_framing    = 0;

static volatile u32   g_pipe_frames       = 0u;
static volatile u32   g_shm_seq_counter   = 0u;
static volatile s32   g_pipe_dbm          = -105;
static volatile u32   g_pipe_hsync        = 0u;
static volatile u64   g_pipe_t_start      = 0ULL;
static volatile u32   g_last_pk_iq        = 0u;
static u8             g_worker_stack[65536u] __attribute__((aligned(16)));

static __attribute__((naked, noinline)) s64 spawn_worker_thread(void (*fn)(void), void *stack_top, u64 flags)
{
    __asm__ volatile(
        "sub x1, x1, #16\n\t"
        "str x0, [x1]\n\t"
        "mov x0, x2\n\t"
        "mov x2, #0\n\t"
        "mov x3, #0\n\t"
        "mov x4, #0\n\t"
        "mov x8, #220\n\t"
        "svc #0\n\t"
        "cbnz x0, 1f\n\t"
        "ldr x9, [sp]\n\t"
        "blr x9\n\t"
        "mov x0, #0\n\t"
        "mov x8, #93\n\t"
        "svc #0\n\t"
        "1:\n\t"
        "ret\n\t"
    );
}

/* ---- 2/3-thread futex slice pool for the CVBS decoder (cvbs_cfg_t.parfor) ----
 * The decode thread plus up to two helpers. Coherent QUAD shares out rows on demand.
 * The futex completion barrier never spins for long if a helper is preempted. */
static u8                       g_par_stack[2][65536u] __attribute__((aligned(16)));
static volatile u32             g_par_kick[2] = { 0u, 0u };
static volatile u32             g_par_done[2] = { 0u, 0u };
static volatile u32             g_par_active  = 1u;
static volatile u32             g_par_waiter  = 0u;
static volatile int             g_par_rows    = 0;
static volatile cvbs_slice_fn g_par_fn     = NULL;
static void *volatile           g_par_ctx     = NULL;
static int                      g_par_ok      = 0;
static u32 g_bb_quad_iq;          /* USB thread publishes the actual stream route */
static int g_par_shared;          /* snapshot for this job, published by g_par_kick */
static int g_par_next __attribute__((aligned(64)));

static void futex_wait(volatile u32 *addr, u32 expected)
{
    sc6(SYS_futex, (u64)addr, (u64)FUTEX_WAIT_PRIVATE, (u64)expected, 0, 0, 0);
}

static void futex_wait_us(volatile u32 *addr, u32 expected, u64 us)
{
    struct { s64 sec, nsec; } ts = { (s64)(us / 1000000ULL), (s64)(us % 1000000ULL) * 1000 };
    sc6(SYS_futex, (u64)addr, (u64)FUTEX_WAIT_PRIVATE, (u64)expected, (u64)&ts, 0, 0);
}

static void futex_wake(volatile u32 *addr, u32 count)
{
    sc6(SYS_futex, (u64)addr, (u64)FUTEX_WAKE_PRIVATE, (u64)count, 0, 0, 0);
}

/* Debug capture ("bbdump <MiB>" in analog.cmd): the FM stream exactly as the decoder sees it,
 * plus one event per epoch header (ring position, M7 status word, time). Written by whoever calls bb_ring_put (the
 * main thread, or the I/Q thread with I/Q, see iq_demod_flush); written to PATH_BBDUMP when full. */
#define PATH_BBDUMP ODJI_DIR "/bbdump.bin"
static u32  g_fail_stream = 0u; /* debug "failstream N": fail the next N epochs (tests recovery) */
static u8  *g_dump_buf = NULL;
static u64  g_dump_cap = 0ULL, g_dump_len = 0ULL, g_dump_wr0 = 0ULL;
static u32  g_dump_nev = 0u;
static u64  g_dump_ev[1024][3];

static void dump_note(u64 wr, u32 status)
{
    if (!g_dump_buf || g_dump_len >= g_dump_cap || g_dump_len == 0ULL || g_dump_nev >= 1024u) return;
    g_dump_ev[g_dump_nev][0] = wr;
    g_dump_ev[g_dump_nev][1] = status;
    g_dump_ev[g_dump_nev][2] = now_us();
    g_dump_nev++;
}

/* Gap fill (ported from djAI; analog.cmd: set-gapfill 0|1). With a signal on air the stock receiver
 * seizes the RX DMA for 6.000 ms (~17/s next to a VTX, see the hook's g_diag). The hook (FM flag 8192)
 * then emits marker bytes (+127 / -128 alternating) for the samples that never arrived, so the sample
 * timeline stays intact. bb_ring_push() replaces the marker by the blank level and records the hole; the
 * strip decoder leaves rows inside a hole to the concealment instead of losing the field. */
#define FM_FLAG_GAP_FILL 8192u
static volatile u32 g_gapfill = 1u;
/* Fitted DC for the CP offload: removes the dashed lines (docs/ANALOG_RESEARCH.md 27, 33.4, 33.7).
 * On by default, but only with a hook that reports ODJI_CAP_DCFIT. Older hooks have the djAI circle
 * fit behind the same flag; it misfires on the 27 us broad V-sync pulses and V-sync collapses.
 * Off: set-dcfit 0 in analog.cmd for this session, the file no_dcfit for good. Not tested yet: PAL. */
#define FM_FLAG_DC_FIT 16384u
#define PATH_NO_DCFIT ODJI_DIR "/no_dcfit"
static volatile u32 g_dcfit = 1u;
static int dcfit_on(void)
{
    return g_dcfit && (g_hook_caps & ODJI_CAP_DCFIT) ? 1 : 0;
}
/* 20 MHz read-loop rules in the AP hook (s2_bw5_v2.h): yield only on a low backlog, a later snap, up to three
 * rate probes after a cold arm, the gain template sweep in pieces (ANALOG_RESEARCH.md section 37, G1). On by
 * default; off with set-bw5-v2 0 in analog.cmd or the file no_bw5_v2. Sent only at 20 MHz and only to a hook that
 * reports ODJI_CAP_BW5_V2, so no older hook ever sees the bit. */
#define FM_FLAG_BW5_V2 0x10000u
#define PATH_NO_BW5_V2 ODJI_DIR "/no_bw5_v2"
static volatile u32 g_bw5_v2 = 1u;
static int bw5_v2_on(void)
{
    return g_bw5_v2 && (g_hook_caps & ODJI_CAP_BW5_V2) && g_rf_bw == 5u ? 1 : 0;
}
/* Path-alignment pre-arm (docs/overnight/2026-12-20-analog-limits-report.md 2.2b; ANALOG_RESEARCH.md section 37.4):
 * the first tune after a radio setup asks the AP hook to arm n3_path_align.h before it switches, so a DUAL start whose
 * antennas came up in different path modes (dup=1, 16 B/sample) is aligned by that switch instead of by a heal retune
 * after the first stream. On by default; off with set-pa-prearm 0 in analog.cmd or the file no_pa_prearm. Sent only
 * for DUAL at 10 MHz (so also for QUAD that runs as DUAL on hooks without ODJI_CAP_QUAD), not for DUAL on 4 chains
 * (ant_iq_ok: quad_path_align() does it for all four), and only to a hook that reports ODJI_CAP_PA_PREARM. The first-tune order (single hop, first_tune_gate) is unchanged. */
#define PATH_NO_PA_PREARM ODJI_DIR "/no_pa_prearm"
static volatile u32 g_pa_prearm = 1u;
static u32 pa_prearm_on(u32 ant)
{
    return g_pa_prearm && (g_hook_caps & ODJI_CAP_PA_PREARM) && g_rf_bw == 4u && ant_in_use(ant) == ANT_DUAL &&
           !ant_iq_ok() ? 1u : 0u;
}
/* 24 KiB USB TX requests in the hook (ported from djAI): 12x fewer USB transfers. */
#define FM_FLAG_BIGREQ 4096u
static volatile u32 g_bigreq = 1u;
static volatile u32 g_fill_byte;          /* raw int8 blank level, set once a strip has measured it */
/* Holes (marker runs) in absolute stream positions. Single writer: the stream thread. */
#define BB_HOLES 32u
static struct { u64 s, e; } g_bb_holes[BB_HOLES];
static volatile u32 g_bb_hole_n;          /* holes recorded so far (index = n % BB_HOLES) */
static volatile u64 g_bb_hole_open;       /* start + 1 of a hole that still runs at the ring head, else 0 */

static inline int bb_is_mark(u8 b) { return (b == 0x7fu || b == 0x80u) ? 1 : 0; }
static inline int bb_mark8(const u8 *p)
{
    if (!bb_is_mark(p[0]) || (u8)(p[0] ^ p[1]) != 0xffu) return 0;
    return (p[2] == p[0] && p[3] == p[1] && p[4] == p[0] && p[5] == p[1] && p[6] == p[0] && p[7] == p[1]) ? 1 : 0;
}
static void bb_hole_record(u64 s, u64 e)
{
    u32 n = g_bb_hole_n;
    g_bb_holes[n % BB_HOLES].s = s;
    g_bb_holes[n % BB_HOLES].e = e;
    __atomic_store_n(&g_bb_hole_n, n + 1u, __ATOMIC_RELEASE);
}
static void bb_ring_fill(u64 pos, u32 n, u8 v)
{
    for (u32 k = 0u; k < n; k++) g_bb_ring[(u32)((pos + k) & (u64)BB_RING_MASK)] = v;
}
/* Find marker runs (>= 256 B) in a chunk about to land at stream position wr; returns the ranges to blank */
static u32 bb_hole_scan(const u8 *src, u32 n, u64 wr, u32 pa[4], u32 pb[4])
{
    u32 np = 0u, i = 0u;
    u64 open = g_bb_hole_open;
    if (open) {
        while (i < n && bb_is_mark(src[i])) i++;
        pa[np] = 0u; pb[np] = i; np++;
        if (i >= n) return np;
        bb_hole_record(open - 1ULL, wr + i);
        __atomic_store_n(&g_bb_hole_open, 0ULL, __ATOMIC_RELEASE);
    }
    for (; i + 8u <= n && np < 4u; i += 64u) {
        if (!bb_mark8(src + i)) continue;
        u32 a = i, b = i + 8u;
        while (a > 0u && bb_is_mark(src[a - 1u])) a--;
        while (b < n && bb_is_mark(src[b])) b++;
        if (b < n && b - a < 256u) { i = b & ~63u; continue; }
        u64 hs = wr + a;
        if (a == 0u) {   /* the run may have started in the tail of the previous chunk */
            u32 back = 0u;
            while (back < 128u && hs > 0ULL && bb_is_mark(g_bb_ring[(u32)((hs - 1ULL) & (u64)BB_RING_MASK)])) { hs--; back++; }
            if (back) bb_ring_fill(hs, back, (u8)(g_fill_byte & 0xffu));
        }
        pa[np] = a; pb[np] = b; np++;
        if (b >= n) { __atomic_store_n(&g_bb_hole_open, hs + 1ULL, __ATOMIC_RELEASE); return np; }
        bb_hole_record(hs, wr + b);
        i = b & ~63u;
    }
    return np;
}

/* Arrival times of the stream: (write position after a push, CLOCK_MONOTONIC us), single writer (the stream
 * thread). The decode worker looks up when the samples that closed a field arrived ([perf] arr2buf_us). */
#define BB_PT_N 128u
static volatile u64 g_pt_wr[BB_PT_N], g_pt_us[BB_PT_N];
static volatile u32 g_pt_i;

/* When the stream first reached `pos` (0 if that push is no longer in the table). */
static u64 bb_arrival_us(u64 pos)
{
    const u32 n = __atomic_load_n(&g_pt_i, __ATOMIC_ACQUIRE);
    u64 t = 0ULL;
    for (u32 k = 1u; k <= BB_PT_N - 8u && k <= n; k++) {      /* newest first; stay clear of the slots being rewritten */
        const u32 j = (n - k) & (BB_PT_N - 1u);
        if (g_pt_wr[j] < pos) break;
        t = g_pt_us[j];
    }
    return t;
}

static void bb_ring_put(const u8 *src, u32 n)
{
    if (n == 0u) return;
    u64 wr = __atomic_load_n(&g_bb_wr, __ATOMIC_RELAXED);
    if (g_dump_buf && g_dump_len < g_dump_cap) {
        if (g_dump_len == 0ULL) g_dump_wr0 = wr;
        u64 k = g_dump_cap - g_dump_len;
        if (k > n) k = n;
        for (u64 i = 0u; i < k; i++) g_dump_buf[g_dump_len + i] = src[i];
        g_dump_len += k;
    }
    u32 hpa[4], hpb[4];
    const u32 hnp = g_gapfill ? bb_hole_scan(src, n, wr, hpa, hpb) : 0u;
    if (!g_gapfill) __atomic_store_n(&g_bb_hole_open, 0ULL, __ATOMIC_RELEASE);   /* set-gapfill 0 mid-hole */
    u32 off = (u32)(wr & (u64)BB_RING_MASK);
    u32 first = BB_RING_SZ - off;
    if (first > n) first = n;
    u8 *d0 = g_bb_ring + off;
    u32 k = 0u;
    if (((u64)d0 & 7u) == 0u && ((u64)src & 7u) == 0u) {
        for (; k + 8u <= first; k += 8u) *(u64 *)(d0 + k) = *(const u64 *)(src + k);
    }
    for (; k < first; k++) d0[k] = src[k];
    if (first < n) {
        u32 rem = n - first;
        const u8 *s1 = src + first;
        u8 *d1 = g_bb_ring;
        k = 0u;
        if (((u64)s1 & 7u) == 0u) {
            for (; k + 8u <= rem; k += 8u) *(u64 *)(d1 + k) = *(const u64 *)(s1 + k);
        }
        for (; k < rem; k++) d1[k] = s1[k];
    }
    for (u32 h = 0u; h < hnp; h++)
        if (hpb[h] > hpa[h]) bb_ring_fill(wr + hpa[h], hpb[h] - hpa[h], (u8)(g_fill_byte & 0xffu));
    u64 nwr = wr + (u64)n;
    __atomic_store_n(&g_bb_wr, nwr, __ATOMIC_RELEASE);
    {
        const u32 pi = g_pt_i;
        g_pt_us[pi & (BB_PT_N - 1u)] = now_us();
        g_pt_wr[pi & (BB_PT_N - 1u)] = nwr;
        __atomic_store_n(&g_pt_i, pi + 1u, __ATOMIC_RELEASE);
    }
    __atomic_thread_fence(__ATOMIC_SEQ_CST); /* store-load: pairs with the fence in bb_wait_for_wr */
    u64 tgt = __atomic_load_n(&g_bb_wake_target, __ATOMIC_RELAXED);
    if (nwr >= tgt) {
        __atomic_store_n(&g_bb_wake_target, ~0ULL, __ATOMIC_RELAXED);
        u32 ws = __atomic_load_n(&g_bb_wake_seq, __ATOMIC_RELAXED) + 1u;
        __atomic_store_n(&g_bb_wake_seq, ws, __ATOMIC_RELEASE);
        futex_wake(&g_bb_wake_seq, 1u);
    }
}

/* FM flag FM_FLG_IQ_OUT (ODJI_CAP_IQ_MRC): the hook streams int8 (I, Q) pairs (10 MHz QUAD coherent MRC, 20 MHz one
 * antenna pair-averaged), 2 B a 15.36 MSPS sample. They become int8 FM on the I/Q thread before the ring: g_bb_ring, its holes, the dump
 * and the arrival times all see the same bytes as from the CP's own detector, one byte a sample. The hook's
 * FM_FILL_WORD (gap filler, CP timeout) arrives as runs of (I, Q) = (+127, -128) and leaves as the same number of FM
 * marker bytes; the filter restarts after each run. */
#define FM_FLG_IQ_OUT    (1u << 17)
#define FM_FLG_A55_DC    (1u << 18)   /* n3_iq_dc.h runs here: the weights of s2_quad_pi.h (20 MHz on 2 or 4 antennas,
                                       * and 10 MHz QUAD) then leave DC steps to it. Hooks up to v0.6.3 do not read it. */
#define FM_FLG_DROP_SHIFT 20u         /* bits 20..23: chains to leave out, with FM_FLG_IQ_OUT and mask 0x0f only */
#include "n3_iq_dc.h"        /* detector with DC tracking, in place of n3_iq_demod_block */
#define IQ_FILL_RUN      32u                       /* samples: shorter runs of (+127, -128) are signal */
#define IQ_FM_TILE       16384u                    /* FM bytes per n3_iq_demod_block call (32 KiB of I/Q) */
static n3_iq_demod_t g_iq_dem;
static int g_stream_iq;                            /* the epoch being read carries I/Q */
static int g_iq_restart = 1;                       /* the next I/Q byte does not continue the last one */
static u32 g_iq_fill_left;                         /* a marker run reached the end of the last push */
static u32 g_iq_hold;                              /* (+127, -128) samples at the end of the last push, < IQ_FILL_RUN:
                                                    * marker run or signal is decided by what follows */
static u8  g_iq_odd, g_iq_odd_n;                   /* an I byte whose Q is in the next push */
static u8  g_iq_fm[IQ_FM_TILE + N3_DC_HOLD_MAX] __attribute__((aligned(64)));
/* exp_iq_lift, 10 MHz only: FIR taps that lift weak sync tips at the edge of the radio's 10 MHz filter. Offline:
 * fewer lost lines on weak recordings, up to 13 % more luma error where an echo puts a dip into the picture. */
#define PATH_EXP_IQ_LIFT       ODJI_DIR "/exp_iq_lift"
static n3_iqdc_t g_iq_dcs;
/* For I/Q. 10 MHz I/Q is QUAD, or fewer antennas on its path (ant_iq_ok): unless no_iq_dc. 20 MHz I/Q has the same
 * 15.36 MSPS: always in a session that may combine antennas (g_bw5_multi), on one antenna too. There one DC a job of
 * the hook lags every step of the radio's DC, and in the model the picture of 2 or 4 antennas was then worse than that
 * of one from 14 dB up. */
#define IQ_DC_ACTIVE()  (g_rf_bw == 5u ? g_bw5_multi != 0u : g_iq_dc != 0)
static int g_iq_dc_run;                            /* this epoch's I/Q goes through g_iq_dcs (bb_read_epoch) */

static inline int iq_is_fill(const u8 *p) { return p[0] == 0x7fu && p[1] == 0x80u; }

/* g_iq_dcs looks ahead and holds back up to N3_DC_HOLD_MAX samples (24 us). iq_tail_len() is their number, and
 * iq_tail_out() puts their FM bytes into the ring: before marker bytes, and wherever the stream does not go on (then on
 * the USB thread, right behind iq_demod_flush(), so the I/Q thread is idle). An epoch that continues the last one needs
 * neither. A stream that stalls keeps them until the read fails or the decoder is paused; both call it. */
static u32 iq_tail_len(void)
{
    return g_iq_dc_run ? n3_iqdc_pending(&g_iq_dcs) : 0u;
}

static void iq_tail_out(void)
{
    if (iq_tail_len()) bb_ring_put(g_iq_fm, n3_iqdc_flush(&g_iq_dcs, (int8_t *)g_iq_fm));
}

/* The detector starts over: after a marker run (gap), or with nothing kept (fresh). */
static void iq_dem_reset(int fresh)
{
    n3_iq_demod_reset(&g_iq_dem);
    if (!g_iq_dc_run) return;
    iq_tail_out();
    if (fresh) n3_iqdc_reset(&g_iq_dcs);
    else       n3_iqdc_restart(&g_iq_dcs);
}

/* Samples from p[0] on that are markers (stops at n). */
static u32 iq_fill_len(const u8 *p, u32 n)
{
    u32 k = 0u;
    while (k < n && iq_is_fill(p + 2u * k)) k++;
    return k;
}

/* Marker bytes alternate +127 / -128 across the whole run, also where it spans pushes (bb_mark8). */
static void iq_put_marks(u32 n, int fresh)
{
    static u8 s_next = 0x7fu;
    if (fresh) s_next = 0x7fu;
    while (n > 0u) {
        const u32 t = n > IQ_FM_TILE ? IQ_FM_TILE : n;
        for (u32 k = 0u; k < t; k++) { g_iq_fm[k] = s_next; s_next ^= 0xffu; }
        bb_ring_put(g_iq_fm, t);
        n -= t;
    }
}

static void iq_put_signal(const u8 *iq, u32 ns)
{
    if (g_iq_fill_left) {   /* the marker run ended exactly at the end of the last push */
        g_iq_fill_left = 0u;
        iq_dem_reset(0);
    }
    if (g_iq_dc_run) {
        bb_ring_put(g_iq_fm, n3_iqdc_push(&g_iq_dcs, (const int8_t *)iq, ns, (int8_t *)g_iq_fm));
        return;
    }
    n3_iq_demod_block(&g_iq_dem, (const int8_t *)iq, (int8_t *)g_iq_fm, ns);
    bb_ring_put(g_iq_fm, ns);
}

static void iq_put_run(u32 f, u32 at_end)
{
    iq_tail_out();
    iq_put_marks(f, !g_iq_fill_left);
    g_iq_fill_left = at_end;
    if (!at_end) iq_dem_reset(0);
}

/* ns whole (I, Q) samples -> ns FM bytes into the ring (a short trailing (+127, -128) run waits for the next push,
 * so the bytes never depend on where USB split the stream) */
static void iq_demod_samples(const u8 *iq, u32 ns)
{
    static const u8 k_fill[2u * IQ_FILL_RUN] = {
        0x7f, 0x80, 0x7f, 0x80, 0x7f, 0x80, 0x7f, 0x80, 0x7f, 0x80, 0x7f, 0x80, 0x7f, 0x80, 0x7f, 0x80,
        0x7f, 0x80, 0x7f, 0x80, 0x7f, 0x80, 0x7f, 0x80, 0x7f, 0x80, 0x7f, 0x80, 0x7f, 0x80, 0x7f, 0x80,
        0x7f, 0x80, 0x7f, 0x80, 0x7f, 0x80, 0x7f, 0x80, 0x7f, 0x80, 0x7f, 0x80, 0x7f, 0x80, 0x7f, 0x80,
        0x7f, 0x80, 0x7f, 0x80, 0x7f, 0x80, 0x7f, 0x80, 0x7f, 0x80, 0x7f, 0x80, 0x7f, 0x80, 0x7f, 0x80 };
    if (g_iq_restart) {
        iq_dem_reset(1);
        g_iq_fill_left = 0u;
        g_iq_hold = 0u;
        g_iq_restart = 0;
    }
    u32 i = 0u;
    if (g_iq_hold) {
        const u32 f0 = iq_fill_len(iq, ns);
        if (g_iq_hold + f0 >= IQ_FILL_RUN) {
            iq_put_run(g_iq_hold + f0, f0 == ns);
            i = f0;
        } else if (f0 == ns) {
            g_iq_hold += f0;            /* still undecided */
            return;
        } else {
            iq_put_signal(k_fill, g_iq_hold);
        }
        g_iq_hold = 0u;
    }
    while (i < ns) {
        const u32 f = iq_fill_len(iq + 2u * i, ns - i);
        if (f > 0u && (g_iq_fill_left || f >= IQ_FILL_RUN)) {   /* a run from the last push continues at any length */
            i += f;
            iq_put_run(f, i == ns);
            continue;
        }
        if (f > 0u && i + f == ns) {    /* short run at the end: decided with the next push */
            g_iq_hold = f;
            return;
        }
        /* signal up to the next marker run of IQ_FILL_RUN or to a short run at the end of this push */
        u32 e = i + (f > 0u ? f : 1u);
        const u32 lim = (ns - i > IQ_FM_TILE) ? i + IQ_FM_TILE : ns;
        while (e < lim) {
            /* Any full run starting in the next 32 samples, or short run
             * extending to the end, must include sample 31. One non-marker
             * there rules out the whole window, including across tile edges. */
            if (lim - e >= IQ_FILL_RUN && !iq_is_fill(iq + 2u * (e + IQ_FILL_RUN - 1u))) {
                e += IQ_FILL_RUN;
            } else if (iq_is_fill(iq + 2u * e)) {
                const u32 r = iq_fill_len(iq + 2u * e, ns - e);
                if (r >= IQ_FILL_RUN || e + r == ns) break;
                e += r;
            } else {
                e++;
            }
        }
        if (e > lim) e = lim;
        iq_put_signal(iq + 2u * i, e - i);
        i = e;
    }
}

static void iq_ring_push(const u8 *src, u32 n)
{
    if (g_iq_restart) g_iq_odd_n = 0u;
    if (g_iq_odd_n && n > 0u) {   /* USB lengths are even in practice; keep the pairing exact if one is not */
        const u8 pair[2] = { g_iq_odd, src[0] };
        g_iq_odd_n = 0u;
        iq_demod_samples(pair, 1u);
        src++;
        n--;
    }
    iq_demod_samples(src, n >> 1);
    if (n & 1u) { g_iq_odd = src[n - 1u]; g_iq_odd_n = 1u; }
}

/* Everything the stream thread reads from USB lands here: FM bytes as they are, I/Q through the A55 demodulator. */
static void bb_ring_push(const u8 *src, u32 n)
{
    if (g_stream_iq) iq_ring_push(src, n);
    else             bb_ring_put(src, n);
}

/* Read one epoch's samples (len USB bytes) for a request with FM flags `flags`. */
static int bulk_read_stream_to_ring(int fd, u32 total, u32 timeout_ms, const struct odji_req *next);

/* I/Q demod thread. The USB thread (Core 0, FIFO 45) only copies I/Q bytes into g_iq_ring; iq_demod_main (Core 0,
 * FIFO 38) runs the stage above (iq_ring_push -> n3_iq_demod_block -> bb_ring_put). With the demodulator on the USB
 * thread a 32 KiB tile could hold the endpoint unread across a 1 ms tick and the hook's ring snapped (bench: 1.3
 * holes/s, 1:1 with AP ring snaps). Single producer (the USB thread), single consumer (the I/Q thread).
 *
 * Who calls the stage: only the I/Q thread while g_iq_thread_ok and I/Q is being streamed; the USB thread itself
 * otherwise. Every hand-over goes through iq_demod_flush(), which returns once the I/Q thread has nothing left to
 * process, so bb_ring_put, the stage's state (g_iq_dem, g_iq_restart, g_iq_hold ...) and the bbdump buffer never
 * have two writers at a time. Ordering: g_iq_wr (release by the USB thread) publishes the bytes and any state the
 * USB thread set before them (g_iq_restart); g_iq_rd and g_iq_flush_done (release by the I/Q thread) publish
 * everything the stage wrote. Waiting is futex only, on both sides: no FIFO thread spins. */
#define IQ_SPSC_SZ     1048576u                    /* 34 ms of 30.72 MB/s I/Q (QUAD 10 MHz) */
#define IQ_SPSC_MASK   (IQ_SPSC_SZ - 1u)
#define IQ_SPSC_CHUNK  8192u                       /* bytes per stage call on the I/Q thread: 0.27 ms of QUAD I/Q
                                                    * (32 KiB was 1.07 ms), so FM bytes reach g_bb_ring and the
                                                    * decoder in smaller steps (ANALOG_RESEARCH §40.1) */
#define IQ_GAP_N       16u                         /* overflow records (power of 2) */
static u8           g_iq_ring[IQ_SPSC_SZ] __attribute__((aligned(64)));
static volatile u64 g_iq_wr __attribute__((aligned(64)));  /* USB thread only */
static volatile u64 g_iq_rd __attribute__((aligned(64)));  /* I/Q thread only */
static volatile u32 g_iq_wake;                     /* futex: bumped by the USB thread when the I/Q thread sleeps */
static volatile u32 g_iq_idle;                     /* the I/Q thread is about to sleep on g_iq_wake */
static volatile u32 g_iq_flush_req, g_iq_flush_done, g_iq_flush_reset;
static volatile u32 g_iq_drops;                    /* pushes dropped because the ring was full (stat) */
static volatile u32 g_iq_peak;                     /* largest backlog seen by a push, bytes; [perf] reads and clears */
static int          g_iq_thread_ok;
static u8           g_iq_stack[65536u] __attribute__((aligned(16)));
/* Bytes the USB thread had to drop (ring full) and the ring position where they belong: the I/Q thread puts the
 * same number of FM marker bytes there, so the sample timeline stays intact and bb_hole_scan marks the hole. */
static struct { u64 pos, bytes; } g_iq_gap[IQ_GAP_N];
static volatile u32 g_iq_gap_head, g_iq_gap_tail;  /* head: USB thread, tail: I/Q thread */

/* USB thread: ~1 memcpy. */
static void iq_spsc_push(const u8 *src, u32 n)
{
    if (n == 0u) return;
    const u64 wr = g_iq_wr;
    const u64 used = wr - __atomic_load_n(&g_iq_rd, __ATOMIC_ACQUIRE);
    if (used + n > (u64)IQ_SPSC_SZ) {
        const u32 h = g_iq_gap_head;
        if (h - __atomic_load_n(&g_iq_gap_tail, __ATOMIC_ACQUIRE) < IQ_GAP_N) {
            g_iq_gap[h & (IQ_GAP_N - 1u)].pos = wr;
            g_iq_gap[h & (IQ_GAP_N - 1u)].bytes = n;
            __atomic_store_n(&g_iq_gap_head, h + 1u, __ATOMIC_RELEASE);
        }
        __atomic_add_fetch(&g_iq_drops, 1u, __ATOMIC_RELAXED);
    } else {
        if ((u32)(used + n) > __atomic_load_n(&g_iq_peak, __ATOMIC_RELAXED))
            __atomic_store_n(&g_iq_peak, (u32)(used + n), __ATOMIC_RELAXED);
        const u32 off = (u32)(wr & (u64)IQ_SPSC_MASK);
        const u32 first = (IQ_SPSC_SZ - off < n) ? IQ_SPSC_SZ - off : n;
        u8 *d = g_iq_ring + off;
        u32 k = 0u;
        if ((((u64)d | (u64)src) & 7u) == 0u)
            for (; k + 8u <= first; k += 8u) *(u64 *)(d + k) = *(const u64 *)(src + k);
        for (; k < first; k++) d[k] = src[k];
        const u8 *s1 = src + first;
        k = 0u;
        if (((u64)s1 & 7u) == 0u)
            for (; k + 8u <= n - first; k += 8u) *(u64 *)(g_iq_ring + k) = *(const u64 *)(s1 + k);
        for (; k < n - first; k++) g_iq_ring[k] = s1[k];
        __atomic_store_n(&g_iq_wr, wr + n, __ATOMIC_RELEASE);
    }
    __atomic_thread_fence(__ATOMIC_SEQ_CST);   /* store-load: pairs with the fence in iq_demod_main */
    if (__atomic_load_n(&g_iq_idle, __ATOMIC_RELAXED)) {
        __atomic_add_fetch(&g_iq_wake, 1u, __ATOMIC_RELEASE);
        futex_wake(&g_iq_wake, 1u);
    }
}

/* USB thread: returns once the I/Q thread has processed (reset = 0) or dropped (reset = 1) every byte pushed so far
 * and is idle; after it the USB thread may call the stage and set g_iq_restart itself. Blocks on a futex. */
static void iq_demod_flush(int reset)
{
    if (!g_iq_thread_ok) return;
    if (__atomic_load_n(&g_iq_rd, __ATOMIC_ACQUIRE) == g_iq_wr &&
        __atomic_load_n(&g_iq_gap_tail, __ATOMIC_ACQUIRE) == g_iq_gap_head) {
        if (reset) g_iq_restart = 1;   /* nothing to drop; the I/Q thread is done with the stage */
        return;
    }
    __atomic_store_n(&g_iq_flush_reset, reset ? 1u : 0u, __ATOMIC_RELAXED);
    const u32 req = g_iq_flush_req + 1u;
    __atomic_store_n(&g_iq_flush_req, req, __ATOMIC_RELEASE);
    __atomic_add_fetch(&g_iq_wake, 1u, __ATOMIC_RELEASE);
    futex_wake(&g_iq_wake, 1u);
    for (;;) {
        const u32 d = __atomic_load_n(&g_iq_flush_done, __ATOMIC_ACQUIRE);
        if (d == req) break;
        futex_wait(&g_iq_flush_done, d);
    }
}

/* I/Q thread: the overflow record at ring position rd (if any) becomes FM marker bytes. 1 = one was handled. */
static int iq_gap_at(u64 rd)
{
    const u32 t = g_iq_gap_tail;
    if (t == __atomic_load_n(&g_iq_gap_head, __ATOMIC_ACQUIRE) || g_iq_gap[t & (IQ_GAP_N - 1u)].pos != rd) return 0;
    u64 ns = g_iq_gap[t & (IQ_GAP_N - 1u)].bytes;
    if (!g_iq_restart) { ns = ((ns + g_iq_odd_n) >> 1) + g_iq_hold; g_iq_hold = 0u; g_iq_odd_n = 0u; }
    else               ns >>= 1;
    if (ns > 0xffffffffULL) ns = 0xffffffffULL;
    iq_tail_out();
    iq_put_marks((u32)ns, 1);
    g_iq_restart = 1;   /* what follows does not continue what came before the drop */
    __atomic_store_n(&g_iq_gap_tail, t + 1u, __ATOMIC_RELEASE);
    return 1;
}

/* Bytes the I/Q thread may process from rd on: contiguous in the ring, up to the next overflow record. */
static u32 iq_chunk(u64 rd, u64 wr)
{
    u64 n = wr - rd;
    const u32 t = g_iq_gap_tail;
    if (t != __atomic_load_n(&g_iq_gap_head, __ATOMIC_ACQUIRE)) {
        const u64 g = g_iq_gap[t & (IQ_GAP_N - 1u)].pos;
        if (g > rd && g - rd < n) n = g - rd;
    }
    const u32 off = (u32)(rd & (u64)IQ_SPSC_MASK);
    if (n > (u64)(IQ_SPSC_SZ - off)) n = IQ_SPSC_SZ - off;
    if (n > IQ_SPSC_CHUNK) n = IQ_SPSC_CHUNK;
    return (u32)n;
}

/* I/Q thread: when the decoder waits for a sample inside this chunk, end the chunk right behind it, so its FM bytes
 * are published before the rest is demodulated. The loop goes on with the rest at once: nothing is held back, and a
 * decoder that starts to wait later is woken by the chunk already running, as without the cut. IQ_FILL_RUN covers
 * samples the stage may hold (g_iq_hold); whole filter tiles keep the click blanker's windows where they were. With
 * n3_iq_dc.h up to N3_DC_HOLD_MAX more are held: then the next round of the loop cuts again. */
static u32 iq_cut_at_need(u32 n)
{
    const u64 need = __atomic_load_n(&g_bb_wake_target, __ATOMIC_ACQUIRE), pos = g_bb_wr;
    if (need == ~0ULL || need <= pos) return n;
    const u64 cut = 2u * ((need - pos + IQ_FILL_RUN + N3_IQ_TILE - 1u) / N3_IQ_TILE * N3_IQ_TILE);
    return cut < n ? (u32)cut : n;
}

static void iq_demod_main(void)
{
    sc6(SYS_setpriority, 0, 0, (u64)(s64)-10, 0, 0, 0);   /* if SCHED_FIFO is refused or the budget runs out */
    set_cpu_affinity(0x1u);   /* Core 0 below USB3 (FIFO 45): leaves Cores 1-2 free for CVBS decode + NV12 helpers */
    set_rt_fifo(38);          /* above the decode threads (30), below the USB3 reader (45) */
    n3_rt_budget rb;          /* 75 % drain, 120 ms bucket: the QUAD 10 MHz startup load stays real-time */
    n3_rt_budget_start_cap(&rb, now_us(), thread_cpu_us(), N3_RT_IQ_DRAIN_PCT, N3_RT_IQ_FULL_US);
    rb.id = N3_RT_IQ;
    u64 rd = g_iq_rd;
    for (;;) {
        rt_check(&rb, 38);
        const u32 seq = __atomic_load_n(&g_iq_wake, __ATOMIC_ACQUIRE);
        const u32 freq = __atomic_load_n(&g_iq_flush_req, __ATOMIC_ACQUIRE);
        const int flushing = freq != g_iq_flush_done;
        const u64 wr = __atomic_load_n(&g_iq_wr, __ATOMIC_ACQUIRE);
        if (flushing && __atomic_load_n(&g_iq_flush_reset, __ATOMIC_RELAXED)) {
            rd = wr;   /* drop the backlog and any overflow records */
            __atomic_store_n(&g_iq_gap_tail, __atomic_load_n(&g_iq_gap_head, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
            g_iq_restart = 1;
            __atomic_store_n(&g_iq_rd, rd, __ATOMIC_RELEASE);
        }
        if (iq_gap_at(rd)) continue;
        if (rd != wr) {
            const u32 n = iq_cut_at_need(iq_chunk(rd, wr));
            iq_ring_push(g_iq_ring + (u32)(rd & (u64)IQ_SPSC_MASK), n);
            rd += n;
            __atomic_store_n(&g_iq_rd, rd, __ATOMIC_RELEASE);
            continue;
        }
        if (flushing) {
            __atomic_store_n(&g_iq_flush_done, freq, __ATOMIC_RELEASE);
            futex_wake(&g_iq_flush_done, 1u);
            continue;
        }
        __atomic_store_n(&g_iq_idle, 1u, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);   /* store-load: pairs with the fence in iq_spsc_push */
        if (__atomic_load_n(&g_iq_wr, __ATOMIC_ACQUIRE) == rd &&
            __atomic_load_n(&g_iq_flush_req, __ATOMIC_ACQUIRE) == freq &&
            __atomic_load_n(&g_iq_gap_head, __ATOMIC_ACQUIRE) == g_iq_gap_tail)
            futex_wait(&g_iq_wake, seq);
        __atomic_store_n(&g_iq_idle, 0u, __ATOMIC_RELAXED);
    }
}

/* What the USB reader calls for every chunk it reads: I/Q to the I/Q thread when it runs, everything else as before. */
static void bb_stream_push(const u8 *src, u32 n)
{
    if (g_stream_iq && g_iq_thread_ok) iq_spsc_push(src, n);
    else                               bb_ring_push(src, n);
}

static int bb_read_epoch(int fd, u32 len, u32 flags, u32 timeout_ms, const struct odji_req *next)
{
    const int iq = (flags & FM_FLG_IQ_OUT) ? 1 : 0;
    const int dc = iq && IQ_DC_ACTIVE();
    const u8 lift = dc && g_iq_lift && g_rf_bw == 4u;   /* 20 MHz cuts nothing there */
    if (iq != g_stream_iq || dc != g_iq_dc_run || lift != g_iq_dcs.lift_on) {
        iq_demod_flush(0);   /* the last I/Q bytes reach the ring before the first FM byte */
        iq_tail_out();
        g_iq_restart = 1;
        g_iq_dc_run = dc;
        g_iq_dcs.lift_on = lift;
        if (dc) out_str("[sdr] stream: int8 I/Q, FM detector with DC tracking\n");
        else out_str(iq ? "[sdr] stream: int8 I/Q, A55 IF filter + FM detector\n" : "[sdr] stream: int8 FM from the CP\n");
    }
    g_stream_iq = iq;
    const int rc = bulk_read_stream_to_ring(fd, len, timeout_ms, next);
    if (rc != 0) iq_demod_flush(1);  /* the failed epoch's I/Q backlog is dropped, not demodulated */
    if (rc != 0) iq_tail_out();
    if (rc != 0) g_iq_restart = 1;   /* the next epoch does not continue this one */
    return rc;
}

static void bb_signal_epoch(int reset_demod)
{
    if (reset_demod) {
        n3_agc_retune(&g_agc); /* stream thread only, like n3_agc_step */
        u32 re = __atomic_load_n(&g_bb_reset_epoch, __ATOMIC_RELAXED) + 1u;
        __atomic_store_n(&g_bb_reset_epoch, re, __ATOMIC_RELEASE);
    }
    iq_demod_flush(0);   /* the epoch starts behind every byte read so far */
    iq_tail_out();
    g_iq_restart = 1;   /* new route, channel or restart: the I/Q filter and detector start over */
    u64 wr = __atomic_load_n(&g_bb_wr, __ATOMIC_ACQUIRE);
    dump_note(wr, 0xffffffffu); /* worker epoch reset marker */
    __atomic_store_n(&g_bb_epoch_start_wr, wr, __ATOMIC_RELEASE);
    u32 ep = __atomic_load_n(&g_bb_epoch, __ATOMIC_RELAXED) + 1u;
    __atomic_store_n(&g_bb_epoch, ep, __ATOMIC_RELEASE);
    u32 ws = __atomic_load_n(&g_bb_wake_seq, __ATOMIC_RELAXED) + 1u;
    __atomic_store_n(&g_bb_wake_seq, ws, __ATOMIC_RELEASE);
    futex_wake(&g_bb_wake_seq, 1u);
}

static void bb_pause_worker(void)
{
    iq_demod_flush(0);   /* no I/Q thread write into the ring while the decoder is paused */
    iq_tail_out();
    __atomic_store_n(&g_bb_pause_req, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&g_bb_active, 0, __ATOMIC_RELEASE);
    u32 ws = __atomic_load_n(&g_bb_wake_seq, __ATOMIC_RELAXED) + 1u;
    __atomic_store_n(&g_bb_wake_seq, ws, __ATOMIC_RELEASE);
    futex_wake(&g_bb_wake_seq, 1u);
    for (int i = 0; i < 400; i++) {
        if (__atomic_load_n(&g_bb_paused, __ATOMIC_ACQUIRE) != 0u) break;
        sleep_ms(1);
    }
}

static void bb_resume_worker(void)
{
    __atomic_store_n(&g_bb_pause_req, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_bb_active, 1, __ATOMIC_RELEASE);
    u32 ws = __atomic_load_n(&g_bb_wake_seq, __ATOMIC_RELAXED) + 1u;
    __atomic_store_n(&g_bb_wake_seq, ws, __ATOMIC_RELEASE);
    futex_wake(&g_bb_wake_seq, 1u);
}

/* Stream exact `total` bytes directly from USB 3.0 Bulk IN into g_bb_ring as EVERY 2048 B
 * (133 us!) async URB completes! Remembers 2048 B CherryUSB framing after first transfer so
 * subsequent epochs skip the sync probe and launch all 16 async URBs immediately! */
/* L2 was turned off for a missing request: back on once its backoff has passed (SPEC_RETRY_MAX times). */
static void spec_retry_check(u64 now)
{
    if (!g_spec_disabled || !g_spec_miss_us || g_spec_miss_n == 0u || g_spec_miss_n > SPEC_RETRY_MAX) return;
    if (now - g_spec_miss_us < (SPEC_RETRY_BASE_US << (g_spec_miss_n - 1u))) return;
    g_spec_disabled = 0;
    err_str("s2_sdr_daemon: L2 epoch pipelining back on after a missing request\n");
}

static void spec_submit(int fd, const struct odji_req *next)
{
    if (next && g_spec_disabled && g_spec_miss_us) spec_retry_check(now_us());
    if (!next || g_spec_disabled || g_spec_pending || g_spec_urb_live) return;
    g_spec_req = *next;
    g_spec_sent_ok = 0;
    mset(&g_spec_urb, 0, sizeof(g_spec_urb));
    g_spec_urb.type          = USBDEVFS_URB_TYPE_BULK;
    g_spec_urb.endpoint      = EP_OUT;
    g_spec_urb.buffer        = &g_spec_req;
    g_spec_urb.buffer_length = (s32)sizeof(g_spec_req);
    if (sys_ioctl(fd, USBDEVFS_SUBMITURB, &g_spec_urb) < 0) return;
    g_spec_pending  = 1;
    g_spec_urb_live = 1;
}

/* Finish the OUT URB: cancel it if the M7 has not taken it yet (no-op once it completed),
 * then reap it. Only called with no IN URB in flight, so the reap returns it. */
static void spec_reap_out(int fd)
{
    if (!g_spec_urb_live) return;
    sys_ioctl(fd, USBDEVFS_DISCARDURB, &g_spec_urb);
    while (g_spec_urb_live) {
        struct usbdevfs_urb *u = NULL;
        if (sys_ioctl(fd, USBDEVFS_REAPURB, &u) < 0) { g_spec_urb_live = 0; break; }
        spec_urb_reaped(u);
    }
}

/* Header of an epoch whose request was queued early. Resend only if the request provably
 * never left the host (OUT URB cancelled before completing); if the M7 has it, it is just
 * slow, and a second copy would put the protocol one reply out of step. */
static int spec_read_hdr(int fd, struct odji_rsp *rsp, u32 tmo)
{
    int rc = bulk_read_exact(fd, (u8 *)rsp, sizeof(*rsp), SPEC_HDR_TMO_MS);
    spec_reap_out(fd);
    if (rc == 0) return 0;
    if (g_spec_sent_ok) return bulk_read_exact(fd, (u8 *)rsp, sizeof(*rsp), tmo);
    g_spec_disabled = 1;
    {
        const u64 t = now_us();
        if (!g_spec_miss_us || t - g_spec_miss_us > SPEC_RETRY_QUIET_US) g_spec_miss_n = 0u;
        g_spec_miss_n++;
        g_spec_miss_us = t;
    }
    err_str(g_spec_miss_n <= SPEC_RETRY_MAX
            ? "s2_sdr_daemon: queued epoch request never reached the M7 -> pipelining off for a while\n"
            : "s2_sdr_daemon: queued epoch request never reached the M7 -> pipelining off until the link reopens\n");
    if (bulk_xfer(fd, EP_OUT, &g_spec_req, sizeof(g_spec_req), 2000) != (s64)sizeof(g_spec_req)) return -1;
    return bulk_read_exact(fd, (u8 *)rsp, sizeof(*rsp), tmo);
}

/* `next` (may be NULL): request to pipeline behind this epoch. */
/* Why the last stream read failed (logged with "stream USB error"): site and rc/status. */
static u32 g_stream_err_site;
static s64 g_stream_err_rc;
static u32 g_stream_err_got, g_stream_err_total;
#define STREAM_FAIL(site, rc) (g_stream_err_site = (site), g_stream_err_rc = (s64)(rc))

/* L2 on the sync N3 path ended in a failed read: back to unpipelined requests until the link is opened again
 * (g_spec_disabled is cleared there). The callers' recovery reads or discards a request still queued. */
static void pipe_epoch_fallback(void)
{
    if (g_spec_disabled) return;
    g_spec_disabled = 1;
    g_spec_miss_us = 0ULL;   /* off until the link reopens, not on a timer */
    err_str("s2_sdr_daemon: stream read failed with L2 epoch pipelining -> pipelining off until the link reopens\n");
}

static int bulk_read_stream_to_ring(int fd, u32 total, u32 timeout_ms, const struct odji_req *next)
{
    g_stream_err_total = total;
    u32 got = 0u;
    if (total >= 32768u && (total & 2047u) == 0u) {
        if (!g_usb_2k_framing) {
            s64 n0 = bulk_xfer(fd, EP_IN, g_async_buf[0], 65536u, timeout_ms);
            if (n0 < 0) { STREAM_FAIL(10u, n0); return -1; }
            if (n0 > 0) {
                u32 take = ((u32)n0 > total) ? total : (u32)n0;
                bb_stream_push(g_async_buf[0], take);
                got = take;
            }
            if (got >= total) return 0;
            if (n0 == 2048) g_usb_2k_framing = 1;
        }
        if (g_usb_2k_framing) {
            u32 rem_pkts = (total - got) >> 11;
            u32 pkts_sub = 0u, queued = 0u;
            int ok = 1;
            for (u32 i = 0u; i < ASYNC_URB_N && pkts_sub < rem_pkts; i++) {
                mset(&g_async_urbs[i], 0, sizeof(g_async_urbs[i]));
                g_async_urbs[i].type          = USBDEVFS_URB_TYPE_BULK;
                g_async_urbs[i].endpoint      = EP_IN;
                g_async_urbs[i].buffer        = g_async_buf[i];
                g_async_urbs[i].buffer_length = (s32)ASYNC_URB_LEN;
                s64 sr = sys_ioctl(fd, USBDEVFS_SUBMITURB, &g_async_urbs[i]);
                if (sr < 0) { STREAM_FAIL(11u, sr); ok = 0; break; }
                pkts_sub++;
                queued++;
            }
            if (ok && pkts_sub >= rem_pkts) spec_submit(fd, next);
            int stop_sub = !ok;
            while (queued > 0u) {
                struct usbdevfs_urb *reaped = NULL;
                s64 rr = sys_ioctl(fd, USBDEVFS_REAPURBNDELAY, &reaped);
                if (rr == -11) {
                    struct pollfd pfd = { fd, POLLOUT, 0 };
                    struct timespec ts = { (s64)(timeout_ms / 1000u), (s64)((timeout_ms % 1000u) * 1000000u) };
                    s64 pr = sc6(SYS_ppoll, (u64)&pfd, 1u, (u64)&ts, 0u, 8u, 0u);
                    if (pr == -4) continue;
                    if (pr <= 0 || (pfd.revents & (POLLERR | POLLHUP))) {
                        STREAM_FAIL(pr <= 0 ? 12u : 13u, pr <= 0 ? pr : (s64)pfd.revents);
                        ok = 0;
                        break;
                    }
                    continue;
                }
                if (rr < 0 || !reaped) { STREAM_FAIL(14u, rr); ok = 0; break; }
                if (spec_urb_reaped(reaped)) continue;
                queued--;
                if (reaped->status < 0) { STREAM_FAIL(15u, reaped->status); ok = 0; break; }
                u32 alen = (u32)reaped->actual_length;
                if (alen > total - got) alen = total - got;
                if (alen > 0u) {
                    bb_stream_push((const u8 *)reaped->buffer, alen);
                    got += alen;
                }
                if (alen != 2048u) {
                    stop_sub = 1;
                    if (alen > 2048u) g_usb_2k_framing = 0;
                }
                if (!stop_sub && pkts_sub < rem_pkts) {
                    reaped->status        = 0;
                    reaped->actual_length = 0;
                    reaped->buffer_length = (s32)ASYNC_URB_LEN;
                    if (sys_ioctl(fd, USBDEVFS_SUBMITURB, reaped) < 0) stop_sub = 1;
                    else { pkts_sub++; queued++; }
                    if (pkts_sub >= rem_pkts) spec_submit(fd, next);
                }
            }
            if (queued > 0u) {
                for (u32 i = 0u; i < ASYNC_URB_N; i++) sys_ioctl(fd, USBDEVFS_DISCARDURB, &g_async_urbs[i]);
                while (queued > 0u) {
                    struct usbdevfs_urb *reaped = NULL;
                    if (sys_ioctl(fd, USBDEVFS_REAPURB, &reaped) < 0) break;
                    if (spec_urb_reaped(reaped)) continue;
                    queued--;
                }
            }
            g_stream_err_got = got;
            if (!ok) return -1;
            if (got == total) return 0;
        }
    }
    /* Fallback for non-2048 B USB framing (e.g. N3): 16 KiB (1.07 ms) live streaming reads. 8 KiB reads were
     * measured and rejected (section 36: +0.5 ms decode CPU, no m7lag gain). */
    static u8 s_fb_chunk[16384u] __attribute__((aligned(64)));
    const u32 fb_max = (u32)sizeof(s_fb_chunk);
    /* L2 (g_pipe_epoch, on by default): queue the next request before the epoch's last read, as the 2 KiB
     * path does once its last URB is in flight, so the M7 starts the next epoch without waiting for the host's
     * turnaround. spec_submit is a no-op once a request is queued (or pipelining was turned off); spec_read_hdr
     * resends a request that never left the host and turns pipelining off; a failed read turns it off too. */
    const int pipe = g_pipe_epoch && next;
    u32 zlp_n = 0u, halt_clears = 0u;
    while (got < total) {
        u32 rem = total - got;
        u32 chunk = rem > fb_max ? fb_max : rem;
        if (pipe && rem <= fb_max) spec_submit(fd, next);
        s64 n = bulk_xfer(fd, EP_IN, s_fb_chunk, chunk, timeout_ms);
        /* -EPROTO (-71) / -EPIPE (-32) on the bulk IN: a protocol error or stall on
         * the endpoint, not a dead radio (2026-12-14 flight logs: site=16 rc=-71).
         * Clear the halt and read again a few times before declaring the stream
         * failed; the lost chunk is a short gap the decoder re-syncs over. */
        if ((n == -71 || n == -32) && halt_clears < 3u) {
            u32 ep = EP_IN;
            halt_clears++;
            g_usb_halt_clears++;
            (void)sys_ioctl(fd, USBDEVFS_CLEAR_HALT, &ep);
            continue;
        }
        if (n < 0) { STREAM_FAIL(16u, n); g_stream_err_got = got; if (pipe) pipe_epoch_fallback(); return -1; }
        if (n == 0) {
            if (++zlp_n > 16u) { STREAM_FAIL(17u, 0); g_stream_err_got = got; if (pipe) pipe_epoch_fallback(); return -1; }
            continue;
        }
        zlp_n = 0u;
        bb_stream_push(s_fb_chunk, (u32)n);
        got += (u32)n;
    }
    return 0;
}

#ifdef N3_FAST_GAIN_BENCH
/* Only bench builds request the extended reply. A legacy peer never
 * acknowledges it. A failed readback latches the M7 off until restart. */
static void gain_status(struct odji_rsp *r, u32 flags)
{
    fast_active = 0;
    if (!(flags & N3_FAST_REQUEST)) return;
    if (!(r->status & N3_FAST_ACK)) {
        fast_fault = 1;
        out_str("[sdr] no fast gain acknowledgement, using userspace AGC\n");
        return;
    }
    u32 code = (r->status >> 27) & 15u;
    r->status &= 0x07ffffffu;
    if (code > 13u) {
        fast_fault = 1;
        out_str("[sdr] fast gain readback failed, using userspace AGC\n");
        return;
    }
    fast_active = 1;
    g_rf_gain_idx = (s32)code;
    n3_agc_reset_streaks(&g_agc);
}
#endif

static int s2_cmd_stream_to_ring(int fd, u32 cmd, u32 a0, u32 a1, u32 a2, u32 a3,
                                 struct odji_rsp *rsp, u32 tmo)
{
    struct odji_req req = { ODJI_MAGIC, cmd, a0, a1, a2, a3 };
    g_stream_err_site = 0u;
    if (g_spec_pending && !req_eq(&g_spec_req, &req) && spec_consume(fd, tmo) != 0) {
        if (!g_stream_err_site) STREAM_FAIL(1u, 0);
        return -1;
    }
    if (g_spec_pending) {
        g_spec_pending = 0; /* this exact request is already queued at the M7 */
        if (spec_read_hdr(fd, rsp, tmo) != 0) { STREAM_FAIL(2u, 0); return -1; }
    } else {
        s64 wr = bulk_xfer(fd, EP_OUT, &req, sizeof(req), 2000);
        if (wr != (s64)sizeof(req)) { STREAM_FAIL(3u, wr); return -1; }
        if (bulk_read_exact(fd, (u8 *)rsp, sizeof(*rsp), tmo) != 0) { STREAM_FAIL(4u, 0); return -1; }
    }
    if (rsp->magic != ODJI_MAGIC || rsp->cmd != cmd || rsp->len == 0u) {
        STREAM_FAIL(5u, (s64)rsp->status);
        g_stream_err_got = 0u;
        return -1;
    }
#ifdef N3_FAST_GAIN_BENCH
    gain_status(rsp, a3);
#endif
    __atomic_store_n(&g_bb_pk_iq,    (rsp->status >> 16) & 0xffffu, __ATOMIC_RELAXED);
    __atomic_store_n(&g_bb_tx_diag,  (rsp->status >> 6)  & 0x3ffu,  __ATOMIC_RELAXED);
    __atomic_store_n(&g_bb_overruns, rsp->status & 0x3fu,           __ATOMIC_RELAXED);
    if (g_dump_buf) iq_demod_flush(0);   /* bbdump: the event's ring position includes every byte read */
    dump_note(__atomic_load_n(&g_bb_wr, __ATOMIC_RELAXED) + (g_dump_buf ? iq_tail_len() : 0u), rsp->status);
    if (bb_read_epoch(fd, rsp->len, a3, tmo, &req) != 0) return -1;
    return 0;
}

/* Read the queued epoch into the ring without queueing another (the next request differs). */
static int spec_consume(int fd, u32 tmo)
{
    struct odji_rsp rsp;
    g_spec_pending = 0;
    if (spec_read_hdr(fd, &rsp, tmo) != 0) return -1;
    if (rsp.magic != ODJI_MAGIC || rsp.cmd != g_spec_req.cmd || rsp.len == 0u) return -1;
#ifdef N3_FAST_GAIN_BENCH
    gain_status(&rsp, g_spec_req.a3);
#endif
    __atomic_store_n(&g_bb_pk_iq,    (rsp.status >> 16) & 0xffffu, __ATOMIC_RELAXED);
    __atomic_store_n(&g_bb_tx_diag,  (rsp.status >> 6)  & 0x3ffu,  __ATOMIC_RELAXED);
    __atomic_store_n(&g_bb_overruns, rsp.status & 0x3fu,           __ATOMIC_RELAXED);
    if (g_dump_buf) iq_demod_flush(0);
    dump_note(__atomic_load_n(&g_bb_wr, __ATOMIC_RELAXED) + (g_dump_buf ? iq_tail_len() : 0u), rsp.status);
    return bb_read_epoch(fd, rsp.len, g_spec_req.a3, tmo, NULL);
}

/* Read and drop the queued epoch (handle closing after a failure: its samples predate the reset). */
static void spec_discard(int fd)
{
    struct odji_rsp rsp;
    g_spec_pending = 0;
    if (spec_read_hdr(fd, &rsp, 300) != 0 || rsp.magic != ODJI_MAGIC || rsp.len == 0u) return;
    for (u32 left = rsp.len; left > 0u;) { /* stops at 300 ms idle */
        s64 n = bulk_xfer(fd, EP_IN, g_async_buf[0], 65536u, 300u);
        if (n <= 0) break;
        left = ((u64)n >= left) ? 0u : left - (u32)n;
    }
}

/* USB and I/Q preempt whichever decode thread lands on Core 0. Let the
 * others take its unstarted rows. A worker owns its scratch ID throughout.
 * Kick/done publish the job and its results. Only the row claim needs RMW. */
static void par_run_rows(int total, u32 nhelp, u32 id, cvbs_slice_fn fn, void *ctx)
{
    if (!g_par_shared) {
        int y0, y1;
        n3_parfor_slice(total, nhelp, id, &y0, &y1);
        fn(y0, y1, (int)id, ctx);
        return;
    }
    int left = id == 0u && !g_old_rt ? n3_parfor_caller_max(total) : total;   /* the helpers always finish the rest */
    for (; left > 0; left -= N3_PARFOR_BATCH) {
        const int y = __atomic_fetch_add(&g_par_next, N3_PARFOR_BATCH, __ATOMIC_RELAXED);
        if (y >= total) return;
        const int end = y + N3_PARFOR_BATCH;
        fn(y, end < total ? end : total, (int)id, ctx);
    }
}

static void par_helper_loop(int id)
{
    sc6(SYS_setpriority, 0, 0, (u64)(s64)-10, 0, 0, 0);
    set_cpu_affinity(g_dec_cpus); /* Cores 0-2 (exp_dec_cores12: 1-2); Core 3 reserved for n3_analog_disp */
    set_rt_fifo(30);
    n3_rt_budget rb;
    n3_rt_budget_start(&rb, now_us(), thread_cpu_us());
    rb.id = N3_RT_HELP0 + id;
    u32 seen = 0u;
    for (;;) {
        rt_check(&rb, 30);
        u32 g = __atomic_load_n(&g_par_kick[id], __ATOMIC_ACQUIRE);
        if (g == seen) {
            /* Sleep at once, never spin for the next parfor. Normal tasks cannot preempt a FIFO spin, and
             * analog-n3 (9fa657a) lost DJI's dji_sys and the picture after ~15 min with one. */
            futex_wait(&g_par_kick[id], seen);
            continue;
        }
        seen = g;
        int total = g_par_rows;
        u32 nhelp = g_par_active;
        cvbs_slice_fn fn = g_par_fn;
        void *ctx = g_par_ctx;
        par_run_rows(total, nhelp, (u32)id + 1u, fn, ctx);
        __atomic_store_n(&g_par_done[id], seen, __ATOMIC_RELEASE);
        __asm__ volatile("dmb ish" ::: "memory");
        if (__atomic_load_n(&g_par_waiter, __ATOMIC_ACQUIRE) != 0u) {
            futex_wake(&g_par_done[id], 1u);
        }
    }
}

static void par_helper_0(void) { par_helper_loop(0); }
static void par_helper_1(void) { par_helper_loop(1); }

static u32 g_par_calls, g_par_disp, g_par_disp3;   /* telemetry: parfor calls, of them on helpers, on two helpers */
static u32 g_par_balanced;

/* Slices and helper count: n3_parfor_plan.h. Three threads from 24 rows on (8 rows a slice) when the decode mask
 * has three cores; two on a two-core mask (exp_dec_cores12). Before §40.2 two helpers needed >= 45 rows. */
static void parfor_dispatch(int total_rows, cvbs_slice_fn fn, void *ctx)
{
    g_par_calls++;
    const u32 nhelp = g_par_ok ? n3_parfor_helpers(total_rows, g_dec_cpus) : 0u;
    if (nhelp == 0u) {
        fn(0, total_rows, 0, ctx);
        return;
    }
    g_par_disp++;
    if (nhelp == 2u) g_par_disp3++;
    g_par_shared = nhelp == 2u && __atomic_load_n(&g_bb_quad_iq, __ATOMIC_RELAXED);
    if (g_par_shared) {
        __atomic_store_n(&g_par_next, 0, __ATOMIC_RELAXED);
        g_par_balanced++;
    }
    g_par_rows   = total_rows;
    g_par_active = nhelp;
    g_par_fn     = fn;
    g_par_ctx    = ctx;
    __atomic_store_n(&g_par_waiter, 0u, __ATOMIC_RELAXED);
    u32 want[2] = { 0u, 0u };
    for (u32 i = 0u; i < nhelp; i++) {
        want[i] = __atomic_load_n(&g_par_kick[i], __ATOMIC_RELAXED) + 1u;
        __atomic_store_n(&g_par_kick[i], want[i], __ATOMIC_RELEASE);
        futex_wake(&g_par_kick[i], 1u);
    }
    par_run_rows(total_rows, nhelp, 0u, fn, ctx);
    for (u32 i = 0u; i < nhelp; i++) {
        u32 spin = 0u;
        while (__atomic_load_n(&g_par_done[i], __ATOMIC_ACQUIRE) != want[i]) {
            if (++spin < 200u) {
                __asm__ volatile("yield" ::: "memory");
            } else {
                __atomic_store_n(&g_par_waiter, 1u, __ATOMIC_RELEASE);
                __asm__ volatile("dmb ish" ::: "memory");
                u32 cur = __atomic_load_n(&g_par_done[i], __ATOMIC_ACQUIRE);
                if (cur != want[i]) futex_wait(&g_par_done[i], cur);
                __atomic_store_n(&g_par_waiter, 0u, __ATOMIC_RELAXED);
                spin = 0u;
            }
        }
    }
}

/* Wait with < 133 us precision until g_bb_wr >= target: 1; pause / new epoch: 0; deadline_us passed
 * (0 = none): 2 */
static int bb_wait_for_wr(u64 target, u32 expected_epoch, u64 deadline_us)
{
    for (;;) {
        if (__atomic_load_n(&g_bb_pause_req, __ATOMIC_ACQUIRE) ||
            !__atomic_load_n(&g_bb_active, __ATOMIC_ACQUIRE) ||
            __atomic_load_n(&g_bb_epoch, __ATOMIC_ACQUIRE) != expected_epoch) {
            __atomic_store_n(&g_bb_wake_target, ~0ULL, __ATOMIC_RELAXED);
            return 0;
        }
        u64 wr = __atomic_load_n(&g_bb_wr, __ATOMIC_ACQUIRE);
        if (wr >= target) {
            __atomic_store_n(&g_bb_wake_target, ~0ULL, __ATOMIC_RELAXED);
            return 1;
        }
        u32 seq = __atomic_load_n(&g_bb_wake_seq, __ATOMIC_ACQUIRE);
        __atomic_store_n(&g_bb_wake_target, target, __ATOMIC_RELEASE);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        /* Re-check after arming wake_target to eliminate lost-wakeup race */
        if (__atomic_load_n(&g_bb_wr, __ATOMIC_ACQUIRE) >= target) {
            __atomic_store_n(&g_bb_wake_target, ~0ULL, __ATOMIC_RELAXED);
            return 1;
        }
        if (__atomic_load_n(&g_bb_pause_req, __ATOMIC_ACQUIRE) ||
            __atomic_load_n(&g_bb_epoch, __ATOMIC_ACQUIRE) != expected_epoch) {
            __atomic_store_n(&g_bb_wake_target, ~0ULL, __ATOMIC_RELAXED);
            return 0;
        }
        if (deadline_us) {
            u64 t = now_us();
            if (t >= deadline_us) {
                __atomic_store_n(&g_bb_wake_target, ~0ULL, __ATOMIC_RELAXED);
                return 2;
            }
            futex_wait_us(&g_bb_wake_seq, seq, deadline_us - t);
        } else {
            futex_wait(&g_bb_wake_seq, seq);
        }
    }
}

/* Half-precision vector arithmetic (HWCAP_ASIMDHP in AT_HWCAP): the G3's Cortex-A55 has it, an A53 does not.
 * Read once from /proc/self/auxv (no libc). */
static int cpu_has_fp16(void)
{
    static int cached = -1;
    if (cached >= 0) return cached;
    cached = 0;
    s64 fd = sys_open("/proc/self/auxv", 0, 0);
    if (fd < 0) return 0;
    u64 av[64];
    s64 n = sys_read((int)fd, av, sizeof av);
    sys_close((int)fd);
    for (s64 i = 0; i + 1 < n / 8; i += 2)
        if (av[i] == 16u) { cached = (av[i + 1] & (1u << 10)) ? 1 : 0; break; }   /* AT_HWCAP, HWCAP_ASIMDHP */
    return cached;
}

static void demod_ensure_config(u32 vmode, int reset_demod, u32 ant_sel)
{
    u32 cp_on   = __atomic_load_n(&g_cp_ready, __ATOMIC_ACQUIRE);
    u32 want_fs = (vmode == 1u) ? 7680000u : (cp_on ? 15360000u : 10240000u);
    /* What the frame looks like changes between two fields: inside one, the decoder would lose its lock. */
    static int deint, fp16, preset;
    if (!g_cv_inited || reset_demod || !cvbs_field_open(g_cv)) {
        deint  = __atomic_load_n(&g_deinterlace, __ATOMIC_RELAXED);
        fp16   = g_fp16_on && cpu_has_fp16();
        preset = g_cvbs_preset;
    }
    cvbs_cfg_t c;
    c.fs         = want_fs;
    c.std        = (g_std_override == 1) ? CVBS_NTSC : (g_std_override == 2) ? CVBS_PAL : CVBS_AUTO;
    c.mode       = (vmode == 1u || __atomic_load_n(&g_bb_mono, __ATOMIC_RELAXED)) ? CVBS_MODE_MONO : CVBS_MODE_COLOR;
    c.deint      = deint < 0 ? 0 : deint > 3 ? 3 : deint;
    c.invert     = g_invert_fm;
    c.ntsc_vsign = g_ntsc_vflip ? 1 : -1;
    c.parfor     = g_par_ok ? parfor_dispatch : NULL;
    c.no_tnr     = 0;
    c.sat_pct    = g_sat_pct;
    c.auto_level = g_auto_level;
    c.preset     = g_renderer_yuv ? preset : CVBS_PRESET_QUALITY;
    c.channel_filter = cp_on && __atomic_load_n(&g_bb_iq_pref, __ATOMIC_RELAXED);
    c.fp16       = fp16;
    /* c is filled field by field (not cleared): the magic tells the decoder the tuning fields below are set. */
    c.ext_magic  = CVBS_CFG_EXT_MAGIC;
    c.despike    = g_despike;
    c.mono_comb  = (u8)(g_mono_comb ? 1 : 0);
    c.contrast   = (s8)clamp_int(g_contrast, -CVBS_ADJ_MAX, CVBS_ADJ_MAX);
    c.brightness = (s8)clamp_int(g_brightness, -CVBS_ADJ_MAX, CVBS_ADJ_MAX);
    c.gamma      = (s8)clamp_int(g_gamma, -CVBS_ADJ_MAX, CVBS_ADJ_MAX);
    c.sharpness  = (u8)clamp_int(g_sharpness, 0, CVBS_SHARP_MAX);
    /* PAL: 4 strips; 8 only with the exp_strips8 bench file (§36 W3/W4 rejected 6 / 8 strips on dec_us ~13 ms, measured
     * while 30- and 40-row strips still ran parfor on two threads: §40.2) */
    const int fast = g_locked_ntsc && fast_ntsc();
    c.n_strips   = g_strips8 || (g_rows_ahead && fast) ? CVBS_STRIPS_MAX : fast ? CVBS_STRIPS_LOW : CVBS_STRIPS;
    c.weak_adapt    = (u8)(g_weak_adapt ? 1 : 0);
    c.chroma_smooth = g_chroma_smooth;
    c.rows_done     = fast && __atomic_load_n(&g_tail_overlap, __ATOMIC_RELAXED) ? video_tail_rows : NULL;
    g_di_par        = fast;
    c.old_way       = (u8)(g_fix_off & CVBS_OLD_ALL);
    const u32 on_a55 = __atomic_load_n(&g_fm_on_a55, __ATOMIC_RELAXED);
    c.sideband      = (u8)(!cp_on ? 0 : g_rf_bw == 5u ? (on_a55 && !g_sideband ? 4 : 0) : g_sideband == 1 ? (on_a55 ? 2 : 1) : g_sideband == 2 && on_a55 ? 3 : 0);
    if (reset_demod || !g_cv_inited || g_cv_fs != want_fs) {
        cvbs_init(g_cv, &c);
        g_cv_inited = 1;
        g_cv_fs = want_fs;
        g_nolock_streak = 0u;
        g_poor_streak = 0u;
        if (reset_demod) {
            g_locked_ntsc = 0;
            g_pol_locked = 0;
            g_last_good_us = 0ULL;
            for (u32 i = 0u; i < 4u; i++) g_ant_scores[i] = -1000;
            g_ant_probe_idx = 0u;
            g_ant_probe_rem = (ant_sel == 0u) ? 1u : 0u; /* single 4 ms 4-antenna fast diversity probe! */
        }
    } else {
        cvbs_config(g_cv, &c);
    }
    /* Apply forced standard immediately so epochs/static match before the first clean lock. */
    if (g_std_override == 1)      g_locked_ntsc = 1;
    else if (g_std_override == 2) g_locked_ntsc = 0;
}

static s32 compute_rssi_dbm(u32 pk_iq)
{
    s32 gain_atten_db = n3_gain_atten_db(g_rf_gain_idx, g_gain_v2);   /* measured steps, ANALOG_RESEARCH 34.7 */
    s32 dbm = -112 + approx_20log10(pk_iq * 6u + 1u) - 10 + gain_atten_db;
    if (dbm < -115) dbm = -115;
    if (dbm > -20)  dbm = -20;
    return dbm;
}

/* The decoder's view of the ring: closed holes still in reach, plus one still open at the head. wr is read
 * first: the stream thread records a hole before it publishes the bytes after it, so every hole below wr is
 * seen (a close between the hole loads only shows it twice). */
static cvbs_span_t g_cv_holes[BB_HOLES + 1u];
static void bb_view(cvbs_view_t *v)
{
    const u64 wr = __atomic_load_n(&g_bb_wr, __ATOMIC_ACQUIRE);
    const u64 op = __atomic_load_n(&g_bb_hole_open, __ATOMIC_ACQUIRE);
    const u32 hn = __atomic_load_n(&g_bb_hole_n, __ATOMIC_ACQUIRE);
    u64 fl = __atomic_load_n(&g_bb_epoch_start_wr, __ATOMIC_ACQUIRE);
    const u64 keep = (u64)(BB_RING_SZ - 65536u);       /* margin against the writer lapping a read */
    if (wr > keep && wr - keep > fl) fl = wr - keep;
    int n = 0;
    for (u32 k = 0u; k < BB_HOLES && k < hn; k++) {
        const u32 h = (hn - 1u - k) % BB_HOLES;
        if (g_bb_holes[h].e <= fl) break;               /* older holes lie further back */
        g_cv_holes[n].s = g_bb_holes[h].s;
        g_cv_holes[n].e = g_bb_holes[h].e;
        n++;
    }
    if (op) { g_cv_holes[n].s = op - 1ULL; g_cv_holes[n].e = wr; n++; }
    v->buf = g_bb_ring;
    v->mask = BB_RING_SZ - 1u;
    v->wr = wr;
    v->floor = fl;
    v->holes = g_cv_holes;
    v->n_holes = n;
}

/* A field still open when its next strip is this late (past the time its last sample was due) closes now, its
 * missing rows concealed: a radio seize stalls the stream for 6 ms, and waiting would show it a field later. */
#define FIELD_LATE_US 2500ULL

static volatile u64 g_poll_max_us = 0ULL;   /* longest the USB thread was busy with commands between two reads */

static u64 thread_major_faults(void)
{
    s64 ru[18];
    mset(ru, 0, sizeof ru);
    sc6(SYS_getrusage, 1u /* RUSAGE_THREAD */, (u64)ru, 0, 0, 0, 0);
    return (u64)ru[9];   /* ru_majflt: after two timevals and five longs */
}

/* was: the counter before n3_freeze_shown, with the longest single calls of the pause. */
static __attribute__((noinline)) void freeze_report(int cause, const n3_freeze *was, const n3_freeze *fz, u64 majflt)
{
    static const char *const CAUSE[] = { "", "picture-file", "stream", "decode", "other" };
    char m[256], *mp = m;
    __atomic_store_n(&g_st_freezes, fz->count, __ATOMIC_RELAXED);
    __atomic_store_n(&g_st_freeze_max, fz->longest_ms, __ATOMIC_RELAXED);
    mp = buf_str(mp, "[freeze] ms=");  mp = buf_u64(mp, fz->last_ms);
    mp = buf_str(mp, " cause=");       mp = buf_str(mp, CAUSE[cause]);
    mp = buf_str(mp, " file_ms=");     mp = buf_u64(mp, was->file / 1000ULL);
    mp = buf_str(mp, " wait_ms=");     mp = buf_u64(mp, was->wait / 1000ULL);
    mp = buf_str(mp, " dec_ms=");      mp = buf_u64(mp, was->dec / 1000ULL);
    mp = buf_str(mp, " poll_ms=");     mp = buf_u64(mp, __atomic_load_n(&g_poll_max_us, __ATOMIC_RELAXED) / 1000ULL);
    mp = buf_str(mp, " majflt=");      mp = buf_u64(mp, majflt);
    mp = buf_str(mp, " n=");           mp = buf_u64(mp, fz->count);
    *mp++ = '\n';
    log_write(1, m, (size_t)(mp - m));
}

/* Decode worker: strips as the stream arrives (cvbs_need / cvbs_step), staged rows to SHM3 as they finish,
 * each field presented when it closes. No lock: static after 120 ms (the last field holds until then). */
static void demod_worker_main(void)
{
    u32 seen_epoch = 0xffffffffu, seen_freq = 0u, seen_reset_epoch = 0u, last_vmode = 0xffffffffu;
    int field_rows = 0;           /* rows of the open field already finished */
    int field_poor = 0;           /* its strips that coasted on the grid or slipped */
    n3_video_lock video_lock;
    mset(&video_lock, 0, sizeof video_lock);
    u32 conc_seen = 0u;
    u64 epoch_us = 0ULL, snow_us = 0ULL;
    u32 snow_n = 0u;
    /* [perf], over 128 fields */
    u32 p_fields = 0u, p_steps = 0u, p_late = 0u, p_conc = 0u, p_err[8] = { 0u };
    u64 p_dec_us = 0ULL, p_ren_us = 0ULL, p_arr_us = 0ULL;
    u32 p_arr_n = 0u;
    u64 p_q_us = 0ULL;   /* stream ahead of the decoder when it starts the closing step */
    u64 step_need = 0ULL;
    n3_field_clock field_clock = { 0 };
    n3_freeze fz;
    mset(&fz, 0, sizeof fz);
    u64 majflt = thread_major_faults();   /* at the last [perf] line */

    log_use_ring(&g_log_video);
    sc6(SYS_setpriority, 0, 0, (u64)(s64)-10, 0, 0, 0); /* high demod priority below USB3 reaper (-16) */
    set_cpu_affinity(g_dec_cpus); /* Cores 0-2 (exp_dec_cores12: 1-2); Core 3 reserved for n3_analog_disp */
    set_rt_fifo(30);
    n3_rt_budget rb;
    if (g_old_rt) n3_rt_budget_start(&rb, now_us(), thread_cpu_us());
    else          n3_rt_budget_start_cap(&rb, now_us(), thread_cpu_us(), N3_RT_DEC_DRAIN_PCT, N3_RT_DEC_FULL_US);
    rb.id = N3_RT_DEC;
    u64 p_cpu[N3_RT_IDS] = { 0ULL }, p_cpu_wall = now_us();   /* at the last [perf] line */

    for (;;) {
        rt_check(&rb, 30);
        if (__atomic_load_n(&g_bb_pause_req, __ATOMIC_ACQUIRE) ||
            !__atomic_load_n(&g_bb_active, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&g_bb_paused, 1u, __ATOMIC_RELEASE);
            g_stage_open = 0;
            field_rows = 0;
            u32 wseq = __atomic_load_n(&g_bb_wake_seq, __ATOMIC_ACQUIRE);
            if (__atomic_load_n(&g_bb_pause_req, __ATOMIC_ACQUIRE) ||
                !__atomic_load_n(&g_bb_active, __ATOMIC_ACQUIRE)) {
                futex_wait(&g_bb_wake_seq, wseq);
            }
            continue;
        }
        __atomic_store_n(&g_bb_paused, 0u, __ATOMIC_RELEASE);

        u32 cur_epoch = __atomic_load_n(&g_bb_epoch, __ATOMIC_ACQUIRE);
        u32 cur_vmode = __atomic_load_n(&g_bb_vmode, __ATOMIC_ACQUIRE);
        u32 cur_ant   = __atomic_load_n(&g_bb_ant,   __ATOMIC_RELAXED);
        u32 cur_chain = __atomic_load_n(&g_bb_chain, __ATOMIC_RELAXED);
        u32 cur_freq  = __atomic_load_n(&g_bb_freq,  __ATOMIC_RELAXED);
        u32 cur_band  = __atomic_load_n(&g_bb_band,  __ATOMIC_RELAXED);
        u32 cur_ch    = __atomic_load_n(&g_bb_ch,    __ATOMIC_RELAXED);
        u32 cur_pk    = __atomic_load_n(&g_bb_pk_iq, __ATOMIC_RELAXED);
        u32 cur_reset_ep = __atomic_load_n(&g_bb_reset_epoch, __ATOMIC_ACQUIRE);
        int do_reset     = (cur_reset_ep != seen_reset_epoch) ? 1 : 0;
        if (do_reset) seen_reset_epoch = cur_reset_ep;
        (void)cur_chain;

        if (cur_epoch != seen_epoch || cur_vmode != last_vmode || do_reset) {
            /* new stream epoch (retune, antenna, mode): positions before it are another signal */
            const int same_camera = cur_freq == seen_freq && cur_vmode == last_vmode && !do_reset;
            seen_freq = cur_freq;
            seen_epoch = cur_epoch;
            last_vmode = cur_vmode;
            g_stage_open = 0;
            field_rows = 0;
            field_poor = 0;
            epoch_us = now_us();
            n3_freeze_restart(&fz);
            mset(&video_lock, 0, sizeof video_lock);
            __atomic_store_n(&g_st_on_time, 0u, __ATOMIC_RELAXED);
            demod_ensure_config(cur_vmode, do_reset, cur_ant);
            if (same_camera) cvbs_restart(g_cv);
            else cvbs_reset(g_cv);
            conc_seen = cvbs_stats(g_cv)->rows_concealed;
        } else {
            demod_ensure_config(cur_vmode, 0, cur_ant);
        }

        int late = 0;
        const u64 need = cvbs_need(g_cv);
        step_need = need;
        if (need) {
            const u64 wr = __atomic_load_n(&g_bb_wr, __ATOMIC_ACQUIRE);
            if (wr < need) {
                if (need - wr > (u64)(g_cv_fs >> 2)) {
                    /* Physically impossible >250 ms future target: reset grid instead of stalling */
                    out_str("[wdog] cvbs_need >250ms ahead of wr -> cvbs_reset\n");
                    cvbs_reset(g_cv);
                    conc_seen = cvbs_stats(g_cv)->rows_concealed;
                    g_stage_open = 0;
                    field_rows = 0;
                    field_poor = 0;
                    continue;
                }
                u64 dl = (field_rows > 0)
                    ? (now_us() + (need - wr) * 1000000ULL / g_cv_fs + FIELD_LATE_US)
                    : (now_us() + 250000ULL);
                const u64 w0 = now_us();
                int w = bb_wait_for_wr(need, seen_epoch, dl);
                n3_freeze_max(&fz.wait, now_us() - w0);
                if (w == 0) continue;
                if (w == 2 && field_rows == 0) continue; /* safety wakeup: never block forever */
                late = (w == 2);
            }
        }

        cvbs_out_t o;
        const u64 t0 = now_us();
        const u64 wr_at_step = __atomic_load_n(&g_bb_wr, __ATOMIC_ACQUIRE);
        if (late) {
            cvbs_close_field(g_cv, &o);
            p_late++;
        } else {
            cvbs_view_t v;
            bb_view(&v);
            cvbs_step(g_cv, &v, &o);
        }
        const u64 t1 = now_us();
        p_dec_us += t1 - t0;
        n3_freeze_max(&fz.dec, t1 - t0);
        p_steps++;
        p_err[o.err & 7]++;
#if N3_CVBS_SYNC_DIAGNOSTICS
        log_hsync_step(t1, cur_epoch);
#endif
        if (o.err == CVBS_E_WEAK || o.err == CVBS_E_SLIP) field_poor++;
        const cvbs_stats_t *st = cvbs_stats(g_cv);

        if (o.locked) {
            g_fill_byte = (u32)cvbs_fill_byte(g_cv);
            g_locked_ntsc = (st->std == CVBS_NTSC && g_std_override != 2) ? 1 : 0;
            g_last_good_us = t1;
            g_nolock_streak = 0u;
            g_pol_locked = 1;
        } else {
            fz.lost = 1;
        }

        if (o.field_done) {
            n3_video_lock_field(&video_lock, t1, epoch_us, (unsigned)o.hsync_on_time);
            /* The fine tuning is not part of the channel the status names. */
            __atomic_store_n(&g_st_carrier_khz, cvbs_carrier_khz(g_cv) + (g_nf_override ? 0 : 1000 * g_finetune_nf), __ATOMIC_RELAXED);
            __atomic_store_n(&g_st_on_time, (u32)o.hsync_on_time, __ATOMIC_RELAXED);
            int rows = 0;
            cvbs_field(g_cv, &rows, NULL);
            const u32 conc = (st->rows_concealed >= conc_seen) ? (st->rows_concealed - conc_seen) : st->rows_concealed;
            conc_seen = st->rows_concealed;
            p_conc += conc;
            const u32 hs = (rows > 0 && conc < (u32)rows) ? 100u - 100u * conc / (u32)rows : 0u;
            const s32 dbm = compute_rssi_dbm(cur_pk);
            const u32 clk = (u32)(st->click_rate * 1000.0f);
            g_pipe_dbm = dbm;
            g_pipe_hsync = hs;
            g_last_pk_iq = cur_pk;
            __atomic_store_n(&g_pipe_click_x1000, clk, __ATOMIC_RELAXED);
            g_on_time_ref = !late;
#if N3_CVBS_SYNC_DIAGNOSTICS
            log_abnormal_field(&o, t1, cur_epoch, g_shm_seq_counter + 1, late);
#endif
            const u32 fnum = ++g_pipe_frames;
            /* field's last samples in: timed below (arr2buf_us=), and by the sample clock on the slot (lat_us=, vsync_wait_us=) */
            const u64 arr = (!late && step_need) ? bb_arrival_us(step_need) : 0ULL;
            const u64 field_end = n3_field_end(&field_clock, step_need, arr, g_cv_fs);
            const u64 r0 = now_us();
            render_live_video_canvas(cur_freq, BAND_NAMES[cur_band], cur_ch, dbm, cur_ant, hs,
                                     ++g_shm_seq_counter, 1, NULL, 0u, field_end);
            const u64 r1 = now_us();
            p_ren_us += r1 - r0;
            n3_freeze_max(&fz.file, r1 - r0);
            const n3_freeze was = fz;
            const int frozen = n3_freeze_shown(&fz, r1, 1);
            if (frozen) freeze_report(frozen, &was, &fz, thread_major_faults() - majflt);
            if (arr && r1 >= arr && r1 - arr < 200000ULL) {
                p_arr_us += r1 - arr; p_arr_n++;
                if (wr_at_step > step_need) p_q_us += (wr_at_step - step_need) * 1000000ULL / g_cv_fs;
            }
            g_field_seq++;
            g_stage_open = 0;
            if (fnum == 1u || (fnum & 15u) == 0u)
                write_analog_status(1, dbm, fnum, (u32)((r1 - g_pipe_t_start) / 1000000ULL));

            /* AUTO diversity: only re-probe after sustained poor fields (~0.75s) so brief blips
             * never interrupt a locked 60 FPS N3 stream every 4-5s */
            const int bad = field_poor > 0;
            if (cur_ant == 0u && g_ant_probe_rem == 0u && bad && cur_pk >= 15u && cur_pk < 850u) {
                if (++g_poor_streak >= 45u) {
                    u64 last_p = __atomic_load_n(&g_last_div_probe_us, __ATOMIC_RELAXED);
                    if (last_p == 0ULL || r1 - last_p >= __atomic_load_n(&g_probe_gap_us, __ATOMIC_RELAXED)) {
                        g_poor_streak = 0u;
                        __atomic_store_n(&g_last_div_probe_us, r1, __ATOMIC_RELAXED);
                        g_ant_probe_rem = 1u;
                    } else {
                        g_poor_streak = 20u;
                    }
                }
            } else if (!bad) {
                g_poor_streak = 0u;
            }
            field_rows = 0;
            field_poor = 0;

            if (++p_fields >= 128u) {
                char pb[832], *pp = pb;   /* ~600 B typical, up to ~50 more with n3_iq_dc.h */
                __atomic_store_n(&g_st_dec_us, (u32)(p_dec_us / p_fields), __ATOMIC_RELAXED);
                __atomic_store_n(&g_st_conc_pct, (u32)((u64)p_conc * 100u / ((u64)p_fields * (u64)(rows > 0 ? rows : 1))), __ATOMIC_RELAXED);
                __atomic_store_n(&g_st_fp16, (u32)(g_fp16_on && cpu_has_fp16()), __ATOMIC_RELAXED);
                __atomic_store_n(&g_st_chain, cur_chain, __ATOMIC_RELAXED);
                __atomic_store_n(&g_st_dual_fb, (u32)(g_dual_fallback ? 1 : 0), __ATOMIC_RELAXED);
                __atomic_store_n(&g_st_valid, 1u, __ATOMIC_RELAXED);
                pp = buf_str(pp, "[perf] mode=V10 vm="); pp = buf_u64(pp, (u64)cur_vmode); pp = buf_str(pp, " fp16="); pp = buf_u64(pp, (u64)(g_fp16_on && cpu_has_fp16()));
                pp = buf_str(pp, " std="); pp = buf_str(pp, st->std == CVBS_PAL ? "PAL" : "NTSC");
                pp = buf_str(pp, " il="); pp = buf_u64(pp, (u64)st->interlaced);
                pp = buf_str(pp, " clr="); pp = buf_u64(pp, (u64)st->color);
                pp = buf_str(pp, " di="); pp = buf_u64(pp, (u64)__atomic_load_n(&g_deinterlace, __ATOMIC_RELAXED));
                pp = buf_str(pp, " ant="); pp = buf_str(pp, ant_chain_name(cur_chain));
                pp = buf_str(pp, " fps="); pp = buf_u64(pp, (u64)g_live_fps);
                pp = buf_str(pp, " dec_us="); pp = buf_u64(pp, p_dec_us / p_fields);
                pp = buf_str(pp, " steps="); pp = buf_u64(pp, (u64)p_steps);
                pp = buf_str(pp, " par="); pp = buf_u64(pp, (u64)g_par_calls); pp = buf_str(pp, "/"); pp = buf_u64(pp, (u64)g_par_disp);
                pp = buf_str(pp, "/"); pp = buf_u64(pp, (u64)g_par_ok);
                pp = buf_str(pp, " par3="); pp = buf_u64(pp, (u64)g_par_disp3);   /* of them on three threads */
                pp = buf_str(pp, " bal="); pp = buf_u64(pp, (u64)g_par_balanced);
                pp = buf_str(pp, " ren_us="); pp = buf_u64(pp, p_ren_us / p_fields);
                pp = buf_str(pp, " di_us="); pp = buf_u64(pp, g_di_us_acc / p_fields);   /* native rows, per field */
                pp = buf_str(pp, " arr2buf_us="); pp = buf_u64(pp, p_arr_n ? p_arr_us / p_arr_n : 0ULL);
                pp = buf_str(pp, " q_us="); pp = buf_u64(pp, p_arr_n ? p_q_us / p_arr_n : 0ULL);
                pp = buf_str(pp, " late="); pp = buf_u64(pp, (u64)p_late);
                pp = buf_str(pp, " conc%="); pp = buf_u64(pp, (u64)p_conc * 100u / ((u64)p_fields * (u64)(rows > 0 ? rows : 1)));
                pp = buf_str(pp, " err=");
                for (int i = 0; i < 8; i++) { if (i) *pp++ = ','; pp = buf_u64(pp, (u64)p_err[i]); }
                pp = buf_str(pp, " clk="); pp = buf_u64(pp, (u64)clk);
                pp = buf_str(pp, " burst%="); pp = buf_u64(pp, (u64)(st->burst * 100.0f));
                pp = buf_str(pp, " L="); pp = buf_u64(pp, (u64)(st->line_len * 1000.0));
                pp = buf_str(pp, " reacq="); pp = buf_u64(pp, (u64)st->reacq);
                pp = buf_str(pp, " slips="); pp = buf_u64(pp, (u64)st->slips);
                pp = buf_str(pp, " holes="); pp = buf_u64(pp, (u64)__atomic_load_n(&g_bb_hole_n, __ATOMIC_RELAXED));
                pp = buf_str(pp, " ovr="); pp = buf_u64(pp, (u64)__atomic_load_n(&g_bb_overruns, __ATOMIC_RELAXED));
                u32 txd = __atomic_load_n(&g_bb_tx_diag, __ATOMIC_RELAXED);
                pp = buf_str(pp, " dup="); pp = buf_u64(pp, (u64)((txd >> 9) & 1u));
                pp = buf_str(pp, " txw="); pp = buf_u64(pp, (u64)((txd >> 6) & 7u));
                pp = buf_str(pp, " m7lag_us="); pp = buf_u64(pp, (u64)(txd & 63u) * 250u);
                pp = buf_str(pp, " pf="); pp = buf_u64(pp, (u64)__atomic_load_n(&g_bb_iq_pref, __ATOMIC_RELAXED));
                pp = buf_str(pp, " cp="); pp = buf_u64(pp, (u64)__atomic_load_n(&g_cp_ready, __ATOMIC_RELAXED));
                pp = buf_str(pp, " dcfit="); pp = buf_u64(pp, (u64)dcfit_on());
                if (bw5_v2_on()) pp = buf_str(pp, " bw5v2=1");   /* only while the 20 MHz rules v2 are sent */
                pp = buf_str(pp, " usb_ms="); pp = buf_u64(pp, (u64)__atomic_load_n(&g_bb_usb_ms, __ATOMIC_RELAXED));
                pp = buf_str(pp, " rtdrop="); pp = buf_u64(pp, (u64)__atomic_load_n(&g_rt_drops, __ATOMIC_RELAXED));
                /* decode thread, helper 1, helper 2, I/Q thread: real time given up (since start), CPU since the last line */
                pp = buf_str(pp, " rtd=");
                for (int i = 0; i < N3_RT_IDS; i++) { if (i) *pp++ = ','; pp = buf_u64(pp, (u64)__atomic_load_n(&g_rt_drops_of[i], __ATOMIC_RELAXED)); }
                pp = buf_str(pp, " cpu%=");
                for (int i = 0; i < N3_RT_IDS; i++) {
                    const u64 cpu = __atomic_load_n(&g_rt_cpu_us[i], __ATOMIC_RELAXED);
                    if (i) *pp++ = ',';
                    pp = buf_u64(pp, r1 > p_cpu_wall ? (cpu - p_cpu[i]) * 100u / (r1 - p_cpu_wall) : 0ULL);
                    p_cpu[i] = cpu;
                }
                p_cpu_wall = r1;
                pp = buf_str(pp, " freezes="); pp = buf_u64(pp, (u64)fz.count);
                pp = buf_str(pp, " freeze_max_ms="); pp = buf_u64(pp, (u64)fz.longest_ms);
                pp = buf_str(pp, " restarts="); pp = buf_u64(pp, (u64)fz.restarts);
                pp = buf_str(pp, " poll_ms="); pp = buf_u64(pp, __atomic_exchange_n(&g_poll_max_us, 0ULL, __ATOMIC_RELAXED) / 1000ULL);
                const u64 mf = thread_major_faults();
                pp = buf_str(pp, " majflt="); pp = buf_u64(pp, mf - majflt);
                majflt = mf;
                /* L2 epoch pipelining in effect (on by default; 0 after set-pipe-epoch 0, no_pipe_epoch or a
                 * failed read) */
                pp = buf_str(pp, " l2="); pp = buf_u64(pp, (u64)(g_pipe_epoch && !g_spec_disabled));
                /* I/Q thread: pushes dropped on a full ring (since start), largest backlog since the last line */
                pp = buf_str(pp, " iqdrop="); pp = buf_u64(pp, (u64)__atomic_load_n(&g_iq_drops, __ATOMIC_RELAXED));
                pp = buf_str(pp, " iqpk_kb="); pp = buf_u64(pp, (u64)(__atomic_exchange_n(&g_iq_peak, 0u, __ATOMIC_RELAXED) >> 10));
                /* Gain index and input level now, steps switched off by set-fix-off */
                pp = buf_str(pp, " gi="); pp = buf_u64(pp, (u64)g_rf_gain_idx);
                pp = buf_str(pp, " pk="); pp = buf_u64(pp, (u64)cur_pk);
                pp = buf_str(pp, " fix="); pp = buf_u64(pp, (u64)g_fix_off);
                /* Where the DC tracking detector may run: in use now, DC steps and step fits since the last line */
                if (g_iq_dc || (g_rf_bw == 5u && g_bw5_multi)) {
                    static u32 s_steps, s_fits;
                    const u32 st = __atomic_load_n(&g_iq_dcs.steps, __ATOMIC_RELAXED);
                    const u32 ft = __atomic_load_n(&g_iq_dcs.fits, __ATOMIC_RELAXED);
                    pp = buf_str(pp, " iqdc="); pp = buf_u64(pp, (u64)g_iq_dc_run);
                    pp = buf_str(pp, " iqdcst="); pp = buf_u64(pp, (u64)(st - s_steps));
                    pp = buf_str(pp, " iqdcfit="); pp = buf_u64(pp, (u64)(ft - s_fits));
                    s_steps = st; s_fits = ft;
                }
                *pp++ = '\n';
                log_write(1, pb, (size_t)(pp - pb));
                p_fields = p_steps = p_late = p_conc = 0u;
                for (int i = 0; i < 8; i++) p_err[i] = 0u;
                p_dec_us = p_ren_us = p_arr_us = 0ULL;
                g_di_us_acc = 0ULL;
                p_arr_n = 0u;
                p_q_us = 0ULL;
            }
        } else if (o.rows_to > o.rows_from) {
            field_rows = o.rows_to;
            video_stage_rows(o.rows_to);
            n3_freeze_max(&fz.file, now_us() - t1);
        }

        if (!o.locked) {
            /* no lock for a while: static, AUTO diversity probe, I/Q pre-filter (g_nolock_streak ~ fields) */
            const u64 since = g_last_good_us > epoch_us ? g_last_good_us : epoch_us;
            const u64 lost_us = t1 > since ? t1 - since : 0ULL;
            const u32 nl = lost_us >= 20000000ULL ? 1000u : (u32)(lost_us / 20000ULL);
            const s32 dbm = compute_rssi_dbm(cur_pk);
            g_pipe_dbm = dbm;
            g_pipe_hsync = 0u;
            if (cur_pk >= 15u && cur_pk < 850u) {
                if (nl >= 25u && g_nolock_streak < 25u)   /* lock lost >=0.5s: re-probe after 8s cooldown */
                    __atomic_store_n(&g_probe_gap_us, 8000000ULL, __ATOMIC_RELAXED);
                g_nolock_streak = nl;
                if (cur_ant == 0u && g_ant_probe_rem == 0u && nl >= 25u) {
                    u64 last_p = __atomic_load_n(&g_last_div_probe_us, __ATOMIC_RELAXED);
                    if (last_p == 0ULL || t1 - last_p >= __atomic_load_n(&g_probe_gap_us, __ATOMIC_RELAXED)) {
                        __atomic_store_n(&g_last_div_probe_us, t1, __ATOMIC_RELAXED);
                        g_ant_probe_rem = 1u;
                    }
                }
            }
            if (lost_us > 120000ULL && !cvbs_has_grid(g_cv) &&
                !n3_video_lock_recent(&video_lock, t1) &&
                t1 - snow_us >= 33000ULL) {   /* ~30 FPS static keeps the E3T cool */
                __atomic_store_n(&g_st_on_time, 0u, __ATOMIC_RELAXED);
                snow_us = t1;
                u32 fnum = ++g_pipe_frames;
                render_live_video_band(cur_freq, BAND_NAMES[cur_band], cur_ch, dbm, cur_ant, 0u,
                                       ++g_shm_seq_counter, 0, (const s8 *)g_bb_ring, BB_RING_SZ, 0ULL);
                const n3_freeze was = fz;
                const int frozen = n3_freeze_shown(&fz, t1, 0);
                if (frozen) freeze_report(frozen, &was, &fz, thread_major_faults() - majflt);
                if ((++snow_n & 15u) == 1u)
                    write_analog_status(dbm > -80 ? 1 : 0, dbm, fnum, (u32)((t1 - g_pipe_t_start) / 1000000ULL));
            }
        }
    }
}

static void pipe_drain(void)
{
    bb_pause_worker();
}

/* 0, or -1 when the data did not all reach the file (EIO, ENOSPC, card gone). */
static int write_all(int fd, const void *buf, size_t len)
{
    const u8 *p = (const u8 *)buf;
    size_t rem = len;
    while (rem > 0u) {
        s64 n = sys_write(fd, p, rem);
        if (n == -4) continue; /* EINTR */
        if (n <= 0) return -1;
        p += (size_t)n;
        rem -= (size_t)n;
    }
    return 0;
}
/* ---- Main entry point ---- */
int c_main(int argc, char **argv)
{
    sys_mkdir(ODJI_DIR, 0777);
    load_saved_scan_results();

    int mode_scan_once = 0;
    int scan_all = 0;
    const char *ppm_out = NULL;

    for (int i = 1; i < argc; i++) {
        if (streq(argv[i], "--scan-once")) {
            mode_scan_once = 1;
            if (i + 1 < argc && streq(argv[i + 1], "all")) { scan_all = 1; i++; }
            else if (i + 1 < argc && streq(argv[i + 1], "common")) { scan_all = 0; i++; }
        } else if (streq(argv[i], "--invert") && i + 1 < argc) {
            g_invert_fm = parse_dec(argv[++i]) ? 1 : 0;
        } else if (streq(argv[i], "--aspect") && i + 1 < argc) {
            const char *a = argv[++i];
            g_aspect_16_9 = (starts_with(a, "16")) ? 1 : 0;
        } else if (streq(argv[i], "--ppm") && i + 1 < argc) {
            ppm_out = argv[++i];
        } else if (streq(argv[i], "--version")) {
            out_str("AnalG3N v" ANALG3N_VERSION "\n");
            return 0;
        } else if (streq(argv[i], "--help") || streq(argv[i], "-h")) {
            out_str("Usage: s2_sdr_daemon [--daemon | --scan-once [common|all]] [--aspect 4:3|16:9] [--invert 0|1] [--ppm file] [--version]\n");
            return 0;
        }
    }
    out_str("[sdr] AnalG3N v" ANALG3N_VERSION " s2_sdr_daemon\n");
    /* L2 epoch pipelining: on unless the opt-out file exists (analog.cmd set-pipe-epoch can change it later). */
    n3_iq_demod_init(&g_iq_dem);   /* FM_FLG_IQ_OUT: builds the 64x64 atan2 table once (~4 KiB) */
    g_pipe_epoch = path_exists(PATH_NO_PIPE_EPOCH) ? 0 : 1;
    if (!g_pipe_epoch) out_str("[sdr] " PATH_NO_PIPE_EPOCH ": L2 epoch pipelining off\n");
    /* 20 MHz read-loop rules (s2_bw5_v2.h): on unless the opt-out file exists (set-bw5-v2 can change it later). */
    g_bw5_v2 = path_exists(PATH_NO_BW5_V2) ? 0u : 1u;
    if (!g_bw5_v2) out_str("[sdr] " PATH_NO_BW5_V2 ": 20 MHz read-loop rules v2 off\n");
    /* Path-alignment pre-arm: on unless the opt-out file exists (set-pa-prearm can change it later). */
    g_pa_prearm = path_exists(PATH_NO_PA_PREARM) ? 0u : 1u;
    if (!g_pa_prearm) out_str("[sdr] " PATH_NO_PA_PREARM ": path-alignment pre-arm off\n");
    /* Weak-signal filters: weak_adapt on unless opt-out; chroma_smooth off unless opt-in (set-* can change later). */
    g_weak_adapt = path_exists(PATH_NO_WEAK_ADAPT) ? 0 : 1;
    g_chroma_smooth = path_exists(PATH_EXP_CHROMA_SMOOTH) ? 1 : 0;
    if (!g_weak_adapt) out_str("[sdr] " PATH_NO_WEAK_ADAPT ": noise-adaptive deinterlace / grain / comb thresholds off\n");
    if (g_chroma_smooth) out_str("[sdr] " PATH_EXP_CHROMA_SMOOTH ": vertical chroma smoothing and coring on\n");
    /* Bench opt-ins (before the decode threads start: they read g_dec_cpus once). */
    g_strips8 = path_exists(PATH_EXP_STRIPS8) ? 1 : 0;
    g_tail_overlap = path_exists(PATH_NO_TAIL_OVERLAP) ? 0u : 1u;
    if (!g_tail_overlap) out_str("[sdr] " PATH_NO_TAIL_OVERLAP ": last strip sent whole\n");
    g_dec_cpus = path_exists(PATH_EXP_DEC_CORES12) ? N3_DEC_CPUS_CORES12 : N3_DEC_CPUS_DEFAULT;
    g_rows_ahead = path_exists(PATH_NO_ROWS_AHEAD) ? 0 : 1;
    if (g_rows_ahead) out_str("[sdr] rows ahead of the scan: 8 decoder strips per NTSC field\n");
    g_old_rt = path_exists(PATH_EXP_OLD_RT) ? 1 : 0;
    n3_iqdc_init(&g_iq_dcs);
    g_iq_dc_ok = cpu_has_fp16();
    g_iq_dc = g_iq_dc_ok && !path_exists(PATH_NO_IQ_DC);
    g_no_ant_iq = path_exists(PATH_NO_ANT_IQ) ? 1 : 0;
    if (g_no_ant_iq) out_str("[sdr] " PATH_NO_ANT_IQ ": DUAL, AUTO and single antennas on the CP detector\n");
    if (g_strips8) out_str("[sdr] " PATH_EXP_STRIPS8 ": 8 decoder strips per field\n");
    if (!g_iq_dc) out_str(g_iq_dc_ok ? "[sdr] " PATH_NO_IQ_DC ": 10 MHz QUAD on the older FM detector\n"
                                     : "[sdr] no half-precision vectors: 10 MHz QUAD on the older FM detector\n");
    if (g_old_rt) out_str("[sdr] " PATH_EXP_OLD_RT ": decode thread with the old real-time limits\n");
    if (g_dec_cpus != N3_DEC_CPUS_DEFAULT) out_str("[sdr] " PATH_EXP_DEC_CORES12 ": decode threads on Cores 1-2, parfor in two\n");

    /* Snapshot current analog.cmd EOF BEFORE any USB probe so commands arriving during startup are never lost */
    sdr_cmd_cursor cmd_cur = { 0, 0 };
    {
        s64 cfd = sys_open(PATH_ANALOG_CMD, O_RDONLY, 0);
        if (cfd >= 0) {
            sdr_cmd_tail((int)cfd, &cmd_cur);
            sys_close((int)cfd);
        }
    }
    /* Tell the launcher the snapshot is taken: it appends set-mode only after this
     * (n3_analog_launcher.sh start_daemon_and_tune), so the first tune is never
     * skipped as "old" by a slow daemon start. */
    {
        s64 rfd = sys_open(ODJI_DIR "/sdr_daemon.ready", O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (rfd >= 0) sys_close((int)rfd);
    }

    int fd = -1;
    struct odji_rsp rsp;
    if (mode_scan_once) {
        if (ensure_analog_rf(&fd) != 0) {
            err_str("ERROR: Sparrow2 volatile Analog RF not available\n");
            return 1;
        }
    } else {
        /* Daemon mode starts cleanly in DIGITAL standby even on stock unhooked Sparrow2! */
        probe_hook_live(&fd);
    }

    u64 t_start = now_us();

    /* Mode 1: One-shot live 5 GHz hardware channel scan + canvas snapshot */
    if (mode_scan_once) {
        u32 bb = 4, bc = 4; s32 bdb = -100;
        run_live_scan(fd, scan_all, &bb, &bc, &bdb);
        /* Tune to best channel and capture 1 live spectrum frame */
        u32 nf = mhz_to_nf(BAND_FREQ[bb][bc]);
        u32 tres[2] = {0};
        s2_cmd(fd, CMD_TUNE_5G, nf, 0, 0, 0, &rsp, tres, sizeof(tres), 3000);
        u32 hsync = 0;
        int cvbs_ok = 0;
        if (s2_cmd(fd, CMD_IQ_CAPTURE, 0x00103100u, 0x0003c000u, 0x0cu, 0xffffu,
                   &rsp, g_iq_buf, sizeof(g_iq_buf), 4000) == 0) {
            bdb = process_iq_frame(g_iq_buf, rsp.len, 0u, 0, &hsync, &cvbs_ok);
        }
        render_canvas(1u, BAND_FREQ[bb][bc], BAND_NAMES[bb], bc + 1u, bdb, 0u, hsync, 1u);
        if (ppm_out) save_canvas_ppm(ppm_out);
        write_analog_status(bdb > -80 ? 1 : 0, bdb, 1u, (u32)((now_us() - t_start) / 1000000ULL));
        close_sparrow2_bulk10(fd);
        return 0;
    }

    /* Mode 3: Full continuous background daemon bridging menu.cmd + analog.cmd <-> Sparrow2 */
    sc6(SYS_setpriority, 0, 0, (u64)(s64)-16, 0, 0, 0); /* top USB3 URB reaper priority -> zero Sparrow2 SHARERAM overruns! */
    set_cpu_affinity(1u); /* Core 0 dedicated to USB3 URB reaper */
    set_rt_fifo(45); /* above demod (30) & display (20), below kernel IRQ (50) */
    out_str("s2_sdr_daemon online (standalone Analog Source <-> stock DJI O4 Digital)\n");
    int cur_mode = 0;      /* 0=digital, 1=analog */
    u32 cur_freq = 5806u;
    u32 cur_band = 4u;
    u32 cur_ch   = 5u;
    u32 cur_ant  = ANT_DEFAULT;
    g_ant_set = cur_ant;
    u32 last_tuned_nf = 0u;
    s32 cur_dbm  = -105;
    u32 frames   = 0u;
    u32 hsync    = 0u;
    load_analog_conf(&cur_band, &cur_ch, &cur_freq);
    PUBLISH_TUNED_CH();
    write_analog_status(0, cur_dbm, 0u, 0u);
    g_pipe_t_start = t_start;
    int pipe_pending_reset = 0;
    u64 last_recov_us = 0ULL;
    u32 recov_fast_tries = 0u;
    u32 dead_streak = 0u; /* stream failures since the last good epoch (radio alive but not streaming) */
    int start_wait = 0;      /* 1 = no picture yet since set-mode analog: START_TRIES_MAX applies */
    u32 start_frames = 0u;   /* frames at that moment */
    int site5_reclock = 0;
    u32 dup_streak = 0u;
    u32 dup_fix_tries = 0u;
    u32 quad_rate_tries = 0u; /* quad_rate_action() retunes since the last good epoch */
    u64 last_dup_fix_us = 0ULL;
    shm_share_start();
    lock_hot_memory();
    log_use_ring(&g_log_usb);   /* in use once aux_worker_main runs (g_aux_ok) */
    g_iq_lift = g_iq_dc && path_exists(PATH_EXP_IQ_LIFT);
    if (g_iq_lift) out_str("[sdr] " PATH_EXP_IQ_LIFT ": weak sync tips lifted\n");
    int p0_ok = (spawn_worker_thread(par_helper_0, g_par_stack[0] + sizeof(g_par_stack[0]), CLONE_THREAD_FLAGS) > 0);
    int p1_ok = (spawn_worker_thread(par_helper_1, g_par_stack[1] + sizeof(g_par_stack[1]), CLONE_THREAD_FLAGS) > 0);
    g_par_ok = (p0_ok && p1_ok) ? 1 : 0;
    int worker_ok = (spawn_worker_thread(demod_worker_main, g_worker_stack + sizeof(g_worker_stack), CLONE_THREAD_FLAGS) > 0);
    if (!worker_ok) err_str("s2_sdr_daemon: decode worker thread failed to start, analog shows static only\n");
    g_iq_thread_ok = (spawn_worker_thread(iq_demod_main, g_iq_stack + sizeof(g_iq_stack), CLONE_THREAD_FLAGS) > 0);
    if (!g_iq_thread_ok) err_str("s2_sdr_daemon: I/Q demod thread failed to start, I/Q is demodulated on the USB thread\n");
    __atomic_store_n(&g_aux_ok,
                     spawn_worker_thread(aux_worker_main, g_aux_stack + sizeof(g_aux_stack), CLONE_THREAD_FLAGS) > 0,
                     __ATOMIC_RELEASE);

    for (;;) {
        const u64 poll_t0 = now_us();
        /* 1. Check /data/local/tmp/odji/menu.cmd (from native "ODJI" sidebar entry via mod_menu_inject) */
        {
            char mbuf[64];
            s64 mfd = sys_open(PATH_MENU_CMD, O_RDONLY, 0);
            if (mfd >= 0) {
                s64 mn = sys_read((int)mfd, mbuf, sizeof(mbuf) - 1);
                sys_close((int)mfd);
                sys_unlink(PATH_MENU_CMD);
                if (mn > 0) {
                    mbuf[mn] = 0;
                    /* analog-on is the N3 UI guard's lease, owned by the launcher.
                     * The legacy overlay open/close commands no longer touch it. */
                    if (starts_with(mbuf, "status")) {
                        write_analog_status(cur_mode && cur_dbm > -80, cur_dbm, frames,
                                            (u32)((now_us() - t_start) / 1000000ULL));
                    }
                }
            }
        }

        if (g_dump_buf) iq_demod_flush(0);   /* the I/Q thread also writes the dump: idle before it is read */
        if (g_dump_buf && g_dump_len >= g_dump_cap) {
            /* Full: header {"BBD1", ver, data_len, ring pos of byte 0, n_events, vmode, ntsc, 0},
             * then n_events x {ring pos, M7 status (0xffffffff = worker epoch reset), t_us}, then data. */
            u32 hdr[10] = { 0x31444242u, 1u, (u32)g_dump_len, (u32)(g_dump_len >> 32),
                            (u32)g_dump_wr0, (u32)(g_dump_wr0 >> 32), g_dump_nev,
                            (u32)g_video_mode, (u32)g_locked_ntsc, 0u };
            s64 dfd = sys_open(PATH_BBDUMP, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (dfd >= 0) {
                write_all((int)dfd, hdr, sizeof(hdr));
                write_all((int)dfd, g_dump_ev, (size_t)g_dump_nev * 24u);
                write_all((int)dfd, g_dump_buf, (size_t)g_dump_len);
                sys_close((int)dfd);
            }
            sys_munmap(g_dump_buf, (size_t)g_dump_cap);
            g_dump_buf = NULL;
            out_str(dfd >= 0 ? "[bbdump] saved " PATH_BBDUMP "\n" : "[bbdump] open failed\n");
        }

        /* 2. Check /data/local/tmp/odji/analog.cmd for new complete lines (sdr_command_reader.h) */
        {
            static char cbuf[16384];
            s64 cfd = sys_open(PATH_ANALOG_CMD, O_RDONLY, 0);
            if (cfd >= 0) {
                s64 cn = sdr_cmd_read((int)cfd, &cmd_cur, cbuf, sizeof(cbuf));
                sys_close((int)cfd);
                if (cn > 0) {
                    char *line = cbuf;
                    while (*line) {
                        char *nl = line;
                        while (*nl && *nl != '\n' && *nl != '\r') nl++;
                        char saved = *nl;
                        *nl = 0;
                        if (starts_with(line, "set-mode analog")) {
                            /* Parse "set-mode analog [band X ch N freq FFFF] [nf 0xXXXX]" */
                            int had_freq = 0;
                            const u32 old_band = cur_band, old_ch = cur_ch, old_freq = cur_freq;
                            const char *fp = line;
                            while (*fp && !starts_with(fp, "freq ")) fp++;
                            if (starts_with(fp, "freq ")) { cur_freq = (u32)parse_dec(fp + 5); had_freq = 1; }
                            const char *bp = line;
                            while (*bp && !starts_with(bp, "band ")) bp++;
                            if (starts_with(bp, "band ")) {
                                for (u32 bi = 0; bi < 11u; bi++)
                                    if (BAND_NAMES[bi][0] == bp[5]) cur_band = bi;
                            }
                            const char *cp = line;
                            while (*cp && !starts_with(cp, "ch ")) cp++;
                            if (starts_with(cp, "ch ")) cur_ch = (u32)parse_dec(cp + 3);
                            const char *np = line;
                            while (*np && !starts_with(np, "nf ")) np++;
                            g_nf_override = starts_with(np, "nf ") ? parse_hex(np + 3) : 0u;
                            if (!had_freq && !g_nf_override) {
                                /* Reload saved band/channel/aspect from analog.conf (e.g. Switch Aircraft) */
                                load_analog_conf(&cur_band, &cur_ch, &cur_freq);
                            }

                            /* Untunable channel (mhz_to_nf == 0): keep the previous one */
                            if (!g_nf_override && !mhz_to_nf(cur_freq)) { cur_band = old_band; cur_ch = old_ch; cur_freq = old_freq; }
                            PUBLISH_TUNED_CH();  /* status/menu reflect the requested channel even during recovery */
                            int was_analog = (cur_mode == 1);
                            int fresh = !was_analog || fd < 0; /* radio not yet set up for this mode */
                            if (!was_analog) {
                                g_start_tries = 0u;
                                start_wait = 1;
                                if (worker_ok) frames = g_pipe_frames;
                                start_frames = frames;
                                sys_unlink(PATH_RF_STATUS); /* an earlier session's message */
                            }
                            /* Already analog with a live fd (menu Apply): skip the probe, its 100 ms drain
                             * laps the warm ring. The stream loop detects a dead link. */
                            const int rf_ok = !fresh || ensure_analog_rf(&fd) == 0;
                            /* Also after a failed setup: the recovery sets up the radio with these.
                             * Not before it: the bandwidth depends on what the hook reports. */
                            if (!was_analog) {
                                pick_startup_bw();
                                g_dcfit = path_exists(PATH_NO_DCFIT) ? 0u : 1u;
                            }
                            if (rf_ok) {
                                u32 rb = 0;
                                /* Already analog (menu apply re-sends this line): SET_BW stops the
                                 * warm DMA on the M7, a sample gap the worker is never told about. */
                                if (fresh) {
                                    if (g_bw_pick_due) pick_startup_bw();   /* the setup before this one failed */
                                    g_start_trace = 1;
                                    start_trace(fd, "radio online");
                                    s2_cmd(fd, CMD_SET_BW, g_rf_bw, 0, 0, 0, &rsp, &rb, 4u, 3000);
                                    start_trace(fd, "first bandwidth sent");
                                    g_start_trace = 0;
                                }
                                /* On fresh Switch-Aircraft / Analog entry without explicit freq,
                                 * check if current channel has carrier; if empty, auto-lock R1-R8 (~0.35s)! */
                                if (!was_analog && !had_freq && !g_nf_override) {
                                    u32 cur_nf = mhz_to_nf(cur_freq);
                                    u32 sres[8] = {0};
                                    u32 cur_rms = 0;
                                    bw5_tune_before_scan(fd, cur_nf);
                                    if (cur_nf && s2_cmd(fd, CMD_SCAN_CH, cur_nf, 0x0003c000u, 0, 0,
                                                         &rsp, sres, sizeof(sres), 2500) == 0) {
                                        cur_rms = sres[4] > sres[6] ? sres[4] : sres[6];
                                    }
                                    if (cur_rms < 1000u) {
                                        quick_scan_raceband(fd, &cur_band, &cur_ch, &cur_freq);
                                        PUBLISH_TUNED_CH();
                                    }
                                }
                                u32 nf = start_nf(cur_freq);
                                if (nf) {
                                    if (fresh || nf != last_tuned_nf) {
                                        if (!fresh) pipe_drain();
                                        g_tune_prearm = fresh ? pa_prearm_on(cur_ant) : 0u;   /* pa_prearm */
                                        g_start_trace = fresh;  /* the first tune after a setup */
                                        g_first_tune = fresh ? first_tune_no() : 0u;
                                        int trc = n3_tune_and_clock(fd, nf);
                                        g_first_tune = 0u;
                                        g_start_trace = 0;
                                        g_tune_prearm = 0u;
                                        if (trc == -2) trc = 0; /* hold left released; stream on */
                                        dup_streak = 0u;
                                        dup_fix_tries = 0u;
                                        dead_streak = 0u;
                                        site5_reclock = 0;
                                        if (trc == -3) {
                                            /* L1C stopped: the next recovery goes straight to reset-setup */
                                            site5_reclock = 1;
                                            dead_streak = 1u;
                                            recov_fast_tries = 2u;
                                            last_recov_us = 0ULL;
                                        }
                                        g_dual_fallback = g_dual_crashed;
                                        g_ant_iq_off = 0;
                                        if (g_rf_gain_mode != 0 && g_rf_gain_idx >= 0 && g_rf_gain_idx <= 13 && g_rf_gain_idx != 12) {
                                            reapply_rf_gain(fd);
                                        }
                                        last_tuned_nf = nf;
                                        if (trc != 0) {
                                            /* Not sent (s2_cmd first reads a queued epoch; that read
                                             * failed): the link state is unknown. Recovery re-opens
                                             * and tunes to last_tuned_nf. */
                                            close_sparrow2_bulk10(fd);
                                            fd = -1;
                                            g_usb_2k_framing = 0;
                                        }
                                        pipe_pending_reset = 1;
                                        g_ant_probe_idx = 0u;
                                        g_ant_probe_rem = (ant_in_use(cur_ant) == 0u) ? 1u : 0u;
                                        g_probe_gap_us = 2500000ULL;
                                        mset(g_psd_peak, 0, sizeof(g_psd_peak));
                                    }
                                    cur_mode = 1;
                                    write_analog_status(0, cur_dbm, frames, (u32)((now_us() - t_start) / 1000000ULL));
                                    char smsg[96], *sp = smsg;
                                    sp = buf_str(sp, "s2_sdr_daemon: analog RX streaming active on ");
                                    sp = buf_str(sp, BAND_NAMES[cur_band]); sp = buf_u64(sp, cur_ch);
                                    sp = buf_str(sp, " "); sp = buf_u64(sp, cur_freq);
                                    sp = buf_str(sp, "MHz (nf=0x"); sp = buf_hex16(sp, nf);
                                    sp = buf_str(sp, ")\n");
                                    out_str(smsg);
                                }
                            } else {
                                /* Stay in analog without a radio: the recovery below tries again. It used
                                 * to go to digital here, and the renderer waited for good. */
                                if (fd >= 0) close_sparrow2_bulk10(fd);
                                fd = -1;
                                g_usb_2k_framing = 0;
                                cur_mode = 1;
                                last_tuned_nf = start_nf(cur_freq);
                                dup_streak = 0u;
                                dup_fix_tries = 0u;
                                dead_streak = 0u;
                                site5_reclock = 0;
                                pipe_pending_reset = 1;
                                g_ant_probe_idx = 0u;
                                g_ant_probe_rem = (ant_in_use(cur_ant) == 0u) ? 1u : 0u;
                                g_probe_gap_us = 2500000ULL;
                                mset(g_psd_peak, 0, sizeof(g_psd_peak));
                                recov_fast_tries = 2u;      /* the hook did not answer just now: set up, don't probe */
                                last_recov_us = now_us();
                                if (start_wait) start_retry_note();
                                write_analog_status(0, -110, frames, (u32)((now_us() - t_start) / 1000000ULL));
                            }
                        } else if (starts_with(line, "set-mode digital")) {
                            int was_active = (cur_mode != 0 || g_rf_hooked != 0);
                            cur_mode = 0;
                            start_wait = 0;
                            last_tuned_nf = 0u;
                            dup_streak = 0u;
                            dup_fix_tries = 0u;
                            dead_streak = 0u;
                            site5_reclock = 0;
                            g_dual_fallback = g_dual_crashed;
                            pipe_drain();
                            g_cv_inited = 0;
                            g_nf_override = 0u;
                            g_rf_gain_idx = 12;
                            n3_agc_reset_streaks(&g_agc);
                            if (was_active) {
                                revert_to_stock_digital(&fd);
                            } else {
                                shm_close_digital();
                            }
                            write_analog_status(0, -110, frames, (u32)((now_us() - t_start) / 1000000ULL));
                        } else if (starts_with(line, "search ")) {
                            if (ensure_analog_rf(&fd) == 0) {
                                /* A search can be the way into Analog: it needs the bandwidth of a start. */
                                if (cur_mode != 1 || g_bw_pick_due) pick_startup_bw();
                                pipe_drain();
                                if (g_rf_gain_mode == 0 && g_rf_gain_idx != 12) {
                                    /* full sensitivity during band scan; by command, a scan sends no stream requests */
                                    apply_rf_gain_idx_ex(fd, 12, g_gain_v2);
                                }
                                bw5_tune_before_scan(fd, mhz_to_nf(cur_freq));
                                int do_all = starts_with(line + 7, "all");
                                u32 bb = cur_band, bc = cur_ch > 0 ? cur_ch - 1u : 0u;
                                run_live_scan(fd, do_all, &bb, &bc, &cur_dbm);
                                /* Flush stale stick presses queued during scan, while honoring any
                                 * set-mode digital request that arrived before or during the scan. */
                                int want_digital = (saved && sdr_cmd_has_digital(nl + 1)) ? 1 : 0;
                                s64 ffd = sys_open(PATH_ANALOG_CMD, O_RDONLY, 0);
                                if (ffd >= 0) {
                                    char fbuf[4096];
                                    for (int fk = 0; fk < 8; fk++) {
                                        s64 fn = sdr_cmd_read((int)ffd, &cmd_cur, fbuf, sizeof(fbuf));
                                        if (fn <= 0) break;
                                        if (sdr_cmd_has_digital(fbuf)) want_digital = 1;
                                    }
                                    sdr_cmd_tail((int)ffd, &cmd_cur);
                                    sys_close((int)ffd);
                                }
                                if (want_digital) {
                                    cur_mode = 0;
                                    start_wait = 0;
                                    last_tuned_nf = 0u;
                                    dup_streak = 0u;
                                    dup_fix_tries = 0u;
                                    dead_streak = 0u;
                                    g_dual_fallback = g_dual_crashed;
                                    pipe_drain();
                                    g_cv_inited = 0;
                                    g_nf_override = 0u;
                                    g_rf_gain_idx = 12;
                                    n3_agc_reset_streaks(&g_agc);
                                    revert_to_stock_digital(&fd);
                                    write_analog_status(0, -110, frames, (u32)((now_us() - t_start) / 1000000ULL));
                                    break;
                                }
                                cur_band = bb; cur_ch = bc + 1u; cur_freq = BAND_FREQ[bb][bc];
                                PUBLISH_TUNED_CH();
                                g_nf_override = 0u;
                                g_finetune_nf = 0;
                                u32 nf = mhz_to_nf(cur_freq);
                                if (nf) {
                                    n3_tune_and_clock(fd, nf);
                                    last_tuned_nf = nf;
                                    dup_streak = 0u;
                                    dup_fix_tries = 0u;
                                    site5_reclock = 0;
                                    g_dual_fallback = g_dual_crashed;
                                    g_ant_iq_off = 0;
                                    pipe_pending_reset = 1;
                                    g_ant_probe_idx = 0u;
                                    g_ant_probe_rem = (ant_in_use(cur_ant) == 0u) ? 1u : 0u;
                                    g_probe_gap_us = 2500000ULL;
                                }
                                cur_mode = 1;
                                break;
                            }
                        } else if (starts_with(line, "set-antenna ")) {
                            const char *av = line + 12;
                            const u32 prev_ant = cur_ant;
                            if (starts_with(av, "auto"))        cur_ant = 0u;
                            else if (starts_with(av, "ant2"))   cur_ant = 1u;
                            else if (starts_with(av, "ant3"))   cur_ant = 2u;
                            else if (starts_with(av, "rx0"))    cur_ant = 3u;
                            else if (starts_with(av, "rx1"))    cur_ant = 4u;
                            else if (starts_with(av, "dual"))   cur_ant = ANT_DUAL; /* clean 0x0c ANT2+ANT3 MRC */
                            else if (starts_with(av, "quad"))   cur_ant = ANT_QUAD; /* 4-antenna 0x0f i8x4 QuadFusion */
                            else {
                                s32 v = parse_dec(av);
                                if (v >= 0 && v <= 8) cur_ant = (v >= 6) ? ANT_QUAD : (u32)v;
                            }
                            /* The menu re-sends this on every apply: only an actual change may
                             * clear the DUAL fallback or re-arm the AUTO probe (a cold DMA restart). */
                            if (cur_ant != prev_ant) {
                                g_dual_fallback = 0;
                                g_dual_crashed = 0;
                                g_ant_iq_off = 0;
                                if (cur_ant == 0u) {
                                    g_ant_probe_idx = 0u;
                                    g_ant_probe_rem = 1u;
                                }
                            }
                            /* asked for QUAD (at 20 MHz DUAL too): check its path modes again */
                            if (cur_ant == ANT_QUAD || (cur_ant == ANT_DUAL && g_rf_bw == 5u)) {
                                g_quad_pa_fallback = 0;
                                g_quad_pa_checked = 0;
                            }
                            g_ant_set = cur_ant;
                            /* Into or out of QUAD: L1C changes between 4 and 2 RX chains only at a tune, so retune
                             * to the channel in use (through the neighbour, a real switch) before the next epoch. */
                            if (cur_mode == 1 && fd >= 0 && last_tuned_nf && quad4r_wanted() != g_tune_quad4r) {
                                int trc = n3_tune_and_clock(fd, last_tuned_nf);
                                if (trc == -2) trc = 0; /* hold left released; stream on */
                                pipe_pending_reset = 1;
                                if (trc != 0) { /* link state unknown: recovery re-tunes to last_tuned_nf */
                                    close_sparrow2_bulk10(fd);
                                    fd = -1;
                                    g_usb_2k_framing = 0;
                                }
                            }
                            if (g_rf_bw == 5u && cur_ant != prev_ant) g_bw5_say = 1;
                            if (g_rf_bw == 5u && cur_ant != prev_ant && cur_ant >= ANT_DUAL && ant_in_use(cur_ant) == 0u) {
                                g_ant_probe_idx = 0u;    /* DUAL or QUAD that runs on one antenna: find the better one */
                                g_ant_probe_rem = 1u;
                            }
                        } else if (starts_with(line, "set-gain ")) {
                            int gidx = -1;
                            if (sdr_gain_parse(line + 9, &gidx)) {
                                if (gidx < 0) {
                                    g_rf_gain_mode = 0;
                                    n3_agc_reset_streaks(&g_agc);
                                } else {
                                    g_rf_gain_mode = 100 + gidx;
                                    /* Menu Apply re-sends this: an unchanged gain must not reseed DC/envelope. */
#ifdef N3_FAST_GAIN_BENCH
                                    /* A queued automatic epoch may have changed the index. */
                                    if (g_spec_pending) spec_consume(fd, 3000);
                                    if (fast_active) g_rf_gain_idx = -1;
#endif
                                    if (g_rf_gain_idx != gidx) apply_rf_gain_idx(fd, gidx);
                                }
                            }
                        } else if (starts_with(line, "set-finetune ")) {
                            s32 ft = parse_dec(line + 13);
                            if (ft < -3) ft = -3; /* the menu's range, 1 nf = 1 MHz */
                            if (ft >  3) ft =  3;
                            g_finetune_nf = ft;
                            if (cur_mode == 1 && fd >= 0 && !g_nf_override) {
                                u32 nf = mhz_to_nf(cur_freq);
                                u32 fnf = (u32)((s32)nf + g_finetune_nf);
                                if (fnf >= 0x08ecu && fnf <= 0x0adfu && fnf != last_tuned_nf) {
                                    int trc = n3_tune_and_clock(fd, fnf);
                                    if (trc == -2) trc = 0; /* hold left released; stream on */
                                    last_tuned_nf = fnf;
                                    pipe_pending_reset = 1;
                                    if (trc != 0) { /* link state unknown: recovery re-tunes to last_tuned_nf */
                                        close_sparrow2_bulk10(fd);
                                        fd = -1;
                                        g_usb_2k_framing = 0;
                                    }
                                }
                            }
                        } else if (starts_with(line, "set-aspect ")) {
                            const char *av = line + 11;
                            if (starts_with(av, "16")) g_aspect_16_9 = 1;
                            else if (starts_with(av, "4")) g_aspect_16_9 = 0;
                            else {
                                int v = parse_dec(av);
                                g_aspect_16_9 = (v == 1 || v == 2) ? 1 : 0;
                            }
                        } else if (starts_with(line, "set-banner ")) {
                            const char *bv = line + 11;
                            int on;
                            if (starts_with(bv, "off") || starts_with(bv, "hide")) on = 0;
                            else if (starts_with(bv, "on") || starts_with(bv, "show")) on = 1;
                            else on = parse_dec(bv) ? 1 : 0;
                            __atomic_store_n(&g_show_banner, on, __ATOMIC_RELAXED);
                        } else if (starts_with(line, "set-hud-cfg ")) {
                            const char *p = line + 12;
                            int vals[5] = { 1, 0, 0, 1, 0 };
                            for (int k = 0; k < 5; k++) {
                                while (*p == ' ') p++;
                                if (!*p) break;
                                vals[k] = parse_dec(p);
                                while (*p && *p != ' ') p++;
                            }
                            if (vals[0] < 0 || vals[0] > 2) vals[0] = 1;
                            vals[1] = vals[1] ? 1 : 0;
                            if (vals[2] < 0 || vals[2] > 3) vals[2] = 0;
                            if (vals[3] < 0 || vals[3] > 3) vals[3] = 1;
                            if (vals[4] < 0 || vals[4] > 7) vals[4] = 0;
                            __atomic_store_n(&g_hud_side,   vals[0], __ATOMIC_RELAXED);
                            __atomic_store_n(&g_hud_layout, vals[1], __ATOMIC_RELAXED);
                            __atomic_store_n(&g_hud_font,   vals[2], __ATOMIC_RELAXED);
                            __atomic_store_n(&g_hud_size,   vals[3], __ATOMIC_RELAXED);
                            __atomic_store_n(&g_hud_color,  vals[4], __ATOMIC_RELAXED);
                        } else if (starts_with(line, "set-ant-hud ")) {
                            const char *hv = line + 12;
                            if (starts_with(hv, "off")) {
                                __atomic_store_n(&g_hud_side, 0, __ATOMIC_RELAXED);
                            } else if (starts_with(hv, "bottom") || starts_with(hv, "g3")) {
                                __atomic_store_n(&g_hud_side, 1, __ATOMIC_RELAXED);
                                __atomic_store_n(&g_hud_layout, 0, __ATOMIC_RELAXED);
                            } else if (starts_with(hv, "left")) {
                                __atomic_store_n(&g_hud_side, 2, __ATOMIC_RELAXED);
                                __atomic_store_n(&g_hud_layout, 1, __ATOMIC_RELAXED);
                            } else if (starts_with(hv, "right")) {
                                __atomic_store_n(&g_hud_side, 1, __ATOMIC_RELAXED);
                                __atomic_store_n(&g_hud_layout, 1, __ATOMIC_RELAXED);
                            } else {
                                int h = parse_dec(hv);
                                if (h == 0)      { __atomic_store_n(&g_hud_side, 0, __ATOMIC_RELAXED); __atomic_store_n(&g_hud_layout, 0, __ATOMIC_RELAXED); }
                                else if (h == 1) { __atomic_store_n(&g_hud_side, 1, __ATOMIC_RELAXED); __atomic_store_n(&g_hud_layout, 0, __ATOMIC_RELAXED); }
                                else if (h == 2) { __atomic_store_n(&g_hud_side, 2, __ATOMIC_RELAXED); __atomic_store_n(&g_hud_layout, 1, __ATOMIC_RELAXED); }
                                else if (h == 3) { __atomic_store_n(&g_hud_side, 1, __ATOMIC_RELAXED); __atomic_store_n(&g_hud_layout, 1, __ATOMIC_RELAXED); }
                            }
                        } else if (starts_with(line, "set-standard ")) {
                            g_std_override = parse_dec(line + 13);
                        } else if (starts_with(line, "set-vmode ")) {
                            const char *vv = line + 10;
                            if (starts_with(vv, "fast") || starts_with(vv, "bw")) g_video_mode = 1;
                            else if (starts_with(vv, "raw")) g_video_mode = 0;   /* v9 RAW CLR = QUALITY in v10 */
                            else if (starts_with(vv, "quality")) g_video_mode = 0;
                            else {
                                s32 vm = parse_dec(vv);
                                if (vm >= 0 && vm <= 2) g_video_mode = (vm == 1) ? 1 : 0;   /* 2 = v9 RAW CLR */
                            }
                        } else if (starts_with(line, "set-deinterlace ")) {
                            const char *dv = line + 16;
                            if (starts_with(dv, "bob")) __atomic_store_n(&g_deinterlace, 0, __ATOMIC_RELAXED);
                            else if (starts_with(dv, "ela")) __atomic_store_n(&g_deinterlace, 1, __ATOMIC_RELAXED);
                            else if (starts_with(dv, "weave")) __atomic_store_n(&g_deinterlace, 2, __ATOMIC_RELAXED);
                            else if (starts_with(dv, "adaptive") || starts_with(dv, "auto") || starts_with(dv, "yadif")) __atomic_store_n(&g_deinterlace, 3, __ATOMIC_RELAXED);
                            else {
                                s32 dm = parse_dec(dv);
                                if (dm >= 0 && dm <= 3) __atomic_store_n(&g_deinterlace, dm, __ATOMIC_RELAXED);
                            }
                        } else if (starts_with(line, "set-nf ")) {
                            g_nf_override = parse_hex(line + 7);
                            if (cur_mode == 1 && fd >= 0 && g_nf_override) {
                                n3_tune_and_clock(fd, g_nf_override);
                                g_cv_inited = 0;
                            }
                        } else if (starts_with(line, "set-invert ")) {
                            g_invert_fm = parse_dec(line + 11) ? 1 : 0;
                        } else if (starts_with(line, "set-scale ")) {
                            const char *sv = line + 10;
                            s32 sn = starts_with(sv, "full") ? 0 : (starts_with(sv, "native") ? 1 : (parse_dec(sv) ? 1 : 0));
                            __atomic_store_n(&g_scale_native, sn, __ATOMIC_RELAXED);
                        } else if (starts_with(line, "set-gapfill ")) {
                            g_gapfill = (parse_dec(line + 12) != 0) ? 1u : 0u;   /* next stream request */
                        } else if (starts_with(line, "set-channel-filter ")) {
                            const char *mode = line + 19;
                            g_filter_override = *mode == '1' ? 1 : *mode == '0' ? 0 : -1;
                        } else if (starts_with(line, "set-dcfit ")) {
                            g_dcfit = (parse_dec(line + 10) != 0) ? 1u : 0u;   /* next stream request */
                        } else if (starts_with(line, "set-bw5-v2 ")) {
                            g_bw5_v2 = (parse_dec(line + 11) != 0) ? 1u : 0u;  /* next stream request, 20 MHz only */
                        } else if (starts_with(line, "set-tail-overlap ")) {
                            __atomic_store_n(&g_tail_overlap, parse_dec(line + 17) != 0 ? 1u : 0u, __ATOMIC_RELAXED);
                        } else if (starts_with(line, "set-pa-prearm ")) {
                            g_pa_prearm = (parse_dec(line + 14) != 0) ? 1u : 0u;  /* next first tune, DUAL 10 MHz only */
                        } else if (starts_with(line, "set-ntsc-vflip ")) {
                            g_ntsc_vflip = parse_dec(line + 15) ? 1 : 0;
                        } else if (starts_with(line, "set-fp16 ")) {
                            g_fp16_on = parse_dec(line + 9) ? 1 : 0;
                        } else if (starts_with(line, "renderer-yuv ")) {
                            g_renderer_yuv = parse_dec(line + 13) == 1;
                        } else if (starts_with(line, "set-preset ")) {
                            g_cvbs_preset = parse_dec(line + 11) == 1 ? CVBS_PRESET_HYBRID : CVBS_PRESET_QUALITY;
                        } else if (starts_with(line, "set-sat ")) {
                            s32 sp = parse_dec(line + 8);
                            g_sat_pct = sp < 0 ? 0 : sp > 200 ? 200 : sp;
                        } else if (starts_with(line, "set-auto-level ")) {
                            g_auto_level = parse_dec(line + 15) ? 1 : 0;
                        } else if (starts_with(line, "set-despike ")) {
                            g_despike = parse_dec(line + 12) ? 1 : 0;
                        } else if (starts_with(line, "set-mono-comb ")) {
                            g_mono_comb = parse_dec(line + 14) ? 1 : 0;
                        } else if (starts_with(line, "set-weak-adapt ")) {
                            g_weak_adapt = parse_dec(line + 15) ? 1 : 0;
                        } else if (starts_with(line, "set-chroma-smooth ")) {
                            g_chroma_smooth = parse_dec(line + 18) ? 1 : 0;
                        } else if (starts_with(line, "set-sideband ")) {
                            g_sideband = clamp_int(parse_dec(line + 13), 0, 2);
                        } else if (starts_with(line, "set-fix-off ")) {
                            const u32 fix_was = g_fix_off;
                            g_fix_off = (u32)clamp_int(parse_dec(line + 12), 0, 31);
                            if (((fix_was ^ g_fix_off) & FIX_OFF_GAIN) && g_rf_gain_mode == 0 && cur_mode == 1 && fd >= 0) {
                                apply_rf_gain_idx(fd, FIX_OFF_GAIN_START);
                                n3_agc_reset_streaks(&g_agc);
                            }
                            char fb[64], *fp = buf_str(fb, "[sdr] fixes off mask=");
                            fp = buf_u64(fp, g_fix_off);
                            fp = buf_str(fp, "\n");
                            out_str(fb);
                        } else if (starts_with(line, "set-contrast ")) {
                            g_contrast = clamp_int(parse_dec(line + 13), -CVBS_ADJ_MAX, CVBS_ADJ_MAX);
                        } else if (starts_with(line, "set-brightness ")) {
                            g_brightness = clamp_int(parse_dec(line + 15), -CVBS_ADJ_MAX, CVBS_ADJ_MAX);
                        } else if (starts_with(line, "set-gamma ")) {
                            g_gamma = clamp_int(parse_dec(line + 10), -CVBS_ADJ_MAX, CVBS_ADJ_MAX);
                        } else if (starts_with(line, "set-sharpness ")) {
                            g_sharpness = clamp_int(parse_dec(line + 14), 0, CVBS_SHARP_MAX);
                        } else if (starts_with(line, "set-pipe-epoch ")) {
                            g_pipe_epoch = parse_dec(line + 15) ? 1 : 0;     /* next stream read */
                            out_str(g_pipe_epoch ? "[sdr] set-pipe-epoch: L2 epoch pipelining on\n"
                                                 : "[sdr] set-pipe-epoch: L2 epoch pipelining off\n");
                        } else if (starts_with(line, "set-bw ")) {
                            /* Startup only: a live bw change stalls the L1C 0xc001 consumer about once
                             * in 3-5 switches (AR section 20.3). This picks the next Analog start. */
                            g_bw_next = (parse_dec(line + 7) == 5) ? 5u : 4u;
                            if (g_bw_next == 5u && g_rf_bw != 5u) {   /* picked again: the next start tries it again */
                                g_bw5_refused = 0;
                                g_bw_note = g_rf_hooked && !bw5_hook_ok() ? "no_hook" : "ok";
                            }
                            out_str(g_bw_next == 4u
                                    ? "[sdr] set-bw: 10 MHz from the next Analog start\n"
                                    : "[sdr] set-bw: 20 MHz from the next Analog start, if the radio hooks have it\n");
                        } else if (starts_with(line, "bbdump ")) {
                            u64 mib = (u64)parse_dec(line + 7);
                            if (!g_dump_buf && mib >= 1u && mib <= 64u) {
                                iq_demod_flush(0);
                                void *m = sys_mmap(NULL, (size_t)(mib << 20), PROT_READ | PROT_WRITE,
                                                   0x22 /* MAP_PRIVATE|MAP_ANONYMOUS */, -1, 0);
                                if (m != (void *)-1) {
                                    g_dump_nev = 0u;
                                    g_dump_len = 0ULL;
                                    g_dump_cap = mib << 20;
                                    g_dump_buf = (u8 *)m;
                                    out_str("[bbdump] capturing\n");
                                }
                            }
                        } else if (starts_with(line, "failstream ")) {
                            s32 nf2 = parse_dec(line + 11);
                            g_fail_stream = (nf2 > 0 && nf2 < 100) ? (u32)nf2 : 0u;
                        } else if (starts_with(line, "w32 ")) {
                            /* Debug: "w32 <hexaddr> <hexval>" (live radio patch experiments) */
                            const char *ap = line + 4;
                            u32 waddr = parse_hex(ap), wrb = 0u;
                            while (*ap && *ap != ' ') ap++;
                            while (*ap == ' ') ap++;
                            u32 wval = parse_hex(ap);
                            /* Never L1C ITCM (a store there faults the radio, CLAUDE.md section 2 rule 7), the TX
                             * registers, or the dump-base pointer that would aim the hook's own DMA arm at them */
                            const int wbad = n3_w32_forbidden(waddr);
                            if (wbad) out_str("[w32] REFUSED: L1C ITCM, TX registers or the dump-base pointer\n");
                            int wrc = (fd >= 0 && !wbad) ? s2_cmd(fd, CMD_W32, waddr, wval, 0, 0, &rsp, &wrb, 4u, 2000) : -1;
                            char wb[96], *wp = wb;
                            wp = buf_str(wp, "[w32] 0x"); wp = buf_hex16(wp, waddr >> 16); wp = buf_hex16(wp, waddr);
                            wp = buf_str(wp, " <- 0x");   wp = buf_hex16(wp, wval >> 16);  wp = buf_hex16(wp, wval);
                            wp = buf_str(wp, wrc == 0 ? " rb=0x" : " FAILED rb=0x");
                            wp = buf_hex16(wp, wrb >> 16); wp = buf_hex16(wp, wrb);
                            wp = buf_str(wp, "\n"); *wp = 0;
                            out_str(wb);
                        } else if (starts_with(line, "readmem ")) {
                            /* Debug: "readmem <hexaddr> <hexlen>" -> ODJI_DIR/mem_<hexaddr>.bin (radio address space).
                             * M7 CPU loads (CMD_R32, 2 KiB per command), so peripheral registers work too.
                             * Never the L1C ITCM (0x71000000): neither the CPU nor the USB DMA can reach it
                             * while L1C runs, and the radio dies (use sdr/sparrow2_lk_dump.py instead). */
                            const char *ap = line + 8;
                            u32 maddr = parse_hex(ap);
                            while (*ap && *ap != ' ') ap++;
                            while (*ap == ' ') ap++;
                            u32 mlen = (parse_hex(ap) + 3u) & ~3u, mdone = 0u;
                            if (n3_l1c_itcm_overlaps(maddr, mlen)) mlen = 0u; /* L1C ITCM: kills the radio */
                            char mpath[96], *mp = mpath;
                            mp = buf_str(mp, ODJI_DIR "/mem_");
                            mp = buf_hex16(mp, maddr >> 16); mp = buf_hex16(mp, maddr);
                            mp = buf_str(mp, ".bin");
                            s64 mfd = (fd >= 0 && mlen > 0u && mlen <= 0x01000000u)
                                          ? sys_open(mpath, O_WRONLY | O_CREAT | O_TRUNC, 0644) : -1;
                            while (mfd >= 0 && mdone < mlen) {
                                u32 mc = mlen - mdone;
                                if (mc > 2048u) mc = 2048u;
                                if (s2_cmd(fd, CMD_R32, maddr + mdone, mc / 4u, 0, 0, &rsp, g_iq_buf, 2048u, 2000) != 0 ||
                                    rsp.len != mc) break;
                                write_all((int)mfd, g_iq_buf, mc);
                                mdone += mc;
                            }
                            if (mfd >= 0) sys_close((int)mfd);
                            char rb2[128], *rp = rb2;
                            rp = buf_str(rp, "[readmem] "); rp = buf_str(rp, mpath);
                            rp = buf_str(rp, " bytes="); rp = buf_u64(rp, mdone);
                            *rp++ = '\n';
                            log_write(1, rb2, (size_t)(rp - rb2));
                        } else if (starts_with(line, "stalllog")) {
                            /* The hook's DMA stall log (g_diag, pinned at 0x61180000 by s2_ap_hook.ld) */
                            static u32 sl[8 + 16 * 16];
                            if (fd >= 0 && s2_cmd(fd, CMD_READ_MEM, 0x61180000u, sizeof(sl), 0, 0,
                                                  &rsp, sl, sizeof(sl), 3000) == 0 && rsp.len >= sizeof(sl)) {
                                char lb[256], *lp = lb;
                                lp = buf_str(lp, "[stall] events=");  lp = buf_u64(lp, sl[0]);
                                lp = buf_str(lp, " ctl_undone=");     lp = buf_u64(lp, sl[1]);
                                lp = buf_str(lp, " last_ctl=0x");     lp = buf_hex16(lp, sl[2] >> 16); lp = buf_hex16(lp, sl[2]);
                                lp = buf_str(lp, " progress_tick=");  lp = buf_u64(lp, sl[3]);
                                lp = buf_str(lp, " fills=");          lp = buf_u64(lp, sl[5]);
                                lp = buf_str(lp, " fill_out=");       lp = buf_u64(lp, sl[6]);
                                lp = buf_str(lp, " rate_q20=");       lp = buf_u64(lp, sl[7]);
                                *lp++ = '\n';
                                log_write(1, lb, (size_t)(lp - lb));
                                for (u32 i = (sl[0] > 16u) ? sl[0] - 16u : 0u; i < sl[0]; i++) {
                                    const u32 *e = &sl[8u + (i & 15u) * 16u];
                                    static const char *const nm[3] = { " rxst=0x", " nf=0x", " ctl=0x" };
                                    lp = lb;
                                    lp = buf_str(lp, "[stall] tick=");  lp = buf_u64(lp, e[0]);
                                    lp = buf_str(lp, " ms=");           lp = buf_u64(lp, e[1]);
                                    for (u32 k = 0u; k < 3u; k++) {
                                        lp = buf_str(lp, nm[k]);
                                        lp = buf_hex16(lp, e[2u + k] >> 16); lp = buf_hex16(lp, e[2u + k]);
                                    }
                                    *lp++ = '\n';
                                    log_write(1, lb, (size_t)(lp - lb));
                                }
                            }
                        } else if (starts_with(line, "capture")) {
                            u32 cmask = (line[7] == ' ') ? (parse_hex(line + 8) & 0x0fu) : 0x0cu;
                            if (cmask == 0u) cmask = 0x0cu;
                            if (fd >= 0 && s2_cmd(fd, CMD_IQ_CAPTURE, 0x00103100u, 0x000f0000u, cmask, 0xffffu,
                                       &rsp, g_iq_buf, sizeof(g_iq_buf), 5000) == 0) {
                                char cpath[96], *cp = cpath;
                                cp = buf_str(cp, ODJI_DIR "/capture_");
                                cp = buf_u64(cp, cur_freq);
                                cp = buf_str(cp, "MHz.iq");
                                write_file_atomic(ODJI_DIR "/capture.tmp", cpath, g_iq_buf, rsp.len);
                            }
                        }
                        if (!saved) break;
                        line = nl + 1;
                        while (*line == '\n' || *line == '\r') line++;
                    }
                }
            }
        }

        /* 3. If in ANALOG mode, stream continuous 8 KiB (0.53 ms!) FM-S8 chunks via CMD_IQ_FIELD_FM
         * directly into our 1 MiB lock-free circular ring (g_bb_ring) with ZERO blocking FIFO!
         * Demod worker beam-races half-fields live (~10 ms PAL / ~8.3 ms NTSC) with <133 us wake! */
        if (cur_mode == 1 && fd >= 0) {
            const u64 poll_us = now_us() - poll_t0;
            if (poll_us > __atomic_load_n(&g_poll_max_us, __ATOMIC_RELAXED))
                __atomic_store_n(&g_poll_max_us, poll_us, __ATOMIC_RELAXED);
            int is_probe = 0;
            u32 asel;
            bw5_path_check(fd, cur_ant);
            /* once a tune, before the first request on QUAD's path: chains in different path modes -> DUAL */
            if (!g_quad_pa_checked && (ant_in_use(cur_ant) == ANT_QUAD || ant_iq_on())) quad_path_mode_check(fd);
            const u32 sel_ant = ant_in_use(cur_ant);
            if (sel_ant >= 1u && sel_ant <= 4u) {
                asel = sel_ant - 1u; /* 1=ANT2(0), 2=ANT3(1), 3=RX0(2), 4=RX1(3) */
            } else if (sel_ant == ANT_QUAD || (sel_ant == ANT_DUAL && g_rf_bw == 5u)) {
                asel = 0x0fu;        /* QUAD MRC RX0+RX1+ANT2+ANT3 (0x0f i8x4!); at 20 MHz DUAL too, RX0/RX1 empty */
            } else if (sel_ant >= 5u) {
                asel = 4u;           /* DUAL MRC ANT2+ANT3 (0x0c, 100% clean continuous 8 B/samp MRC!) */
            } else if (sel_ant == 0u && g_ant_probe_rem > 0u &&
                       !(g_rf_gain_mode == 0 && g_last_pk_iq >= 750u && g_rf_gain_idx > 0)) {
                asel = g_ant_probe_idx & 3u;
                g_ant_probe_idx = (g_ant_probe_idx + 1u) & 3u;
                is_probe = 1;
            } else {
                asel = g_auto_ant_idx & 3u;
            }
            const u32 chain_id = (sel_ant == ANT_DUAL) ? 4u : asel;   /* ant_chain_name(): DUAL at 20 MHz is mask 0x0f too */
            const u32 drop = !is_probe && ant_iq_on() ? ant_drop_mask(chain_id) : 0u;
            if (drop) asel = 0x0fu;
            /* The 2:1 decimator of fast mode does not exist at 20 MHz (the hook refuses it): full rate there, and the
             * decoder leaves the colour out (g_bb_mono). */
            int cur_vmode = (g_rf_bw == 5u) ? 0 : g_video_mode;
            u32 cp_on = __atomic_load_n(&g_cp_ready, __ATOMIC_ACQUIRE);
            u32 probe_bytes = cp_on ? (g_locked_ntsc ? FM_FIELD_NTSC_B : FM_FIELD_PAL_B)
                                    : (g_locked_ntsc ? FM_FIELD_NTSC_10M_B : FM_FIELD_PAL_10M_B);
            u32 epoch_bytes = cp_on ? (g_locked_ntsc ? FM_EPOCH_NTSC_B : FM_EPOCH_PAL_B)
                                    : (g_locked_ntsc ? FM_EPOCH_NTSC_10M_B : FM_EPOCH_PAL_10M_B);
            u32 fm_flags = is_probe ? 0u : (4u | 8u); /* v9.0 async TX ring + warm DMA! */
            if (cur_vmode == 1) {
                probe_bytes = (g_locked_ntsc ? FM_FIELD_NTSC_B : FM_FIELD_PAL_B) >> 1;
                epoch_bytes = g_locked_ntsc ? 524288u : 622592u; /* 4 fields, exact 8192 B multiple @ 7.68M */
                fm_flags |= 2u;   /* 2:1 decimator (1-ant AA / 2-ant 360-MRC @ 7.68 MSPS) */
                if (cp_on) fm_flags |= 64u;
            } else {
                /* CP offload: full 15.36 MSPS + [1,1]/2 IF + 360-MRC; AP fallback: 10.24M 3:2 */
                fm_flags |= cp_on ? 64u : 32u;
            }
#ifdef N3_FAST_GAIN_BENCH
            if (!is_probe && cp_on && !dcfit_on() && !fast_fault && g_rf_gain_mode == 0)
                fm_flags |= N3_FAST_REQUEST;
#endif
            if (!is_probe && g_gapfill) fm_flags |= FM_FLAG_GAP_FILL;
            if (!is_probe && cp_on && dcfit_on()) fm_flags |= FM_FLAG_DC_FIT;
            if (g_bigreq)               fm_flags |= FM_FLAG_BIGREQ;
            if (cp_on && (bw5_v2_on() || (g_bw5_v2 && (g_hook_caps & ODJI_CAP_BW5_V2) && (sel_ant == ANT_QUAD || drop)))) fm_flags |= FM_FLAG_BW5_V2;
            /* I/Q out, demodulated here (n3_iq_demod.h): 10 MHz QUAD as coherent 4-antenna MRC, fewer antennas the same
             * way with the other chains left out (drop), and 20 MHz on one
             * antenna or as coherent MRC of 2 or 4 (bw5_ant) pair-averaged 30.72 -> 15.36 MSPS by the CP,
             * which replaces lag-2 FM and gets the 6 MHz IF LPF. Twice the USB bytes for the same FM bytes in the
             * ring (30.72 MB/s). 20 MHz needs ODJI_CAP_IQ_PAIR too: a hook with bit 6 alone refuses one antenna as
             * I/Q, which would send every 20 MHz start back to 10 MHz. no_iq_mrc masks bit 6: QUAD on the CP FM
             * detector, 20 MHz on the FM detector of an older hook (bw5_hook_ok). */
            if (!is_probe && cp_on && cur_vmode != 1 &&
                (sel_ant == ANT_QUAD || drop || (g_rf_bw == 5u && (g_hook_caps & ODJI_CAP_IQ_PAIR))) &&
                (g_hook_caps & ODJI_CAP_IQ_MRC))
                fm_flags |= FM_FLG_IQ_OUT | (drop << FM_FLG_DROP_SHIFT);
            if ((fm_flags & FM_FLG_IQ_OUT) && IQ_DC_ACTIVE()) fm_flags |= FM_FLG_A55_DC;
            if (!is_probe) __atomic_store_n(&g_fm_on_a55, (fm_flags & FM_FLG_IQ_OUT) ? 1u : 0u, __ATOMIC_RELAXED);
            const u32 req_bytes = (fm_flags & FM_FLG_IQ_OUT) ? (epoch_bytes << 1) : epoch_bytes;
            if (is_probe && now_us() < g_div_stale_until_us) {
                g_ant_probe_rem = 0u; /* frozen-scan cooldown: don't burn worker on stale probes */
            } else if (worker_ok && is_probe) {
                /* Ultra-fast 4 ms 4-antenna simultaneous RF+FM-SNR diversity blitz probe!
                 * Uses CMD_SCAN_CH(a0=0) to capture 0x0c (ANT2+ANT3) & 0x03 (RX0+RX1) for ~1.5 ms each
                 * WITHOUT retuning or 100 ms video freeze! Selects best single chain AND best MRC pair! */
                if (g_spec_pending) spec_consume(fd, 3000); /* decode the queued epoch before pausing */
                bb_pause_worker();
                u32 p_res[8];
                mset(p_res, 0, sizeof(p_res));
                if (s2_cmd(fd, CMD_SCAN_CH, 0u, 0x00028000u, 0u, 0u,
                           &rsp, p_res, sizeof(p_res), 2000) == 0 && rsp.len >= 16u) {
                    int frozen = div_res_eq(p_res, g_div_prev_res, 8u);
                    div_res_copy(g_div_prev_res, p_res, 8u);
                    g_div_stale_cnt = frozen ? (g_div_stale_cnt + 1u) : 0u;
                    if (frozen && g_div_stale_cnt >= 2u) {
                        g_div_stale_until_us = now_us() + 2000000ULL;
                        g_ant_probe_rem = 0u;
                        g_poor_streak = 0u;
                        __atomic_store_n(&g_last_div_probe_us, now_us(), __ATOMIC_RELAXED);
                    } else {
                        u32 best_i = g_auto_ant_idx & 3u;
                        s32 best_s = -20000;
                        s32 raw_sc[4];
                        for (u32 i = 0u; i < 4u; i++) {
                            u32 rms = p_res[i * 2u + 0u];
                            u32 cm  = p_res[i * 2u + 1u];
                            s32 sc  = -10000;
                            if (rms > 0u) {
                                u32 rms_c = (rms > 80000u) ? 80000u : rms;
                                s32 snr_b = (cm > 1130u) ? (s32)(cm - 1130u) * 6 : 0;
                                sc = (s32)(rms_c / 25u) + snr_b;
                            }
                            raw_sc[i] = sc;
                            s32 hsc = (rms > 0u && i == (g_auto_ant_idx & 3u)) ? (sc + 80) : sc;
                            g_ant_scores[i] = sc;
                            if (hsc > best_s) { best_s = hsc; best_i = i; }
                        }
                        u64 gap = __atomic_load_n(&g_probe_gap_us, __ATOMIC_RELAXED);
                        /* N3: back off diversity probes to 30s when locked so 4ms blitz doesn't interrupt 60 FPS */
                        u64 next_gap = (best_i != (g_auto_ant_idx & 3u)) ? 5000000ULL : (gap < 30000000ULL ? gap * 2u : 30000000ULL);
                        __atomic_store_n(&g_probe_gap_us, next_gap, __ATOMIC_RELAXED);
                        g_auto_ant_idx = best_i;
                        g_ant_probe_rem = 0u;
                        g_poor_streak = 0u;
                        __atomic_store_n(&g_last_div_probe_us, now_us(), __ATOMIC_RELAXED);
                        {
                            char lb[160], *lp = lb;
                            lp = buf_str(lp, "[div] 4ms blitz -> "); lp = buf_str(lp, ant_chain_name(best_i));
                            lp = buf_str(lp, " scores=");
                            for (u32 i = 0u; i < 4u; i++) {
                                if (i > 0u) *lp++ = ',';
                                lp = buf_s64(lp, g_ant_scores[i]);
                            }
                            *lp++ = '\n';
                            log_write(1, lb, (size_t)(lp - lb));
                        }
                    }
                    bb_signal_epoch(pipe_pending_reset);
                    pipe_pending_reset = 0;
                } else {
                    g_ant_probe_rem = 0u;
                    err_str("s2_sdr_daemon: fast diversity probe USB error — reconnecting Sparrow2...\n");
                    close_sparrow2_bulk10(fd);
                    fd = -1;
                    g_usb_2k_framing = 0;
                    recov_fast_tries = 0u;
                    last_recov_us = 0ULL;
                }
            } else if (worker_ok) {
                /* Hysteresis for the userspace phase-domain channel filter. */
                static int s_iq_pref_on = 0;
                static u32 s_iq_pref_good_ep = 0u;
                if (cur_vmode == 1 || !cp_on) {
                    s_iq_pref_on = 0;
                    s_iq_pref_good_ep = 0u;
                } else if (g_filter_override >= 0) {
                    s_iq_pref_on = g_filter_override;
                    s_iq_pref_good_ep = 0u;
                } else {
                    u32 cr_m = __atomic_load_n(&g_pipe_click_x1000, __ATOMIC_RELAXED);
                    u32 pk_l = g_last_pk_iq;
                    if (cr_m >= 15u || (cr_m >= 5u && g_rf_gain_idx >= 12 && pk_l > 0u && pk_l < 160u)) {
                        s_iq_pref_on = 1;
                        s_iq_pref_good_ep = 0u;
                    } else if (s_iq_pref_on) {
                        if (cr_m <= 4u && g_nolock_streak == 0u) {
                            if (++s_iq_pref_good_ep >= 12u) {
                                s_iq_pref_on = 0;
                                s_iq_pref_good_ep = 0u;
                            }
                        } else {
                            s_iq_pref_good_ep = 0u;
                        }
                    }
                }
                /* bit 16 (I/Q pre-filter) is not read by the M7 hook: sending it only broke
                 * pipelining (a changed request on every toggle). */
                __atomic_store_n(&g_bb_iq_pref, (u32)s_iq_pref_on, __ATOMIC_RELAXED);

                /* A queued epoch with different parameters must be read with the OLD
                 * route/antenna state, i.e. before the stores and epoch signal below. */
                int spec_fail = 0;
                {
                    struct odji_req want = { ODJI_MAGIC, CMD_IQ_FIELD_FM, req_bytes, asel, gain_word(), fm_flags };
                    if (g_spec_pending && !req_eq(&g_spec_req, &want)) {
                        g_stream_err_site = 0u;
                        spec_fail = (spec_consume(fd, 3000) != 0);
                        if (spec_fail && !g_stream_err_site) STREAM_FAIL(6u, 0);
                    }
                }

                /* Continuous streaming epoch into g_bb_ring (4 fields, ~82 ms PAL / ~69 ms NTSC);
                 * the next one is pipelined behind it (see g_spec_req). */
                static u32 s_last_stream_chain = 0xffffffffu;   /* the antennas, also where the mask is the same */
                static int s_last_stream_vmode = -1;
                /* Publish the parameters first: the epoch signal wakes the worker, which would
                 * otherwise decode one window with the old vmode / sample rate. */
                __atomic_store_n(&g_bb_freq,  cur_freq,        __ATOMIC_RELAXED);
                __atomic_store_n(&g_bb_band,  cur_band,        __ATOMIC_RELAXED);
                __atomic_store_n(&g_bb_ch,    cur_ch,          __ATOMIC_RELAXED);
                __atomic_store_n(&g_bb_ant,   sel_ant,         __ATOMIC_RELAXED);
                __atomic_store_n(&g_bb_quad_iq, asel == 0x0fu && (fm_flags & FM_FLG_IQ_OUT), __ATOMIC_RELAXED);
                __atomic_store_n(&g_bb_chain, chain_id,        __ATOMIC_RELAXED);
                __atomic_store_n(&g_st_run, chain_id + 1u,     __ATOMIC_RELAXED);
                __atomic_store_n(&g_bb_mono, (u32)(g_rf_bw == 5u && g_video_mode == 1), __ATOMIC_RELAXED);
                __atomic_store_n(&g_bb_vmode, (u32)cur_vmode,  __ATOMIC_RELEASE);
                if (pipe_pending_reset || (chain_id | asel << 8) != s_last_stream_chain || cur_vmode != s_last_stream_vmode) {
                    s_last_stream_chain = chain_id | asel << 8;
                    s_last_stream_vmode = cur_vmode;
                    bb_signal_epoch(pipe_pending_reset);
                    pipe_pending_reset = 0;
                }
                bb_resume_worker();

                u64 t_u0 = now_us();
                if (g_fail_stream) { g_fail_stream--; spec_fail = 1; STREAM_FAIL(9u, 0); }
                if (!spec_fail &&
                    s2_cmd_stream_to_ring(fd, CMD_IQ_FIELD_FM, req_bytes, asel, gain_word(), fm_flags,
                                          &rsp, 3000) == 0) {
                    dead_streak = 0u;
                    site5_reclock = 0;
                    quad_rate_tries = 0u;
                    /* It streams without the reset that was asked for: forget the request, or the next one would
                     * find the wait already over and end the session at once. */
                    if (g_guard_reset_us && now_us() - g_guard_reset_us > GUARD_RESET_WAIT_US) g_guard_reset_us = 0ULL;
                    if (g_bw5_tries && now_us() - g_bw5_refused_us >= BW5_GOOD_US) g_bw5_tries = 0u;
                    g_bw5_drop = 0;            /* and so does 20 MHz, after a new channel while the reset was awaited */
                    u64 usb_dt_ms = (now_us() - t_u0) / 1000ULL;
                    __atomic_store_n(&g_bb_usb_ms, (u32)usb_dt_ms, __ATOMIC_RELAXED);
                    u32 cur_pk_iq = (rsp.status >> 16) & 0xffffu;

                    if (g_bw5_say && g_rf_bw == 5u) {
                        g_bw5_say = 0;
                        bw5_log_start(fd, sel_ant, (__atomic_load_n(&g_bb_tx_diag, __ATOMIC_RELAXED) >> 9) & 1u);
                    }
                    /* Live dup=1 self-heal: if DUAL 2+3 (0x0c) ever lands in 16 B/sample duplicated
                     * beats (dup=1), execute one clean bw=5->4 re-clock to restore 8 B/sample (dup=0, ovr=0)! */
                    u32 cur_dup = (__atomic_load_n(&g_bb_tx_diag, __ATOMIC_RELAXED) >> 9) & 1u;
                    if (asel == 4u && cur_dup != 0u) {
                        u64 t_now = now_us();
                        if (++dup_streak >= 2u && dup_fix_tries < 1u &&
                            (last_dup_fix_us == 0ULL || (t_now - last_dup_fix_us) >= 3000000ULL)) {
                            dup_streak = 0u;
                            dup_fix_tries++;
                            last_dup_fix_us = t_now;
                            if (g_spec_pending) spec_consume(fd, 3000); /* decode it before pausing */
                            bb_pause_worker();
                            if (last_tuned_nf) {
                                (void)n3_tune_and_clock(fd, last_tuned_nf);
                                out_str("[sdr] dup=1 detected -> re-clocking on the current channel\n");
                            } else {
                                /* No bw toggle: it never fixed dup=1 and is a site=5 trigger. */
                                out_str("[sdr] dup=1 detected, no channel to re-clock on\n");
                            }
                            if (g_rf_gain_idx >= 0 && g_rf_gain_idx <= 13 && g_rf_gain_idx != 12) {
                                reapply_rf_gain(fd);
                            }
                            pipe_pending_reset = 1;
                        } else if (dup_streak >= 2u && dup_fix_tries >= 1u && !g_dual_fallback) {
                            g_dual_fallback = 1;
                            g_ant_probe_idx = 0u;
                            g_ant_probe_rem = 1u; /* pick the best single chain right away */
                            pipe_pending_reset = 1;
                            out_str("[sdr] DUAL still dup=1 after re-clock (M7 overruns) -> best single antenna\n");
                        }
                    } else {
                        dup_streak = 0u;
                    }

                    /* LNA-aware closed-loop hardware RFIC AGC, one decision per epoch of 4 fields
                     * (~82 ms PAL / ~68 ms NTSC). Quick steps down while there is no
                     * picture or the overload after a tune has not cleared; see n3_agc_step.h. */
                    if (g_rf_gain_mode == 0
#ifdef N3_FAST_GAIN_BENCH
                        && !fast_active
#endif
                    ) {
                        u64 agc_now_us = now_us();
                        int agc_locked = n3_agc_locked(__atomic_load_n(&g_last_good_us, __ATOMIC_RELAXED), agc_now_us);
                        g_agc.old_rules = (g_fix_off & FIX_OFF_GAIN) != 0u;
                        g_agc.int8 = !g_agc.old_rules && g_gain_v2 && asel == 0x0fu; /* 8-bit samples, whatever antennas are combined: rest higher */
                        s32 agc_idx = n3_agc_step(&g_agc, agc_now_us, cur_pk_iq, g_rf_gain_idx, agc_locked);
                        if (agc_idx != g_rf_gain_idx) {
                            apply_rf_gain_idx(fd, agc_idx);
                            if (g_gain_v2 && g_spec_pending) n3_agc_inband(&g_agc);
                        }
                    }
                    frames  = g_pipe_frames;
                    cur_dbm = g_pipe_dbm;
                    if (start_wait && frames != start_frames) {
                        start_wait = 0;
                        g_start_tries = 0u;
                    }
                    hsync   = g_pipe_hsync;
                } else {
                    {
                        char eb[192], *ep = eb;
                        ep = buf_str(ep, "s2_sdr_daemon: stream USB error (site=");
                        ep = buf_u64(ep, g_stream_err_site);
                        ep = buf_str(ep, " rc=");
                        ep = buf_s64(ep, g_stream_err_rc);
                        ep = buf_str(ep, " got=");
                        ep = buf_u64(ep, g_stream_err_got);
                        ep = buf_str(ep, "/");
                        ep = buf_u64(ep, g_stream_err_total);
                        ep = buf_str(ep, ") — closing handle for auto-recovery...\n");
                        err_str(eb);
                    }
                    /* DUAL (both chains, 8-16 B/sample) runs the M7 at its throughput limit and
                     * was measured to drop the radio off USB (POLLHUP) every ~20 s, while a single
                     * chain ran clean. Come back on the best single antenna instead of looping. */
                    /* Latch DUAL off only when the radio actually dropped off USB (site 13 =
                     * POLLHUP), not on every stream error (audit P0-7). */
                    if (cur_ant >= 5u && !g_dual_fallback && g_stream_err_site == 13u && ant_in_use(cur_ant) >= ANT_DUAL) {
                        g_dual_fallback = 1;
                        g_dual_crashed = 1;
                        g_ant_probe_idx = 0u;
                        g_ant_probe_rem = 1u;
                        out_str("[sdr] DUAL lost the radio -> best single antenna until antenna/mode change\n");
                    }
                    if (drop && cur_ant < ANT_DUAL && g_stream_err_site == 13u) {
                        g_ant_iq_off = 1;
                        out_str("[sdr] the radio left USB -> this antenna setting on the CP detector until a new channel or antenna\n");
                    }
                    int site5 = (g_stream_err_site == 5u && (u32)g_stream_err_rc == 0xe0000005u);
                    int q_frozen = (site5 && !site5_reclock) ? l1c_c001_queue_frozen(fd) : 0;
                    /* A refused ring is QUAD's ring for every setting on its path: retuned in place like QUAD's, then
                     * the setting goes back to its own path (10 MHz: g_ant_iq_off, 20 MHz: g_dual_fallback). */
                    const u32 ring_ant = drop ? ANT_QUAD : sel_ant;
                    const int quad_rate = quad_rate_action(g_stream_err_site, g_stream_err_rc, ring_ant, g_rf_bw,
                                                           quad_rate_tries);
                    const char *const set_name = sel_ant ? ant_chain_name(chain_id) : "AUTO";
                    const int bw5 = bw5_ladder(g_rf_bw, g_stream_err_site, g_stream_err_rc, ring_ant, g_bw5_tries,
                                               !start_wait, g_rf_bw == 5u && ui_bound(), g_start_tries, START_TRIES_MAX);
                    if (bw5 != BW5_NONE) {
                        /* 20 MHz: the hook measured a ring rate that it cannot decode and did not start. */
                        bw5_log(sel_ant, ring_rate_word(fd), bw5);
                        g_bw5_refused_us = now_us();
                        g_ant_probe_rem = 0u;
                        bb_pause_worker();
                        bb_signal_epoch(0);
                        int leave_20 = (bw5 != BW5_RETUNE && bw5 != BW5_ONE_ANT);
                        if (bw5 == BW5_RETUNE) {
                            g_bw5_tries++;
                            const u32 nf = last_tuned_nf ? last_tuned_nf
                                                         : (g_nf_override ? g_nf_override : mhz_to_nf(cur_freq));
                            const int trc = nf ? n3_tune_and_clock(fd, nf) : 0;
                            if (nf && trc != -1) last_tuned_nf = nf;
                            leave_20 = (trc == -3);   /* L1C stopped: only a reset helps, and it does not try 20 MHz again */
                            if (!leave_20 && g_rf_gain_idx >= 0 && g_rf_gain_idx <= 13 && g_rf_gain_idx != 12) {
                                reapply_rf_gain(fd);
                            }
                            sleep_ms(15);
                            pipe_pending_reset = 1;
                        } else if (bw5 == BW5_ONE_ANT) {
                            g_bw5_tries = 0u;
                            g_dual_fallback = 1;      /* until a new channel, antenna setting or start */
                            g_ant_probe_idx = 0u;
                            g_ant_probe_rem = 1u;
                            pipe_pending_reset = 1;
                        }
                        if (leave_20) {
                            /* The recovery below resets the radio, or asks for it under a bound UI. 10 MHz from the
                             * moment that reset has run (radio_started_over), never before. */
                            g_bw5_drop = 1;
                            close_sparrow2_bulk10(fd);
                            fd = -1;
                            g_usb_2k_framing = 0;
                            site5_reclock = 1;
                            dead_streak = 1u;
                            recov_fast_tries = 2u;
                            last_recov_us = 0ULL;
                        }
                    } else if (quad_rate == 1) {
                        /* 10 MHz 4-chain cold start at the wrong ring rate (the hook stopped its DMA): retune in
                         * place, the next epoch arms cold again. Same steps as the site=5 re-arm below. */
                        quad_rate_tries++;
                        {
                            struct odji_rsp drsp;
                            u32 meas = 0u;
                            (void)s2_cmd(fd, CMD_R32, 0x6118001cu, 1u, 0, 0, &drsp, &meas, 4u, 500);
                            char rb_msg[160], *rp = rb_msg;
                            rp = buf_str(rp, "[sdr] 4-chain ring at 10 MHz (");
                            rp = buf_str(rp, set_name);
                            rp = buf_str(rp, "): cold start ring rate is not 15.36 MSPS (meas=");
                            rp = buf_u64(rp, meas);
                            rp = buf_str(rp, ") -> retune in place (");
                            rp = buf_u64(rp, quad_rate_tries);
                            rp = buf_str(rp, "/2)\n");
                            out_str(rb_msg);
                        }
                        site5_reclock = 1;
                        g_ant_probe_rem = 0u;
                        bb_pause_worker();
                        bb_signal_epoch(0);
                        u32 nf = last_tuned_nf ? last_tuned_nf
                                               : (g_nf_override ? g_nf_override : mhz_to_nf(cur_freq));
                        if (nf) {
                            if (n3_tune_and_clock(fd, nf) != -1) last_tuned_nf = nf;
                        }
                        if (g_rf_gain_idx >= 0 && g_rf_gain_idx <= 13 && g_rf_gain_idx != 12) {
                            reapply_rf_gain(fd);
                        }
                        sleep_ms(15);
                        pipe_pending_reset = 1;
                    } else if (quad_rate == 2) {
                        /* Two retunes did not bring the ring to 15.36 MSPS at 8 B a sample (mixed path modes that
                         * could not be aligned, or no flow). Before the first picture (start_wait, bounded by
                         * START_TRIES_MAX), do one orderly Sparrow2 reset; mid-flight, never reset — fall back instead. */
                        quad_rate_tries = 0u;
                        bb_pause_worker();
                        bb_signal_epoch(0);
                        if (drop) {
                            out_str("[sdr] 4-chain ring at 10 MHz (");
                            out_str(set_name);
                            out_str("): rate still wrong after 2 retunes -> this antenna setting on the CP detector\n");
                            g_ant_iq_off = 1;
                            pipe_pending_reset = 1;
                        } else if (start_wait && g_start_tries < START_TRIES_MAX) {
                            out_str("[sdr] QUAD 10 MHz: ring rate still wrong after 2 retunes -> Sparrow2 reset\n");
                            g_ant_probe_rem = 0u;
                            close_sparrow2_bulk10(fd);
                            fd = -1;
                            g_usb_2k_framing = 0;
                            site5_reclock = 1;
                            dead_streak = 1u;
                            recov_fast_tries = 2u;
                            last_recov_us = 0ULL;
                        } else {
                            out_str("[sdr] QUAD 10 MHz: ring rate still wrong after 2 retunes -> best single antenna\n");
                            g_dual_fallback = 1;
                            g_ant_probe_idx = 0u;
                            g_ant_probe_rem = 1u;
                            pipe_pending_reset = 1;
                        }
                    } else if (site5 && !site5_reclock && q_frozen != 0) {
                        /* Frozen (or unreadable) 0xc001 consumer: no in-place cure exists, so
                         * go straight to an orderly reset. In guarded mode run_rf_switch refuses
                         * and asks the launcher to leave the guard, reset and re-attach. */
                        out_str(q_frozen == 2 ? "[sdr] site=5 and L1C has stopped -> Sparrow2 reset\n"
                              : q_frozen > 0  ? "[sdr] site=5 with a frozen L1C 0xc001 consumer -> Sparrow2 reset\n"
                                              : "[sdr] site=5, L1C queue unreadable -> Sparrow2 reset\n");
                        site5_reclock = 1;
                        g_ant_probe_rem = 0u;
                        bb_pause_worker();
                        bb_signal_epoch(0);
                        close_sparrow2_bulk10(fd);
                        fd = -1;
                        g_usb_2k_framing = 0;
                        dead_streak = 1u;      /* with site5_reclock: the recovery goes to reset-setup */
                        recov_fast_tries = 2u; /* skip fast re-probes of a radio that won't stream */
                        last_recov_us = 0ULL;
                    } else if (site5 && !site5_reclock) {
                        if (sel_ant == 0u && !drop) {
                            g_auto_ant_idx ^= 1u; /* avoid chain-specific Sparrow2 slow-start (ANT2 <-> ANT3) */
                        }
                        out_str("[sdr] DMA arm timeout (site=5 0xe0000005), L1C queue healthy -> re-arming in place...\n");
                        site5_reclock = 1;
                        g_ant_probe_rem = 0u;
                        bb_pause_worker();
                        bb_signal_epoch(0);
                        u32 nf = last_tuned_nf ? last_tuned_nf
                                               : (g_nf_override ? g_nf_override : mhz_to_nf(cur_freq));
                        if (nf) {
                            if (n3_tune_and_clock(fd, nf) != -1) last_tuned_nf = nf;
                        }
                        if (g_rf_gain_idx >= 0 && g_rf_gain_idx <= 13 && g_rf_gain_idx != 12) {
                            reapply_rf_gain(fd);
                        }
                        sleep_ms(15);
                        pipe_pending_reset = 1;
                    } else {
                        if (g_stream_err_site == 5u) g_ant_probe_rem = 0u;
                        bb_pause_worker();
                        bb_signal_epoch(0);
                        close_sparrow2_bulk10(fd);
                        fd = -1;
                        g_usb_2k_framing = 0;
                        /* The fast path re-opens a radio that still answers, so a radio whose RX DMA
                         * no longer arms (site 5, 0xe0000005) looped here for 25 min (2026-12-10).
                         * Escalate quickly once in-place reclocking has already failed. */
                        dead_streak++;
                        recov_fast_tries = (dead_streak >= 3u || (site5_reclock && dead_streak >= 1u) || g_stream_err_site == 13u) ? 2u : 0u; /* 13 = POLLHUP: die gone, fast probes can't succeed */
                        last_recov_us = 0ULL;
                    }
                }
            } else if (s2_cmd(fd, CMD_IQ_FIELD_FM, probe_bytes, asel, gain_word(),
                              (cur_vmode == 1) ? (2u | (cp_on ? 64u : 0u)) : (cp_on ? 64u : 32u),
                              &rsp, g_iq_buf, FM_FIELD_PAL_B, 3000) == 0 && rsp.len > 0u) {
                /* no decode worker (its thread failed to start): live static from the capture only */
                u32 pk_iq = (rsp.status >> 16) & 0xffffu;
                cur_dbm = compute_rssi_dbm(pk_iq);
                hsync = 0u;
                frames++;
                start_wait = 0;
                render_live_video_canvas(cur_freq, BAND_NAMES[cur_band], cur_ch, cur_dbm, cur_ant,
                                         hsync, frames, 0, (const s8 *)g_iq_buf, rsp.len, 0ULL);
                if (frames == 1u || (frames & 15u) == 0u) {
                    write_analog_status(cur_dbm > -80 ? 1 : 0, cur_dbm, frames,
                                        (u32)((now_us() - t_start) / 1000000ULL));
                }
            } else {
                err_str("s2_sdr_daemon: fallback USB error — closing handle for auto-recovery...\n");
                close_sparrow2_bulk10(fd);
                fd = -1;
                g_usb_2k_framing = 0;
                recov_fast_tries = 0u;
                last_recov_us = 0ULL;
            }
        } else if (cur_mode == 1 && fd < 0) {
            /* Analog mode USB lost (transient glitch or Sparrow2 reset): NEVER freeze silently!
             * First try fast re-probe twice; if hook is gone, automatically re-run volatile RF setup. */
            if (__atomic_load_n(&g_bb_active, __ATOMIC_RELAXED)) bb_pause_worker();
            u64 tnow = now_us();
            if (last_recov_us == 0ULL || (tnow - last_recov_us) >= 1500000ULL) {
                last_recov_us = tnow;
                int ok_rec = 0;
                if (recov_fast_tries < 2u) {
                    recov_fast_tries++;
                    ok_rec = probe_hook_live(&fd);
                } else if (start_wait && g_start_tries >= START_TRIES_MAX) {
                    /* Every setup of this start failed, or none brought a picture. */
                    start_give_up();
                    cur_mode = 0;
                    start_wait = 0;
                    last_tuned_nf = 0u;
                    dead_streak = 0u;
                    site5_reclock = 0;
                    recov_fast_tries = 0u;
                    last_recov_us = 0ULL;
                } else if (dead_streak >= 3u || (site5_reclock && dead_streak >= 1u)) {
                    if (!(g_bw5_drop && g_guard_reset_us))   /* said when it was asked for */
                        out_str("s2_sdr_daemon: radio answers but won't stream -> direct Sparrow2 reset + Analog RF setup...\n");
                    const int sw = run_rf_switch("reset-setup");
                    /* Refused under a bound UI while 20 MHz has to end: ask again until the launcher has taken the UI
                     * down. A probe instead would find the hook alive and go on with the radio as it is. */
                    if (sw != RF_SWITCH_REFUSED || !g_bw5_drop) {
                        dead_streak = 0u;
                        site5_reclock = 0;
                    }
                    ok_rec = (sw == 0) && probe_hook_live(&fd);
                    if (ok_rec) {
                        recov_fast_tries = 0u;
                        g_ant_probe_rem = 1u;
                    }
                } else {
                    out_str("s2_sdr_daemon: Sparrow2 hook lost — auto-recovering volatile Analog RF...\n");
                    ok_rec = (ensure_analog_rf(&fd) == 0);
                    if (ok_rec) recov_fast_tries = 0u;
                }
                if (ok_rec && fd >= 0) {
                    u32 rb = 0;
                    if (g_bw_pick_due) pick_startup_bw();   /* the start's own setup had failed */
                    g_start_trace = 1;
                    start_trace(fd, "radio online");
                    s2_cmd(fd, CMD_SET_BW, g_rf_bw, 0, 0, 0, &rsp, &rb, 4u, 3000);
                    start_trace(fd, "first bandwidth sent");
                    u32 nf = last_tuned_nf ? last_tuned_nf
                                           : (g_nf_override ? g_nf_override : mhz_to_nf(cur_freq));
                    g_tune_prearm = pa_prearm_on(cur_ant);   /* pa_prearm */
                    g_first_tune = first_tune_no();
                    int trc = nf ? n3_tune_and_clock(fd, nf) : 0;
                    g_first_tune = 0u;
                    g_tune_prearm = 0u;
                    g_start_trace = 0;
                    if (nf) last_tuned_nf = nf;
                    if (trc == -3 || trc == -1) {
                        /* L1C stopped in the first tune (issues 14-16), or USB failed: not recovered.
                         * After a stop the next round goes straight to reset-setup; the start
                         * limit (START_TRIES_MAX) still ends a start that never brings a picture. */
                        out_str(trc == -3 ? "s2_sdr_daemon: radio set up again, but L1C stopped in the first tune\n"
                                          : "s2_sdr_daemon: radio set up again, but USB failed in the first tune\n");
                        close_sparrow2_bulk10(fd);
                        fd = -1;
                        g_usb_2k_framing = 0;
                        if (trc == -3) {
                            site5_reclock = 1;
                            dead_streak = 1u;
                            recov_fast_tries = 2u;
                        }
                        if (start_wait) start_retry_note();
                        write_analog_status(0, -110, frames, (u32)((tnow - t_start) / 1000000ULL));
                    } else {
                        dup_streak = 0u;
                        dup_fix_tries = 0u; /* g_dual_fallback stays: recovery must not re-enter DUAL */
                        if (g_rf_gain_idx >= 0 && g_rf_gain_idx <= 13 && g_rf_gain_idx != 12) {
                            reapply_rf_gain(fd);
                        }
                        pipe_pending_reset = 1;
                        g_usb_2k_framing = 0;
                        g_spec_disabled = 0; /* fresh link: pipelining may work again */
                        if (start_wait) sys_unlink(PATH_RF_STATUS);   /* "trying again" is over */
                        /* -2: L1C runs, but no channel switch was seen; the stream shows whether it works. */
                        out_str(trc == 0 ? "s2_sdr_daemon: Analog RF auto-recovered!\n"
                                         : "s2_sdr_daemon: radio set up again; channel switch not confirmed\n");
                    }
                } else {
                    if (start_wait) start_retry_note();
                    write_analog_status(0, -110, frames, (u32)((tnow - t_start) / 1000000ULL));
                }
            }
            sleep_ms(50);
        } else {
            /* Digital mode: keep demod worker paused + lightweight idle poll */
            if (__atomic_load_n(&g_bb_active, __ATOMIC_RELAXED)) bb_pause_worker();
            if (g_spec_pending && fd >= 0 && spec_consume(fd, 3000) != 0) {
                close_sparrow2_bulk10(fd);
                fd = -1;
                g_usb_2k_framing = 0;
            }
            static u32 idle_ticks;
            if ((++idle_ticks % 20u) == 0u) {
                write_analog_status(0, -110, frames, (u32)((now_us() - t_start) / 1000000ULL));
            }
            sleep_ms(50);
        }
    }
}

__attribute__((naked)) void _start(void)
{
    __asm__ volatile(
        "ldr x0, [sp]\n"
        "add x1, sp, #8\n"
        "bl c_main\n"
        "mov x8, #94\n"
        "svc #0\n"
    );
}
