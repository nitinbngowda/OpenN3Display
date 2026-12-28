/* SPDX-License-Identifier: GPL-3.0-or-later */
/* cvbs_line.c - one line: despike, low-pass interpolate straight onto the 640-px output grid (line-locked: the
 * same offset from the H edge on every line), burst, adaptive comb, band-pass, demodulation by the carrier
 * table, chroma low-pass, ARGB.
 *
 * Pixels sit at the same place on all lines of a field, and NTSC lines differ by 180 deg of carrier (PAL: lines
 * two apart), so comb lines line up pixel for pixel. The carrier phase is the line's own (from the line count)
 * plus a per-pixel table; the line part is folded into the burst reference, so demodulation is one table
 * multiply per pixel. Loading and rendering touch only their line and per-slice scratch (parallel); the burst
 * PLL is sequential. */
#include "cvbs_int.h"
#include "cvbs_math.h"
#include "channel.h"
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#define FC_HZ 5.0e6                  /* input low-pass: video to 4.2 MHz, FM noise (rising with f) above */

static double sincd(double x)
{
    if (m_fabs(x) < 1e-9) return 1.0;
    double s, c;
    m_sincos(CVBS_PI * x, &s, &c);
    return s / (CVBS_PI * x);
}

void cvbs_line_init(cvbs_t *d)
{
    const cvbs_std_t *S = d->std;
    for (int i = 0; i < 256; ++i) {
        double sn, cs;
        m_sincos(i * (CVBS_2PI / 256), &sn, &cs);
        d->sine[i] = (int16_t)m_round(8192 * sn);
        if (i < 64) {
            d->sine_lo[i] = (uint8_t)d->sine[i];
            d->sine_hi[i] = (uint8_t)(d->sine[i] >> 8);
        }
    }
    const double fc2 = 2.0 * FC_HZ / (double)d->cfg.fs;
    for (int p = 0; p < SP; p++) {
        double f = (double)p / SP, sum = 0.0, w[ST];
        for (int j = 0; j < ST; j++) {                   /* windowed sinc (Lanczos-4): tap j at offset (j - 3) - f */
            double x = (double)(j - 3) - f;
            w[j] = m_fabs(x) < 4.0 ? sincd(fc2 * x) * sincd(x / 4.0) : 0.0;
            sum += w[j];
        }
        for (int j = 0; j < ST; j++) d->sinc[p][j] = (float)(w[j] / sum);
#if defined(__aarch64__)
        for (int j = 0; j < ST; j++) { union { __fp16 h; uint16_t u; } cv; cv.h = (__fp16)d->sinc[p][j]; d->sinch[p][j] = cv.u; }
#endif
    }
    /* chroma band-pass, 5 taps on the pixel grid: 0 at DC, 1 and flat at fsc */
    double wc = CVBS_2PI * S->fsc * S->act_us * 1e-6 / CVBS_W, s1, c1, s2, c2;
    m_sincos(wc, &s1, &c1);
    m_sincos(2.0 * wc, &s2, &c2);
    /* a0 + 2 a1 + 2 a2 = 0;  a0 + 2 a1 c1 + 2 a2 c2 = 1;  a1 s1 + 2 a2 s2 = 0 */
    double a2 = 1.0 / (2.0 * (c2 - 1.0) - 4.0 * (c1 - 1.0) * s2 / s1), a1 = -2.0 * a2 * s2 / s1;
    d->bp[0] = (float)(-2.0 * a1 - 2.0 * a2);
    d->bp[1] = (float)a1;
    d->bp[2] = (float)a2;
    const double nt[5] = { -a2, -a1, 1.0 - (-2.0 * a1 - 2.0 * a2), -a1, -a2 };   /* notch = 1 - band-pass */
    for (int i = 0; i < 4; i++) {                    /* (notch * [1 1 1] / 3), tap i from the centre */
        double t = 0.0;
        for (int k = -1; k <= 1; k++) { int j = i + k + 2; if (j >= 0 && j < 5) t += nt[j]; }
        d->mk[i] = (float)(t / 3.0);
    }
    d->pp = S->act_us * d->spu / CVBS_W;
    d->lo_gb = 0.0;
}

/* m_sincos of dth * (j - PXO) for the whole row, two angles per vector: the same operations in the same order, so the
 * same bits (test_carrier_row). 716 scalar calls per strip, on one thread, were 0.4 ms of every field. */
#define VN 4                                                /* independent vectors per pass (in-order core) */
void cvbs_carrier_row(double dth, float *c, float *s)
{
    typedef double  vd __attribute__((vector_size(16)));
    typedef int64_t vl __attribute__((vector_size(16)));
    typedef uint64_t vu __attribute__((vector_size(16)));
    _Static_assert(PX_N % 4 == 0, "whole passes, the last one half used");
    for (int j = 0; j < PX_N; j += 2 * VN) {
        vd x[VN], q[VN], r[VN], r2[VN], sn[VN], cs[VN];
        vl n[VN];
        float cv[2 * VN], sv[2 * VN];
        for (int k = 0; k < VN; k++) {
            const vd p = { (double)(j + 2 * k - PXO), (double)(j + 2 * k + 1 - PXO) };
            x[k] = dth * p;
        }
        for (int k = 0; k < VN; k++) {
            const vd y = x[k] * (2.0 / CVBS_PI) + 0.5;
            const vl i = __builtin_convertvector(y, vl);
            const vd f = __builtin_convertvector(i, vd);
            n[k] = i + (vl)(y < f);                         /* m_floor: a true compare is -1 */
            q[k] = __builtin_convertvector(n[k], vd);
        }
        for (int k = 0; k < VN; k++) {
            r[k] = x[k] - q[k] * (CVBS_PI / 2.0);
            r2[k] = r[k] * r[k];
            sn[k] = r[k] * (1.0 + r2[k] * (-1.0 / 6 + r2[k] * (1.0 / 120 + r2[k] * (-1.0 / 5040 + r2[k] * (1.0 / 362880)))));
            cs[k] = 1.0 + r2[k] * (-0.5 + r2[k] * (1.0 / 24 + r2[k] * (-1.0 / 720 + r2[k] * (1.0 / 40320))));
        }
        for (int k = 0; k < VN; k++) {
            /* quadrant: odd swaps sine and cosine; the signs flip in quadrants 2, 3 (sine) and 1, 2 (cosine) */
            const vu u = (vu)n[k], odd = -(u & 1), ns = (u & 2) << 62, nc = ((u + 1) & 2) << 62;
            const vd sq = (vd)((((vu)cs[k] & odd) | ((vu)sn[k] & ~odd)) ^ ns);
            const vd cq = (vd)((((vu)sn[k] & odd) | ((vu)cs[k] & ~odd)) ^ nc);
            sv[2 * k] = (float)sq[0]; sv[2 * k + 1] = (float)sq[1];
            cv[2 * k] = (float)cq[0]; cv[2 * k + 1] = (float)cq[1];
        }
        for (int k = 0; k < 2 * VN && j + k < PX_N; k++) { c[j + k] = cv[k]; s[j + k] = sv[k]; }
    }
}
#undef VN

#if defined(__aarch64__)
/* float -> half, n % 8 == 0 (FCVTN needs no FEAT_FP16) */
static void to_half(const float *x, uint16_t *h, int n)
{
    for (int i = 0; i < n; i += 8)
        vst1q_u16(h + i, vreinterpretq_u16_f16(vcombine_f16(vcvt_f16_f32(vld1q_f32(x + i)), vcvt_f16_f32(vld1q_f32(x + i + 4)))));
}
#endif

/* carrier tables for the current line length (sequential, before a strip's lines are loaded) */
void cvbs_line_grid(cvbs_t *d)
{
    if (d->lo_gb == d->gb) return;
    const cvbs_std_t *S = d->std;
    const double wsc = CVBS_2PI * (S->fsc / S->fh) / d->gb;       /* carrier, rad per input sample */
    d->dth = wsc * d->pp;
    d->th0 = wsc * (S->act_us0 * d->spu + 0.5 * d->pp);
    cvbs_carrier_row(d->dth, d->lo_c, d->lo_s);
#if defined(__aarch64__)
    to_half(d->lo_c, d->lo_ch, PX_N & ~7);                  /* the renderer stops short of the last 4 */
    to_half(d->lo_s, d->lo_sh, PX_N & ~7);
#endif
    d->lo_gb = d->gb;
}

/* carrier phase at the H edge of line lam, with fsc locked to fh (slow drift is tracked by the burst PLL) */
static double line_phase(const cvbs_std_t *S, int64_t lam)
{
    double ratio = S->fsc / S->fh, fr = ratio - m_floor(ratio);
    double x = (double)(lam % 1000000) * fr;
    return CVBS_2PI * (x - m_floor(x));
}

