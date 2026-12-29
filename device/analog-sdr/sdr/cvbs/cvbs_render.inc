/* SPDX-License-Identifier: GPL-3.0-or-later */
/* cvbs_render.inc - the row renderer, written once over the compute type CF and included twice by cvbs_line.c:
 * CF = float (any CPU), and CF = _Float16 on AArch64 CPUs with half-precision arithmetic (the G3's Cortex-A55),
 * where every vector op does 8 pixels instead of 4 (the renderer is compute-bound there). Lines and carrier tables
 * are read in that type (cvbs_aline_t.hx, lo_ch / lo_sh): each line is needed on three rows and is converted once.
 * Half precision is plenty for 8-bit video: inputs are int8 codes, the largest intermediate is ~4x that, and the
 * rounding error stays below 0.1 code (~0.3 output levels).
 *
 * Needs: CF, RNAME (function name), RATTR (function attributes), RSUF (suffix for the helpers); RPX(line), RLO_C,
 * RLO_S: the pixels of a line and the carrier tables as CF; RLINE(x): a float line in the slice scratch as CF.
 * Loop ends: the trip counts of the pre-filter loops are whole vectors of 8. The last few results of each lie past
 * what the next stage uses; they are not in the picture, but as single pixels they cost more than a vector.
 * RYUV defined: HYBRID output, one YUV row (cvbs.h) at dst, no luma TNR (the grain filter runs on the bytes after). */
#define RCAT2(a, b) a##b
#define RCAT(a, b) RCAT2(a, b)
#define soften_ RCAT(soften, RSUF)
#define sharpen_ RCAT(sharpen, RSUF)
#define comb_ RCAT(comb, RSUF)
#define comb_y_ RCAT(comb_y, RSUF)
#define demod_ RCAT(demod, RSUF)
#define CABS(x) ((x) < (CF)0 ? -(x) : (x))
#define CCLAMP(x, lo, hi) ((x) < (lo) ? (lo) : ((x) > (hi) ? (hi) : (x)))

/* Luma softening: FM noise rises with frequency (triangular), so the top of the luma band is mostly noise on
 * real links; [1 4 1] / 6 (-3 dB at 3.9 MHz) matches the edge sharpness of the original decoder. y[-3 .. CH+6],
 * Y[-2 .. CH+5]: up to y[CH+2] and Y[CH+1] they count. */
RATTR static inline void soften_(const CF *restrict y, CF *restrict Y)
{
    const CF n = (CF)(1.0f / (LUMA_C + 2.0f)), c = (CF)LUMA_C;
    for (int i = -2; i < CH + 6; i++) Y[i] = n * (y[i - 1] + c * y[i] + y[i + 1]);
}

/* cfg.sharpness, in place of soften_: cored horizontal peaking Y = y + k core(y - [1 2 1] / 4 y), core(h) =
 * sign(h) min(|h| - thr, pmax) where |h| > thr, else 0. FM grain (|h| <= thr) passes untouched (not even softened),
 * real edges get an overshoot of at most k pmax. Same range as soften_. */
RATTR static inline void sharpen_(const CF *y, CF *Y, CF thr, CF k, CF pmax)
{
    const CF c0 = (CF)0, ch = (CF)0.5f, cq = (CF)0.25f;
    for (int i = -2; i < CH + 2; i++) {
        CF h = ch * y[i] - cq * (y[i - 1] + y[i + 1]);
        CF ah = CABS(h) - thr;
        if (ah <= c0) { Y[i] = y[i]; continue; }
        ah = ah > pmax ? pmax : ah;
        Y[i] = y[i] + k * (h < c0 ? -ah : ah);
    }
}

/* Comb match for one chunk: 3-line where both neighbours match, else the matching 2-line, else 1-D (band-pass
 * alone). Match: the line difference with the subcarrier notched out, over 3 px. Missing neighbour: bu / bd huge.
 * Out: c (the comb's chroma estimate) and kw (0 lines match .. 1 1-D) at [-5, CH+5), filled to CH+11 (whole
 * vectors); s[-8 .. CH+16), of which [CH+8, CH+16) only reaches the fill.
 * lf: the vertical luma detail the averaging takes out, below the subcarrier (the notched 3-px means of the match
 * test, so no chroma). */
