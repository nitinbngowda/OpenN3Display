/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Host tests of the live H.264 sink (n3_stream.h), and a sender for trying it with a real player.
 *
 *   test_n3_stream                         run the tests
 *   test_n3_stream send FILE PORT [FPS] [SECONDS] [LOG]
 *       play an Annex B H.264 file in a loop through the sink, one access unit per 1/FPS s, as the
 *       encoder worker does. LOG gets one line per access unit: its number, the wall clock in us and
 *       whether a reader took it. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <time.h>

#include "n3_stream.h"

#undef assert
#define assert(x)                                                                                            \
    do {                                                                                                     \
        if (!(x)) {                                                                                          \
            printf("FAIL line %d: %s\n", __LINE__, #x);                                                      \
            fflush(stdout);                                                                                  \
            exit(1);                                                                                         \
        }                                                                                                    \
    } while (0)

static uint64_t clock_us(clockid_t id) {
    struct timespec t;
    clock_gettime(id, &t);
    return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}

/* ---- Made-up access units: start code, header, number, size, filler without zeros ---- */
enum { IDR = 0x65, P = 0x41, SPS = 0x67, PPS = 0x68 };
static const uint8_t sps[] = {0, 0, 0, 1, SPS, 0x64, 0x00, 0x2a, 0xac}, pps[] = {0, 0, 0, 1, PPS, 0xee, 0x3c, 0x80};
static uint8_t unit[STREAM_AU_MAX + 4096];
static size_t make_unit(int type, uint32_t number, size_t size, int with_sets) {
    size_t n = 0;
    if (with_sets) {
        memcpy(unit, sps, sizeof sps);
        memcpy(unit + sizeof sps, pps, sizeof pps);
        n = sizeof sps + sizeof pps;
    }
    const uint8_t head[] = {0, 0, 0, 1, (uint8_t)type};
    memcpy(unit + n, head, 5);
    for (int i = 0; i < 4; i++) { /* 7 bits a byte, top bit set: never a start code */
        unit[n + 5 + i] = 0x80 | ((number >> (7 * i)) & 0x7f);
        unit[n + 9 + i] = 0x80 | ((size >> (7 * i)) & 0x7f);
    }
    for (size_t i = 13; i < size; i++)
        unit[n + i] = 0x80 | (uint8_t)((number + i) % 127);
    return n + size;
}
static uint32_t field(const uint8_t *p) {
    return (p[0] & 0x7fu) | (p[1] & 0x7fu) << 7 | (p[2] & 0x7fu) << 14 | (uint32_t)(p[3] & 0x7f) << 21;
}

static unsigned test_port;
static int reader(void) {
    int c = socket(AF_INET, SOCK_STREAM, 0);
    const int room = 64 << 10; /* small and fixed, so "the reader is behind" does not depend on the host */
    (void)setsockopt(c, SOL_SOCKET, SO_RCVBUF, &room, sizeof room);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)test_port),
                            .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    assert(c >= 0 && !connect(c, (struct sockaddr *)&a, sizeof a));
    return c;
}
/* Everything the reader can get within wait_ms of silence. */
static size_t take(int c, uint8_t *to, size_t cap, int wait_ms) {
    size_t n = 0;
    struct pollfd p = {c, POLLIN, 0};
    while (n < cap && poll(&p, 1, wait_ms) > 0) {
        ssize_t k = recv(c, to + n, cap - n, 0);
        if (k <= 0)
            break;
        n += (size_t)k;
    }
    return n;
}
/* Check that got is a row of whole units. Returns how many pictures; first[] and types[] describe them. */
static unsigned parse(const uint8_t *got, size_t n, uint32_t *numbers, uint8_t *types, unsigned cap, unsigned *sets) {
    unsigned count = 0, closed = 0;
    *sets = 0;
    for (size_t i = 0; i < n;) {
        assert(n - i >= 5 && !got[i] && !got[i + 1] && !got[i + 2] && got[i + 3] == 1);
        const uint8_t type = got[i + 4];
        if (type == SPS || type == PPS) {
            const uint8_t *want = type == SPS ? sps : pps;
            const size_t len = type == SPS ? sizeof sps : sizeof pps;
            assert(n - i >= len && !memcmp(got + i, want, len));
            /* a parameter set is always followed by the other one or by an IDR */
            assert(n - i > len + 4 && (got[i + len + 4] == IDR || (type == SPS && got[i + len + 4] == PPS)));
            *sets += 1;
            i += len;
            continue;
        }
        if (type == 9) { /* the delimiter: right behind a picture, never anywhere else */
            assert(count && closed == count - 1 && n - i >= 6 && got[i + 5] == 0xf0);
            closed++;
            i += 6;
            continue;
        }
        assert((type == IDR || type == P) && n - i >= 13 && closed == count);
        const uint32_t number = field(got + i + 5), size = field(got + i + 9);
        assert(size >= 13 && size <= n - i);
        for (size_t k = 13; k < size; k++)
            assert(got[i + k] == (0x80 | (uint8_t)((number + k) % 127)));
        assert(count < cap);
        numbers[count] = number;
        types[count++] = type;
        i += size;
    }
    assert(closed == count);
    return count;
}

