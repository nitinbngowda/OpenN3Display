/* SPDX-License-Identifier: GPL-3.0-or-later */
/* cvbs.c - decoder state machine: acquire -> per-strip tracking (V at strip 0, H grid, levels, render,
 * conceal) -> field close (last strip or deadline) -> flywheel to the next field. */
#include "cvbs_int.h"
#include "cvbs_math.h"

#ifdef CVBS_PROF
double cvbs_prof[8];
#endif

_Static_assert(sizeof(cvbs_t) <= CVBS_STATE_BYTES, "raise CVBS_STATE_BYTES");

uint32_t cvbs_sizeof(void) { return (uint32_t)sizeof(cvbs_t); }

static int8_t clamp_adj(int v) { return (int8_t)clampi(v, -CVBS_ADJ_MAX, CVBS_ADJ_MAX); }

static void apply_cfg(cvbs_t *d, const cvbs_cfg_t *c)
{
    d->cfg = *c;
    if (!d->cfg.fs) d->cfg.fs = 15360000u;
    if (!d->cfg.ntsc_vsign) d->cfg.ntsc_vsign = 1;
    d->spu = (double)d->cfg.fs / 1e6;
    d->yuv = d->cfg.preset == CVBS_PRESET_HYBRID;
    /* picture tuning (cvbs.h): off / neutral unless asked for with the magic, then clamped to the documented ranges */
    cvbs_cfg_t *k = &d->cfg;
    if (k->ext_magic != CVBS_CFG_EXT_MAGIC) {
        k->despike = k->mono_comb = k->sharpness = k->n_strips = 0;
        k->contrast = k->brightness = k->gamma = 0;
        k->weak_adapt = k->chroma_smooth = 0;
        k->sideband = 0;
        k->old_way = 0;
        k->rows_done = 0;
    }
    k->despike = k->despike != 0;
    if (k->sideband > 4 || k->fs != 15360000u) k->sideband = 0;
    k->mono_comb = k->mono_comb != 0;
    k->contrast = clamp_adj(k->contrast);
    k->brightness = clamp_adj(k->brightness);
    k->gamma = clamp_adj(k->gamma);
    if (k->sharpness > CVBS_SHARP_MAX) k->sharpness = CVBS_SHARP_MAX;
    /* 1 (any value below 0x80) = the measured rule set; 0x80 | bits picks sub-rules (bench A/B only) */
    d->wa = !k->weak_adapt ? 0 : (k->weak_adapt & 0x80) ? (k->weak_adapt & 0x7f) : WA_ALL;
    d->cs = !k->chroma_smooth ? 0 : (k->chroma_smooth & 0x80) ? (k->chroma_smooth & 0x7f) : CS_ALL;
    d->n_str_req = k->n_strips ? clampi(k->n_strips, CVBS_STRIPS, CVBS_STRIPS_MAX) : CVBS_STRIPS;
    k->n_strips = (uint8_t)d->n_str_req;
    if (!d->n_str || (d->strip == 0 && !d->adv_pending)) d->n_str = d->n_str_req;   /* else: at the next field */
    if (!k->gamma) {
        d->gamma_on = 0;
    } else if (!d->gamma_on || d->gamma_lut_v != k->gamma) {
        cvbs_gamma_lut(k->gamma, d->gamma_lut);
        d->gamma_lut_v = k->gamma;
        d->gamma_on = 1;
    }
}

static void drop_lines(cvbs_t *d)
{
    for (int i = 0; i < NAL; i++) { d->al[i].lam = INT64_MIN; d->al[i].ok = 0; }
}

static void ae_reset(cvbs_t *d)
{
    d->ae_black = 0.0f;
    d->ae_gain = 1.0f;
    for (int s = 0; s < NSL; s++)
        for (int b = 0; b < AE_BINS; b++) d->scr[s].ae_hist[b] = 0u;
}

/* Peak-white guard. The contrast is 1 / sync depth, and a sync pulse cut by the channel edge or compressed by
 * overload reads too shallow: the picture goes white. A camera does not send much above white, so when more than
 * 2 % of the picture lies above PW_TOP the depth must be wrong. Fast to darken, slow (~4 s) to give back.
 * Part of auto level: it also dims a camera that really sends more than 100 % white. */
#define PW_TOP 1.0f
#define PW_MAX 3.5f
#define PW_RELEASE (1.0f / 256)
static void peak_white(cvbs_t *d, const uint32_t *hist, uint32_t total)
{
    if (!d->locked || total < 256u || d->active_h_edges * 10 < d->rows) return;   /* a coasting field shows noise */
    uint32_t acc = 0u, t2 = total / 50u;
    int b = AE_BINS - 1;
    for (; b > 0; b--) { acc += hist[b]; if (acc > t2) break; }
    /* the noise's own share of the top 2 %: nz is a mean |deviation|, 2 sigma = 2.5 nz on the porch,
     * about half of that after the picture filters */
    const float noise = 1.25f * d->nz_f / ((float)d->std->span_ratio * (d->depth_f > 4.0f ? d->depth_f : 4.0f));
    const float want = d->pw * ((float)b * (1.0f / 31.0f) - noise) / PW_TOP;
    if (want > d->pw) d->pw += 0.25f * (want - d->pw);
    else d->pw += ((want > 1.0f ? want : 1.0f) - d->pw) * PW_RELEASE;
    d->pw = clampf(d->pw, 1.0f, PW_MAX);
}

/* OpenGoggles 32-bin p2/p98 fast auto-exposure / contrast stretch per field. */
static void ae_finalize(cvbs_t *d)
{
    uint32_t hist[AE_BINS], total = 0u;
    for (int b = 0; b < AE_BINS; b++) hist[b] = 0u;
    for (int s = 0; s < NSL; s++) {
        for (int b = 0; b < AE_BINS; b++) {
            uint32_t c = d->scr[s].ae_hist[b];
            d->scr[s].ae_hist[b] = 0u;
            hist[b] += c;
            total += c;
        }
    }
    if (!d->cfg.auto_level) {
        d->pw = 1.0f;
        d->ae_black = 0.0f;
        d->ae_gain = 1.0f;
        return;
    }
    if (!d->locked || total < 256u) return;
    peak_white(d, hist, total);
    uint32_t t2 = total / 50u;
    uint32_t t98 = (total * 49u) / 50u;
    uint32_t acc = 0u;
    int b2 = 0, b98 = AE_BINS - 1;
    int got2 = 0;
    for (int b = 0; b < AE_BINS; b++) {
        acc += hist[b];
        if (!got2 && acc >= t2) { b2 = b; got2 = 1; }
        if (acc >= t98) { b98 = b; break; }
    }
    float p2 = (float)b2 * (1.0f / 31.0f);
    float p98 = (float)b98 * (1.0f / 31.0f);
    float span = p98 - p2;
    if (span < (24.0f / 255.0f)) return; /* flat/black scene: avoid amplifying noise */
    float tb = 0.0f, tg = 1.0f;
    if (span < (240.0f / 255.0f) || p98 > 1.0f) {
        tb = (p2 > 0.02f) ? (p2 - 0.02f) : 0.0f;
        tg = 0.96f / span;
        tg = clampf(tg, 0.40f, 2.50f);
    }
    float ag = (tg < d->ae_gain) ? 0.35f : 0.10f;
    float ab = (tb < d->ae_black) ? 0.35f : 0.10f;
    d->ae_gain += ag * (tg - d->ae_gain);
    d->ae_black += ab * (tb - d->ae_black);
}

