/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef N3_CHANNEL_H
#define N3_CHANNEL_H
#include <stdint.h>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

/* 15.36 MS/s, symmetric Hamming-windowed sinc at 6.36 MHz, Q15.
 * DC gain 1, -3.17 dB at 6 MHz. The caller supplies eight samples
 * either side of the centre. Use identical real taps on I and Q. */
static const int16_t channel_taps[] = {27054,5159,-3968,2479,-1167,324,36,-102,96};

static inline int channel_fir(const int16_t *x, int stride)
{
    int64_t v = (int64_t)x[0] * channel_taps[0];
    for (int k = 1; k <= 8; ++k)
        v += (x[-k * stride] + x[k * stride]) * channel_taps[k];
    return (int)((v + 16384) >> 15);
}

#define BEAT_GAP  24                 /* samples: jumps closer than this belong to one stretch */
#define BEAT_HITS 4                  /* jumps (two per spike) that make a stretch */

/* One bad phase sample changes the two neighbouring increments in
 * opposite directions. Preserve their sum by splitting it equally.
 * Require quiet flanks and consistent net phase to protect real edges. */
static inline int repair_phase_burst(int8_t *x, int n, int span, int *b0, int *b1, int *stray)
{
    int repaired = 0, run0 = 0, last = -BEAT_GAP, hits = 0, all = 0, in = 0;
    *b0 = *b1 = 0;
    for (int i = 1; i + 2 < n; ++i) {
#if defined(__aarch64__)
        if (i + 17 < n && vmaxvq_u8(vreinterpretq_u8_s8(vabdq_s8(vld1q_s8(x+i), vld1q_s8(x+i+1)))) <= span) {
            i += 15;
            continue;
        }
#endif
        int a = x[i], b = x[i+1];
        if (__builtin_abs(a-b) <= span) continue;
        int left = x[i-1], right = x[i+2], sum = a+b;
        if (__builtin_abs(left-right) > span/4 || __builtin_abs(sum-left-right) > span/3) {
            /* Not one bad sample. Several such jumps close together are a carrier beating against the receiver's DC
             * offset, which jumps twice per millisecond: a spike every 256 / level samples, ~3 us long. A spike past
             * +-127 comes out with the other sign, so the mean is lost too: the longest such stretch is reported. */
            if (i - last >= BEAT_GAP) { run0 = i; hits = 0; }
            last = i;
            ++all;
            if (++hits >= BEAT_HITS && i - run0 >= *b1 - *b0) { *b0 = run0; *b1 = i + 1; in = hits; }
            continue;
        }
        x[i] = (int8_t)(sum / 2);
        x[i+1] = (int8_t)(sum - x[i]);
        ++repaired;
        ++i;
    }
    *stray = repaired + all - in;   /* jumps outside the stretch: noise has them all over the line */
    return repaired;
}
static inline int repair_phase(int8_t *x, int n, int span)
{
    int s, e, r;
    return repair_phase_burst(x, n, span, &s, &e, &r);
}
#endif