#if defined(__aarch64__)
/* Clamp and interpolate the repaired line in half precision. */
__attribute__((target("fullfp16")))
static void load_px_f16(const cvbs_t *d, int nin, float lo, float hi, float sg,
                        uint64_t P, uint64_t Q, cvbs_scr_t *sc, float *px)
{
    _Float16 *x = (_Float16 *)sc->hraw;
    const _Float16 hlo = (_Float16)lo, hhi = (_Float16)hi, hsg = (_Float16)sg;
    for (int i = 0; i < nin; i++) {
        _Float16 t = hsg * (_Float16)sc->fm[i];
        x[i] = t < hlo ? hlo : (t > hhi ? hhi : t);
    }
    const float16_t *tab = (const float16_t *)&d->sinch[0][0];
    const float16_t *xs = (const float16_t *)x;
    int j = 0;
    for (; j + 8 <= PX_N; j += 8) {
        float16x8_t t[8];
        for (int k = 0; k < 8; k++, P += Q)
            t[k] = vmulq_f16(vld1q_f16(tab + ((P >> 26) & (SP - 1)) * ST), vld1q_f16(xs + (P >> 32) - 3));
        float16x8_t r = vpaddq_f16(vpaddq_f16(vpaddq_f16(t[0], t[1]), vpaddq_f16(t[2], t[3])),
                                   vpaddq_f16(vpaddq_f16(t[4], t[5]), vpaddq_f16(t[6], t[7])));
        vst1q_f32(px + j, vcvt_f32_f16(vget_low_f16(r)));
        vst1q_f32(px + j + 4, vcvt_high_f32_f16(r));
    }
    for (; j < PX_N; j++, P += Q) {
        const float16_t *h = tab + ((P >> 26) & (SP - 1)) * ST, *xx = xs + (P >> 32) - 3;
        float acc = 0.0f;
        for (int k = 0; k < ST; k++) acc += (float)h[k] * (float)xx[k];
        px[j] = acc;
    }
}
#endif

#if defined(__aarch64__)
/* Mirror into the first quadrant. The quarter turn itself is outside
 * the two 64-byte tables and is exactly 8192. */
static inline void sine16(int16_t *dst, uint8x16_t phase, uint8x16x4_t lo, uint8x16x4_t hi)
{
    int8x16_t p = vreinterpretq_s8_u8(phase);
    uint8x16_t t = vreinterpretq_u8_s8(vabsq_s8(p));
    t = vminq_u8(t, vsubq_u8(vdupq_n_u8(128), t));
    uint8x16_t l = vqtbl4q_u8(lo, t);
    uint8x16_t h = vqtbx4q_u8(vdupq_n_u8(32), hi, t);
    uint8x16_t neg = vcltzq_s8(p);
    uint8x16_t sl = veorq_u8(l, neg), sh = veorq_u8(h, neg);
    int16x8_t a = vreinterpretq_s16_u8(vzip1q_u8(sl, sh));
    int16x8_t b = vreinterpretq_s16_u8(vzip2q_u8(sl, sh));
    vst1q_s16(dst, vsubw_s8(a, vget_low_s8(vreinterpretq_s8_u8(neg))));
    vst1q_s16(dst+8, vsubw_high_s8(b, vreinterpretq_s8_u8(neg)));
}

/* Unit phasors have amplitude 8192, so symmetric pairs fit in int16
 * and even the sum of absolute products fits in int32. */
static inline int16x8_t phasor_fir(const int16_t *x)
{
    int16x8_t mid = vld1q_s16(x);
    int32x4_t lo = vmull_n_s16(vget_low_s16(mid), channel_taps[0]);
    int32x4_t hi = vmull_high_n_s16(mid, channel_taps[0]);
#pragma clang loop unroll(full)
    for (int k = 1; k <= 8; ++k) {
        int16x8_t pair = vaddq_s16(vld1q_s16(x-k), vld1q_s16(x+k));
        lo = vmlal_n_s16(lo, vget_low_s16(pair), channel_taps[k]);
        hi = vmlal_high_n_s16(hi, pair, channel_taps[k]);
    }
    return vcombine_s16(vrshrn_n_s32(lo, 15), vrshrn_n_s32(hi, 15));
}

static inline float32x4_t phase_delta(int16x4_t a, int16x4_t b, int16x4_t x, int16x4_t y)
{
    float32x4_t cross = vcvtq_f32_s32(vmlsl_s16(vmull_s16(b, x), a, y));
    float32x4_t dot = vcvtq_f32_s32(vmlal_s16(vmull_s16(a, x), b, y));
    float32x4_t num = vmulq_f32(vmulq_n_f32(cross, (float)(256 / CVBS_2PI)), dot);
    float32x4_t den = vmlaq_f32(vmulq_f32(dot, dot), vmulq_n_f32(cross, 0.28f), cross);
    float32x4_t r = vrecpeq_f32(den);
    return vmulq_f32(num, vmulq_f32(r, vrecpsq_f32(den, r)));
}
#endif

/* The CP only exports signed phase increments. Integrate modulo one turn,
 * reconstruct unit phasors, filter both quadratures and differentiate
 * the corrected phase. Amplitude information is unavailable on this path.
 * The first and last eight samples are guards outside the visible picture. */
static void filter_phase(const cvbs_t *d, cvbs_scr_t *sc, int n)
{
    int16_t *re = sc->iq[0], *im = sc->iq[1];
    uint8_t phase = 0;
    int i = 0;
#if defined(__aarch64__)
    uint8x16x4_t lo = vld1q_u8_x4(d->sine_lo), hi = vld1q_u8_x4(d->sine_hi);
    uint8x16_t zero = vdupq_n_u8(0), carry = zero;
    for (; i + 16 <= n; i += 16) {
        uint8x16_t p = vreinterpretq_u8_s8(vld1q_s8(sc->fm+i));
        p = vaddq_u8(p, vextq_u8(zero, p, 15));
        p = vaddq_u8(p, vextq_u8(zero, p, 14));
        p = vaddq_u8(p, vextq_u8(zero, p, 12));
        p = vaddq_u8(p, vextq_u8(zero, p, 8));
        p = vaddq_u8(p, carry);
        carry = vdupq_laneq_u8(p, 15);
        sine16(re+i, vaddq_u8(p, vdupq_n_u8(64)), lo, hi);
        sine16(im+i, p, lo, hi);
    }
    phase = vgetq_lane_u8(carry, 0);
#endif
    for (; i < n; ++i) {
        phase += sc->fm[i];
        re[i] = d->sine[(phase + 64) & 255];
        im[i] = d->sine[phase];
    }
    /* Difference from the input phase via z_filtered * conj(z_input).
     * The centre tap dominates the sum of all other magnitudes so the
     * real part is positive. Approximate atan around zero. */
    float *correction = sc->raw;
    i = 8;
#if defined(__aarch64__)
    for (; i + 8 <= n - 8; i += 8) {
        int16x8_t a = phasor_fir(re+i), b = phasor_fir(im+i);
        int16x8_t x = vld1q_s16(re+i), y = vld1q_s16(im+i);
        vst1q_f32(correction+i, phase_delta(vget_low_s16(a), vget_low_s16(b), vget_low_s16(x), vget_low_s16(y)));
        vst1q_f32(correction+i+4, phase_delta(vget_high_s16(a), vget_high_s16(b), vget_high_s16(x), vget_high_s16(y)));
    }
#endif
    for (; i < n - 8; ++i) {
        int a = channel_fir(re + i, 1), b = channel_fir(im + i, 1);
        float cross = (float)(b * re[i] - a * im[i]);
        float dot = (float)(a * re[i] + b * im[i]);
        correction[i] = (float)(256 / CVBS_2PI) * cross * dot / (dot * dot + 0.28f * cross * cross);
    }
    i = 9;
#if defined(__aarch64__)
    for (; i + 8 <= n - 8; i += 8) {
        float32x4_t a = vsubq_f32(vld1q_f32(correction+i), vld1q_f32(correction+i-1));
        float32x4_t b = vsubq_f32(vld1q_f32(correction+i+4), vld1q_f32(correction+i+3));
        int16x8_t diff = vcombine_s16(vmovn_s32(vcvtaq_s32_f32(a)), vmovn_s32(vcvtaq_s32_f32(b)));
        /* Saturating narrow + add: a wrapped sample flips a near-white pixel to black
         * (and back) on strong signals (audit P0-12). Matches the scalar tail below. */
        vst1_s8(sc->fm+i, vqadd_s8(vld1_s8(sc->fm+i), vqmovn_s16(diff)));
    }
#endif
    for (; i < n - 8; ++i) {
        float delta = correction[i] - correction[i - 1];
        int d = (int)(delta + (delta < 0 ? -0.5f : 0.5f));
        if (d < -128) d = -128;
        if (d > 127) d = 127;
        int v = sc->fm[i] + d;
        sc->fm[i] = (int8_t)(v < -128 ? -128 : (v > 127 ? 127 : v));
    }
}