void cvbs_reset(cvbs_t *d)
{
    d->resets++;
    d->reset_reason = CVBS_RESET_EXTERNAL;
    d->clock_fit.inliers = 0;
    d->clock_anchor_count = 0;
    d->trusted_period = d->carry = 0.0;
    d->stable_clock_used = d->blanking_votes = d->blanking_strong_votes = 0;
    d->raw_blanking_votes = 0;
    d->blanking_pending = 0.0;
    d->previous_h_edges = 0;
    d->probe_wr = 0;
    d->probe_votes = 0;
    d->mono_rows = 0;
    if (d->pushed) d->fb = d->spare;
    d->hist_n = 0;
    m_zero(d->held, sizeof d->held);
    m_zero(d->lost, sizeof d->lost);
    d->have_grid = d->locked = 0;
    d->strip = d->weak = d->vs_done = d->adv_pending = d->pushed = 0;
    d->n_str = d->n_str_req;
    d->vs_prev_ok = d->v_miss = 0;
    d->yh_ok[0] = d->yh_ok[1] = 0;
    d->eh_n = d->eh_w = 0;
    d->active_h_edges = 0;
    d->porch_amp = d->agree = 0.0f;
    d->agree_n = 1.0f;               /* an interferer until shown otherwise: colour waits for both averages */
    d->ref_re = d->ref_im = d->ref_mag = 0.0f;
    d->color_on = d->burst_rej = 0;
    d->nz = d->nz_f = d->stray = 0.0f;
    d->cs_lam = INT64_MIN;
    d->need = 0;
    ae_reset(d);
    drop_lines(d);
    for (int y = 0; y < CVBS_H_MAX; y++) d->row_ok[y] = 0;
}

void cvbs_init(cvbs_t *d, const cvbs_cfg_t *cfg)
{
    m_zero(d, sizeof *d);
    for (int i = 0; i < NHIST; i++) d->hist[i] = d->fbuf[i];
    d->fb = d->fbuf[NHIST];
    apply_cfg(d, cfg);
    cvbs_set_std(d, cfg->std == CVBS_PAL ? &CVBS_STD_PAL_BG : &CVBS_STD_NTSC_M);
    d->st.std = 0;
    cvbs_line_init(d);
    cvbs_reset(d);
}

void cvbs_config(cvbs_t *d, const cvbs_cfg_t *cfg)
{
    int restart = cfg->fs != d->cfg.fs || cfg->std != d->cfg.std || cfg->invert != d->cfg.invert;
    int fmt = (cfg->preset == CVBS_PRESET_HYBRID) != d->yuv;
    /* Half a field cannot change its frame geometry or pixel format: it is dropped with the lock. (fp16 can change: each
     * line has both formats, cvbs_aline_t.) Between two fields nothing of the signal is lost, so callers change these there (cvbs_field_open). */
    int cut = (fmt || cfg->deint != d->cfg.deint) && cvbs_field_open(d);
    if ((cfg->auto_level != 0) != (d->cfg.auto_level != 0)) ae_reset(d);
    apply_cfg(d, cfg);
    if (fmt) {                       /* the fields held are in the other pixel format */
        d->hist_n = 0;
        d->yh_ok[0] = d->yh_ok[1] = 0;
        d->cs_lam = INT64_MIN;
    }
    if (!restart) {
        if (cut) cvbs_reset(d);
        return;
    }
    if (cfg->std) cvbs_set_std(d, cfg->std == CVBS_PAL ? &CVBS_STD_PAL_BG : &CVBS_STD_NTSC_M);
    cvbs_line_init(d);
    cvbs_reset(d);
}

cvbs_timing_t cvbs_timing(const cvbs_t *d)
{
    return (cvbs_timing_t){
        .has_grid = d->have_grid,
        .resets = d->resets,
        .vertical_realigns = d->vertical_realigns,
        .vertical_shift_lines = d->vertical_shift_lines,
        .trusted_ppb = d->clock_anchor_count && d->L_nom > 0.0
                     ? (int32_t)((d->trusted_period / d->L_nom - 1.0) * 1e9) : 0,
        .stable_clock_used = d->stable_clock_used,
        .blanking_corrections = d->blanking_corrections,
        .blanking_phase_ns = d->blanking_phase_ns,
        .blanking_delta_ns = d->blanking_delta_ns,
        .reset_reason = d->reset_reason,
        .resume = d->resume,
        .clock_fit = d->clock_fit
    };
}

const cvbs_stats_t *cvbs_stats(const cvbs_t *d) { return &d->st; }
int cvbs_is_yuv(const cvbs_t *d) { return d->yuv; }

int cvbs_fill_byte(const cvbs_t *d)
{
    if (!d->st.std) return 0;
    int b = (int)m_round(d->blank);
    if (d->cfg.invert) b = -b;
    return (int)(uint8_t)(int8_t)clampi(b, -127, 126);   /* never a marker byte (0x7f / 0x80) */
}

/* A raw step is fs / 256 of frequency, so the levels move with the tuning. On its own channel a
 * transmitter has blank 1.2 sync heights below the middle (28 bench recordings of one transmitter,
 * 2026-12-15: -2.72 +- 0.16 MHz with 2.3 MHz of sync). */
int cvbs_carrier_khz(const cvbs_t *d)
{
    const float middle = (d->blank + 1.2f * d->sync_h) * (d->cfg.invert ? -1.0f : 1.0f);
    return (int)m_round(middle * (float)d->cfg.fs / 256000.0f);
}

void cvbs_restart(cvbs_t *d)
{
    const float black = d->ae_black, gain = d->ae_gain;
    const uint32_t anchors = d->clock_anchor_count;
    const double trusted = d->trusted_period, carry = !d->have_grid ? d->carry : anchors >= 32 ? trusted : d->gb;
    cvbs_reset(d);
    d->carry = carry;
    if (carry != 0.0) {
        d->clock_anchor_count = anchors;
        d->trusted_period = trusted;
    }
    d->ae_black = black;
    d->ae_gain = gain;
}

/* ---------------------------------------------------------------- geometry */

/* strip k of d->n_str (fixed within a field: a cfg change waits for field_advance) */
static void strip_rows(const cvbs_t *d, int k, int *r0, int *r1)
{
    if (d->rows == 240 && d->n_str == 4) {     /* NTSC: 64 + 64 + 64 + 48, the field ends on the shortest strip */
        *r0 = k * 64;
        *r1 = k == 3 ? 240 : *r0 + 64;
    } else if (d->rows == 240 && d->n_str == CVBS_STRIPS_LOW) {
        /* Two of 64: the first rows are out as soon as with 4 strips.
         * Two of 24 at the end: the least that three threads share (n3_parfor_plan.h). */
        static const uint8_t edge[CVBS_STRIPS_LOW + 1] = { 0, 64, 128, 160, 192, 216, 240 };
        *r0 = edge[k];
        *r1 = edge[k + 1];
    } else {
        *r0 = k * d->rows / d->n_str;
        *r1 = (k + 1) * d->rows / d->n_str;
    }
}

