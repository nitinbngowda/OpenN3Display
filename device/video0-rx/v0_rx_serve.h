/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * v0_rx_serve.h — TCP framing loop of the N3 VIDEO0 receiver: [u32 LE len][AU]
 * in, 4-byte back-channel (v0_link.h) out. Shared by n3_video0_rx.c and the
 * host socket test test_video0_rx_framing.c.
 *
 * The decoder is reached only through v0_rx_sink_t, so the same loop runs on the
 * goggles against vdec0 and on a host against a stub. No Android, ION or vdec
 * headers here: POSIX sockets, or Winsock 2 under _WIN32 (host tests only; the
 * goggles build is always POSIX).
 *
 * License: GPL-3.0-or-later, see LICENSE.
 */
#ifndef V0_RX_SERVE_H
#define V0_RX_SERVE_H

#ifdef _WIN32
#  if !defined(_WIN32_WINNT) || _WIN32_WINNT < 0x0600
#    undef _WIN32_WINNT
#    define _WIN32_WINNT 0x0600 /* WSAPoll */
#  endif
#  include <winsock2.h>
#  include <windows.h>
#else
#  include <errno.h>
#  include <poll.h>
#  include <sys/socket.h>
#  include <sys/types.h>
#  include <time.h>
#endif
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "v0_link.h"

#ifdef _WIN32
typedef SOCKET v0_sock_t;
typedef WSAPOLLFD v0_pollfd_t;
#  define V0_SOCK_NONE INVALID_SOCKET
#else
typedef int v0_sock_t;
typedef struct pollfd v0_pollfd_t;
#  define V0_SOCK_NONE (-1)
#endif

/* Wait / read / serve results. */
#define V0_W_READY      0
#define V0_W_STOP      -1  /* stop requested, or a socket/poll error */
#define V0_W_TIMEOUT   -2  /* the wait deadline passed (v0_rx_wait only) */
#define V0_W_HANDOVER  -3  /* a new client is waiting on the listening socket */
#define V0_W_EOF       -4  /* the peer closed the connection */
#define V0_W_IDLE      -5  /* the peer was silent for io->idle_ms: dead link */
#define V0_W_BAD_LEN   -6  /* length above V0_HARD_CAP_AU_BYTES: desynchronised */

#define V0_RX_IDR_REQ_US       500000ULL  /* at most one IDR request per interval */
#define V0_RX_WARN_INTERVAL_US 1000000ULL /* at most one oversize warning per second */
#define V0_RX_STATS_EVERY      240        /* periodic stats log, in submitted AUs */

typedef struct {
    volatile sig_atomic_t *stop;  /* nonzero: stop at once */
    v0_sock_t sig_fd;             /* readable on a stop signal, or V0_SOCK_NONE */
    int idle_ms;                  /* silence that marks a dead link */
    int poll_cap_ms;              /* no single poll waits longer than this */
} v0_rx_io_t;

/* The decoder side. acquire returns a stream buffer index >= 0 (with its
 * address and size), -1 on stop, or -2 when the decoder held every buffer too
 * long (the AU is then drained and dropped). release gives back a buffer that
 * was not submitted. submit returns 0 when the decoder took the AU; the buffer
 * then belongs to the decoder. take_decode_error returns 1 once per decoder
 * error reported since the last call. log may be NULL. */
typedef struct {
    void *user;
    int  codec;                  /* 0 = H.264 Annex-B, 1 = HEVC Annex-B */
    int  (*acquire)(void *user, uint8_t **buf, size_t *cap);
    void (*release)(void *user, int idx);
    int  (*submit)(void *user, int idx, uint32_t len);
    int  (*take_decode_error)(void *user);
    void (*log)(void *user, const char *tag);
} v0_rx_sink_t;

typedef struct {
    unsigned long submitted;     /* AUs the decoder took */
    unsigned long submit_errors; /* AUs the decoder refused */
    unsigned long dropped;       /* AUs drained on a decoder stall */
    unsigned long gated;         /* AUs discarded while waiting for an IDR */
    unsigned long oversize;      /* AUs above V0_MAX_AU_BYTES, drained */
    unsigned long heartbeats;    /* zero-length frames */
    unsigned long idr_req;       /* IDR requests sent to the sender */
} v0_rx_stats_t;