void cvbs_line_load(cvbs_t *d, const cvbs_view_t *v, int64_t lam, cvbs_scr_t *sc)
{
    cvbs_aline_t *a = &d->al[lam & (NAL - 1)];
    if (a->lam == lam) return;
    a->lam = lam;
    a->ok = a->dead = a->bbad = 0;
    const cvbs_std_t *S = d->std;
    const double pp = d->pp;
    const double pos0 = cvbs_gt(d, lam) + S->act_us0 * d->spu + (0.5 - PXO) * pp, pend = pos0 + (PX_N - 1) * pp;
    if (pos0 - 4.0 < (double)v->floor || pend + 8.0 > (double)v->wr) return;
    if (cvbs_in_hole(v, pos0 - 4.0, pend + 5.0)) return;

    /* Phase repair precedes range clipping so opposite excursions cancel. */
    const int64_t i0 = (int64_t)m_floor(pos0) - 3;
    int nin = (int)(pend - (double)i0) + 6;
    if (nin > LRAW) nin = LRAW;
    const float span = (float)S->span_ratio * d->sync_h;
    /* a damaged sync must not clip white */
    const float hd = d->depth_f > d->sync_h && !(d->cfg.old_way & CVBS_OLD_DEPTH) ? d->depth_f : d->sync_h;
    const float lo = d->tip - 0.6f * d->sync_h, hi = d->blank + 2.2f * ((float)S->span_ratio * hd);
    const float sg = d->cfg.invert ? -1.0f : 1.0f;
    const uint64_t mask = v->mask, rs = (uint64_t)i0 & mask;
    int n1 = (int)(mask + 1 - rs) < nin ? (int)(mask + 1 - rs) : nin;     /* split at the ring wrap */
    const int8_t *b1 = (const int8_t *)v->buf + rs, *b2 = (const int8_t *)v->buf;
    for (int i = 0; i < n1; ++i) sc->fm[i] = b1[i];
    for (int i = n1; i < nin; ++i) sc->fm[i] = b2[i - n1];
    int s0, s1;
    a->nclk = repair_phase_burst(sc->fm, nin, (int)span, &s0, &s1, &a->stray);
    a->beat0 = a->beat1 = 0;
    if (s1 - s0 > 0 && s1 - s0 <= BEAT_MAX) {
        const int j0 = (int)((s0 - 8 + (double)i0 - pos0) / pp), j1 = (int)((s1 + 8 + (double)i0 - pos0) / pp) + 1;
        a->beat0 = j0 < PXO ? PXO : j0;
        a->beat1 = j1 > PXO + CVBS_W ? PXO + CVBS_W : j1;
        if (a->beat1 < a->beat0) a->beat1 = a->beat0;
    }
    /* A missing sync alone never hides picture. Detect digital silence
     * or near-random full-scale noise across the entire active line. */
    if (d->lost[lam & (NAL - 1)]) {
        int flat = 0, wild = 0, count = 0;
        for (int i = nin / 8; i < nin; i += 7) {
            int diff = __builtin_abs(sc->fm[i] - sc->fm[i-1]);
            flat += diff == 0;
            wild += diff > 1.25f * span;
            count++;
        }
        if (flat == count || wild * 2 > count) { a->dead = 1; return; }
    }
    if (d->cfg.channel_filter && d->cfg.fs == 15360000u)
        filter_phase(d, sc, nin);
    uint64_t P = (uint64_t)((pos0 - (double)i0) * 4294967296.0), Q = (uint64_t)(pp * 4294967296.0);
    float *px = a->px;
    a->nin = nin;
#if defined(__aarch64__)
    if (d->cfg.fp16)
        load_px_f16(d, nin, lo, hi, sg, P, Q, sc, px);
    else
#endif
    {
        float *x2 = sc->raw;
        for (int i = 0; i < nin; i++) x2[i] = clampf(sg * (float)sc->fm[i], lo, hi);

        /* low-pass interpolation onto the pixel grid (32.32 fixed-point position) */
        int j = 0;
#if defined(__aarch64__)
        /* 4 outputs per pass: independent chains, one pairwise-add tree for all 4 sums (in-order A55) */
        for (; j + 4 <= PX_N; j += 4) {
            float32x4_t t[4];
            for (int i = 0; i < 4; i++, P += Q) {
                const float *h = d->sinc[(P >> 26) & (SP - 1)], *xx = x2 + (P >> 32) - 3;
                t[i] = vfmaq_f32(vmulq_f32(vld1q_f32(h), vld1q_f32(xx)), vld1q_f32(h + 4), vld1q_f32(xx + 4));
            }
            vst1q_f32(px + j, vpaddq_f32(vpaddq_f32(t[0], t[1]), vpaddq_f32(t[2], t[3])));
        }
#endif
        for (; j < PX_N; j++, P += Q) {
            const float *h = d->sinc[(P >> 26) & (SP - 1)], *xx = x2 + (P >> 32) - 3;
            px[j] = h[0] * xx[0] + h[1] * xx[1] + h[2] * xx[2] + h[3] * xx[3] + h[4] * xx[4] + h[5] * xx[5] + h[6] * xx[6] + h[7] * xx[7];
        }
    }

#if defined(__aarch64__)
    to_half(px, a->hx, PX_N + PX_PAD - 4);                  /* also without cfg.fp16: it can change between two strips */
#endif

    /* burst phasor, absolute carrier phase: sum y exp(-j (TH + dth x)), TH = the line's phase at pixel 0 */
    const int k0 = PXO + (int)((S->burst_us0 - S->act_us0) * d->spu / pp), k1 = PXO + (int)((S->burst_us1 - S->act_us0) * d->spu / pp);
    float mean = 0.0f, zr = 0.0f, zi = 0.0f;
    for (int k = k0; k < k1; k++) mean += px[k];
    mean /= (float)(k1 - k0);
    for (int k = k0; k < k1; k++) {
        float y = px[k] - mean;
        zr += y * d->lo_c[k];
        zi -= y * d->lo_s[k];
    }
    double sn, cs;
    m_sincos(line_phase(S, lam) + d->th0, &sn, &cs);
    a->cth = (float)cs;
    a->sth = (float)sn;
    a->bre = 2.0f * (zr * a->cth + zi * a->sth) / (float)(k1 - k0);
    a->bim = 2.0f * (zi * a->cth - zr * a->sth) / (float)(k1 - k0);
    const int p0 = PXO + (int)((8.1 - S->act_us0) * d->spu / pp);
    const int p1 = PXO + (int)((9.3 - S->act_us0) * d->spu / pp);
    float pedestal = 0.0f, nr = 0.0f, ni = 0.0f;
    for (int k = p0; k < p1; ++k) pedestal += px[k];
    pedestal /= (float)(p1 - p0);
    for (int k = p0; k < p1; ++k) {
        nr += (px[k] - pedestal) * d->lo_c[k];
        ni -= (px[k] - pedestal) * d->lo_s[k];
    }
    a->porch_amp = 2.0f * m_sqrtf(nr * nr + ni * ni) / (float)(p1 - p0);
    if (d->wa || d->cs) {           /* picture noise: no picture on the porch */
        float dev = 0.0f;
        for (int k = p0; k < p1; ++k) dev += m_fabsf(px[k] - pedestal);
        a->nzy = dev / (float)(p1 - p0);
    }
    a->nre = nr * a->cth + ni * a->sth;
    a->nim = ni * a->cth - nr * a->sth;
    a->ok = 1;
}

static const cvbs_aline_t *slot(const cvbs_t *d, int64_t lam)
{
    const cvbs_aline_t *a = &d->al[lam & (NAL - 1)];
    return (a->lam == lam && a->ok) ? a : 0;
}

/* Burst PLL (EMA over lines), ACC and colour killer for one row; sequential over the rows of a strip.
 * Demod: burst at +90 deg (-U axis): U = -Re(z conj r), V = -Im(z conj r); PAL V switch from the line's own
 * burst swing; ACC brings the burst to its standard amplitude (gain capped at 4). */
/* burst of line lam on the reference axis: PAL bursts swing +-45 deg about -U with the V switch, undone with the
 * learned switch polarity. 0 if the line has no burst. */
static int burst_axis(const cvbs_t *d, int64_t lam, float *re, float *im, float *sw)
{
    const cvbs_aline_t *a = slot(d, lam);
    if (!a) return 0;
    *re = a->bre; *im = a->bim; *sw = 1.0f;
    if (d->std->id == CVBS_PAL) {
        *sw = (d->pal_pol >= 0.0f ? 1.0f : -1.0f) * ((lam & 1) ? -1.0f : 1.0f);
        const float h = 0.70710678f, ci = *sw < 0.0f ? -h : h;        /* rotate by -+45 deg */
        float nr = a->bre * h - a->bim * ci, ni = a->bre * ci + a->bim * h;
        *re = nr; *im = ni;
    }
    return 1;
}

static inline float cosang(float ar, float ai, float br, float bi)
{
    return (ar * br + ai * bi) / (m_sqrtf((ar * ar + ai * ai) * (br * br + bi * bi)) + 1e-12f);
}

