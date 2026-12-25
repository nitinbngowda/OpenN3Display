/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The live feed's picture: the receiver's own 640 columns, as NV12 for the encoder.
 *
 * The MP4 recorder scales every picture to 1920x1080 first, which is most of its work. Next to a
 * running session that left the feed 24 of 60 pictures a second (N3, 2026-12-22). A PC scales better
 * and for free, so the feed sends the picture as it was received: 640x480 (NTSC) or 640x576 (PAL),
 * 4:3 or anamorphic 16:9 as the camera sends it.
 *
 * A receiver row is 640 Y, 320 Cb, 320 Cr (4:2:2); feed_from_argb makes one of an ARGB row. With
 * SHM3_FMT_FIELD the picture is one field and each of its rows becomes two, the same way the screen
 * shows it (n3_scale_yuv.h, cubic_setup):
 * the top field's rows stay on the even lines, the bottom field's on the odd ones, and the lines in
 * between are the mean of their neighbours. */
#ifndef N3_FEED_H
#define N3_FEED_H

#include <stdint.h>
#include <string.h>

#define FEED_W 640u
#define FEED_ROW (2u * FEED_W) /* bytes of one receiver row */

/* Lines the feed sends for a receiver picture of h rows. */
static unsigned feed_lines(unsigned h, int field) {
    return field ? 2u * h : h;
}
static void feed_mean(uint8_t *to, const uint8_t *a, const uint8_t *b, unsigned n) {
    for (unsigned i = 0; i < n; i++)
        to[i] = (uint8_t)((a[i] + b[i] + 1u) >> 1);
}
/* Receiver row that line y shows, and the second one to average with it (the same row when there is
 * none to average). */
static void feed_source(unsigned y, unsigned h, int field, int parity, unsigned *a, unsigned *b) {
    if (!field) {
        *a = *b = y;
        return;
    }
    /* position in the field: y/2 for the top field, y/2 - 1/2 for the bottom one */
    const int twice = (int)y - (parity ? 1 : 0);
    int lo = twice >> 1, hi = lo + (twice & 1);
    if (twice < 0)
        lo = hi = 0;
    if (hi > (int)h - 1)
        hi = (int)h - 1;
    *a = (unsigned)lo;
    *b = (unsigned)hi;
}
/* src: h receiver rows. to: NV12, feed_lines() lines of FEED_W, luma rows stride apart, the CbCr
 * plane slice lines below the first luma row. */
static void feed_picture(const uint8_t *src, unsigned h, int field, int parity, uint8_t *to, unsigned stride,
                         unsigned slice) {
    const unsigned lines = feed_lines(h, field);
    uint8_t cb[FEED_W / 2], cr[FEED_W / 2];
    for (unsigned y = 0; y < lines; y++) {
        unsigned a, b;
        feed_source(y, h, field, parity, &a, &b);
        const uint8_t *ra = src + (size_t)a * FEED_ROW, *rb = src + (size_t)b * FEED_ROW;
        uint8_t *luma = to + (size_t)y * stride;
        if (a == b)
            memcpy(luma, ra, FEED_W);
        else
            feed_mean(luma, ra, rb, FEED_W);
        if (y & 1u)
            continue;
        /* 4:2:0 from 4:2:2: one chroma row for this line and the next */
        unsigned next[2];
        feed_source(y + 1u < lines ? y + 1u : y, h, field, parity, &next[0], &next[1]);
        const unsigned d = next[1];
        feed_mean(cb, ra + FEED_W, src + (size_t)d * FEED_ROW + FEED_W, FEED_W / 2);
        feed_mean(cr, ra + FEED_W + FEED_W / 2, src + (size_t)d * FEED_ROW + FEED_W + FEED_W / 2, FEED_W / 2);
        uint8_t *chroma = to + (size_t)slice * stride + (size_t)(y / 2u) * stride;
        for (unsigned x = 0; x < FEED_W / 2; x++) {
            chroma[2u * x] = cb[x];
            chroma[2u * x + 1u] = cr[x];
        }
    }
}
/* The receiver's ARGB pictures (the Quality preset, and the noise it shows without a camera) as rows of its YUV
 * layout. rows other than h: the nearest ones, for noise that is not as high as the camera's picture. */
static void feed_from_argb(const uint32_t *src, unsigned h, uint8_t *to, unsigned rows) {
    for (unsigned y = 0; y < rows; y++, to += FEED_ROW) {
        const uint32_t *p = src + (size_t)(y * h / rows) * FEED_W;
        for (unsigned x = 0; x < FEED_W; x++) {
            const int r = p[x] >> 16 & 255u, g = p[x] >> 8 & 255u, b = p[x] & 255u;
            to[x] = (uint8_t)((66 * r + 129 * g + 25 * b + 4224) >> 8); /* BT.601, 16 to 235 */
        }
        for (unsigned x = 0; x < FEED_W / 2; x++) {
            const uint32_t m = p[2u * x], n = p[2u * x + 1u];
            const int r = (int)((m >> 16 & 255u) + (n >> 16 & 255u)), g = (int)((m >> 8 & 255u) + (n >> 8 & 255u)),
                      b = (int)((m & 255u) + (n & 255u));
            to[FEED_W + x] = (uint8_t)((112 * b - 38 * r - 74 * g + 65792) >> 9);
            to[FEED_W + FEED_W / 2 + x] = (uint8_t)((112 * r - 94 * g - 18 * b + 65792) >> 9);
        }
    }
}
/* Moving colour bars in the receiver's layout, for a test without a receiver. */
static void feed_bars(uint8_t *src, unsigned h, unsigned frame) {
    static const uint8_t bars[8][3] = {{235, 128, 128}, {210, 16, 146}, {170, 166, 16}, {145, 54, 34},
                                       {106, 202, 222}, {81, 90, 240}, {41, 240, 110}, {16, 128, 128}};
    for (unsigned y = 0; y < h; y++) {
        uint8_t *row = src + (size_t)y * FEED_ROW;
        for (unsigned x = 0; x < FEED_W; x++) {
            const uint8_t *c = bars[((x + 4u * frame) % FEED_W) / (FEED_W / 8u)];
            row[x] = y >= h - h / 8u && (x / 8u + frame) % 2u ? 16 : c[0];
            if (!(x & 1u)) {
                row[FEED_W + x / 2u] = c[1];
                row[FEED_W + FEED_W / 2u + x / 2u] = c[2];
            }
        }
    }
}
#endif
