/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Host test of n3_feed.h: the receiver's rows as the NV12 picture the live feed encodes. */
#include <stdio.h>
#include <stdlib.h>

#include "n3_feed.h"

static int fails;
#define CHECK(c)                                                         \
    do {                                                                 \
        if (!(c)) {                                                      \
            printf("FAIL line %d: %s\n", __LINE__, #c);                  \
            fails++;                                                     \
        }                                                                \
    } while (0)

enum { STRIDE = 768, GUARD = 0xA5 };

/* Row y: luma y+x, Cb 2y, Cr 2y+1 (all mod 256), so every output byte says where it came from. */
static void rows(uint8_t *src, unsigned h) {
    for (unsigned y = 0; y < h; y++)
        for (unsigned x = 0; x < FEED_W; x++) {
            src[y * FEED_ROW + x] = (uint8_t)(y + x);
            if (x < FEED_W / 2) {
                src[y * FEED_ROW + FEED_W + x] = (uint8_t)(2 * y);
                src[y * FEED_ROW + FEED_W + FEED_W / 2 + x] = (uint8_t)(2 * y + 1);
            }
        }
}
/* Nothing outside the picture's own bytes is written: the encoder's rows are longer than 640. */
static void check_guard(const uint8_t *to, unsigned lines, unsigned slice) {
    int clean = 1;
    for (unsigned y = 0; y < slice + lines / 2; y++) {
        const int inside = y < lines || y >= slice;
        for (unsigned x = inside ? FEED_W : 0; x < STRIDE; x++)
            clean &= to[y * STRIDE + x] == GUARD;
    }
    CHECK(clean);
}

int main(void) {
    static uint8_t src[576 * FEED_ROW], to[(600 + 300) * STRIDE];

    /* A whole frame: luma is copied, chroma rows are the mean of two lines. */
    for (unsigned h = 480; h <= 576; h += 96) {
        const unsigned slice = h == 480 ? 480 : 592; /* the encoder may round the slice height up */
        rows(src, h);
        memset(to, GUARD, sizeof to);
        feed_picture(src, h, 0, 0, to, STRIDE, slice);
        CHECK(feed_lines(h, 0) == h);
        int luma = 1, chroma = 1;
        for (unsigned y = 0; y < h; y++)
            for (unsigned x = 0; x < FEED_W; x++)
                luma &= to[y * STRIDE + x] == (uint8_t)(y + x);
        for (unsigned y = 0; y < h / 2; y++)
            for (unsigned x = 0; x < FEED_W / 2; x++) {
                const uint8_t *c = to + (slice + y) * STRIDE + 2 * x;
                /* lines 2y and 2y+1: Cb 4y and 4y+2, Cr 4y+1 and 4y+3 */
                chroma &= c[0] == (uint8_t)((((4 * y) & 255) + ((4 * y + 2) & 255) + 1) / 2);
                chroma &= c[1] == (uint8_t)((((4 * y + 1) & 255) + ((4 * y + 3) & 255) + 1) / 2);
            }
        CHECK(luma);
        CHECK(chroma);
        check_guard(to, h, slice);
    }

    /* One field becomes a frame of twice its rows. Its own rows land on the lines of its parity and
     * the lines between are the mean of the rows above and below, clamped at the picture's edge. */
    for (int turn = 0; turn < 4; turn++) {
        const int parity = turn & 1;
        const unsigned h = turn < 2 ? 240 : 288, lines = feed_lines(h, 1);
        rows(src, h);
        memset(to, GUARD, sizeof to);
        feed_picture(src, h, 1, parity, to, STRIDE, lines);
        CHECK(lines == (turn < 2 ? 480 : 576));
        int own = 1, between = 1;
        for (unsigned y = 0; y < lines; y++) {
            const int at = (int)y - parity; /* twice the position in the field */
            const uint8_t got = to[y * STRIDE + 3];
            if (at < 0) {
                own &= got == src[3];
            } else if (!(at & 1)) {
                own &= got == src[(unsigned)(at / 2) * FEED_ROW + 3];
            } else {
                const unsigned a = (unsigned)(at / 2), b = a + 1 < h ? a + 1 : a;
                between &= got == (uint8_t)((src[a * FEED_ROW + 3] + src[b * FEED_ROW + 3] + 1) / 2);
            }
        }
        CHECK(own);
        CHECK(between);
        check_guard(to, lines, lines);
    }

    /* A flat picture stays flat whatever the path: no rounding drift in luma or chroma. */
    for (int field = 0; field < 2; field++) {
        memset(src, 0, sizeof src);
        for (unsigned y = 0; y < 288; y++) {
            memset(src + y * FEED_ROW, 77, FEED_W);
            memset(src + y * FEED_ROW + FEED_W, 201, FEED_W / 2);
            memset(src + y * FEED_ROW + FEED_W + FEED_W / 2, 33, FEED_W / 2);
        }
        const unsigned lines = feed_lines(288, field);
        feed_picture(src, 288, field, 1, to, STRIDE, lines);
        int flat = 1;
        for (unsigned y = 0; y < lines; y++)
            for (unsigned x = 0; x < FEED_W; x++)
                flat &= to[y * STRIDE + x] == 77;
        for (unsigned y = 0; y < lines / 2; y++)
            for (unsigned x = 0; x < FEED_W; x++)
                flat &= to[(lines + y) * STRIDE + x] == (x & 1 ? 33 : 201);
        CHECK(flat);
    }

    /* ARGB rows: BT.601 colours, and noise of another height takes the nearest rows. */
    static uint32_t argb[576 * FEED_W];
    static const uint32_t in[4] = {0xffffffffu, 0xff000000u, 0xffff0000u, 0xff0000ffu};
    static const uint8_t want[4][3] = {{235, 128, 128}, {16, 128, 128}, {82, 90, 240}, {41, 240, 110}};
    for (unsigned y = 0; y < 576; y++)
        for (unsigned x = 0; x < FEED_W; x++)
            argb[y * FEED_W + x] = in[y / 144];
    for (unsigned h = 480; h <= 576; h += 96) {
        memset(src, GUARD, sizeof src);
        feed_from_argb(argb, 576, src, h);
        int right = 1;
        for (unsigned y = 0; y < h; y++)
            for (unsigned p = 0; p < 3; p++) {
                const uint8_t *got = src + y * FEED_ROW + (p ? FEED_W + (p - 1) * FEED_W / 2 : 0);
                for (unsigned x = 0; x < (p ? FEED_W / 2 : FEED_W); x++)
                    right &= abs(got[x] - want[y * 4 / h][p]) <= 1;
            }
        CHECK(right);
        CHECK(h == 576 || src[h * FEED_ROW] == GUARD);
    }

    /* The test picture moves, and its bars are in the receiver's layout. */
    static uint8_t one[480 * FEED_ROW], two[480 * FEED_ROW];
    feed_bars(one, 480, 1);
    feed_bars(two, 480, 2);
    CHECK(memcmp(one, two, sizeof one) != 0);
    CHECK(one[0] != one[FEED_W / 2] && one[FEED_W + 60] != one[FEED_W + FEED_W / 2 + 60]);

    puts(fails ? "FAILED" : "ALL OK");
    return fails != 0;
}
