/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Live H.264 for a PC: the encoder's access units go, as they are (Annex B), to one TCP client.
 *
 *   goggles: n3_analog_disp --avc-stream ...      PC: adb forward tcp:5573 tcp:5573
 *                                                     ffplay -f h264 tcp://127.0.0.1:5573
 *
 * Rules, each covered by test_n3_stream.c:
 *  - No call here waits for the PC. A slow or stopped reader costs pictures on the PC only.
 *  - A reader always gets whole access units, and its first one is an IDR with SPS and PPS in front.
 *  - Each access unit is followed by an access unit delimiter. A player's parser only knows that a
 *    picture is complete when the next one starts; the delimiter tells it at once and saves it one
 *    picture of waiting (PC, ffmpeg 4.4: 22 ms -> 6 ms from here to the decoded picture).
 *  - When the reader falls behind by more than STREAM_LAG bytes, access units are dropped until the
 *    next IDR, so the delay on the PC stays bounded instead of growing.
 *  - The listener is on 127.0.0.1 unless asked otherwise: nothing is offered on the USB network.
 * One thread uses a n3_stream. */
#ifndef N3_STREAM_H
#define N3_STREAM_H

#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define STREAM_PORT 5573
#define STREAM_LAG (512u << 10)    /* 0.34 s at 12 Mbit/s: more than this behind, and pictures are dropped */
#define STREAM_AU_MAX (1536u << 10) /* a larger access unit is not sent */
#define STREAM_SETS 256u

typedef struct {
    int listener, client;
    int wait_key;                    /* the reader's next access unit must be an IDR */
    uint8_t sets[2][STREAM_SETS];    /* SPS, PPS without start code */
    uint32_t nsets[2];
    uint8_t *q;                      /* bytes accepted for the reader and not yet taken by the kernel */
    uint32_t at, len;
    unsigned clients, sent, dropped; /* readers so far; access units accepted and dropped for them */
    uint64_t bytes;
} n3_stream;