/* Colour killer. Noise and no colour look alike by size once the noise on the line is as large as the burst (about
 * 12 dB carrier to noise), but not by phase: the burst has the phase of the line comb_d before, noise has it within
 * 45 deg on one line in four. Share of such lines at 8 dB, over AGREE_LINES: burst 0.60 NTSC, 0.51 PAL; 0.25 without
 * colour, never above 0.35. An interferer is as steady as a burst, but also where no burst belongs, after it: the
 * share there has to be at chance, or at least far closer to it. */
#define AGREE_LINES  256
#define AGREE_COS    0.7071f
#define AGREE_CHANCE 0.25f
#define AGREE_ON     0.42f
#define AGREE_HOLD   0.34f
#define AGREE_STEP   0.80f        /* below it the bursts are too noisy to tell a step from chance */

/* Burst reference for one row; sequential over a strip, whose lines (and the comb lines after it) are loaded.
 * EMA over lines against burst noise, but the burst also steps (the camera's line timing jumps across a hole and
 * wanders, by up to ~1 sample = 84 deg NTSC): a burst > 30 deg off the reference whose next two lines agree with
 * it is a step, taken at once (an EMA would smear it into a fading hue streak); off alone, an outlier, skipped.
 * After 8 skipped in a row, plain EMA again, so a burst that turned to noise still reaches the colour killer.
 * A lone outlier (the line before was taken, the next one agrees with the reference) is a line whose timing was hit,
 * by the Sparrow2 RFIC DC update every 1.000 ms landing on its H sync and burst: its chroma is turned like its burst.
 * That line is drawn without colour and left out of its neighbours' comb (bbad), or it and both comb neighbours turn
 * into full-width green / magenta stripes. */
/* lone burst outlier at lam against the reference as it stands: off by > 30 deg, the line before and (if loaded)
 * the line after within 30 deg of it. Only while steps are told from chance (clear burst or AGREE_STEP), and only a
 * burst of its usual size: a line hit in timing keeps it, while a line without a burst or one in the noise does not. */
static int lone_outlier(const cvbs_t *d, int64_t lam, float br, float bi, int prev_ok)
{
    const cvbs_aline_t *a = slot(d, lam);
    float r, i, s;
    if (!a || !(d->ref_mag > 2.6f * d->porch_amp || d->agree > AGREE_STEP)) return 0;
    const float rm = m_sqrtf(d->ref_re * d->ref_re + d->ref_im * d->ref_im);
    const float bmag = m_sqrtf(a->bre * a->bre + a->bim * a->bim);
    if (bmag < 0.7f * d->ref_mag || bmag > 1.4f * d->ref_mag || rm <= 0.05f * bmag ||
        cosang(br, bi, d->ref_re, d->ref_im) >= 0.866f)
        return 0;
    if (prev_ok < 0) prev_ok = burst_axis(d, lam - 1, &r, &i, &s) && cosang(r, i, d->ref_re, d->ref_im) > 0.866f;
    if (!prev_ok) return 0;
    return !burst_axis(d, lam + 1, &r, &i, &s) || cosang(r, i, d->ref_re, d->ref_im) > 0.866f;
}

/* The comb look-ahead lines after a strip are rendered as neighbours before their own row's burst is taken (next
 * strip): flag them now against the reference at the strip's end. Their own row decides again (it may be a step). */
void cvbs_line_flag_ahead(cvbs_t *d, int64_t lam)
{
    float br, bi, sw;
    if (!burst_axis(d, lam, &br, &bi, &sw)) return;
    d->al[lam & (NAL - 1)].bbad = lone_outlier(d, lam, br, bi, -1);
}

void cvbs_line_chroma_ref(cvbs_t *d, int64_t lam, cvbs_rowc_t *rc)
{
    const cvbs_std_t *S = d->std;
    const cvbs_aline_t *a = slot(d, lam);
    const float span = (float)S->span_ratio * d->depth_f;
    float sw = 1.0f, br, bi;
    /* A received line without a sync edge, or with nothing but noise, is none with a burst: the line grid runs on for
     * 2000 lines after the transmitter has gone, and noise must not be drawn in colour that long. */
    const cvbs_aline_t *got = &d->al[lam & (NAL - 1)];
    const int dead = got->lam == lam && (got->dead || (got->ok && d->lost[lam & (NAL - 1)]));
    if (dead) d->agree -= d->agree * (1.0f / AGREE_LINES);
    if (a) {
        float bmag = m_sqrtf(a->bre * a->bre + a->bim * a->bim);
        float rm = m_sqrtf(d->ref_re * d->ref_re + d->ref_im * d->ref_im);
        if (S->id == CVBS_PAL && rm > 0.05f * bmag) {  /* learn the V-switch polarity against the line number */
            float side = a->bim * d->ref_re - a->bre * d->ref_im;   /* > 0: +45 side, switch -1 */
            float alt = (lam & 1) ? -1.0f : 1.0f;
            d->pal_pol = 0.9f * d->pal_pol + 0.1f * (side > 0.0f ? -alt : alt);
        }
        burst_axis(d, lam, &br, &bi, &sw);
        const cvbs_aline_t *p = slot(d, lam - S->comb_d);          /* same phase, in PAL also the same V switch */
        if (p && !dead) {
            const float b = cosang(a->bre, a->bim, p->bre, p->bim) > AGREE_COS ? 1.0f : 0.0f;
            const float n = cosang(a->nre, a->nim, p->nre, p->nim) > AGREE_COS ? 1.0f : 0.0f;
            d->agree += (b - d->agree) * (1.0f / AGREE_LINES);
            d->agree_n += (n - d->agree_n) * (1.0f / AGREE_LINES);
        }
        /* Noisy bursts: no steps, and an average over more lines, or the hue changes from line to line. */
        const int clear = d->ref_mag > 2.6f * d->porch_amp;
        const float k = clear ? 0.15f : clampf(0.03f + (d->agree - 0.6f) * (0.12f / 0.35f), 0.03f, 0.15f);
        int ema = 1, bbad = 0;
        if ((clear || d->agree > AGREE_STEP) && rm > 0.05f * bmag && cosang(br, bi, d->ref_re, d->ref_im) < 0.866f && d->burst_rej < 8) {
            float r1, i1, r2, i2, s1, s2;
            ema = 0;
            if (burst_axis(d, lam + 1, &r1, &i1, &s1) && burst_axis(d, lam + 2, &r2, &i2, &s2) &&
                cosang(br, bi, r1, i1) > 0.94f && cosang(br, bi, r2, i2) > 0.94f) {
                float sr = br + r1 + r2, si = bi + i1 + i2, m = rm / (m_sqrtf(sr * sr + si * si) + 1e-12f);
                d->ref_re = sr * m; d->ref_im = si * m;          /* step: new direction, same magnitude */
                d->burst_rej = 0;
            } else {
                bbad = lone_outlier(d, lam, br, bi, d->burst_rej == 0);   /* the line before taken, the next agrees */
                d->burst_rej++;
            }
        }
        if (ema) {
            d->ref_re += (br - d->ref_re) * k;
            d->ref_im += (bi - d->ref_im) * k;
            d->burst_rej = 0;
        }
        d->al[lam & (NAL - 1)].bbad = bbad;
        d->ref_mag = 0.85f * d->ref_mag + 0.15f * bmag;
        d->porch_amp = 0.85f * d->porch_amp + 0.15f * a->porch_amp;
    }
    float rmag = m_sqrtf(d->ref_re * d->ref_re + d->ref_im * d->ref_im);
    float norm = rmag / ((float)S->burst_amp * span), coh = d->ref_mag > 0.0f ? rmag / d->ref_mag : 0.0f;
    /* By size for a clear burst, by phase for one in the noise; either is enough. */
    const int steady = d->agree > (d->color_on ? AGREE_HOLD : AGREE_ON) &&
                       d->agree - AGREE_CHANCE > (d->color_on ? 2.0f : 3.0f) * (d->agree_n - AGREE_CHANCE);
    if (!d->color_on) {
        if (norm > 0.26f && (steady || (coh > 0.62f && d->ref_mag > 2.6f * d->porch_amp))) d->color_on = 1;
    } else if (norm < 0.08f || rmag < 1e-6f ||
               (!steady && (d->ref_mag < 1.7f * d->porch_amp || (coh < 0.22f && d->agree < 0.6f)))) {
        d->color_on = 0;
    }
    d->st.burst = norm;
    d->st.color = d->color_on;
    rc->color = a && d->cfg.mode == CVBS_MODE_COLOR && d->color_on && S->fsc + 0.6e6 < 0.5 * (double)d->cfg.fs;
    if (!rc->color) return;
    rc->rre = d->ref_re / rmag;
    rc->rim = d->ref_im / rmag;
    float g = (float)S->burst_amp * span / rmag;
    if (g > 4.0f) g = 4.0f;
    g *= (float)(d->cfg.sat_pct > 0 ? d->cfg.sat_pct : 100) * 0.01f;  /* 0 = the standard (burst-referenced) level */
    g /= cvbs_sbc_inv(&CVBS_SBC[S->id == CVBS_NTSC ? d->cfg.sideband : 0], d->blank);   /* the burst sits at blanking; the row renderer adds each pixel's own */
    if (S->id != CVBS_PAL && d->cfg.ntsc_vsign < 0) sw = -1.0f;
    rc->gu = a->bbad ? 0.0f : -2.0f * g / span;
    rc->gv = rc->gu * sw;
}