static int64_t row_lam(const cvbs_t *d, int r) { return d->lam0 + d->std->first_active + r; }

/* stream position after the last sample strip k needs (its last row + comb look-ahead, whole line + taps) */
static uint64_t strip_need(const cvbs_t *d, int k)
{
    int r0, r1;
    strip_rows(d, k, &r0, &r1);
    double t = cvbs_gt(d, row_lam(d, r1 - 1) + d->std->comb_d) + 1.03 * d->gb + 16.0;
    return t < 0.0 ? 0 : (uint64_t)t;
}

int cvbs_has_grid(const cvbs_t *d) { return d->have_grid; }
int cvbs_field_open(const cvbs_t *d) { return d->strip > 0 && !d->adv_pending; }

uint64_t cvbs_need(const cvbs_t *d)
{
    if (d->adv_pending) return 0;
    return d->have_grid ? strip_need(d, d->strip) : d->need;
}

static void field_advance(cvbs_t *d)
{
    if (d->pushed) d->fb = d->spare;
    d->pushed = 0;
    d->lam0 += d->step[d->par];
    if (d->il_score >= 2) d->par ^= 1;
    d->strip = 0;
    d->n_str = d->n_str_req;
    d->previous_h_edges = d->active_h_edges;
    d->active_h_edges = 0;
    d->mono_rows = 0;
    d->vs_done = 0;
    if (d->blanking_pending != 0.0) {
        d->ga += d->blanking_pending;
        /* Keep the next comparison in the newly corrected coordinates. */
        d->blanking_candidate -= d->blanking_pending;
        d->raw_blanking_phase -= d->blanking_pending;
        d->blanking_corrections++;
        d->blanking_delta_ns = (int32_t)(d->blanking_pending * 1000.0 / d->spu);
        d->blanking_pending = 0.0;
    }
    for (int y = 0; y < d->rows; y++) d->row_ok[y] = 0;
}

static void close_field(cvbs_t *d, cvbs_out_t *o)
{
    int r0 = d->rows, r1;
    if (d->strip < d->n_str) strip_rows(d, d->strip, &r0, &r1);
    if (r0 < d->rows) {
        hold_lost_lines(d, r0, d->rows);
        o->rows_from = r0;
        o->rows_to = d->rows;
    }
    cvbs_field_push(d);
    ae_finalize(d);
    d->st.fields++;
    d->st.interlaced = d->il_score >= 2;
    d->st.parity = d->par;
    d->st.line_len = d->gb;
    d->st.sync_h = d->sync_h;
    d->st.blank = d->blank;
    if (d->clk_s) d->st.click_rate = 0.7f * d->st.click_rate + 0.3f * (float)d->clk_n / (float)d->clk_s;
    d->clk_n = d->clk_s = 0;
    o->field_done = 1;
    const double start = cvbs_gt(d, d->lam0);
    const double end = cvbs_gt(d, d->lam0 + d->step[d->par]);
    o->field_start_sample = start > 0.0 ? (uint64_t)start : 0;
    o->field_end_sample = end > 0.0 ? (uint64_t)end : 0;
    o->field_parity = d->par;
    o->mono_rows = d->mono_rows;
    o->hsync_on_time = d->rows ? 100 * d->active_h_edges / d->rows : 0;
    d->strip = d->n_str;
    d->adv_pending = 1;             /* advance on the next call: the caller may still render this field */
}

void cvbs_close_field(cvbs_t *d, cvbs_out_t *o)
{
    m_zero(o, sizeof *o);
    o->locked = d->locked;
    if (!d->have_grid || d->adv_pending) return;
    close_field(d, o);
}

/* Fold several active lines around the predicted period. Look for the
 * repeatable sync tip between the front and back porches, rather than a
 * dark patch inside the picture. This is phase-only evidence. */
void cvbs_coast_blanking(cvbs_t *d, const cvbs_view_t *v, int first, int end)
{
    enum { BINS = 128 };
    float fold[BINS] = {0};
    int count = 0;
    const double dx = d->gb / BINS;
    for (int y = first; y < end; y += 3) {
        const double start = cvbs_gt(d, row_lam(d, y)) - 0.5 * d->gb;
        if (start < (double)v->floor || start + d->gb >= (double)v->wr ||
            cvbs_in_hole(v, start, start + d->gb)) continue;
        for (int j = 0; j < BINS; j++)
            fold[j] += cvbs_vget(d, v, (uint64_t)(start + j * dx));
        count++;
    }
    if (d->blanking_votes && (d->lam0 < d->blanking_field ||
        d->lam0 - d->blanking_field > 2 * (d->std->field_lines + 2))) {
        d->blanking_votes = d->blanking_strong_votes = 0;
    }
    if (count < 12) return;
    /* A wide dark band can have a clear leading edge without the narrow
     * tip and porch shape. Keep it as a candidate for VBI verification. */
    if (d->active_h_edges * 5 < d->rows * 2) {
        float strongest = 0.35f * count * d->sync_h;
        int edge = -1;
        for (int j = 0; j < BINS; j++) {
            if (m_fabs((j - BINS / 2) * dx) < 8.0 * d->spu) continue;
            const float before = fold[(j-4)&127] + fold[(j-2)&127];
            const float after = fold[(j+2)&127] + fold[(j+4)&127];
            const float drop = (before - after) * 0.5f;
            if (drop > strongest) { strongest = drop; edge = j; }
        }
        if (edge >= 0) {
            const double phase = (edge - BINS / 2) * dx;
            const int64_t gap = d->lam0 - d->raw_blanking_field;
            double delta = phase - d->raw_blanking_phase;
            delta -= m_round(delta / d->gb) * d->gb;
            d->raw_blanking_votes = gap > 0 && gap <= d->std->field_lines + 2 &&
                m_fabs(delta) <= 2.0 * d->spu && d->raw_blanking_votes ? 2 : 1;
            d->raw_blanking_phase = phase;
            d->raw_blanking_field = d->lam0;
        } else {
            d->raw_blanking_votes = 0;
        }
    }
    float score[BINS];
    int best = 0;
    for (int j = 0; j < BINS; j++) {
        const float tip = (fold[(j+2)&127] + fold[(j+4)&127] + fold[(j+6)&127]) / 3.0f;
        const float front = (fold[(j-1)&127] + fold[(j-2)&127]) * 0.5f;
        const float back = (fold[(j+10)&127] + fold[(j+15)&127]) * 0.5f;
        /* The porches should be near the learned blank level, and the wide
         * low part should resemble the measured sync tip, even in noise. */
        const float porch = (front + back) * 0.5f / count;
        const float depth = (porch - tip / count);
        score[j] = m_fabsf(porch - d->blank) <= 0.65f * d->sync_h &&
                   m_fabsf(front - back) <= count * 0.65f * d->sync_h &&
                   depth <= 1.60f * d->sync_h
                 ? (front < back ? front : back) - tip : 0.0f;
        if (score[j] > score[best]) best = j;
    }
    float other = 0.0f;
    for (int j = 0; j < BINS; j++) {
        int distance = (j - best + BINS) & 127;
        if (distance > 5 && distance < BINS - 5 && score[j] > other) other = score[j];
    }
    if (score[best] < count * 0.28f * d->sync_h || score[best] < 1.35f * other)
        return;
    if (d->blanking_votes && d->blanking_field == d->lam0) return;
    const double phase = (best - BINS / 2) * dx;
    double difference = phase - d->blanking_candidate;
    difference -= m_round(difference / d->gb) * d->gb;
    if (m_fabs(difference) > 1.5 * d->spu)
        d->blanking_votes = d->blanking_strong_votes = 0;
    d->blanking_candidate = phase;
    d->blanking_field = d->lam0;
    if (d->blanking_votes < 3) d->blanking_votes++;
    if (score[best] >= count * 0.40f * d->sync_h && score[best] >= 1.60f * other) {
        if (d->blanking_strong_votes < 3) d->blanking_strong_votes++;
    } else {
        d->blanking_strong_votes = 0;
    }
    if (d->blanking_votes < 2) return;
    const double distance = m_fabs(phase) / d->spu;
    if (distance < 0.4) return;
    double step = distance * 0.25;
    double limit = 0.75;
    if (d->blanking_strong_votes == 3) {
        /* Double the permitted step every 7 us of error. Cap the step
         * and taper near the target so we do not cross the observed edge. */
        const int band = (int)(distance / 7.0);
        limit *= 1 << (band > 4 ? 4 : band);
        step = distance * 0.5;
    }
    if (step > limit) step = limit;
    d->blanking_pending = (phase < 0.0 ? -step : step) * d->spu;
    d->blanking_phase_ns = (int32_t)(phase * 1000.0 / d->spu);
}