/* ------------------------------------------------------------ platform shims */

static inline uint64_t v0_rx_now_us(void)
{
#ifdef _WIN32
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    uint64_t hz = (uint64_t)f.QuadPart, t = (uint64_t)c.QuadPart;
    return (t / hz) * 1000000ULL + (t % hz) * 1000000ULL / hz;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)(ts.tv_nsec / 1000L);
#endif
}

static inline int v0_rx_poll(v0_pollfd_t *p, unsigned n, int ms)
{
#ifdef _WIN32
    return WSAPoll(p, (ULONG)n, ms);
#else
    return poll(p, (nfds_t)n, ms);
#endif
}

/* The last socket/poll call failed only transiently (signal, no data yet). */
static inline int v0_rx_transient_error(void)
{
#ifdef _WIN32
    int e = WSAGetLastError();
    return e == WSAEINTR || e == WSAEWOULDBLOCK;
#else
    return errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK;
#endif
}

static inline long v0_rx_recv(v0_sock_t fd, uint8_t *buf, size_t n)
{
#ifdef _WIN32
    return (long)recv(fd, (char *)buf, n > 0x40000000u ? 0x40000000 : (int)n, 0);
#else
    return (long)recv(fd, buf, n, 0);
#endif
}

/* Never blocks; an old sender that never reads keeps a few bytes in its buffer. */
static inline int v0_rx_send_nb(v0_sock_t fd, const uint8_t *msg, size_t n)
{
#ifdef _WIN32
    return send(fd, (const char *)msg, (int)n, 0) == (int)n;
#else
    int flags = MSG_DONTWAIT;
#  ifdef MSG_NOSIGNAL
    flags |= MSG_NOSIGNAL;
#  endif
    return send(fd, msg, n, flags) == (ssize_t)n;
#endif
}

static inline void v0_rx_pfd(v0_pollfd_t *p, v0_sock_t fd)
{
    p->fd = fd;
    p->events = POLLIN;
    p->revents = 0;
}

/* --------------------------------------------------------------- I/O helpers */

/* Wait until `fd` is readable. A pending connection on `lfd` (unless
 * V0_SOCK_NONE) means a new client wants the stream and wins over the current
 * one (V0_W_HANDOVER): a reconnecting sender means the old link is dead even if
 * TCP has not noticed. Every poll is bounded by io->poll_cap_ms; timeout_ms < 0
 * waits until stop. */
static inline int v0_rx_wait(const v0_rx_io_t *io, v0_sock_t fd, v0_sock_t lfd, int timeout_ms)
{
    uint64_t deadline = timeout_ms >= 0 ? v0_rx_now_us() + (uint64_t)timeout_ms * 1000ULL : 0;
    while (!*io->stop) {
        v0_pollfd_t pfds[3];
        unsigned nfds = 0;
        int i_l = -1, i_s = -1;
        v0_rx_pfd(&pfds[nfds++], fd);
        if (lfd != V0_SOCK_NONE) {
            i_l = (int)nfds;
            v0_rx_pfd(&pfds[nfds++], lfd);
        }
        if (io->sig_fd != V0_SOCK_NONE) {
            i_s = (int)nfds;
            v0_rx_pfd(&pfds[nfds++], io->sig_fd);
        }
        int wait_ms = io->poll_cap_ms;
        if (timeout_ms >= 0) {
            uint64_t t = v0_rx_now_us();
            if (t >= deadline) return V0_W_TIMEOUT;
            uint64_t left = (deadline - t + 999ULL) / 1000ULL;
            if (left < (uint64_t)wait_ms) wait_ms = (int)left;
        }
        int pr = v0_rx_poll(pfds, nfds, wait_ms);
        if (pr < 0) {
            if (v0_rx_transient_error()) continue;
            return V0_W_STOP;
        }
        if (pr == 0) continue; /* re-check the deadline and the stop flag */
        if (i_s >= 0 && (pfds[i_s].revents & POLLIN)) return V0_W_STOP;
        if (i_l >= 0 && (pfds[i_l].revents & POLLIN)) return V0_W_HANDOVER;
        if (pfds[0].revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL)) return V0_W_READY;
    }
    return V0_W_STOP;
}