/* ---------------------------------------------------------------- streak despiker (cfg.despike)
 * FM clicks at a weak link leave one-line dashes, dark or light, that move from field to field. Composite domain,
 * before the comb, on the lines the comb loads anyway (no latency): per pixel the line differences to the comb
 * neighbours with the subcarrier notched out (N = 1 - the chroma band-pass, so chroma is no outlier), fu = N(s - u)
 * and fd = N(s - w). An outlier: both of one sign, both > DSP_MIN of the span, within DSP_AGREE of each other (the
 * lines above and below agree), over a run of >= DSP_RUN px. PAL (comb_d = 2) also needs the line to differ the same
 * way (sign, > DSP_MIN) from its immediate neighbours lam +- 1, so a moving 2- or 3-row bar is no streak; either
 * of them not loaded: nothing is flagged. Never touched (OSD protection):
 *  - pixels whose last same-parity field shows the same outlier there (+-2 px): OSD is static, FM dashes move;
 *  - bright stroke pixels (>= DSP_OSD_HI) with a dark outline (<= DSP_OSD_LO) above or below within +-3 px, +-2 px
 *    around them (the n3_scale_yuv.h stroke guard): a MAX7456 glyph's one-line bar on its first field.
 * Correction, on the kept runs widened by DSP_EXT px (the dash's soft ends after the interpolation filter): the line
 * as the comb models it from its neighbours, s' = (u + w) / 2 - bp(u + w), i.e. their luma and their chroma turned
 * over (chroma is in antiphase comb_d lines apart, the comb's own assumption). That is s - (fu + fd) / 2 plus the
 * dash's own chroma-band content: N = 1 - bp is a 5-tap smoother here ([.15 .17 .35 .17 .15]), so s - (fu + fd) / 2
 * alone leaves a third of the dash at each of its ends, and the chroma under a streak is as broken as its luma.
 * Colour off: s' = (u + w) / 2. Writes the line to out (PX_N floats) and returns 1 if any pixel changed, else 0 and
 * out is unused. No history: no despiking. */
static inline int prev_valid(const cvbs_t *d, const uint32_t *P, int row, int x)
{
    if (d->yuv) return ((const uint8_t *)P)[row * CVBS_YUV_ROW + x] != 0u;
    return (P[row * CVBS_W + x] >> 24) != 0u;
}
static inline float prev_luma(const cvbs_t *d, const uint32_t *P, int row, int x)   /* 0 black .. 1 white */
{
    if (d->yuv) return (((const uint8_t *)P)[row * CVBS_YUV_ROW + x] - 16) * (1.0f / 219.0f);
    const uint32_t p = P[row * CVBS_W + x];
    return (float)((((p >> 16) & 255) + 2 * ((p >> 8) & 255) + (p & 255)) >> 2) * (1.0f / 255.0f);
}

#define DSP_B 16                                            /* pixels per block, CVBS_W % DSP_B == 0 */
#if defined(__aarch64__)
/* Which blocks can hold an outlier at all, in half precision (8 pixels per vector, half the memory): the exact test runs
 * only there. The lines are half precision values to begin with (load_px_f16). Codes are within +-205 (int8 through the
 * interpolator, sum |taps| < 1.6), so rounding moves fu or fd by less than 1 code (difference 0.13, taps 0.25, sums
 * 0.6) and their difference by less than 2: with DSP_F16_ERR of slack no outlier is missed. hot: 0 = none in the block. */
#define DSP_F16_ERR 1.25f
__attribute__((target("fullfp16")))
static int despike_blocks_f16(const cvbs_t *d, const uint16_t *hs, const uint16_t *hu, const uint16_t *hw, float tmin,
                              float tag, uint64_t *hot)
{
    const float16_t *s = (const float16_t *)hs, *u = (const float16_t *)hu, *w = (const float16_t *)hw;
    const float16x8_t t = vdupq_n_f16((float16_t)(tmin > DSP_F16_ERR ? tmin - DSP_F16_ERR : 0.0f));   /* >= 0: all */
    const float16x8_t g = vdupq_n_f16((float16_t)(tag + 2.0f * DSP_F16_ERR));
    const float16_t b0 = (float16_t)d->bp[0], b1 = (float16_t)d->bp[1], b2 = (float16_t)d->bp[2];
#define DIFF(a, j) vsubq_f16(vld1q_f16(s + (j)), vld1q_f16(a + (j)))
#define NOTCH(p, c, n) vsubq_f16(c, vfmaq_n_f16(vfmaq_n_f16(vmulq_n_f16(c, b0), vaddq_f16(vextq_f16(p, c, 7), vextq_f16(c, n, 1)), b1), \
                                                vaddq_f16(vextq_f16(p, c, 6), vextq_f16(c, n, 2)), b2))
    float16x8_t p = DIFF(u, PXO - 8), c = DIFF(u, PXO);
    uint64_t any = 0;
    for (int j = PXO, b = 0; b < CVBS_W / DSP_B; b++, j += DSP_B) {
        const float16x8_t n = DIFF(u, j + 8), q = DIFF(u, j + 16);
        const float16x8_t f0 = NOTCH(p, c, n), f1 = NOTCH(c, n, q);
        uint16x8_t m0 = vcageq_f16(f0, t), m1 = vcageq_f16(f1, t);
        p = n;
        c = q;
        hot[b] = vget_lane_u64(vreinterpret_u64_u8(vmovn_u16(vorrq_u16(m0, m1))), 0);
        if (!hot[b]) continue;
        const float16x8_t wp = DIFF(w, j - 8), wc = DIFF(w, j), wn = DIFF(w, j + 8), wq = DIFF(w, j + 16);
        const float16x8_t e0 = NOTCH(wp, wc, wn), e1 = NOTCH(wc, wn, wq);
        m0 = vandq_u16(vandq_u16(m0, vcageq_f16(e0, t)), vcaltq_f16(vsubq_f16(f0, e0), g));
        m1 = vandq_u16(vandq_u16(m1, vcageq_f16(e1, t)), vcaltq_f16(vsubq_f16(f1, e1), g));
        hot[b] = vget_lane_u64(vreinterpret_u64_u8(vmovn_u16(vorrq_u16(m0, m1))), 0);
        any |= hot[b];
    }
#undef DIFF
#undef NOTCH
    return any != 0;
}
#endif

int cvbs_despike_line(const cvbs_t *d, int64_t lam, float blank, int color, const float *s, const float *u,
                      const float *w, cvbs_scr_t *sc, float *out)
{
    const cvbs_std_t *S = d->std;
    const uint32_t *P = d->spike_prev;
    const float span = (float)S->span_ratio * d->depth_f;
    const int cd = S->comb_d, r = (int)(lam - d->lam0 - S->first_active);
    if (!P || !(span > 0.0f) || r - cd < 0 || r + cd >= d->rows) return 0;
    const float b0 = d->bp[0], b1 = d->bp[1], b2 = d->bp[2];
    const float tmin = DSP_MIN * span, tag = DSP_AGREE * span;
    const int j0 = PXO, j1 = PXO + CVBS_W;                  /* the picture; the margins are never changed */
    int8_t *fl = sc->fm;                                    /* flag per px index: -1 dark, +1 light, 0 */
    int any = 0;
#if defined(__aarch64__)
    uint64_t hotb[CVBS_W / DSP_B];
    const int half = d->cfg.fp16;
    if (half && !despike_blocks_f16(d, d->al[lam & (NAL - 1)].hx, d->al[(lam - cd) & (NAL - 1)].hx,
                                    d->al[(lam + cd) & (NAL - 1)].hx, tmin, tag, hotb)) return 0;
#define DSP_COLD(j) (half && !hotb[((j) - j0) / DSP_B])
#else
#define DSP_COLD(j) 0
#endif
#define DSP_D(a, j) (s[j] - a[j])
#define DSP_N(a, j) (DSP_D(a, j) - (b0 * DSP_D(a, j) + b1 * (DSP_D(a, (j) - 1) + DSP_D(a, (j) + 1)) + \
                                    b2 * (DSP_D(a, (j) - 2) + DSP_D(a, (j) + 2))))
    /* fu for DSP_B pixels from j on, then the differences to w in du. No |fu| > tmin among them: no flag there, whatever
     * the other lines say, and the rest of the test is left out (most of a picture: the line above matches). */