RATTR static inline void comb_(const CF *restrict s, const CF *restrict uu0, const CF *restrict ww0, CF bu, CF bd, int both_lines, CF T,
                               CF iT2, CF m0, CF m1, CF m2, CF m3, CF *restrict c,
                               CF *restrict kw, CF *restrict lf)
{
    const CF c0 = (CF)0, c1 = (CF)1, chalf = (CF)0.5f, cq = (CF)0.25f;
    CF dub[CH + 24], dwb[CH + 24], *du = dub + 8, *dw = dwb + 8;
    for (int i = -8; i < CH + 16; i++) { du[i] = s[i] - uu0[i]; dw[i] = s[i] - ww0[i]; }
    LOOP2
    for (int i = -5; i < CH + 11; i++) {
        CF du_ = du[i], dw_ = dw[i];
        CF fu = m0 * du[i] + m1 * (du[i - 1] + du[i + 1]) + m2 * (du[i - 2] + du[i + 2]) + m3 * (du[i - 3] + du[i + 3]);
        CF fd = m0 * dw[i] + m1 * (dw[i - 1] + dw[i + 1]) + m2 * (dw[i - 2] + dw[i + 2]) + m3 * (dw[i - 3] + dw[i + 3]);
        CF eu = CABS(fu) + bu, ed = CABS(fd) + bd;
        CF c3 = cq * (du_ + dw_), cu = chalf * du_, cd = chalf * dw_;
        int both = (eu < T) & (ed < T) & both_lines;
        CF c2 = eu <= ed ? cu : cd, e2 = eu <= ed ? eu : ed;
        CF cm = both ? c3 : c2, e = both ? (eu > ed ? eu : ed) : e2;
        CF al = (e - T) * iT2;
        al = CCLAMP(al, c0, c1);
        c[i] = cm + al * (s[i] - cm);
        kw[i] = al;
        CF f3 = cq * (fu + fd), f2 = eu <= ed ? chalf * fu : chalf * fd;
        lf[i] = both ? f3 : f2;
    }
}

/* Luma after the comb, one pixel. oldc is a constant in every call: tested inside the loop, CVBS_OLD_COMB keeps
 * clang from unrolling it. */
RATTR static inline __attribute__((always_inline)) CF comb_y_(CF s, CF v, CF c, CF kw, CF lf, CF vth, const int oldc)
{
    const CF c1 = (CF)1;
    return (oldc ? s - v - (c1 - kw) * (c - v) : s - c + kw * (s - v)) + (c1 - kw) * (lf - CCLAMP(lf, -vth, vth));
}

/* chroma band-pass, demodulation by the carrier table and the luma after the comb: i = -3 .. CH + 2, filled to CH+4.
 * restrict: without it clang checks every pair of arrays at run time in every chunk. */
RATTR static inline void demod_(const CF *restrict s, const CF *restrict c, const CF *restrict kw, const CF *restrict lf,
                                const CF *restrict lc, const CF *restrict ls, CF b0, CF b1, CF b2, CF vth,
                                const int oldc, CF *restrict wr, CF *restrict wi, CF *restrict yr)
{
    for (int i = -3; i < CH + 5; i++) {
        CF v = b0 * c[i] + b1 * (c[i - 1] + c[i + 1]) + b2 * (c[i - 2] + c[i + 2]);
        wr[i] = v * lc[i];
        wi[i] = -v * ls[i];
        yr[i] = comb_y_(s[i], v, c[i], kw[i], lf[i], vth, oldc);
    }
}