/* Render the samples at the predicted active-picture position. Rows that
 * intersect a transport hole remain available to the usual concealment. */
static void coast_luma(cvbs_t *d, const cvbs_view_t *v, int first, int end)
{
    const double dx = d->std->act_us * d->spu / CVBS_W;
    const double active = d->std->act_us0 * d->spu + 0.5 * dx;
    const float gain = 219.0f / (d->depth_f > 12.0f ? d->depth_f : 12.0f);
    for (int y = first; y < end; y++) {
        double x = cvbs_gt(d, d->lam0 + d->std->first_active + y) + active;
        const double finish = x + (CVBS_W - 1) * dx + 3.0;
        if (x < (double)v->floor + 2.0 || finish >= (double)v->wr ||
            cvbs_in_hole(v, x - 2.0, finish)) continue;
        uint32_t *rgb = d->fb + y * CVBS_W;
        uint8_t *yuv = (uint8_t *)d->fb + y * CVBS_YUV_ROW;
        for (int i = 0; i < CVBS_W; i++, x += dx) {
            const uint64_t s = (uint64_t)(x + 0.5);
            const float luma = (cvbs_vget(d, v, s - 1) + 2.0f * cvbs_vget(d, v, s) +
                                cvbs_vget(d, v, s + 1)) * 0.25f;
            const int gray = clampi((int)(16.0f + (luma - d->black) * gain), 0, 255);
            if (d->yuv) {
                yuv[i] = (uint8_t)gray;
                yuv[CVBS_W + i] = 128;
            } else {
                const uint32_t full = (uint32_t)clampi((gray - 16) * 255 / 219, 0, 255);
                rgb[i] = 0xff000000u | (full * 0x010101u);
            }
        }
        d->row_ok[y] = 2; /* predicted geometry, excluded from clean-line history */
        d->mono_rows++;
    }
}

/* ---------------------------------------------------------------- one strip */

typedef struct {
    cvbs_t *d; const cvbs_view_t *v; int64_t lam_first; int r0;
    int gqy, gqc;                    /* weak_adapt grain filter scale (cvbs_grain_q), fixed per field: once per strip */
    const cvbs_cs_job_t *cs;         /* chroma_smooth of this strip, run in the render slices, 0 = off */
    /* render_live_slice: rows not taken yet, drawn rows dealt with, one hands over at a time, rows drawn */
    int rows, next, given, busy;
    uint8_t drawn[CVBS_H_MAX / CVBS_STRIPS];
} strip_job_t;

static void load_slice(int i0, int i1, int sl, void *ctx)
{
    strip_job_t *j = (strip_job_t *)ctx;
    for (int i = i0; i < i1; i++) cvbs_line_load(j->d, j->v, j->lam_first + i, &j->d->scr[sl & (NSL - 1)]);
}

/* Transmitters are AC coupled, so all levels drift by ~2 % of white along every field. One black level per strip
 * drew that as a brightness edge at the strip borders: the picture takes its black from each line instead
 * (average over ~BLACK_LINES), and its contrast from many fields (~DEPTH_LINES), fixed within a field. */
#define BLACK_LINES 16
#define DEPTH_LINES 1024
#define DEP_SLACK 1.0f                /* codes: a healthy sync keeps its plain average */
/* Sync damage (channel edge, overload, clicks) is one-sided: the deep lines still show the true depth. dep_hi follows
 * the 90 % quantile of the lines; what plain noise adds to a quantile is taken off (1.28 sigma of a difference of two
 * levels = 1.28 * |line-to-line change| / 0.8), so a clean or evenly noisy signal keeps its average. */
#define DEP_Q 0.9f
#define DEP_STEP 0.05f
#define DEP_NZ 1.6f
#define DEP_MAX_HZ 2.7e6f             /* a tip lost in noise also reads too deep: no correction beyond this (usual 2.3 MHz) */
#ifndef CUT_LINES
#define CUT_LINES 2100                /* 8 fields of NTSC without one sync pulse */
#endif
#ifndef SHIFT_LINES
#define SHIFT_LINES 8                 /* lines in a row before a new level is taken for a change of light */
#endif
#define MEAS_MAX 128                 /* lines measured per strip (a strip + comb look-ahead + 10) */
typedef struct {
    cvbs_t *d; const cvbs_view_t *v; int64_t lo;
    double win;
    double e[MEAS_MAX]; float tp[MEAS_MAX], bl[MEAS_MAX]; signed char st[MEAS_MAX];   /* -1 in a hole, 0, 1 found, 2 at its own level */
    signed char cut[MEAS_MAX]; float pb[MEAS_MAX];
} meas_job_t;

static void meas_slice(int i0, int i1, int sl, void *ctx)
{
    meas_job_t *j = (meas_job_t *)ctx;
    cvbs_t *d = j->d;
    for (int i = i0; i < i1; i++) {
        double pred = cvbs_gt(d, j->lo + i);
        j->cut[i] = 0;
        if (cvbs_in_hole(j->v, pred - 2.0 * d->spu, pred + 10.0 * d->spu)) { j->st[i] = -1; continue; }
        j->st[i] = (signed char)cvbs_measure(d, j->v, pred, j->win, &j->e[i], &j->tp[i], &j->bl[i],
                                             d->scr[sl & (NSL - 1)].fm);
        if (j->st[i] != 1) j->cut[i] = (signed char)cvbs_porch(d, j->v, pred, &j->pb[i], d->scr[sl & (NSL - 1)].raw);
    }
}