#define DSP_NB(k) (du[k] - (b0 * du[k] + b1 * (du[(k) - 1] + du[(k) + 1]) + b2 * (du[(k) - 2] + du[(k) + 2])))
#define DSP_FU \
        float dub[DSP_B + 4], *du = dub + 2, fuv[DSP_B]; \
        int hot = 0; \
        if (DSP_COLD(j)) { \
            for (int k = 0; k < DSP_B; k++) fl[j + k] = 0; \
            continue; \
        } \
        for (int k = -2; k < DSP_B + 2; k++) du[k] = DSP_D(u, j + k); \
        for (int k = 0; k < DSP_B; k++) { \
            fuv[k] = DSP_NB(k); \
            hot |= m_fabsf(fuv[k]) > tmin; \
        } \
        if (!hot) { \
            for (int k = 0; k < DSP_B; k++) fl[j + k] = 0; \
            continue; \
        } \
        for (int k = -2; k < DSP_B + 2; k++) du[k] = DSP_D(w, j + k);
    if (cd == 1) {                                          /* NTSC: the comb neighbours are the immediate ones */
        for (int j = j0; j < j1; j += DSP_B) {
            DSP_FU
            for (int k = 0; k < DSP_B; k++) {
                const float fu = fuv[k], fd = DSP_NB(k);
                int8_t f = 0;
                if ((fu > 0.0f) == (fd > 0.0f) && m_fabsf(fu) > tmin && m_fabsf(fd) > tmin && m_fabsf(fu - fd) < tag)
                    f = fu > 0.0f ? 1 : -1;
                fl[j + k] = f;
                any |= f;
            }
        }
    } else {
        /* PAL (comb_d = 2): a 2- or 3-row bar also differs from lam +- 2. A one-line dash differs from lam +- 1 as
         * well, with the same sign; a bar matches one of them. Either immediate neighbour missing: no flags. */
        const cvbs_aline_t *pa = &d->al[(lam - 1) & (NAL - 1)], *na = &d->al[(lam + 1) & (NAL - 1)];
        if (!(pa->lam == lam - 1 && pa->ok && na->lam == lam + 1 && na->ok)) return 0;
        const float *p1 = pa->px, *n1 = na->px;
        for (int j = j0; j < j1; j += DSP_B) {
            DSP_FU
            for (int k = 0; k < DSP_B; k++) {
                const float fu = fuv[k], fd = DSP_NB(k);
                int8_t f = 0;
                if ((fu > 0.0f) == (fd > 0.0f) && m_fabsf(fu) > tmin && m_fabsf(fd) > tmin && m_fabsf(fu - fd) < tag) {
                    const float gu = DSP_N(p1, j + k), gd = DSP_N(n1, j + k);
                    if ((gu > 0.0f) == (fu > 0.0f) && (gd > 0.0f) == (fu > 0.0f) && m_fabsf(gu) > tmin && m_fabsf(gd) > tmin)
                        f = fu > 0.0f ? 1 : -1;
                }
                fl[j + k] = f;
                any |= f;
            }
        }
    }
#undef DSP_FU
#undef DSP_NB
#undef DSP_COLD
#undef DSP_N
#undef DSP_D
    if (!any) return 0;
    /* vetoes, per flagged pixel (few) */
    const float hiT = blank + (DSP_OSD_HI - 16) * (1.0f / 219.0f) * span, loT = blank + (DSP_OSD_LO - 16) * (1.0f / 219.0f) * span;
    for (int j = j0; j < j1; j++) {
        if (!fl[j]) continue;
        const int x = j - PXO;
        int veto = 0;
        for (int k = -2; k <= 2 && !veto; k++) {
            const int jj = j + k, xx = x + k;
            if (s[jj] >= hiT)                               /* OSD stroke guard */
                for (int q = -3; q <= 3 && !veto; q++) veto = u[jj + q] <= loT || w[jj + q] <= loT;
            if (veto || xx < 0 || xx >= CVBS_W) continue;
            for (int dr = -1; dr <= 1 && !veto; dr++) {      /* persistence gate (+-1 row absorbs V-sync lock-in jitter) */
                const int rr = r + dr;
                if (rr - cd < 0 || rr + cd >= d->rows) continue;
                if (!prev_valid(d, P, rr, xx) || !prev_valid(d, P, rr - cd, xx) || !prev_valid(d, P, rr + cd, xx)) {
                    veto = 1;                                /* partial/unrendered history row: never despike blind */
                    break;
                }
                const float pc = prev_luma(d, P, rr, xx);
                const float pu = pc - prev_luma(d, P, rr - cd, xx), pd = pc - prev_luma(d, P, rr + cd, xx);
                veto = fl[j] > 0 ? (pu > DSP_PREV && pd > DSP_PREV) : (pu < -DSP_PREV && pd < -DSP_PREV);
            }
        }
        if (veto) fl[j] = (int8_t)(2 * fl[j]);              /* +-2: vetoed, still splits runs below */
    }
    /* runs of one sign, unvetoed, >= DSP_RUN px -> 1; vetoed -> 4 (left alone, also by the widening); else 0 */
    int kept = 0;
    for (int j = j0; j < j1;) {
        const int8_t f = fl[j];
        int e = j + 1;
        while (e < j1 && fl[e] == f) e++;
        const int keep = (f == 1 || f == -1) && e - j >= DSP_RUN;
        for (int i = j; i < e; i++) fl[i] = (int8_t)(keep ? 1 : (f == 2 || f == -2) ? 4 : 0);
        kept |= keep;
        j = e;
    }
    if (!kept) return 0;
    for (int j = j0; j < j1; j++) {                         /* widen the kept runs into unflagged pixels -> 3 */
        if (fl[j] != 1) continue;
        for (int q = 1; q <= DSP_EXT; q++) {
            if (j - q >= j0 && !fl[j - q]) fl[j - q] = 3;
            if (j + q < j1 && !fl[j + q]) fl[j + q] = 3;
        }
    }
    for (int j = 0; j < PX_N; j++) {
        if (j < j0 || j >= j1 || (fl[j] != 1 && fl[j] != 3)) { out[j] = s[j]; continue; }
        const float m2 = u[j] + w[j];                       /* twice the neighbours' mean */
        out[j] = 0.5f * m2;
        if (color)
            out[j] -= b0 * m2 + b1 * (u[j - 1] + w[j - 1] + u[j + 1] + w[j + 1]) + b2 * (u[j - 2] + w[j - 2] + u[j + 2] + w[j + 2]);
    }
    return 1;
}

/* Draw the stretch of a line that a DC jump broke (beat0, beat1) as the comb models it from its neighbours, like the
 * despiker: their luma and, in colour, their chroma turned over. A neighbour that is missing or broken there too is
 * left out; with neither, the line stays. */
static int mend_beat(const cvbs_t *d, const cvbs_aline_t *a, const cvbs_aline_t *u, const cvbs_aline_t *w, int color, float *out)
{
    const int j0 = a->beat0, j1 = a->beat1;
    if (u && (u->bbad || (u->beat0 < j1 && u->beat1 > j0))) u = 0;
    if (w && (w->bbad || (w->beat0 < j1 && w->beat1 > j0))) w = 0;
    if (!u && !w) return 0;
    const float *p = u ? u->px : w->px, *q = w ? w->px : u->px;
    const float b0 = color ? d->bp[0] : 0.0f, b1 = color ? d->bp[1] : 0.0f, b2 = color ? d->bp[2] : 0.0f;
    for (int j = 0; j < PX_N; j++) out[j] = a->px[j];
    for (int j = j0; j < j1; j++)
        out[j] = (0.5f - b0) * (p[j] + q[j]) - b1 * (p[j - 1] + q[j - 1] + p[j + 1] + q[j + 1]) - b2 * (p[j - 2] + q[j - 2] + p[j + 2] + q[j + 2]);
    return 1;
}

/* One row, in chunks of CH pixels through every stage, so the intermediates stay in L1 (the A55's 32 KB L1 does
 * not hold whole-row arrays for all stages, and it has no L2 here: whole-row passes ran at a third of the speed). */
#define CH 64                                               /* CVBS_W % CH == 0 */
#ifndef LUMA_C
#define LUMA_C 4.0f                                         /* luma [1 C 1] / (C + 2) */
#endif
#ifndef LUMA_VK
#define LUMA_VK 0.8f                                        /* line average: detail above K x noise (codes) is kept */
#endif
#define CORE2 (0.03f * 0.03f)
/* two vectors per pass: one leaves the in-order core waiting for its own results a good part of the time */
#if defined(__clang__)
#define LOOP2 _Pragma("clang loop interleave_count(2)")
#else
#define LOOP2
#endif
/* HYBRID: decoded (y, u, v) -> BT.709 Y'CbCr, through R = y + 1.1403 v, G = y - 0.3947 u - 0.5806 v, B = y + 2.0325 u */
#define K709_YU (0.0722f * 2.0325f - 0.7152f * 0.3947f)
#define K709_YV (0.2126f * 1.1403f - 0.7152f * 0.5806f)
#define K709_BU ((2.0325f - K709_YU) / 1.8556f)
#define K709_BV (-K709_YV / 1.8556f)
#define K709_RU (-K709_YU / 1.5748f)
#define K709_RV ((1.1403f - K709_YV) / 1.5748f)