#ifdef RYUV
RATTR static void RNAME(const cvbs_t *d, int64_t lam, const cvbs_rowc_t *rc, cvbs_scr_t *sc, uint8_t *dst)
{
    uint8_t *const yh = 0;
    const int tnr = 0;
#else
RATTR static void RNAME(const cvbs_t *d, int64_t lam, const cvbs_rowc_t *rc, cvbs_scr_t *sc, uint32_t *dst, uint8_t *yh, int tnr)
{
#endif
    const cvbs_std_t *S = d->std;
    const cvbs_aline_t *a = slot(d, lam), *up = slot(d, lam - S->comb_d), *dn = slot(d, lam + S->comb_d);
    if (!a) return;
    const float spanf = (float)S->span_ratio * d->depth_f;
    const float inv0_f = 1.0f / spanf;
    const CF inv_raw = (CF)inv0_f, bl_raw = (CF)rc->blank;
    float invf = inv0_f * (d->cfg.auto_level ? d->ae_gain : 1.0f);
    float blf = rc->blank + (d->cfg.auto_level ? d->ae_black * spanf : 0.0f);
    if (d->cfg.contrast || d->cfg.brightness) {   /* yv' = g (yv - 1/2) + 1/2 + beta, folded into inv and bl */
        const float g = 1.0f + 0.01f * (float)d->cfg.contrast, beta = (float)d->cfg.brightness * (1.0f / 219.0f);
        blf += (0.5f * (g - 1.0f) - beta) / (g * invf);
        invf *= g;
    }
    const CF inv = (CF)invf, bl = (CF)blf;
    const int color = rc->color, mcomb = !color && d->cfg.mono_comb;
    const int sharp = d->cfg.sharpness;           /* 0: [1 4 1] / 6 soften; 1..3: cored peaking (thresholds in codes / 219) */
    const CF s_thr = (CF)(SHARP_CORE * (1.0f / 219.0f) * spanf), s_pk = (CF)(SHARP_PEAK * (1.0f / 219.0f) * spanf);
    const CF s_k = (CF)(0.25f * (float)sharp);
#define LUMA_(src) do { if (sharp) sharpen_(src, Y, s_thr, s_k, s_pk); else soften_(src, Y); } while (0)
    /* the line, despiked (cfg.despike) into the slice scratch when it has a streak; the comb neighbours stay as loaded */
    const CF *line = RPX(a);
    if (d->cfg.despike && up && dn && sc && cvbs_despike_line(d, lam, rc->blank, color, a->px, up->px, dn->px, sc, sc->raw))
        line = RLINE(sc->raw);
    else if (a->beat1 > a->beat0 && d->stray < BEAT_NOISE && sc && mend_beat(d, a, up, dn, color, sc->raw))
        line = RLINE(sc->raw);
    /* comb (comb_): 3-line, 2-line or 1-D. Missing neighbour: an infinite mismatch. In colour, a lone burst outlier
     * (bbad: its chroma is turned) is missing too, on its own row (1-D) and as the neighbour of another. */
    const int cbad = color && a->bbad;
    const cvbs_aline_t *cu = up && !cbad && !(color && up->bbad) ? up : 0, *cw = dn && !cbad && !(color && dn->bbad) ? dn : 0;
    const CF *u = RPX(cu ? cu : a) + PXO, *w = RPX(cw ? cw : a) + PXO;
    const CF huge = (CF)60000.0f;
    const CF bu = cu ? (CF)0 : huge, bd = cw ? (CF)0 : huge;
    const int both_lines = cu && cw;
    float Tf = 0.05f * spanf;
    if (d->wa & WA_COMB) Tf = Tf > WA_COMB_K * d->nz_f ? Tf : WA_COMB_K * d->nz_f;   /* noise is no mismatch */
    /* vertical luma detail above the picture noise is given back after the line average (all of it averaged away while
     * there is no noise measurement) */
    const CF vth = d->wa && d->nz_f > 0.0f && !(d->cfg.old_way & CVBS_OLD_VDETAIL) ? (CF)(LUMA_VK * d->nz_f) : huge;
    const int old_comb = (d->cfg.old_way & CVBS_OLD_COMB) != 0;
    const CF T = (CF)Tf, iT2 = (CF)(1.0f / (2.0f * Tf));
    const CF m0 = (CF)d->mk[0], m1 = (CF)d->mk[1], m2 = (CF)d->mk[2], m3 = (CF)d->mk[3];
    const CF b0 = (CF)d->bp[0], b1 = (CF)d->bp[1], b2 = (CF)d->bp[2];
    const CF c0 = (CF)0, c1 = (CF)1, chalf = (CF)0.5f;
    /* demodulation reference, rotated to pixel 0's carrier phase on this line */
    const float rre = color ? rc->rre * a->cth - rc->rim * a->sth : 0.0f, rim = color ? rc->rre * a->sth + rc->rim * a->cth : 0.0f;
    const float gu = color ? rc->gu : 0.0f, gv = color ? rc->gv : 0.0f;
    const cvbs_sbc_t *sbc = &CVBS_SBC[S->id == CVBS_NTSC ? d->cfg.sideband : 0];   /* constants are for 3.58 MHz */
    /* TNR (luma): blend with the last field of the same parity (itself filtered: a first-order recursive filter)
     * where the picture has not changed. The change is averaged over 3 px, so FM noise (~4 codes rms) passes as
     * still and real motion does not. Still: 50/50 (noise x0.58 at steady state); fades to the live value between
     * 8 and 16 codes of change. yh keeps the result in codes. */
    const CF k = (CF)(255.0f / spanf), ik = (CF)(spanf / 255.0f);
    CF dprev = c0;                                          /* TNR change at x0 - 1 (before yh[x0 - 1] was updated) */

    for (int x0 = 0; x0 < CVBS_W; x0 += CH) {
        const CF *s = line + PXO + x0, *uu0 = u + x0, *ww0 = w + x0;    /* index i = x - x0; s[-8 .. CH+16) */
        CF Yb[CH + 8], U[CH], V[CH], *Y = Yb + 2;           /* Y[-2 .. CH+1], filled to CH+6 */
        if (color) {
            CF cbuf[CH + 16], kwb[CH + 16], lfb[CH + 16], wrb[CH + 8], wib[CH + 8], yrb[CH + 10];
            CF *c = cbuf + 5, *kw = kwb + 5, *lf = lfb + 5, *wr = wrb + 3, *wi = wib + 3, *yr = yrb + 3;
            comb_(s, uu0, ww0, bu, bd, both_lines, T, iT2, m0, m1, m2, m3, c, kw, lf);
            /* band-pass at fsc, luma = rest; demodulate by the carrier table (the line's phase is in rre / rim).
             * Luma: where the lines match (kw -> 0) the whole comb output, which also averages the luma over the
             * matching lines ([1 2 1] / 4 vertically, or 2 lines): FM noise down by ~1.6x, vertical detail kept
             * (the lines are equal there by the match test). c already holds kw * s: taking (1 - kw) * c off once more
             * would leave out kw (1 - kw) s, a brightness error of up to a quarter of the raw FM code. */
            const CF *lc = RLO_C + PXO + x0, *ls = RLO_S + PXO + x0;
            if (old_comb) demod_(s, c, kw, lf, lc, ls, b0, b1, b2, vth, 1, wr, wi, yr);
            else demod_(s, c, kw, lf, lc, ls, b0, b1, b2, vth, 0, wr, wi, yr);
            yr[CH + 5] = yr[CH + 6] = c0;                    /* the fill of LUMA_ */
            LUMA_(yr);
            if (x0 == 0) Y[-2] = Y[-1] = huge;               /* no chroma in the 2 edge pixels (step test below) */
            if (x0 + CH == CVBS_W) Y[CH] = Y[CH + 1] = huge;
            /* chroma low-pass [1 2 3 4 3 2 1] / 16 (kills the 2 fsc image, which the pixel rate folds to 3.5..5 MHz),
             * attenuated where it is mostly cross-colour (luma leaking into the chroma band): at sharp horizontal
             * luma steps (OSD glyph sides, fine detail) and where the comb found the lines disagreeing (vertical luma
             * steps: glyph tops and bottoms). Real colour loses ~1 px at such edges, below the chroma bandwidth. */
            const CF c2f = (CF)2, c3f = (CF)3, c4f = (CF)4, c08 = (CF)0.8f, c015 = (CF)0.15f, c16 = (CF)(1.0f / 16.0f);
            LOOP2
            for (int i = 0; i < CH; i++) {
                CF km = kw[i - 2] > kw[i - 1] ? kw[i - 2] : kw[i - 1];   /* comb fallback, max over i-2 .. i+2 */
                km = km > kw[i] ? km : kw[i];
                km = km > kw[i + 1] ? km : kw[i + 1];
                km = km > kw[i + 2] ? km : kw[i + 2];
                CF dy = Y[i + 2] - Y[i - 2];
                CF e = CABS(dy) * inv_raw;                   /* luma step over 4 px */
                CF st = c1 - (e - c015) * c3f;
                st = CCLAMP(st, c0, c1);
                CF at = (c1 - c08 * km) * st * c16;
                U[i] = at * (wr[i - 3] + wr[i + 3] + c2f * (wr[i - 2] + wr[i + 2]) + c3f * (wr[i - 1] + wr[i + 1]) + c4f * wr[i]);
                V[i] = at * (wi[i - 3] + wi[i + 3] + c2f * (wi[i - 2] + wi[i + 2]) + c3f * (wi[i - 1] + wi[i + 1]) + c4f * wi[i]);
            }
        } else if (mcomb) {
            /* colour off (MONO, colour killer, 7.68 MSPS), cfg.mono_comb: the same comb, luma only. The subcarrier
             * of a colour camera is still in the line; [1 4 1] / 6 alone leaves it at -4.8 dB (dot crawl). No
             * demodulation, no chroma filter: less work than the colour path. */
            CF cbuf[CH + 16], kwb[CH + 16], lfb[CH + 16], yrb[CH + 10];
            CF *c = cbuf + 5, *kw = kwb + 5, *lf = lfb + 5, *yr = yrb + 3;
            comb_(s, uu0, ww0, bu, bd, both_lines, T, iT2, m0, m1, m2, m3, c, kw, lf);
#define COMB_LOOP(oldc) \
            for (int i = -3; i < CH + 5; i++) { \
                CF v = b0 * c[i] + b1 * (c[i - 1] + c[i + 1]) + b2 * (c[i - 2] + c[i + 2]); \
                yr[i] = comb_y_(s[i], v, c[i], kw[i], lf[i], vth, oldc); \
            }
            if (old_comb) COMB_LOOP(1) else COMB_LOOP(0)
#undef COMB_LOOP
            yr[CH + 5] = yr[CH + 6] = c0;
            LUMA_(yr);
            for (int i = 0; i < CH; i++) U[i] = V[i] = c0;
        } else {
            LUMA_(s);
            for (int i = 0; i < CH; i++) U[i] = V[i] = c0;
        }
        if (yh) {
            uint8_t *yc = yh + x0;
            if (tnr) {
                CF ddb[CH + 2], *dd = ddb + 1;              /* dd[-1 .. CH] */
                dd[-1] = dprev;
                for (int i = 0; i < CH; i++) dd[i] = (Y[i] - bl_raw) * k - (CF)yc[i];
                dd[CH] = x0 + CH < CVBS_W ? (Y[CH] - bl_raw) * k - (CF)yc[CH] : c0;
                dprev = dd[CH - 1];
                const int i0 = x0 == 0 ? 1 : 0, i1 = x0 + CH == CVBS_W ? CH - 1 : CH;   /* the 2 edge pixels stay live */
                const CF c13 = (CF)(1.0f / 3.0f), c16t = (CF)16, ci16 = (CF)(1.0f / 16.0f);
                for (int i = i0; i < i1; i++) {
                    CF s3 = dd[i - 1] + dd[i] + dd[i + 1];
                    s3 = CABS(s3) * c13;
                    CF wt = (c16t - s3) * ci16;               /* 8 -> 0.5 .. 16 -> 0 */
                    wt = CCLAMP(wt, c0, chalf);
                    Y[i] -= wt * dd[i] * ik;
                }
            }
            const CF c255 = (CF)255, ch5 = (CF)0.5f;
            for (int i = 0; i < CH; i++) {
                CF q = (Y[i] - bl_raw) * k + ch5;
                q = CCLAMP(q, c0, c255);
                yc[i] = (uint8_t)q;
            }
        }
        if (d->cfg.auto_level && sc) {
            for (int j = 0; j < CH; j += 8) {
                float y01 = ((float)Y[j] - rc->blank) * inv0_f;
                int bin = (int)(y01 * 31.0f + 0.5f);
                bin = bin < 0 ? 0 : (bin > AE_BINS - 1 ? AE_BINS - 1 : bin);
                sc->ae_hist[bin]++;
            }
        }

#ifdef RYUV
        /* -> BT.709 video-range Y'CbCr: the same saturation gate and soft coring as the ARGB path below, then the
         * (y, u, v) -> RGB -> Y'CbCr matrix in one step; Cb / Cr the mean of each pixel pair */
        uint8_t *oy = dst + x0, *ocb = dst + CVBS_W + x0 / 2, *ocr = dst + CVBS_W + CVBS_W / 2 + x0 / 2;
        int i = 0;
        RENDER_OUT_YUV_NEON
        for (; i < CH; i += 2) {
            float cb = 0.0f, cr = 0.0f;
            for (int k = 0; k < 2; k++) {
                float yv = ((float)Y[i + k] - (float)bl) * (float)inv;
                float sat = clampf((1.04f - yv) * (1.0f / 0.12f), 0.0f, 1.0f) * clampf(yv * (1.0f / 0.05f), 0.0f, 1.0f) * cvbs_sbc_inv(sbc, (float)Y[i + k]);
                float r0 = (float)U[i + k], i0 = (float)V[i + k];
                float uu = gu * sat * (r0 * rre + i0 * rim), vv = gv * sat * (i0 * rre - r0 * rim);
                float m2v = uu * uu + vv * vv, cr2 = m2v / (m2v + CORE2);
                uu *= cr2;
                vv *= cr2;
                oy[i + k] = (uint8_t)clampf(16.5f + 219.0f * (yv + K709_YU * uu + K709_YV * vv), 0.0f, 255.0f);
                cb += K709_BU * uu + K709_BV * vv;
                cr += K709_RU * uu + K709_RV * vv;
            }
            ocb[i / 2] = (uint8_t)clampf(128.5f + 112.0f * cb, 0.0f, 255.0f);
            ocr[i / 2] = (uint8_t)clampf(128.5f + 112.0f * cr, 0.0f, 255.0f);
        }
#else
        /* YUV -> ARGB. Soft chroma coring: weak chroma (a camera's tint on grey walls, residual noise) x m^2/(m^2+t^2),
         * t = 0.03 (U/V units, white = 1); strong colour almost untouched (0.15 -> x0.96). No colour in clipped
         * highlights (super-white OSD, sky) or at black (noise, and the receiver's I/Q-imbalance spur at 2 x f_inst
         * sits in the chroma band there; the real fix is radio side). */
        uint32_t *o = dst + x0;
        int i = 0;
        RENDER_YUV_NEON
        for (; i < CH; i++) {
            float yv = ((float)Y[i] - (float)bl) * (float)inv;
            float sat = clampf((1.04f - yv) * (1.0f / 0.12f), 0.0f, 1.0f) * clampf(yv * (1.0f / 0.05f), 0.0f, 1.0f) * cvbs_sbc_inv(sbc, (float)Y[i]);
            float r0 = (float)U[i], i0 = (float)V[i];
            float uu = gu * sat * (r0 * rre + i0 * rim), vv = gv * sat * (i0 * rre - r0 * rim);
            float m2v = uu * uu + vv * vv, cr = m2v / (m2v + CORE2);
            uu *= cr;
            vv *= cr;
            float R = yv + 1.1403f * vv, B = yv + 2.0325f * uu, G = yv - 0.3947f * uu - 0.5806f * vv;
            int ri = (int)(clampf(R, 0.0f, 1.0f) * 255.0f + 0.5f);
            int gi = (int)(clampf(G, 0.0f, 1.0f) * 255.0f + 0.5f);
            int bi = (int)(clampf(B, 0.0f, 1.0f) * 255.0f + 0.5f);
            o[i] = 0xff000000u | (uint32_t)(ri << 16) | (uint32_t)(gi << 8) | (uint32_t)bi;
        }
#endif
    }
}

#undef LUMA_
#undef soften_
#undef sharpen_
#undef comb_
#undef comb_y_
#undef demod_
#undef CABS
#undef CCLAMP
#undef RCAT
#undef RCAT2