/* Lines found only at their own level count when most lines that the tracked level missed agree with the one before. */
static void meas_shifted(meas_job_t *j, int n, int allow)
{
    int missed = 0, agree = 0, prev = -1;
    for (int i = 0; i < n; i++) {
        missed += j->st[i] == 0 || j->st[i] == 2;
        if (j->st[i] != 2) continue;
        const double off = j->e[i] - cvbs_gt(j->d, j->lo + i);
        agree += m_fabs(off) < 0.3 * j->d->spu && prev >= 0 && m_fabsf(j->tp[i] - j->tp[prev]) < 0.15f * j->d->sync_h;
        prev = i;
    }
    const signed char found = allow && agree >= 4 && agree * 2 >= missed;
    for (int i = 0; i < n; i++) if (j->st[i] == 2) j->st[i] = found;
}

/* Lines without a sync pulse are kept on the line grid when most of them have a flat porch at one new level. */
static void meas_cut(meas_job_t *j, int n, int allow)
{
    int missed = 0, agree = 0, prev = -1;
    for (int i = 0; i < n; i++) {
        missed += j->st[i] == 0;
        if (j->st[i] != 0 || !j->cut[i]) continue;
        agree += prev >= 0 && m_fabsf(j->pb[i] - j->pb[prev]) < 0.15f * j->d->sync_h;
        prev = i;
    }
    const int keep = allow && agree >= 4 && agree * 3 >= missed * 2 && j->d->cut_run < CUT_LINES;
    for (int i = 0; i < n; i++) {
        j->cut[i] = keep && j->st[i] == 0 && j->cut[i];
        if (!j->cut[i]) continue;
        j->st[i] = 1;
        j->e[i] = cvbs_gt(j->d, j->lo + i);
        j->bl[i] = j->pb[i];
        j->tp[i] = j->pb[i] - j->d->sync_h;
    }
}

static void render_slice(int i0, int i1, int sl, void *ctx)
{
    strip_job_t *j = (strip_job_t *)ctx;
    cvbs_t *d = j->d;
    for (int i = i0; i < i1; i++) {
        int r = j->r0 + i;
        int64_t lam = row_lam(d, r);
        const cvbs_aline_t *a = &d->al[lam & (NAL - 1)];
        if (a->lam == lam && a->ok && d->yuv) {
            uint8_t *row = (uint8_t *)d->fb + r * CVBS_YUV_ROW;
            cvbs_line_render_yuv(d, lam, &d->rowc[r], &d->scr[sl & (NSL - 1)], row);
            if (d->grain_prev && (d->wa & WA_GRAIN)) {
                cvbs_grain_row_t(row, d->grain_prev + r * CVBS_YUV_ROW, j->gqy, j->gqc);
            } else if (d->grain_prev) {
                cvbs_grain_row(row, d->grain_prev + r * CVBS_YUV_ROW);
            }
            d->row_ok[r] = 1;
        } else if (a->lam == lam && a->ok) {
            const int p = d->par & 1;
            cvbs_line_render(d, lam, &d->rowc[r], &d->scr[sl & (NSL - 1)], d->fb + r * CVBS_W,
                             d->cfg.no_tnr ? 0 : d->yh[p] + r * CVBS_W, d->yh_ok[p]);
            d->row_ok[r] = 1;
        } else {
            d->row_ok[r] = 0;
        }
        if (j->cs && i > i0) cvbs_cs_stage(d, j->cs, j->r0 + i0, j->r0 + i1, r - 1);   /* row r - 1's neighbours final */
    }
    if (j->cs && i1 > i0) cvbs_cs_stage(d, j->cs, j->r0 + i0, j->r0 + i1, j->r0 + i1 - 1);
}

/* Rows [r0 + given ..) that are drawn without a gap go to cfg.rows_done, with chroma_smooth two rows later (each waits
 * for its neighbours). A thread that finds another one here leaves its row to it: that one looks again after it has let
 * go. A lost row stays undrawn, so nothing after it goes out. */
static void hand_over(strip_job_t *j)
{
    for (;;) {
        const int given = __atomic_load_n(&j->given, __ATOMIC_SEQ_CST);
        int n = given;
        while (n < j->rows && __atomic_load_n(&j->drawn[n], __ATOMIC_SEQ_CST)) n++;
        if (n == given || __atomic_exchange_n(&j->busy, 1, __ATOMIC_SEQ_CST)) return;
        if (n > j->given) {
            const int final = j->cs ? cvbs_cs_live(j->d, j->cs, j->given, n) : n;
            if (final) j->d->cfg.rows_done(j->r0 + final);
            __atomic_store_n(&j->given, n, __ATOMIC_SEQ_CST);
        }
        __atomic_store_n(&j->busy, 0, __ATOMIC_SEQ_CST);
    }
}

/* The last strip with cfg.rows_done: the threads take its rows in order, one at a time, instead of a third each, so the
 * rows are finished from the top down and the display can scale them meanwhile. The bytes are those of render_slice. */
static void render_live_slice(int i0, int i1, int sl, void *ctx)
{
    strip_job_t *j = (strip_job_t *)ctx;
    (void)i0; (void)i1;
    for (int i; (i = __atomic_fetch_add(&j->next, 1, __ATOMIC_RELAXED)) < j->rows;) {
        render_slice(i, i + 1, sl, ctx);
        if (j->d->row_ok[j->r0 + i] != 1) continue;
        __atomic_store_n(&j->drawn[i], 1, __ATOMIC_SEQ_CST);
        hand_over(j);
    }
}

static void run_slices(cvbs_t *d, int n, cvbs_slice_fn fn, void *ctx)
{
    if (d->cfg.parfor && n >= 8) d->cfg.parfor(n, fn, ctx);
    else fn(0, n, 0, ctx);
}

/* Weak NTSC can lose the broad tips while the end of vertical blanking
 * remains visible. Require a bounded dark interval, then picture and a
 * back-porch transition on the proposed H grid in both fields. */
static int blanking_end(const cvbs_t *d, const cvbs_view_t *v, int64_t line)
{
    const double t = cvbs_gt(d, line) + d->raw_blanking_phase;
    const double a = t - 32 * d->gb, b = t + 8 * d->gb;
    if (a < (double)v->floor || b > (double)v->wr || cvbs_in_hole(v, a, b)) return 0;
    float dark = 0, before = 0, rise = 0, first = 0, last = 0;
    /* Reject most locations after sampling only the two boundary lines. */
    for (int k = 0; k < 30; k++) {
        const int i = k == 0 ? -1 : k == 1 ? 0 :
                      k < 8 ? k - 34 : k < 23 ? k - 24 : k - 22;
        const double x = t + i * d->gb;
        int sum = 0;
        for (int j = 0; j < 64; j++)
            sum += cvbs_vget(d, v, (uint64_t)(x + (0.18 + 0.012 * j) * d->gb));
        const float level = sum / 64.0f;
        if (i < -16) before += level;
        else if (i < 0) {
            dark += level;
            if (i == -1) last = level;
        } else {
            if (!i) {
                first = level;
                if (first - last <= 0.35f * d->sync_h) return 0;
            }
            if (i && level < dark / 16 + 0.30f * d->sync_h) return 0;
            for (int j = 0; j < 16; j++) {
                const double u = x + (5.0 + j * 0.2) * d->spu;
                rise += cvbs_vget(d, v, (uint64_t)(u + 7 * d->spu)) -
                        cvbs_vget(d, v, (uint64_t)u);
            }
        }
    }
    return dark / 16 < d->blank + 0.15f * d->sync_h &&
           before / 6 - dark / 16 > 0.10f * d->sync_h &&
           first > dark / 16 + 0.30f * d->sync_h && rise / 128 > 0.30f * d->sync_h;
}