/* single precision: any CPU */
#if defined(__aarch64__)
/* cvbs_sbc_inv of 4 / 8 pixels, v in FM codes */
#define SBC32(v) ({ float32x4_t _x = vabsq_f32(v); vminq_f32(vmaxq_f32(vfmaq_n_f32(vdupq_n_f32(sbc->a), _x, sbc->b), vdupq_n_f32(sbc->lo)), vfmaq_n_f32(vdupq_n_f32(sbc->c), _x, sbc->d)); })
#define SBC16(v) ({ float16x8_t _x = vabsq_f16(v); vminq_f16(vmaxq_f16(vfmaq_n_f16(vdupq_n_f16(sbc->a), _x, (float16_t)sbc->b), vdupq_n_f16(sbc->lo)), vfmaq_n_f16(vdupq_n_f16(sbc->c), _x, (float16_t)sbc->d)); })
#define recip(v) ({ float32x4_t _v = (v), _r = vrecpeq_f32(_v); vmulq_f32(_r, vrecpsq_f32(_v, _r)); })   /* ~1e-5 rel. */
#define RENDER_YUV_NEON \
        {\
            const float32x4_t vbl = vdupq_n_f32(bl), vinv = vdupq_n_f32(inv), z = vdupq_n_f32(0.0f), one = vdupq_n_f32(1.0f);\
            const float32x4_t k255 = vdupq_n_f32(255.0f), half = vdupq_n_f32(0.5f);\
            for (; i + 4 <= CH; i += 4) {\
                float32x4_t y = vmulq_f32(vsubq_f32(vld1q_f32(Y + i), vbl), vinv);\
                float32x4_t sat = vmulq_f32(vminq_f32(vmaxq_f32(vmulq_n_f32(vsubq_f32(vdupq_n_f32(1.04f), y), 1.0f / 0.12f), z), one),\
                                            vminq_f32(vmaxq_f32(vmulq_n_f32(y, 1.0f / 0.05f), z), one));\
                sat = vmulq_f32(sat, SBC32(vld1q_f32(Y + i)));\
                float32x4_t r0 = vld1q_f32(U + i), i0 = vld1q_f32(V + i);\
                float32x4_t uu = vmulq_f32(vmulq_n_f32(sat, gu), vfmaq_n_f32(vmulq_n_f32(r0, rre), i0, rim));\
                float32x4_t vv = vmulq_f32(vmulq_n_f32(sat, gv), vfmsq_n_f32(vmulq_n_f32(i0, rre), r0, rim));\
                float32x4_t m2v = vfmaq_f32(vmulq_f32(uu, uu), vv, vv), cr = vmulq_f32(m2v, recip(vaddq_f32(m2v, vdupq_n_f32(CORE2))));\
                uu = vmulq_f32(uu, cr);\
                vv = vmulq_f32(vv, cr);\
                float32x4_t R = vfmaq_n_f32(y, vv, 1.1403f), B = vfmaq_n_f32(y, uu, 2.0325f);\
                float32x4_t G = vfmsq_n_f32(vfmsq_n_f32(y, uu, 0.3947f), vv, 0.5806f);\
                uint32x4_t ri = vcvtq_u32_f32(vfmaq_f32(half, vminq_f32(vmaxq_f32(R, z), one), k255));\
                uint32x4_t gi = vcvtq_u32_f32(vfmaq_f32(half, vminq_f32(vmaxq_f32(G, z), one), k255));\
                uint32x4_t bi = vcvtq_u32_f32(vfmaq_f32(half, vminq_f32(vmaxq_f32(B, z), one), k255));\
                uint32x4_t px = vorrq_u32(vorrq_u32(vshlq_n_u32(ri, 16), vshlq_n_u32(gi, 8)), vorrq_u32(bi, vdupq_n_u32(0xff000000u)));\
                vst1q_u32(o + i, px);\
            }\
        }
#else
#define RENDER_YUV_NEON
#endif
/* the lines and the carrier tables in the renderer's own type (cvbs_render.inc) */
#define RPX(a)  ((a)->px)
#define RLO_C   (d->lo_c)
#define RLO_S   (d->lo_s)
#define RLINE(x) (x)
#define CF float
#define RNAME render_f32
#define RSUF _f32
#define RATTR
#include "cvbs_render.inc"
#undef CF
#undef RNAME
#undef RSUF
#undef RATTR
#undef RENDER_YUV_NEON

/* the f32 renderer's luma peaking on one chunk (y[-3 .. CH+2] -> Y[-2 .. CH+1]), for the host tests */
void cvbs_sharpen_chunk_f32(const float *y, float *Y, float thr, float k, float pmax) { sharpen_f32(y, Y, thr, k, pmax); }

/* HYBRID: the same renderer writing YUV rows, 8 pixels per pass */
#if defined(__aarch64__)
#define RENDER_OUT_YUV_NEON \
        {\
            const float32x4_t vbl = vdupq_n_f32(bl), vinv = vdupq_n_f32(inv), z = vdupq_n_f32(0.0f), one = vdupq_n_f32(1.0f);\
            const float32x4_t c255 = vdupq_n_f32(255.0f), cy0 = vdupq_n_f32(16.5f), cc0 = vdupq_n_f32(128.5f);\
            for (; i + 8 <= CH; i += 8) {\
                float32x4_t yo[2], cb[2], cr[2];\
                for (int h = 0; h < 2; h++) {\
                    float32x4_t y = vmulq_f32(vsubq_f32(vld1q_f32(Y + i + 4 * h), vbl), vinv);\
                    float32x4_t sat = vmulq_f32(vminq_f32(vmaxq_f32(vmulq_n_f32(vsubq_f32(vdupq_n_f32(1.04f), y), 1.0f / 0.12f), z), one),\
                                                vminq_f32(vmaxq_f32(vmulq_n_f32(y, 1.0f / 0.05f), z), one));\
                    sat = vmulq_f32(sat, SBC32(vld1q_f32(Y + i + 4 * h)));\
                    float32x4_t r0 = vld1q_f32(U + i + 4 * h), i0 = vld1q_f32(V + i + 4 * h);\
                    float32x4_t uu = vmulq_f32(vmulq_n_f32(sat, gu), vfmaq_n_f32(vmulq_n_f32(r0, rre), i0, rim));\
                    float32x4_t vv = vmulq_f32(vmulq_n_f32(sat, gv), vfmsq_n_f32(vmulq_n_f32(i0, rre), r0, rim));\
                    float32x4_t m2v = vfmaq_f32(vmulq_f32(uu, uu), vv, vv), cr2 = vmulq_f32(m2v, recip(vaddq_f32(m2v, vdupq_n_f32(CORE2))));\
                    uu = vmulq_f32(uu, cr2);\
                    vv = vmulq_f32(vv, cr2);\
                    yo[h] = vfmaq_n_f32(vfmaq_n_f32(y, uu, K709_YU), vv, K709_YV);\
                    cb[h] = vfmaq_n_f32(vmulq_n_f32(uu, K709_BU), vv, K709_BV);\
                    cr[h] = vfmaq_n_f32(vmulq_n_f32(uu, K709_RU), vv, K709_RV);\
                }\
                uint32x4_t y0 = vcvtq_u32_f32(vminq_f32(vmaxq_f32(vfmaq_n_f32(cy0, yo[0], 219.0f), z), c255));\
                uint32x4_t y1 = vcvtq_u32_f32(vminq_f32(vmaxq_f32(vfmaq_n_f32(cy0, yo[1], 219.0f), z), c255));\
                vst1_u8(oy + i, vmovn_u16(vcombine_u16(vmovn_u32(y0), vmovn_u32(y1))));\
                uint32x4_t b4 = vcvtq_u32_f32(vminq_f32(vmaxq_f32(vfmaq_n_f32(cc0, vpaddq_f32(cb[0], cb[1]), 112.0f), z), c255));\
                uint32x4_t r4 = vcvtq_u32_f32(vminq_f32(vmaxq_f32(vfmaq_n_f32(cc0, vpaddq_f32(cr[0], cr[1]), 112.0f), z), c255));\
                uint32x2_t br = vreinterpret_u32_u8(vmovn_u16(vcombine_u16(vmovn_u32(b4), vmovn_u32(r4))));\
                vst1_lane_u32((uint32_t *)(ocb + i / 2), br, 0);\
                vst1_lane_u32((uint32_t *)(ocr + i / 2), br, 1);\
            }\
        }
#else
#define RENDER_OUT_YUV_NEON
#endif
#define RYUV
#define CF float
#define RNAME render_yuv_f32
#define RSUF _yf32
#define RATTR
#include "cvbs_render.inc"
#undef CF
#undef RNAME
#undef RSUF
#undef RATTR
#undef RENDER_OUT_YUV_NEON
#undef RYUV
#undef RPX
#undef RLO_C
#undef RLO_S
#undef RLINE