static uint8_t got[64u << 20];
static uint32_t numbers[4096];
static uint8_t types[4096];

static void tests(void) {
    n3_stream s;
    unsigned sets;
    /* a free port: the tests may run next to another copy */
    for (test_port = 39000 + (unsigned)(getpid() % 2000); stream_open(&s, test_port, 0); test_port++)
        assert(test_port < 45000);

    /* 1. Nobody listens: nothing is kept, nothing waits. */
    for (uint32_t i = 0; i < 200; i++)
        assert(!stream_push(&s, unit, make_unit(i % 30 ? P : IDR, i, 20000, i % 30 == 0)));
    assert(!s.len && !s.sent && !s.dropped && s.client < 0);
    puts("ok  no reader: nothing queued");

    /* 2. A reader that joins in the middle gets nothing until the IDR, and the parameter sets first.
     *    Here they came apart from the pictures (encoder extra data), so the sink puts them in front. */
    stream_close(&s);
    assert(!stream_open(&s, test_port, 0));
    stream_config(&s, sps, sizeof sps);
    stream_config(&s, pps, sizeof pps);
    int c = reader();
    for (uint32_t i = 1; i < 5; i++)
        assert(!stream_push(&s, unit, make_unit(P, i, 3000, 0)));
    assert(s.clients == 1 && s.dropped == 4 && take(c, got, sizeof got, 30) == 0);
    assert(stream_push(&s, unit, make_unit(IDR, 5, 40000, 0)));
    assert(stream_push(&s, unit, make_unit(P, 6, 3000, 0)));
    size_t n = take(c, got, sizeof got, 50);
    assert(n == sizeof sps + sizeof pps + 43000 + 12 && !memcmp(got, sps, sizeof sps));
    assert(parse(got, n, numbers, types, 4096, &sets) == 2 && sets == 2 && numbers[0] == 5 && types[0] == IDR);
    /* An IDR that carries its own sets is sent as it is, not with a second copy. */
    assert(stream_push(&s, unit, make_unit(IDR, 7, 40000, 1)));
    n = take(c, got, sizeof got, 50);
    assert(n == sizeof sps + sizeof pps + 40000 + 6 && parse(got, n, numbers, types, 4096, &sets) == 1 && sets == 2);
    puts("ok  joining reader starts at an IDR with SPS and PPS");

    /* 3. A reader that stops reading: pushes never wait, whole pictures are dropped, and what it gets
     *    later is still a valid row of units that restarts at an IDR after every gap. */
    uint64_t worst = 0, t0 = clock_us(CLOCK_MONOTONIC);
    unsigned accepted = 0;
    for (uint32_t i = 100; i < 700; i++) {
        const uint64_t a = clock_us(CLOCK_MONOTONIC);
        accepted += (unsigned)stream_push(&s, unit, make_unit(i % 30 == 10 ? IDR : P, i, 25000, i % 30 == 10));
        const uint64_t d = clock_us(CLOCK_MONOTONIC) - a;
        if (d > worst)
            worst = d;
    }
    const uint64_t all = clock_us(CLOCK_MONOTONIC) - t0;
    assert(s.dropped > 4 + 300 && accepted < 300 && s.len <= STREAM_LAG + 25000 + 64);
    assert(worst < 20000 && all < 2000000); /* 600 pushes: no call waited for the reader */
    size_t total = 0;
    for (int i = 0; i < 400 && s.len; i++) { /* the reader wakes up */
        total += take(c, got + total, sizeof got - total, 5);
        stream_poll(&s);
    }
    assert(!s.len);
    unsigned old = s.sent;
    for (uint32_t i = 705; i < 760; i++) {
        stream_push(&s, unit, make_unit(i % 30 == 10 ? IDR : P, i, 25000, i % 30 == 10));
        total += take(c, got + total, sizeof got - total, 2); /* reads as fast as the pictures come */
    }
    for (int i = 0; i < 100 && (s.len || i < 10); i++) {
        stream_poll(&s);
        total += take(c, got + total, sizeof got - total, 2);
    }
    unsigned k = parse(got, total, numbers, types, 4096, &sets);
    assert(k == accepted + 30 && numbers[k - 30] == 730 && types[k - 30] == IDR && numbers[k - 1] == 759);
    for (unsigned j = 1; j < k; j++)
        assert(numbers[j] == numbers[j - 1] + 1 || (numbers[j] > numbers[j - 1] && types[j] == IDR));
    assert(s.sent - old == 30); /* 705..729 dropped until the IDR 730, then all 30 */
    printf("ok  stalled reader: worst push %llu us, %u dropped, recovery at the next IDR\n",
           (unsigned long long)worst, s.dropped);

    /* 3b. The same with every byte checked: a reader that reads slowly and in small pieces. */
    stream_close(&s);
    close(c);
    assert(!stream_open(&s, test_port, 0));
    c = reader();
    total = 0;
    for (uint32_t i = 0; i < 900; i++) {
        stream_push(&s, unit, make_unit(i % 30 ? P : IDR, i, 20000 + (i % 7) * 3000, i % 30 == 0));
        struct pollfd p = {c, POLLIN, 0};
        if (poll(&p, 1, 0) > 0) { /* 9 kB per picture: less than half of what is produced */
            ssize_t k = recv(c, got + total, 9000, 0);
            assert(k > 0);
            total += (size_t)k;
        }
    }
    for (int i = 0; i < 2000 && (s.len || i < 20); i++) {
        stream_poll(&s);
        total += take(c, got + total, sizeof got - total, 2);
    }
    k = parse(got, total, numbers, types, 4096, &sets);
    assert(k == s.sent && k > 100 && k < 800 && s.dropped > 100);
    assert(types[0] == IDR);
    unsigned gaps = 0;
    for (unsigned j = 1; j < k; j++) {
        assert(numbers[j] > numbers[j - 1]);
        if (numbers[j] != numbers[j - 1] + 1) {
            assert(types[j] == IDR);
            gaps++;
        }
    }
    assert(gaps > 3);
    printf("ok  slow reader: %u of 900 pictures, %u gaps, each followed by an IDR, every byte whole\n", k, gaps);

    /* 4. The reader goes away in the middle: no signal, no error, and the next one starts clean. */
    stream_push(&s, unit, make_unit(IDR, 1000, 300000, 1));
    close(c);
    for (uint32_t i = 1001; i < 1100; i++)
        stream_push(&s, unit, make_unit(P, i, 300000, 0));
    assert(s.client < 0 && !s.len);
    c = reader();
    assert(!stream_push(&s, unit, make_unit(P, 1100, 5000, 0)));
    assert(stream_push(&s, unit, make_unit(IDR, 1101, 5000, 1)));
    n = take(c, got, sizeof got, 50);
    assert(parse(got, n, numbers, types, 4096, &sets) == 1 && numbers[0] == 1101);
    puts("ok  reader closed: sink keeps running, next reader starts at an IDR");

    /* 5. A second reader replaces the first (a player that hung must not block a new one). */
    int d = reader();
    assert(!stream_push(&s, unit, make_unit(P, 1200, 5000, 0)));
    assert(s.clients == 2 || s.clients == 3);
    assert(stream_push(&s, unit, make_unit(IDR, 1201, 5000, 1)));
    n = take(d, got, sizeof got, 50);
    assert(parse(got, n, numbers, types, 4096, &sets) == 1 && numbers[0] == 1201);
    assert(take(c, got, sizeof got, 20) == 0); /* the old one got an end, not data */
    close(c);
    close(d);

    /* 6. Oversize and picture-less units. */
    c = reader();
    assert(!stream_push(&s, unit, make_unit(IDR, 1300, STREAM_AU_MAX + 1, 0)));
    assert(!stream_push(&s, sps, sizeof sps)); /* parameter sets alone: kept, not sent */
    assert(stream_push(&s, unit, make_unit(IDR, 1301, 5000, 0)));
    n = take(c, got, sizeof got, 50);
    assert(parse(got, n, numbers, types, 4096, &sets) == 1 && sets == 2 && numbers[0] == 1301);
    /* An encoder that writes its own delimiter in front of each picture does not get a second one. */
    static const uint8_t own[] = {0, 0, 0, 1, 9, 0xf0, 0, 0, 0, 1, P, 0x80, 0x80};
    assert(stream_push(&s, own, sizeof own) && take(c, got, sizeof got, 50) == sizeof own);
    close(c);
    puts("ok  replaced reader, oversize unit, parameter sets alone, own delimiters");

    /* 7. The port is on the loopback only unless asked. */
    struct sockaddr_in a;
    socklen_t len = sizeof a;
    assert(!getsockname(s.listener, (struct sockaddr *)&a, &len) && a.sin_addr.s_addr == htonl(INADDR_LOOPBACK));
    stream_close(&s);
    assert(!stream_open(&s, test_port, 1));
    assert(!getsockname(s.listener, (struct sockaddr *)&a, &len) && a.sin_addr.s_addr == htonl(INADDR_ANY));
    stream_close(&s);
    assert(stream_open(&s, 0, 0) == -1);
    puts("ok  loopback by default");
    puts("ALL OK");
}