/* After a gap of whole lines every H edge still fits and only the picture is shifted. V_MISS fields in a row
 * without a V-sync in its place trigger a wider search on the existing H grid.
 * Require a second VBI one field earlier before moving the origin. */
#define V_MISS 4
static void vsync_search(cvbs_t *d, const cvbs_view_t *v, int coast)
{
    if (d->v_miss < V_MISS) d->v_miss++;
    if (d->v_miss < V_MISS) return;
    if (coast) d->v_miss = 0;
    const int fl = d->std->field_lines, bn = d->std->broad_n;
    const int j = 2 * d->std->vs_line + bn + 8;
    int64_t nl, previous;
    int np, previous_par, period = 0;
    const int cadence_locked = d->v_matches == 2;
    /* A fade can shift signal levels relative to the learned midpoint.
     * Both VBI detections must agree at the same threshold. */
    const float levels[] = {0.50f, 0.375f, 0.625f, 0.25f};
    const int tries = coast == VSYNC_RAW_BLANKING ? 4 : 1;
    int confirmed = 0;
    for (int i = 0; i < tries; i++) {
        if (!cvbs_vsync_at_level(d, v, d->lam0, j - 2 * fl - 2 * bn - 10, j, j,
                                coast, levels[i], &nl, &np)) continue;
        const int prior = 2 * (d->std->vs_line - fl) - np;
        if (!cvbs_vsync_at_level(d, v, nl, prior - 5, prior + bn + 5, prior,
                                coast, levels[i], &previous, &previous_par)) continue;
        period = 2 * (int)(nl - previous) + previous_par - np;
        if (period < 2 * fl - 2 || period > 2 * fl + 4) continue;
        if (cadence_locked && (period != d->v_period ||
                              (np != previous_par) != (d->il_score >= 2))) continue;
        confirmed = 1;
        break;
    }
    if (!confirmed && coast == VSYNC_RAW_BLANKING && cadence_locked && d->v_period == 525 &&
        d->std->id == CVBS_NTSC && d->il_score >= 2 && d->sync_h > 0) {
        /* First picture line is 22 lines after the NTSC field origin
         * on this source. Alternating 262/263 steps determine parity. */
        for (int i = 0; i <= fl && !confirmed; i++) {
            const int64_t edge = d->lam0 + 22 - i;
            if (!blanking_end(d, v, edge)) continue;
            for (int p = 0; p < 2; p++) {
                if (!blanking_end(d, v, edge - fl - p)) continue;
                nl = edge - 22;
                np = p;
                previous_par = p ^ 1;
                period = 525;
                confirmed = 1;
                break;
            }
        }
    }
    if (!confirmed) return;
    const int interlaced = np != previous_par;
    if (nl < d->lam0 - fl / 2) {
        /* The last confirmed VBI is from the previous field. Project its
         * successor so the renderer does not replay an old field. */
        const int next = interlaced ? np ^ 1 : np;
        nl += (period - np + next) / 2;
        np = next;
    }
    if (coast == VSYNC_RAW_BLANKING) {
        d->ga += d->raw_blanking_phase;
        d->blanking_phase_ns = d->blanking_delta_ns =
            (int32_t)(d->raw_blanking_phase * 1000.0 / d->spu);
        d->blanking_corrections++;
        d->raw_blanking_votes = d->blanking_votes = d->blanking_strong_votes = 0;
        d->eh_n = d->eh_w = 0;
    } else if (nl == d->lam0 && np == d->par) return;

    d->vertical_shift_lines = (int32_t)(nl - d->lam0);
    d->vertical_realigns++;
    d->st.vsync_fix++;
    d->lam0 = nl;
    d->par = np;
    if (!cadence_locked) {
        d->il_score = interlaced ? 2 : 0;
        d->step[0] = (period + interlaced) / 2;
        d->step[1] = (period - interlaced) / 2;
        d->v_period = period;
        d->v_matches = 1;
    }
    d->v_miss = d->vs_prev_ok = 0;
    d->hist_n = 0;
    d->yh_ok[0] = d->yh_ok[1] = 0;
    d->color_on = 0;
    m_zero(d->held, sizeof d->held);
    drop_lines(d);
}

/* V-sync of the field being built (its VBI precedes strip 0). */
void cvbs_vsync_check(cvbs_t *d, const cvbs_view_t *v)
{
    const int jexp = 2 * d->std->vs_line - d->par, bn = d->std->broad_n;
    int64_t nl;
    int np;
    if (d->previous_h_edges * 5 < d->rows * 2) {
        d->vs_prev_ok = 0;
        /* Search on the independently confirmed H phase. Require VBI
         * evidence in two fields, including the NTSC blanking fallback. */
        if (d->raw_blanking_votes == 2 && d->v_matches == 2 &&
            d->lam0 > d->raw_blanking_field &&
            d->lam0 - d->raw_blanking_field <= d->std->field_lines + 2) {
            vsync_search(d, v, VSYNC_RAW_BLANKING);
        } else if (d->blanking_strong_votes == 3 && d->lam0 > d->blanking_field &&
            d->lam0 - d->blanking_field <= d->std->field_lines + 2)
            vsync_search(d, v, VSYNC_BLANKING);
        return;
    }
    /* field_advance already synthesized this field. A bad VBI must
     * neither change the learned cadence nor feed back a bogus parity. */
    const int locked = d->v_matches == 2;
    const int radius = locked ? 3 : 8;
    if (!cvbs_vsync(d, v, d->lam0, jexp - radius - 1, jexp + bn + radius, jexp, 0, &nl, &np)) {
        d->vs_prev_ok = 0;
        if (!locked) d->v_matches = 0;
        vsync_search(d, v, VSYNC_GRID);
        return;
    }
    if (locked) {
        /* Half-line glitches within the window cannot change field length.
         * Only a whole-line correction with the predicted parity is usable. */
        if (np != d->par) {
            vsync_search(d, v, VSYNC_GRID);
            return;
        }
        if (nl != d->lam0) d->st.vsync_fix++;
        d->lam0 = nl;
        d->v_miss = 0;
        return;
    }
    d->v_miss = 0;
    if (d->vs_prev_ok && (nl - d->lam0 > 2 || d->lam0 - nl > 2)) {
        d->vs_prev_ok = d->v_matches = 0;
        return;
    }
    if (nl != d->lam0 || np != d->par) d->st.vsync_fix++;
    if (d->vs_prev_ok) {
        int stp = (int)(nl - d->vs_prev_lam0), fl = d->std->field_lines;
        int half = 2 * stp + d->vs_prev_par - np;
        if (half >= 2 * fl - 2 && half <= 2 * fl + 4) {
            d->v_matches = (half == d->v_period) ? d->v_matches + 1 : 1;
            d->v_period = half;
        } else d->v_matches = 0;
        if (stp >= fl - 1 && stp <= fl + 2) {
            d->step[d->vs_prev_par] = stp;
            d->il_score = np != d->vs_prev_par ? (d->il_score + 2 > 8 ? 8 : d->il_score + 2)
                                               : (d->il_score > 0 ? d->il_score - 1 : 0);
            if (d->il_score < 2) d->step[np] = stp;
        }
    }
    d->lam0 = nl;
    d->par = np;
    d->vs_prev_ok = 1;
    d->vs_prev_lam0 = nl;
    d->vs_prev_par = np;
}