/* half precision: AArch64 with FEAT_FP16 (cfg.fp16, set by the caller from HWCAP_ASIMDHP) */
#if defined(__aarch64__)
#define RPX(a)  ((const _Float16 *)(a)->hx)
#define RLO_C   ((const _Float16 *)d->lo_ch)
#define RLO_S   ((const _Float16 *)d->lo_sh)
#define RLINE(x) (to_half((x), sc->hln, PX_N + PX_PAD - 4), (const _Float16 *)sc->hln)
#define recip16(v) ({ float16x8_t _v = (v), _r = vrecpeq_f16(_v); vmulq_f16(_r, vrecpsq_f16(_v, _r)); })
#define RENDER_YUV_NEON \
        { \
            const float16x8_t vbl = vdupq_n_f16(bl), vinv = vdupq_n_f16(inv), z = vdupq_n_f16(0), one = vdupq_n_f16(1); \
            const float16x8_t k255 = vdupq_n_f16(255), half = vdupq_n_f16(0.5f), core = vdupq_n_f16(CORE2); \
            const float16_t hgu = (float16_t)gu, hgv = (float16_t)gv, hre = (float16_t)rre, him = (float16_t)rim; \
            for (; i + 8 <= CH; i += 8) { \
                float16x8_t y = vmulq_f16(vsubq_f16(vld1q_f16((const float16_t *)(Y + i)), vbl), vinv); \
                float16x8_t sat = vmulq_f16(vminq_f16(vmaxq_f16(vmulq_n_f16(vsubq_f16(vdupq_n_f16(1.04f), y), (float16_t)(1.0f / 0.12f)), z), one), \
                                            vminq_f16(vmaxq_f16(vmulq_n_f16(y, (float16_t)(1.0f / 0.05f)), z), one)); \
                sat = vmulq_f16(sat, SBC16(vld1q_f16((const float16_t *)(Y + i)))); \
                float16x8_t r0 = vld1q_f16((const float16_t *)(U + i)), i0 = vld1q_f16((const float16_t *)(V + i)); \
                float16x8_t uu = vmulq_f16(vmulq_n_f16(sat, hgu), vfmaq_n_f16(vmulq_n_f16(r0, hre), i0, him)); \
                float16x8_t vv = vmulq_f16(vmulq_n_f16(sat, hgv), vfmsq_n_f16(vmulq_n_f16(i0, hre), r0, him)); \
                float16x8_t m2v = vfmaq_f16(vmulq_f16(uu, uu), vv, vv), cr = vmulq_f16(m2v, recip16(vaddq_f16(m2v, core))); \
                uu = vmulq_f16(uu, cr); \
                vv = vmulq_f16(vv, cr); \
                float16x8_t R = vfmaq_n_f16(y, vv, (float16_t)1.1403f), B = vfmaq_n_f16(y, uu, (float16_t)2.0325f); \
                float16x8_t G = vfmsq_n_f16(vfmsq_n_f16(y, uu, (float16_t)0.3947f), vv, (float16_t)0.5806f); \
                uint16x8_t ri = vcvtq_u16_f16(vfmaq_f16(half, vminq_f16(vmaxq_f16(R, z), one), k255)); \
                uint16x8_t gi = vcvtq_u16_f16(vfmaq_f16(half, vminq_f16(vmaxq_f16(G, z), one), k255)); \
                uint16x8_t bi = vcvtq_u16_f16(vfmaq_f16(half, vminq_f16(vmaxq_f16(B, z), one), k255)); \
                const uint32x4_t aa = vdupq_n_u32(0xff000000u); \
                vst1q_u32(o + i, vorrq_u32(vorrq_u32(vshlq_n_u32(vmovl_u16(vget_low_u16(ri)), 16), vshlq_n_u32(vmovl_u16(vget_low_u16(gi)), 8)), \
                                           vorrq_u32(vmovl_u16(vget_low_u16(bi)), aa))); \
                vst1q_u32(o + i + 4, vorrq_u32(vorrq_u32(vshlq_n_u32(vmovl_u16(vget_high_u16(ri)), 16), vshlq_n_u32(vmovl_u16(vget_high_u16(gi)), 8)), \
                                               vorrq_u32(vmovl_u16(vget_high_u16(bi)), aa))); \
            } \
        }
#define CF _Float16
#define RNAME render_f16
#define RSUF _f16
#define RATTR __attribute__((target("fullfp16")))
#include "cvbs_render.inc"
#undef CF
#undef RNAME
#undef RSUF
#undef RATTR
#undef RENDER_YUV_NEON

#define RENDER_OUT_YUV_NEON \
        { \
            const float16x8_t vbl = vdupq_n_f16(bl), vinv = vdupq_n_f16(inv), z = vdupq_n_f16(0), one = vdupq_n_f16(1); \
            const float16x8_t core = vdupq_n_f16(CORE2), cy0 = vdupq_n_f16(16.5f), cc0 = vdupq_n_f16(128.5f); \
            const float16_t hgu = (float16_t)gu, hgv = (float16_t)gv, hre = (float16_t)rre, him = (float16_t)rim; \
            _Pragma("clang loop unroll_count(2)")   /* as LOOP2 */ \
            for (; i + 8 <= CH; i += 8) { \
                float16x8_t y = vmulq_f16(vsubq_f16(vld1q_f16((const float16_t *)(Y + i)), vbl), vinv); \
                float16x8_t sat = vmulq_f16(vminq_f16(vmaxq_f16(vmulq_n_f16(vsubq_f16(vdupq_n_f16(1.04f), y), (float16_t)(1.0f / 0.12f)), z), one), \
                                            vminq_f16(vmaxq_f16(vmulq_n_f16(y, (float16_t)(1.0f / 0.05f)), z), one)); \
                sat = vmulq_f16(sat, SBC16(vld1q_f16((const float16_t *)(Y + i)))); \
                float16x8_t r0 = vld1q_f16((const float16_t *)(U + i)), i0 = vld1q_f16((const float16_t *)(V + i)); \
                float16x8_t uu = vmulq_f16(vmulq_n_f16(sat, hgu), vfmaq_n_f16(vmulq_n_f16(r0, hre), i0, him)); \
                float16x8_t vv = vmulq_f16(vmulq_n_f16(sat, hgv), vfmsq_n_f16(vmulq_n_f16(i0, hre), r0, him)); \
                float16x8_t m2v = vfmaq_f16(vmulq_f16(uu, uu), vv, vv), cr2 = vmulq_f16(m2v, recip16(vaddq_f16(m2v, core))); \
                uu = vmulq_f16(uu, cr2); \
                vv = vmulq_f16(vv, cr2); \
                float16x8_t yo = vfmaq_n_f16(vfmaq_n_f16(y, uu, (float16_t)K709_YU), vv, (float16_t)K709_YV); \
                float16x8_t cb = vfmaq_n_f16(vmulq_n_f16(uu, (float16_t)K709_BU), vv, (float16_t)K709_BV); \
                float16x8_t cr = vfmaq_n_f16(vmulq_n_f16(uu, (float16_t)K709_RU), vv, (float16_t)K709_RV); \
                uint16x8_t y8 = vcvtq_u16_f16(vfmaq_n_f16(cy0, yo, (float16_t)219));   /* below 0 -> 0, narrowed to 255 */ \
                vst1_u8(oy + i, vqmovn_u16(y8)); \
                uint16x8_t c8 = vcvtq_u16_f16(vfmaq_n_f16(cc0, vpaddq_f16(cb, cr), (float16_t)112)); \
                uint32x2_t br = vreinterpret_u32_u8(vqmovn_u16(c8)); \
                vst1_lane_u32((uint32_t *)(ocb + i / 2), br, 0); \
                vst1_lane_u32((uint32_t *)(ocr + i / 2), br, 1); \
            } \
        }
#define RYUV
#define CF _Float16
#define RNAME render_yuv_f16
#define RSUF _yf16
#define RATTR __attribute__((target("fullfp16")))
#include "cvbs_render.inc"
#undef CF
#undef RNAME
#undef RSUF
#undef RATTR
#undef RENDER_OUT_YUV_NEON
#undef RYUV
#endif

void cvbs_line_render(const cvbs_t *d, int64_t lam, const cvbs_rowc_t *rc, cvbs_scr_t *sc, uint32_t *dst,
                      uint8_t *yh, int tnr)
{
#if defined(__aarch64__)
    if (d->cfg.fp16) { render_f16(d, lam, rc, sc, dst, yh, tnr); return; }
#endif
    render_f32(d, lam, rc, sc, dst, yh, tnr);
}

void cvbs_line_render_yuv(const cvbs_t *d, int64_t lam, const cvbs_rowc_t *rc, cvbs_scr_t *sc, uint8_t *dst)
{
#if defined(__aarch64__)
    if (d->cfg.fp16) { render_yuv_f16(d, lam, rc, sc, dst); return; }
#endif
    render_yuv_f32(d, lam, rc, sc, dst);
}