/* Offset of the next start code at or after i, or n. */
static size_t stream_start(const uint8_t *p, size_t n, size_t i) {
    for (; i + 3 <= n; ++i)
        if (!p[i] && !p[i + 1] && (p[i + 2] == 1 || (!p[i + 2] && i + 3 < n && p[i + 3] == 1)))
            return i;
    return n;
}
/* Keep the parameter sets of p and say what it holds: bit 0 IDR, bit 1 SPS, bit 2 a picture, bit 3 a delimiter. */
static unsigned stream_scan(n3_stream *s, const uint8_t *p, size_t n) {
    unsigned has = 0;
    for (size_t i = stream_start(p, n, 0); i < n;) {
        const size_t a = i + (p[i + 2] == 1 ? 3 : 4);
        i = stream_start(p, n, a);
        if (a >= n)
            break;
        size_t len = i - a;
        const unsigned type = p[a] & 31u;
        if (type == 7 || type == 8) {
            while (len && !p[a + len - 1]) /* zeros before the next start code are not part of the unit */
                len--;
            if (len && len <= STREAM_SETS) {
                memcpy(s->sets[type - 7], p + a, len);
                s->nsets[type - 7] = (uint32_t)len;
            }
        }
        has |= (type == 5) | (type == 7) << 1 | (type == 1 || type == 5) << 2 | (type == 9) << 3;
    }
    return has;
}
static void stream_drop_client(n3_stream *s) {
    if (s->client >= 0)
        close(s->client);
    s->client = -1;
    s->at = s->len = 0;
}
/* Hand queued bytes to the kernel. Never waits. */
static void stream_flush(n3_stream *s) {
    while (s->client >= 0 && s->len) {
        const ssize_t k = send(s->client, s->q + s->at, s->len, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (k < 0 && errno == EINTR)
            continue;
        if (k < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return;
        if (k <= 0) {
            stream_drop_client(s);
            return;
        }
        s->at += (uint32_t)k;
        s->len -= (uint32_t)k;
        s->bytes += (uint64_t)k;
    }
    if (!s->len)
        s->at = 0;
}
/* Take a new reader (it replaces the one before, e.g. a player that hung) and send what is queued.
 * Call it about once a millisecond; stream_push calls it too. */
static void stream_poll(n3_stream *s) {
    if (s->listener < 0)
        return;
    const int c = accept(s->listener, NULL, NULL);
    if (c >= 0) {
        const int one = 1, room = 256 << 10;
        stream_drop_client(s);
        if (fcntl(c, F_SETFL, O_NONBLOCK) || fcntl(c, F_SETFD, FD_CLOEXEC)) {
            close(c);
        } else {
            (void)setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
            (void)setsockopt(c, SOL_SOCKET, SO_SNDBUF, &room, sizeof room);
            s->client = c;
            s->wait_key = 1;
            s->clients++;
        }
    }
    stream_flush(s);
}
static void stream_put(n3_stream *s, const uint8_t *p, size_t n) {
    memcpy(s->q + s->at + s->len, p, n);
    s->len += (uint32_t)n;
}
/* Parameter sets that the encoder gives outside the pictures (codec config, extra data). */
static void stream_config(n3_stream *s, const uint8_t *p, size_t n) {
    (void)stream_scan(s, p, n);
}
/* One complete access unit. 1: accepted for the reader. 0: no reader, or dropped. */
static int stream_push(n3_stream *s, const uint8_t *p, size_t n) {
    static const uint8_t code[4] = {0, 0, 0, 1}, delimiter[6] = {0, 0, 0, 1, 9, 0xf0};
    const unsigned has = stream_scan(s, p, n);
    stream_poll(s);
    if (s->client < 0 || !(has & 4u))
        return 0; /* parameter sets alone were kept above and go out with the next IDR */
    const int key = has & 1u;
    const int add_sets = key && !(has & 2u);
    if ((s->wait_key && (!key || (add_sets && (!s->nsets[0] || !s->nsets[1])))) || s->len > STREAM_LAG ||
        n > STREAM_AU_MAX) {
        s->wait_key = 1;
        s->dropped++;
        return 0;
    }
    if (s->at) { /* at most STREAM_LAG bytes, and only while the reader is behind */
        memmove(s->q, s->q + s->at, s->len);
        s->at = 0;
    }
    if (add_sets)
        for (int i = 0; i < 2; i++) {
            stream_put(s, code, 4);
            stream_put(s, s->sets[i], s->nsets[i]);
        }
    stream_put(s, p, n);
    if (!(has & 8u)) /* an encoder that writes its own delimiters is left alone */
        stream_put(s, delimiter, sizeof delimiter);
    s->wait_key = 0;
    s->sent++;
    stream_flush(s);
    return 1;
}
/* any: also offer the stream on the USB network (RNDIS), not only to adb forward. 0 or -1. */
static int stream_open(n3_stream *s, unsigned port, int any) {
    memset(s, 0, sizeof *s);
    s->client = -1;
    s->listener = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    s->q = malloc(STREAM_LAG + STREAM_AU_MAX + 2 * (STREAM_SETS + 4) + 6);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port),
                            .sin_addr.s_addr = htonl(any ? INADDR_ANY : INADDR_LOOPBACK)};
    const int one = 1;
    if (s->listener >= 0)
        (void)setsockopt(s->listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (s->listener < 0 || !s->q || !port || port > 65535 || bind(s->listener, (struct sockaddr *)&a, sizeof a) ||
        listen(s->listener, 1)) {
        if (s->listener >= 0)
            close(s->listener);
        free(s->q);
        s->q = NULL;
        s->listener = -1;
        return -1;
    }
    return 0;
}
static void stream_close(n3_stream *s) {
    stream_drop_client(s);
    if (s->listener >= 0)
        close(s->listener);
    s->listener = -1;
    free(s->q);
    s->q = NULL;
}
#endif