static void render_tracked_strip(cvbs_t *d, const cvbs_view_t *v, int r0, int r1, int cd)
{
    /* render: load the strip's lines (parallel), burst PLL per row (sequential), rows (parallel) */
    strip_job_t job = { d, v, row_lam(d, r0) - cd, r0, 256, 256, 0, r1 - r0, 0, 0, 0, { 0 } };
    cvbs_cs_job_t csj;
    PROF_T(tl);
    cvbs_line_grid(d);
    run_slices(d, (r1 - r0) + 2 * cd, load_slice, &job);
    PROF_ADD(3, tl);
    PROF_T(tr);
    for (int r = r0; r < r1; r++) {
        int64_t lam = row_lam(d, r);
        const cvbs_aline_t *a = &d->al[lam & (NAL - 1)];
        if (a->lam == lam && a->ok) d->stray += ((float)(a->stray < 8 ? a->stray : 8) - d->stray) * (1.0f / 32);
        if (a->lam == lam && a->ok) { d->clk_n += (uint32_t)a->nclk; d->clk_s += (uint32_t)a->nin; }
        if ((d->wa || d->cs) && a->lam == lam && a->ok && !d->lost[lam & (NAL - 1)]) {
            /* picture noise from the porch (no picture there, so no motion and no detail): an FM click is capped */
            const float v = a->nzy < 3.0f * d->nz + 0.5f ? a->nzy : 3.0f * d->nz + 0.5f;
            d->nz += (v - d->nz) * (1.0f / 32);
        }
        d->rowc[r].blank = d->black_at[lam & (NAL - 1)];
        cvbs_line_chroma_ref(d, lam, &d->rowc[r]);
    }
    for (int k = 1; k <= cd; k++) cvbs_line_flag_ahead(d, row_lam(d, r1 - 1) + k);   /* the comb look-ahead lines */
    d->grain_prev = 0;                               /* HYBRID grain filter: the last field of this parity */
    for (int k = 1; k <= 2 && d->yuv && !d->cfg.no_tnr && d->yh_ok[d->par & 1]; k++) {
        int p;
        const uint32_t *f = cvbs_hist_k(d, k, &p);
        if (f && (d->il_score < 2 || p == d->par)) { d->grain_prev = (const uint8_t *)f; break; }
    }
    d->spike_prev = 0;                               /* despiker persistence gate: need a valid same-parity field */
    for (int k = 1; k <= 2 && d->cfg.despike && d->st.fields >= 3 && d->yh_ok[d->par & 1]; k++) {
        int p;
        const uint32_t *f = cvbs_hist_k(d, k, &p);
        if (f && p == d->par) { d->spike_prev = f; break; }
    }
    if (d->grain_prev && (d->wa & WA_GRAIN)) cvbs_grain_q(d, &job.gqy, &job.gqc);
    if (d->cs && d->yuv) { cvbs_cs_begin(d, r0, r1, &csj); job.cs = &csj; }   /* chroma_smooth in the render slices */
    const int live = d->cfg.rows_done && d->yuv && r1 == d->rows && r1 - r0 <= (int)sizeof job.drawn;
    run_slices(d, r1 - r0, live ? render_live_slice : render_slice, &job);
    if (job.cs) cvbs_cs_finish(d, &csj);
    PROF_ADD(4, tr);
}