/* ---- Sender for a real player ---- */
/* End of the access unit that starts at i: the next unit that opens a new one once a picture was seen. */
static size_t next_unit(const uint8_t *p, size_t n, size_t i) {
    int picture = 0;
    for (size_t at = stream_start(p, n, i); at < n;) {
        const size_t a = at + (p[at + 2] == 1 ? 3 : 4);
        if (a + 1 >= n)
            break;
        const unsigned type = p[a] & 31u;
        const int vcl = type == 1 || type == 5;
        if (picture && (type == 6 || type == 7 || type == 8 || type == 9 || (vcl && (p[a + 1] & 0x80))))
            return at; /* first_mb_in_slice == 0: a new picture */
        picture |= vcl;
        at = stream_start(p, n, a);
    }
    return n;
}
static volatile sig_atomic_t stop;
static void on_stop(int sig) {
    (void)sig;
    stop = 1;
}
static int send_file(const char *path, unsigned port, double fps, unsigned seconds, const char *log_path) {
    FILE *f = fopen(path, "rb");
    if (!f || fseek(f, 0, SEEK_END))
        return 1;
    const long size = ftell(f);
    uint8_t *data = malloc((size_t)size);
    rewind(f);
    if (size <= 0 || !data || fread(data, 1, (size_t)size, f) != (size_t)size)
        return 1;
    fclose(f);
    FILE *log = log_path ? fopen(log_path, "w") : NULL;
    n3_stream s;
    if (stream_open(&s, port, 0)) {
        perror("port");
        return 1;
    }
    signal(SIGINT, on_stop);
    signal(SIGTERM, on_stop);
    fprintf(stderr, "sending %s on 127.0.0.1:%u at %.2f fps\n", path, port, fps);
    const uint64_t start = clock_us(CLOCK_MONOTONIC);
    uint64_t worst = 0;
    unsigned count = 0;
    for (size_t at = stream_start(data, (size_t)size, 0); !stop;) {
        const size_t end = next_unit(data, (size_t)size, at);
        uint64_t due = start + (uint64_t)(count * 1e6 / fps), now;
        while ((now = clock_us(CLOCK_MONOTONIC)) < due) { /* the worker's loop: a look every millisecond */
            stream_poll(&s);
            usleep(due - now > 1000 ? 1000 : (useconds_t)(due - now));
        }
        if (seconds && now - start > seconds * 1000000ULL)
            break;
        const uint64_t wall = clock_us(CLOCK_REALTIME), a = clock_us(CLOCK_MONOTONIC);
        const int taken = stream_push(&s, data + at, end - at);
        const uint64_t d = clock_us(CLOCK_MONOTONIC) - a;
        if (d > worst)
            worst = d;
        if (log)
            fprintf(log, "%u %llu %d %zu\n", count, (unsigned long long)wall, taken, end - at);
        count++;
        at = end >= (size_t)size ? stream_start(data, (size_t)size, 0) : end;
    }
    fprintf(stderr, "units=%u readers=%u sent=%u dropped=%u bytes=%llu worst_push_us=%llu\n", count, s.clients,
            s.sent, s.dropped, (unsigned long long)s.bytes, (unsigned long long)worst);
    if (log)
        fclose(log);
    stream_close(&s);
    free(data);
    return 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc >= 4 && !strcmp(argv[1], "send"))
        return send_file(argv[2], (unsigned)atoi(argv[3]), argc > 4 ? atof(argv[4]) : 59.94,
                         argc > 5 ? (unsigned)atoi(argv[5]) : 0, argc > 6 ? argv[6] : NULL);
    tests();
    return 0;
}