/* V0_W_READY = got n bytes; else V0_W_EOF, V0_W_IDLE, V0_W_HANDOVER or V0_W_STOP. */
static inline int v0_rx_read_exact(const v0_rx_io_t *io, v0_sock_t fd, v0_sock_t lfd, uint8_t *buf, size_t n)
{
    size_t got = 0;
    while (got < n) {
        if (*io->stop) return V0_W_STOP;
        int w = v0_rx_wait(io, fd, lfd, io->idle_ms);
        if (w == V0_W_TIMEOUT) return V0_W_IDLE;
        if (w != V0_W_READY) return w;
        long r = v0_rx_recv(fd, buf + got, n - got);
        if (r == 0) return V0_W_EOF;
        if (r < 0) {
            if (v0_rx_transient_error()) continue;
            return V0_W_STOP;
        }
        got += (size_t)r;
    }
    return V0_W_READY;
}

/* Consume and drop `n` payload bytes without closing the link. */
static inline int v0_rx_discard_exact(const v0_rx_io_t *io, v0_sock_t fd, v0_sock_t lfd, size_t n)
{
    static uint8_t scratch[64 * 1024];
    while (n > 0) {
        size_t chunk = n < sizeof scratch ? n : sizeof scratch;
        int r = v0_rx_read_exact(io, fd, lfd, scratch, chunk);
        if (r != V0_W_READY) return r;
        n -= chunk;
    }
    return V0_W_READY;
}

static inline void v0_rx_send_bc(v0_rx_stats_t *st, v0_sock_t fd, uint8_t type, uint8_t arg)
{
    uint8_t msg[V0_BC_LEN];
    v0_bc_encode(msg, type, arg);
    if (v0_rx_send_nb(fd, msg, sizeof msg) && type == V0_BC_IDR) st->idr_req++;
}

static inline void v0_rx_maybe_request_idr(const v0_rx_sink_t *sink, v0_rx_stats_t *st, v0_sock_t fd, v0_gate_t *g)
{
    if (sink->take_decode_error(sink->user)) v0_gate_on_decode_error(g);
    int reason = v0_gate_want_request(g, v0_rx_now_us(), V0_RX_IDR_REQ_US);
    if (reason > 0) v0_rx_send_bc(st, fd, V0_BC_IDR, (uint8_t)reason);
}