void cvbs_step(cvbs_t *d, const cvbs_view_t *v, cvbs_out_t *o)
{
    m_zero(o, sizeof *o);
    if (d->adv_pending) { field_advance(d); d->adv_pending = 0; }
    if (!d->have_grid) {
        if (v->wr < d->need) return;
        const int carried = d->carry != 0.0 ? cvbs_carry_on(d, v) : 0;
        if (carried < 0) return;
        if (!carried && cvbs_acquire(d, v, 0) != CVBS_ACQUIRE_LOCKED) {
            o->err = d->st.std ? CVBS_E_NOVSYNC : CVBS_E_NOSIG;
            d->need = v->wr + (uint64_t)(0.016 * d->cfg.fs);   /* no signal: a try costs ~4 ms on the A55 */
            return;
        }
    }
    const cvbs_std_t *S = d->std;
    const int cd = S->comb_d;

    /* more than one whole field behind (start-up, stall): skip to the newest field that is not yet complete */
    if (d->strip == 0) {
        for (int g = 0; g < 8; g++) {
            int64_t nl = d->lam0 + d->step[d->par];
            if (cvbs_gt(d, nl + S->first_active + d->rows - 1 + cd) + 1.03 * d->gb > (double)v->wr) break;
            field_advance(d);
            d->st.late++;
        }
        /* Do not mark a VBI missing while its samples are still in flight. */
        if (v->wr < strip_need(d, 0)) return;
        if (!d->vs_done) {
            PROF_T(tv);
            cvbs_vsync_check(d, v);
            PROF_ADD(0, tv);
            d->vs_done = 1;
        }
    }
    const int k = d->strip;
    int r0, r1;
    strip_rows(d, k, &r0, &r1);
    if (v->wr < strip_need(d, k)) return;
    double first = cvbs_gt(d, row_lam(d, r0) - cd - 1);
    if (first < (double)v->floor || (double)v->wr - first > 0.9 * (double)v->mask) {
        cvbs_reset(d);
        d->reset_reason = CVBS_RESET_RING;
        o->err = CVBS_E_LATE;
        d->st.late++;
        d->need = v->wr;
        return;
    }

    /* H edges of the strip's lines -> grid; levels */
    int64_t lo = row_lam(d, r0) - (k == 0 ? 10 : 1), hi = row_lam(d, r1 - 1) + cd;
    if (lo < d->lam_meas) lo = d->lam_meas;

    int tried = 0, found = 0;
    int64_t last = d->last_h;
    PROF_T(tm);
    if (hi - lo + 1 > MEAS_MAX) lo = hi + 1 - MEAS_MAX;
    meas_job_t mj;                                       /* no initializer: the daemon has no memset */
    const int recovering = lo - d->last_h >= 64;
    if (recovering && !d->stable_clock_used && d->clock_anchor_count >= 32) {
        d->ga = cvbs_gt(d, lo);
        d->gl = lo;
        d->gb = d->trusted_period;
        d->stable_clock_used = 1;
    }
    mj.d = d; mj.v = v; mj.lo = lo;
    mj.win = (recovering ? 3.0 : 1.0) * d->spu;
    run_slices(d, (int)(hi - lo + 1), meas_slice, &mj);    /* measure in parallel, feed the grid in order */
    meas_shifted(&mj, (int)(hi - lo + 1), !recovering || d->locked);
    meas_cut(&mj, (int)(hi - lo + 1), d->locked);
    /* A few false pulses must not steer the flywheel or extend its timeout. */
    float errors[MEAS_MAX];
    for (int i = 0; i <= hi - lo; i++) {
        if (mj.st[i] < 0) continue;
        tried++;
        if (!mj.st[i]) continue;
        if (recovering) errors[found] = (float)(mj.e[i] - cvbs_gt(d, lo + i));
        found++;
    }
    const int track = recovering ? cvbs_grid_resume(d, errors, found, tried)
                                 : found >= 3 && found * 6 >= tried;
    if (recovering)
        d->resume.missing_ms = (uint32_t)((lo - d->last_h) * d->gb /
                                         (d->spu * 1000.0));
    /* Keep the old grid while independent 27 ms windows are checked for a
     * replacement. Nearby coherent pulses still take the fast phase path. */
    if (!track && k == 0 && hi - d->last_h >= 2 * S->field_lines) {
        if (!d->probe_wr || v->wr - d->probe_wr >= (uint64_t)(0.027 * d->cfg.fs)) {
            d->probe_wr = v->wr;
            const int result = cvbs_acquire(d, v, 1);
            if (result == CVBS_ACQUIRE_FAILED) d->probe_votes = 0;
            if (result == CVBS_ACQUIRE_LOCKED) {
                o->locked = 1;
                o->err = CVBS_E_SLIP;
                return; /* Start at strip zero of the new field on the next step. */
            }
        }
    }
    if (track) {
        d->stable_clock_used = 0;
        /* Sparse tracking can coexist with a misplaced grid. Clear the
         * blanking evidence only when this strip has broad H coverage. */
        if (tried >= 12 && found * 4 >= tried * 3) {
            d->blanking_votes = d->blanking_strong_votes = 0;
            d->blanking_pending = 0.0;
        }
        d->locked = 1;
        d->probe_votes = 0;
    } else if (hi - d->last_h >= 2000) {
        d->locked = 0;
    }
    found = 0;
    int edges = 0;
    for (int64_t lam = lo; lam <= hi; lam++) {
        const int i = (int)(lam - lo);
        const int valid = mj.st[i] == 1 &&
            (!recovering || (track && m_fabs(mj.e[i] - cvbs_gt(d, lam)) <= d->spu));
        d->lost[lam & (NAL - 1)] = !valid;
        d->black_at[lam & (NAL - 1)] = d->black;
        if (!valid) continue;
        if (lam >= row_lam(d, 0) && lam < row_lam(d, d->rows))
            d->active_h_edges++;
        if (mj.cut[i]) d->cut_run++;
        else { d->cut_run = 0; cvbs_grid_add(d, lam, mj.e[i]); edges++; }
        last = lam;
        /* The porch and tip are already medians. Reject large, isolated
         * shifts and slew the black reference from the first valid line.
         * Many lines in a row at one new level are a change of light: follow them faster. */
        const float delta = mj.bl[i] - d->blank;
        const int shifted = m_fabsf(delta) > 0.30f * d->sync_h;
        if (!shifted) d->shift_run = 0;
        else if (d->shift_run && m_fabsf(mj.bl[i] - d->shift_at) < 0.15f * d->sync_h) d->shift_run++;
        else d->shift_run = 1;
        d->shift_at = mj.bl[i];
        if (!shifted || d->shift_run >= SHIFT_LINES) {
            const float rate = shifted ? 1.0f / BLACK_LINES : 1.0f / 64;
            d->blank += delta * rate;
            d->tip += (mj.tp[i] - d->tip) * rate;
            d->sync_h = d->blank - d->tip;
            d->black += (mj.bl[i] - d->black) * (1.0f / BLACK_LINES);
            d->black_at[lam & (NAL - 1)] = d->black;
            const float dep = mj.bl[i] - mj.tp[i], bd = mj.bl[i] - d->bl_prev;
            d->depth += (dep - d->depth) * (1.0f / DEPTH_LINES);
            d->dep_hi += dep > d->dep_hi ? DEP_Q * DEP_STEP : -(1.0f - DEP_Q) * DEP_STEP;
            d->bl_nz += (m_fabsf(bd) - d->bl_nz) * (1.0f / DEPTH_LINES);
            d->bl_prev = mj.bl[i];
        }
        found++;
    }
    if (hi + 1 > d->lam_meas) d->lam_meas = hi + 1;
    PROF_ADD(1, tm);
    PROF_T(tf);
    /* Keep the normal fit while tracking. Recovery uses the retained clock. Only for new edges: each fit moves the period,
     * so with the lines of meas_cut alone the old edges bent the grid by 2 us in a bright field. */
    if (!recovering && edges >= 3) cvbs_grid_fit(d);
    PROF_ADD(2, tf);
    if (k == 0) {
        float hi_dep = d->dep_hi - DEP_NZ * d->bl_nz - DEP_SLACK;
        const float most = DEP_MAX_HZ * 256.0f / (float)d->cfg.fs;
        if (hi_dep > most) hi_dep = most;
        d->depth_f = (hi_dep > d->depth && !(d->cfg.old_way & CVBS_OLD_DEPTH) ? hi_dep : d->depth) * d->pw;
    }
    if (k == 0) d->nz_f = d->nz;
    o->err = CVBS_OK;
    if (tried >= 8) {
        if (found * 10 < tried * 4) { d->weak++; o->err = CVBS_E_WEAK; d->st.weak++; }
        else d->weak = 0;

    } else if (tried < (r1 - r0) / 3) {
        o->err = CVBS_E_HOLE;
    }
    /* Half a line off, the grid still meets the 5 or 6 equalizing pulses of every field: a few edges are no lock.
     * A weak picture has more: 20 of 60 lines and up in recordings at -61 dB. */
    if (found * 6 >= tried) d->last_h = last;

    if (!track && recovering) {
        d->st.color = d->color_on = 0;
        coast_luma(d, v, r0, r1);
    } else {
        render_tracked_strip(d, v, r0, r1, cd);
    }
    PROF_T(tc);
    hold_lost_lines(d, r0, r1);
    PROF_ADD(5, tc);
    o->rows_from = r0;
    o->rows_to = r1;
    o->locked = d->locked;
    d->st.strips++;
    d->strip = k + 1;
    if (d->strip == d->n_str) {
        /* A dark patch can dominate a strip, especially when the V origin
         * is wrong. Vote once with lines distributed over the whole field. */
        if (d->mono_rows && d->active_h_edges * 4 < d->rows * 3)
            cvbs_coast_blanking(d, v, 0, d->rows);
        close_field(d, o);
        o->rows_from = r0;
    }
}