static inline uint32_t v0_rx_le32(const uint8_t b[4])
{
    return (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

/* ------------------------------------------------------------- serve a client
 * Serves one connected client until it goes away. Returns why it ended:
 * V0_W_HANDOVER (another client is waiting), V0_W_EOF, V0_W_IDLE, V0_W_BAD_LEN
 * or V0_W_STOP.
 *   len == 0                          heartbeat: nothing decoded, link stays up
 *   len <= V0_MAX_AU_BYTES            decoded (through the IDR gate)
 *   len <= V0_HARD_CAP_AU_BYTES       drained, IDR requested, link stays up
 *   len >  V0_HARD_CAP_AU_BYTES       stream desynchronised: link closed */
static inline int v0_rx_serve_client(const v0_rx_io_t *io, const v0_rx_sink_t *sink, v0_rx_stats_t *st,
                                     v0_sock_t cfd, v0_sock_t lfd)
{
    /* Announce the back-channel so a new sender can switch to on-demand IDR. */
    v0_rx_send_bc(st, cfd, V0_BC_HELLO, V0_BC_VERSION);

    v0_gate_t gate;
    v0_gate_reset(&gate, v0_rx_now_us());
    (void)sink->take_decode_error(sink->user); /* errors of the previous client */
    v0_ratelog_t warn;
    v0_ratelog_init(&warn);

    int r = V0_W_READY;
    uint8_t hdr[4];
    while (!*io->stop) {
        r = v0_rx_read_exact(io, cfd, lfd, hdr, sizeof hdr);
        if (r != V0_W_READY) break;
        uint32_t len = v0_rx_le32(hdr);
        if (len == 0) {
            st->heartbeats++;
            v0_rx_maybe_request_idr(sink, st, cfd, &gate);
            continue;
        }
        if (len > V0_HARD_CAP_AU_BYTES) {
            fprintf(stderr, "AU length %u above the %u-byte hard cap: stream desynchronised, closing the link\n",
                    len, V0_HARD_CAP_AU_BYTES);
            r = V0_W_BAD_LEN;
            break;
        }
        if (len > V0_MAX_AU_BYTES) {
            /* Too big for a stream buffer. Closing the link would only bring a
             * reconnect and a forced IDR that can be just as big: drain it and
             * ask for a fresh IDR instead. */
            if (v0_ratelog_ok(&warn, v0_rx_now_us(), V0_RX_WARN_INTERVAL_US)) {
                fprintf(stderr, "AU of %u bytes above the %u-byte limit: drained, IDR requested (%u more since the last warning)\n",
                        len, V0_MAX_AU_BYTES, warn.suppressed);
                warn.suppressed = 0;
            }
            r = v0_rx_discard_exact(io, cfd, lfd, len);
            if (r != V0_W_READY) break;
            st->oversize++;
            v0_gate_on_loss(&gate, V0_IDR_REASON_OVERSIZE, v0_rx_now_us(), V0_RX_IDR_REQ_US);
            v0_rx_maybe_request_idr(sink, st, cfd, &gate);
            continue;
        }
        uint8_t *buf = NULL;
        size_t cap = 0;
        int sidx = sink->acquire(sink->user, &buf, &cap);
        if (sidx == -1) {
            r = V0_W_STOP;
            break;
        }
        if (sidx < 0 || !buf || cap < len) {
            /* Decoder stalled: drop this AU; the reference chain is now broken. */
            if (sidx >= 0) sink->release(sink->user, sidx);
            r = v0_rx_discard_exact(io, cfd, lfd, len);
            if (r != V0_W_READY) break;
            st->dropped++;
            v0_gate_on_loss(&gate, V0_IDR_REASON_DROP, v0_rx_now_us(), V0_RX_IDR_REQ_US);
            v0_rx_maybe_request_idr(sink, st, cfd, &gate);
            continue;
        }
        r = v0_rx_read_exact(io, cfd, lfd, buf, len);
        if (r != V0_W_READY) {
            sink->release(sink->user, sidx);
            break;
        }
        const int kind = sink->codec ? v0_au_kind_hevc(buf, len) : v0_au_kind(buf, len);
        if (!v0_gate_admit(&gate, kind)) {
            sink->release(sink->user, sidx);
            st->gated++;
            v0_rx_maybe_request_idr(sink, st, cfd, &gate);
            continue;
        }
        if (sink->submit(sink->user, sidx, len) != 0) {
            sink->release(sink->user, sidx);
            st->submit_errors++;
            v0_gate_on_loss(&gate, V0_IDR_REASON_SUBMIT, v0_rx_now_us(), V0_RX_IDR_REQ_US);
        } else {
            st->submitted++;
            if (sink->log && (st->submitted == 1 || st->submitted % V0_RX_STATS_EVERY == 0)) {
                sink->log(sink->user, "stats");
            }
        }
        v0_rx_maybe_request_idr(sink, st, cfd, &gate);
    }
    if (r == V0_W_READY) r = V0_W_STOP; /* left the loop on a stop request */
    if (r == V0_W_IDLE) fprintf(stderr, "client silent for %d ms: treating the link as dead\n", io->idle_ms);
    if (sink->log) sink->log(sink->user, r == V0_W_HANDOVER ? "client replaced" : "client closed");
    return r;
}

#endif /* V0_RX_SERVE_H */
