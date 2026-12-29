/* SPDX-License-Identifier: GPL-3.0-or-later */
/* cvbs_int.h - decoder internals shared by the cvbs_*.c files (not for the daemon). */
#ifndef CVBS_INT_H
#define CVBS_INT_H

#include "cvbs.h"

#ifdef CVBS_DEBUG
#include <stdio.h>
#define DBG(...) fprintf(stderr, __VA_ARGS__)
#else
#define DBG(...) ((void)0)
#endif
#ifdef CVBS_PROF
#include <time.h>
extern double cvbs_prof[8];
static inline double prof_now(void) { struct timespec t; clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
#define PROF_T(v) double v = prof_now()
#define PROF_ADD(i, v) (cvbs_prof[i] += prof_now() - (v))
#else
#define PROF_T(v) ((void)0)
#define PROF_ADD(i, v) ((void)0)
#endif

#define ACQ_MAX  (1u << 19)          /* acquisition window, samples */
#define EH_N     256                 /* H-edge history (grid fit) */
#define LRAW     1100                /* input samples of one line (15.36 MSPS: ~920 incl. taps) */
#define NAL      128                 /* aligned line slots: a whole strip + comb neighbours (power of two) */
#define NSL      4                   /* max parallel slices */
#define SP       64                  /* interpolation phases */
#define ST       8                   /* interpolation taps */
#define XB       64                  /* pixels kept before the active window (the burst runs through the chroma path) */
#define PXO      (XB + 4)            /* index of pixel 0 in px[] (4 more for the filters) */
#define PX_N     (PXO + CVBS_W + 8)  /* line on the 640-px grid: px[PXO + x], x = -XB-4 .. 647 */
#define PX_PAD   8                   /* zeros after a line: the renderer's last vector reads them, no result uses them */

typedef struct {
    float   px[PX_N + PX_PAD];       /* composite on the line-locked pixel grid (same offset from the H edge on all lines) */
#if defined(__aarch64__)
    uint16_t hx[PX_N + PX_PAD];      /* the same in IEEE half precision: the renderer (cfg.fp16) reads each line three times */
#endif
    float   bre, bim;                /* burst phasor (absolute carrier phase) */
    float   porch_amp;               /* post-burst subcarrier amplitude */
    float   nre, nim;                /* post-burst phasor, like bre / bim */
    float   cth, sth;                /* cos / sin of the carrier phase of pixel 0 */
    int64_t lam;                     /* line index, INT64_MIN = empty */
    int     ok;                      /* 0 = in a hole / not available */
    int     dead;                    /* not ok because it was received, but holds no signal */
    int     bbad;                    /* lone burst outlier (cvbs_line_chroma_ref): chroma muted, out of the comb */
    int   beat0, beat1;              /* pixels [beat0, beat1) broken by a DC jump of the receiver, none: equal */
    int   stray;                     /* phase jumps outside [beat0, beat1) */
    int   nclk, nin;               /* FM clicks removed / input samples (noise telemetry) */
    float nzy;                     /* weak_adapt / chroma_smooth: mean |px - pedestal| on the porch after the burst */
} cvbs_aline_t;

#define AE_BINS 64
typedef struct {                     /* per-slice line scratch */
    float    raw[LRAW];
    int8_t   fm[LRAW];
    int16_t  iq[2][LRAW];
    uint16_t hraw[LRAW + 8];   /* half-precision input (cfg.fp16 load path) */
    uint16_t hln[PX_N + PX_PAD];    /* a despiked line in half precision */
    uint32_t ae_hist[AE_BINS]; /* per-slice active luma histogram, 1/31 of white per bin (up to 2x white) */
} cvbs_scr_t;

typedef struct { float rre, rim, gu, gv, blank; int color; } cvbs_rowc_t;

/* cfg.sideband: 1 / (colour gain of channel + FM detector) against the distance |f| of the carrier from the channel
 * centre, in FM codes (fs / 256 = 60 kHz) as the lines hold it: min(max(lo, a + b |f|), c + d |f|). Both chroma
 * sidebands pass near the centre (lo), one of them is outside the +-5 MHz channel from about 1.9 MHz on (c, d). */
typedef struct { float lo, a, b, c, d; } cvbs_sbc_t;
static const cvbs_sbc_t CVBS_SBC[5] = {
    { 1.0f, 1.0f, 0.0f, 1.0f, 0.0f },                 /* off: 1 everywhere, bit-identical output */
    { 1.34f, 0.53f, 0.0465f, 2.47f, -0.0165f },       /* CP: [1 1] / 2 before the detector weakens a sideband pair */
    { 1.03f, -0.11f, 0.066f, 2.10f, -0.003f },        /* A55: 9-tap 6 MHz filter, flat over the channel */
    { 0.775f, 0.57f, 0.0138f, 0.75f, 0.009f },        /* A55 relative to CP: QUAD colours as strong as DUAL at every luma */
    { 0.70f, 1.53f, -0.029f, 1.06f, 0.0f },           /* 20 MHz made to look like 10 MHz (A55): the gain of the 10 MHz channel over
                                                       * that of 20 MHz with its pair average, from the measured filter curve */
};
static inline float cvbs_sbc_inv(const cvbs_sbc_t *t, float f)
{
    float x = f < 0.0f ? -f : f, r = t->a + t->b * x, h = t->c + t->d * x;
    if (r < t->lo) r = t->lo;
    return r < h ? r : h;
}

struct cvbs {
    cvbs_cfg_t        cfg;
    const cvbs_std_t *std;
    double  spu, L_nom;

    /* line grid: t(lam) = ga + gb * (lam - gl), absolute samples */
    double  ga, gb;
    int64_t gl;
    int64_t eh_lam[EH_N];
    double  eh_t[EH_N];
    int     eh_n, eh_w;
    int64_t lam_meas;                /* lines < lam_meas already measured */

    /* field */
    int     have_grid;               /* grid + field origin valid (flywheel runs) */
    int     locked;                  /* edges agree with the grid */
    int64_t lam0;                    /* line index of field line 0 of the field being built */
    int     par, il_score, vs_prev_ok, vs_prev_par;
    int64_t vs_prev_lam0, last_h;
    int v_matches, v_period;   /* half-lines between measured V pulses */
    int v_miss;                /* fields in a row without a V-sync where it belongs */
    uint8_t lost[NAL];         /* indexed by absolute line modulo NAL */
    uint8_t held[2][CVBS_H_MAX];
    int     step[2];                 /* learned field step after a par 0 / par 1 field */
    int     strip, weak, vs_done, adv_pending;
    int     active_h_edges;
    uint64_t need;

    /* levels (codes, polarity applied) */
    float   tip, blank, sync_h;     /* slow averages: slicing, clip limits, telemetry */
    int     cut_run;                 /* lines since the last sync pulse, all kept by their back porch */
    float   shift_at; int shift_run; /* lines in a row at one level far from `blank`, and that level */
    float   black, black_at[NAL];   /* picture black: follows the level drift along a field, one value per line */
    float   depth, depth_f;         /* picture contrast: sync depth averaged over fields / used for this field */
    float   ae_black, ae_gain;      /* OpenGoggles 32-bin p2/p98 auto-level black offset & gain */
    float   dep_hi;                 /* 90 % quantile of the lines' sync depth: damage only makes a sync shallower */
    float   bl_prev, bl_nz;         /* back porch of the line before, mean |change| from line to line (the levels' own noise) */
    float   pw;                     /* peak-white guard: >= 1, times the sync depth */

    /* chroma */
    double  wsc;                     /* carrier, rad per input sample */
    float   ref_re, ref_im, ref_mag; /* smoothed burst phasor, smoothed |burst| */
    float   porch_amp;              /* matching noise reference */
    int     color_on;
    uint32_t clk_n, clk_s;           /* clicks / samples in the current field */
    int     burst_rej;               /* bursts skipped in a row as outliers */
    float   pal_pol;                 /* PAL V-switch polarity vs line number (EMA of +-1) */
    float   agree, agree_n;          /* share of lines whose burst / post-burst phase is that of the line comb_d before */

    cvbs_aline_t al[NAL];
    float   sinc[SP][ST];             /* input -> pixel grid: low-pass interpolator */
    uint16_t sinch[SP][ST];           /* the same in IEEE half precision (cfg.fp16 load path) */
    float   bp[3];                    /* chroma band-pass on the pixel grid: centre, +-1, +-2 */
    float   mk[4];                    /* comb match: subcarrier notch, then 3-px mean (7 taps: centre .. +-3) */
    float   lo_c[PX_N], lo_s[PX_N];   /* cos / sin (dth * x), x = j - PXO: carrier phase past pixel 0 */
#if defined(__aarch64__)
    uint16_t lo_ch[PX_N], lo_sh[PX_N];   /* the same in IEEE half precision */
#endif
    double  pp, th0, dth, lo_gb;      /* pixel pitch (samples); carrier phase of pixel 0 past the H edge; per pixel;
                                         line length the tables were made for */
    int16_t sine[256];
    uint8_t sine_lo[64], sine_hi[64];
    cvbs_scr_t scr[NSL];              /* per-slice scratch */
    cvbs_rowc_t rowc[CVBS_H_MAX];     /* per-row chroma reference (sequential burst PLL) */

    /* output */
    int      rows;                   /* active rows of the current standard */
    uint32_t *fb;                                 /* current field: one of fbuf, rotating with hist */
    uint8_t  row_ok[CVBS_H_MAX];     /* 1 decoded, 2 concealed, 0 pending */
#define NHIST 4
    uint32_t fbuf[NHIST + 1][CVBS_W * CVBS_H_MAX]; /* the current field and the history, no copies */
    uint32_t *hist[NHIST], *spare;               /* presented fields, ring: hist[hh] newest; spare = evicted */
    int      hist_par[NHIST], hist_n, hh, out_par;
    int      pushed;                     /* the current field is already hist[hh] (closed, not advanced) */
    uint8_t  yh[2][CVBS_W * CVBS_H_MAX];  /* temporal NR: filtered luma (0..255) of the last field per parity */
    int      yh_ok[2];
    int      gap_cut;                    /* last concealment decision (gaps across strips) */
    int      yuv;                        /* fields hold YUV rows (cfg.preset == HYBRID) */
    const uint8_t *grain_prev;           /* HYBRID: last same-parity field for the grain filter, 0 = none */
    const uint32_t *spike_prev;          /* cfg.despike: last same-parity field (persistence gate), 0 = none */
    int      n_str, n_str_req;           /* strips per field: in use (fixed within a field) / asked for by cfg */
    int      gamma_on;                   /* gamma_lut is not the identity */
    int8_t   gamma_lut_v;                /* cfg.gamma the table was built for */
    uint8_t  gamma_lut[256];             /* HYBRID native rows: Y' = lut[Y] */
    /* weak-signal experiments (cfg.weak_adapt, cfg.chroma_smooth); untouched while both are 0 */
    int      wa, cs;                     /* sub-rules in use (WA_*, CS_*), 0 = off */
    float    stray;                      /* phase jumps a line outside the broken stretches, running mean */
    float    nz, nz_f;                   /* picture noise, porch mean |deviation| in codes: running / fixed per field */
    int64_t  cs_lam;                     /* chroma_smooth: line held in cs_last, INT64_MIN = none */
    uint8_t  cs_last[CVBS_YUV_ROW];      /* ... that row before smoothing (the last row of the previous strip) */
    int      cs_gkey;                    /* chroma_smooth CS_CORE: 1 + coring strength in 1/16 codes of cs_glut, 0 = none */
    int16_t  cs_glut[2017];              /* ... Q14 gain per cvbs_cs_gidx(|c|^2) (CS_GLUT entries) */
    uint8_t  cs_out[CVBS_H_MAX][CVBS_W] __attribute__((aligned(16)));   /* chroma_smooth: rows' Cb/Cr, then copied back */
    uint8_t  cs_st[CVBS_H_MAX];          /* ... per row of the strip: 0 pending, 1 in cs_out, 2 copied back (cvbs_cs_stage) */

    int8_t   acq[ACQ_MAX];
    uint32_t resets, vertical_realigns;
    int32_t vertical_shift_lines;
    cvbs_reset_reason_t reset_reason;
    cvbs_resume_t resume;
    cvbs_clock_fit_t clock_fit;
    uint64_t probe_wr;
    uint32_t probe_votes;
    double probe_anchor, probe_period, probe_vbi_at;
    int probe_std, mono_rows;
    double trusted_period, blanking_candidate, blanking_pending;
    int64_t blanking_field, raw_blanking_field;
    double raw_blanking_phase;
    int raw_blanking_votes;
    int previous_h_edges;
    int64_t trusted_fit_line;
    uint32_t clock_anchor_count, blanking_corrections;
    double carry;                    /* line period of the camera before cvbs_restart, until there is a grid again; 0: none */
    int stable_clock_used, blanking_votes, blanking_strong_votes;
    int32_t blanking_phase_ns, blanking_delta_ns;
    cvbs_stats_t st;
};

static inline float cvbs_vget(const cvbs_t *d, const cvbs_view_t *v, uint64_t s)
{
    int x = (int8_t)v->buf[s & v->mask];
    return (float)(d->cfg.invert ? -x : x);
}

/* cvbs_sync.c */
int    cvbs_in_hole(const cvbs_view_t *v, double s, double e);
double cvbs_gt(const cvbs_t *d, int64_t lam);
void   cvbs_grid_add(cvbs_t *d, int64_t lam, double t);
void   cvbs_grid_fit(cvbs_t *d);
void   cvbs_coast_blanking(cvbs_t *d, const cvbs_view_t *v, int first, int end);
int    cvbs_grid_resume(cvbs_t *d, float *errors, int n, int tried);
int    cvbs_porch(const cvbs_t *d, const cvbs_view_t *v, double pred, float *blank, float *x);
int    cvbs_measure(const cvbs_t *d, const cvbs_view_t *v, double pred, double win, double *edge, float *tip, float *blank,
                    int8_t *x);  /* x: LRAW scratch */
int    cvbs_kth_s8(const int8_t *a, int n, int k);           /* k-th smallest of n <= 160; a readable to the next 16 */
void   cvbs_vsync_check(cvbs_t *d, const cvbs_view_t *v);
enum { VSYNC_GRID, VSYNC_BLANKING, VSYNC_RAW_BLANKING };
int    cvbs_vsync_at_level(cvbs_t *d, const cvbs_view_t *v, int64_t lam0,
                          int jlo, int jhi, int jexp, int coast, float sync_level,
                          int64_t *lam0_new, int *par);
int    cvbs_vsync(cvbs_t *d, const cvbs_view_t *v, int64_t lam0, int jlo, int jhi, int jexp, int coast, int64_t *lam0_new, int *par);
enum { CVBS_ACQUIRE_FAILED, CVBS_ACQUIRE_PENDING, CVBS_ACQUIRE_LOCKED };
int    cvbs_acquire(cvbs_t *d, const cvbs_view_t *v, int probe);
int    cvbs_carry_on(cvbs_t *d, const cvbs_view_t *v);
void   cvbs_set_std(cvbs_t *d, const cvbs_std_t *s);

/* cvbs_line.c */
void   cvbs_line_init(cvbs_t *d);
void   cvbs_line_grid(cvbs_t *d);
void   cvbs_carrier_row(double dth, float *c, float *s);     /* cos / sin (dth * (j - PXO)), j = 0 .. PX_N - 1 */
void   cvbs_line_load(cvbs_t *d, const cvbs_view_t *v, int64_t lam, cvbs_scr_t *sc);
void   cvbs_line_chroma_ref(cvbs_t *d, int64_t lam, cvbs_rowc_t *rc);
void   cvbs_line_flag_ahead(cvbs_t *d, int64_t lam);
void   cvbs_line_render(const cvbs_t *d, int64_t lam, const cvbs_rowc_t *rc, cvbs_scr_t *sc, uint32_t *dst,
                        uint8_t *yh, int tnr);
int    cvbs_despike_line(const cvbs_t *d, int64_t lam, float blank, int color, const float *s, const float *u,
                         const float *w, cvbs_scr_t *sc, float *out);
void   cvbs_sharpen_chunk_f32(const float *y, float *Y, float thr, float k, float pmax);   /* test hook */

/* More stray jumps a line than this are noise, and its clicks look like broken stretches: the repair rests. A DC jump alone
 * leaves up to 1.6 (it can break a line in two places), noise 2.3 and more at 12 dB, 8 (the cap) at 10 dB and below. */
#define BEAT_NOISE 2.0f
#define BEAT_MAX 260                 /* samples: a longer broken stretch is a weak signal, not a DC jump */

/* Despiker (cfg.despike), thresholds as fractions of the picture span (blank .. white). */
#define DSP_MIN   0.14f              /* both notched line differences at least this large (~31 Y codes) ... */
#define DSP_AGREE 0.06f              /* ... and within this of each other (the lines above and below agree) */
#define DSP_RUN   4                  /* flagged pixels in a row, one sign: FM streaks are dashes, noise is not */
#define DSP_EXT   2                  /* corrected run widened by this much each side (soft dash ends) */
#define DSP_PREV  0.125f             /* persistence gate: the same outlier in the last same-parity field (output) */
#define DSP_OSD_HI 188               /* OSD stroke guard, BT.709 Y codes (as n3_scale_yuv.h): a bright pixel ... */
#define DSP_OSD_LO 80                /* ... with a dark one within +-3 px on the lines above or below */
/* Sharpness (cfg.sharpness): cored peaking, in BT.709 Y codes (219 = the picture span) */
#define SHARP_CORE 4.0f              /* |high-pass| up to this is noise (FM grain ~4 codes): left alone */
#define SHARP_PEAK 16.0f             /* largest overshoot added */

/* cvbs_field.c */
void   hold_lost_lines(cvbs_t *d, int r0, int r1);
void   cvbs_field_push(cvbs_t *d);
const uint32_t *cvbs_hist_k(const cvbs_t *d, int k, int *par);
void   cvbs_line_render_yuv(const cvbs_t *d, int64_t lam, const cvbs_rowc_t *rc, cvbs_scr_t *sc, uint8_t *dst);
void   cvbs_grain_row(uint8_t *cur, const uint8_t *prev);
void   cvbs_grain_row_ref(uint8_t *cur, const uint8_t *prev);
void   cvbs_conceal_yuv(cvbs_t *d, int a, int b);
void   cvbs_render_native_rows_yuv(const cvbs_t *d, uint8_t *dst, int pitch, int r0, int r1);
/* Missing frame row between YUV rows A (above) and B. ELA: edge-directed on Y (+-2 px), chroma averaged.
 * ADAPTIVE: ELA, then per pixel the other field's row pr where A / B match A2 / B2 (same-parity field before).
 * The plain functions are NEON on AArch64, bit-identical to the _ref ones. */
void   cvbs_ela_row(const uint8_t *A, const uint8_t *B, uint8_t *o);
void   cvbs_ela_row_ref(const uint8_t *A, const uint8_t *B, uint8_t *o);
void   cvbs_adaptive_row(const uint8_t *A, const uint8_t *B, const uint8_t *A2, const uint8_t *B2, const uint8_t *pr,
                         uint8_t *o);
void   cvbs_adaptive_row_ref(const uint8_t *A, const uint8_t *B, const uint8_t *A2, const uint8_t *B2, const uint8_t *pr,
                             uint8_t *o);
void   cvbs_gamma_row(const uint8_t *lut, uint8_t *y, int n);             /* n % 16 == 0 */
void   cvbs_gamma_row_ref(const uint8_t *lut, uint8_t *y, int n);
void   cvbs_gamma_lut(int gamma, uint8_t *lut);                            /* returns the identity for gamma 0 */
/* weak_adapt: ADAPTIVE with motion threshold thr (cvbs_adaptive_row is thr = 6); the threshold of this field */
void   cvbs_adaptive_row_t(const uint8_t *A, const uint8_t *B, const uint8_t *A2, const uint8_t *B2, const uint8_t *pr,
                           uint8_t *o, int thr);
void   cvbs_adaptive_row_t_ref(const uint8_t *A, const uint8_t *B, const uint8_t *A2, const uint8_t *B2,
                               const uint8_t *pr, uint8_t *o, int thr);
/* weak_adapt (WA_PREV): the woven row pr itself also has to match p3, the same row one frame before it. A / B alone miss
 * whatever crossed the row in the other field only (branches, wires, poles in a pan): it stayed as a comb ghost. */
void   cvbs_adaptive_row_p(const uint8_t *A, const uint8_t *B, const uint8_t *A2, const uint8_t *B2, const uint8_t *pr,
                           const uint8_t *p3, uint8_t *o, int thr);
void   cvbs_adaptive_row_p_ref(const uint8_t *A, const uint8_t *B, const uint8_t *A2, const uint8_t *B2,
                               const uint8_t *pr, const uint8_t *p3, uint8_t *o, int thr);
int    cvbs_adaptive_thr(const cvbs_t *d);
float  cvbs_noise_y(const cvbs_t *d);                                     /* nz_f in BT.709 Y codes */
/* chroma_smooth row kernels, integer only; the NEON versions (cvbs_yuv_neon.h) are bit-identical to the _ref ones.
 * c = the row's chroma (Cb[320], Cr[320]), in place. */
#define CVBS_CS_KERNELS 1
#define CS_GLUT 2017                 /* coring gain table: |c|^2 < 1024 exactly, then in steps of 32 (to 32768) */
typedef struct { int16_t ty, ky, tc, kc; } cvbs_cs_gate_t;   /* thresholds and their reciprocals ceil(16384 / t) */
static inline int cvbs_cs_gidx(int m2) { return m2 < 1024 ? m2 : 992 + (m2 >> 5); }
void   cvbs_cs_gate(float n, cvbs_cs_gate_t *g);                          /* gates for picture noise n (Y codes) */
void   cvbs_cs_core_lut(float s, int16_t *lut);                           /* gain sqrt(1 - s^2 / |c|^2), Q14 */
/* vertical average: up (uy luma, uc chroma before smoothing) and / or down (dy, dc), 0 = not used */
void   cvbs_cs_vert_row(uint8_t *c, const uint8_t *y, const uint8_t *uy, const uint8_t *uc, const uint8_t *dy,
                        const uint8_t *dc, const cvbs_cs_gate_t *g);
void   cvbs_cs_vert_row_ref(uint8_t *c, const uint8_t *y, const uint8_t *uy, const uint8_t *uc, const uint8_t *dy,
                            const uint8_t *dc, const cvbs_cs_gate_t *g);
void   cvbs_cs_core_row(uint8_t *c, const int16_t *lut);
void   cvbs_cs_core_row_ref(uint8_t *c, const int16_t *lut);
/* chroma_smooth per strip, fused into the render slices (cvbs.c strip): cvbs_cs_begin before the render, cvbs_cs_stage
 * in each slice as its rows become final, cvbs_cs_finish after the slices (HYBRID, decoded rows of one strip).
 * cvbs_cs_live instead of cvbs_cs_stage for the strip whose rows cfg.rows_done gets. */
typedef struct {
    int r0, r1, vert, core;
    cvbs_cs_gate_t g;
    const uint8_t *uy, *uc;              /* row r0 - 1 before smoothing (cs_last), 0 = none */
} cvbs_cs_job_t;
void   cvbs_cs_begin(cvbs_t *d, int r0, int r1, cvbs_cs_job_t *j);
void   cvbs_cs_stage(cvbs_t *d, const cvbs_cs_job_t *j, int lo, int hi, int q);
int    cvbs_cs_live(cvbs_t *d, const cvbs_cs_job_t *j, int seen, int n);
void   cvbs_cs_finish(cvbs_t *d, const cvbs_cs_job_t *j);
_Static_assert(sizeof ((cvbs_t *)0)->cs_glut == CS_GLUT * sizeof(int16_t), "cs_glut holds CS_GLUT gains");
/* weak_adapt: the grain filter with its motion sums scaled by qy / qc (256 = cvbs_grain_row) */
void   cvbs_grain_row_t(uint8_t *cur, const uint8_t *prev, int qy, int qc);
void   cvbs_grain_row_t_ref(uint8_t *cur, const uint8_t *prev, int qy, int qc);
void   cvbs_grain_q(const cvbs_t *d, int *qy, int *qc);

/* Experiment constants (weak_adapt, chroma_smooth). The bench (test_cvbs_quality.c) measured them. */
#define WA_ADAPT   1                 /* weak_adapt sub-rules (bits, for the bench; the flag turns on WA_ALL) */
#define WA_GRAIN   2
#define WA_COMB    4
#define WA_PREV    8                 /* ADAPTIVE also tests the woven row against the frame before */
#ifndef WA_ALL
#define WA_ALL     (WA_ADAPT | WA_GRAIN | WA_COMB | WA_PREV)
#endif
#ifndef WA_ADAPT_K
#define WA_ADAPT_K 0.7f              /* ADAPTIVE motion threshold 6 + K x noise (Y codes) */
#endif
#define WA_ADAPT_MAX 40
#ifndef WA_GRAIN_N0
#define WA_GRAIN_N0 4.0f             /* grain sums scaled by N0 / noise above this noise (Y codes) */
#endif
#ifndef WA_GRAIN_QMIN
#define WA_GRAIN_QMIN 64             /* ... at most down to QMIN / 256 */
#endif
#ifndef WA_COMB_K
#define WA_COMB_K  1.5f              /* comb match threshold >= K x noise (composite codes) */
#endif
#define CS_VERT    1                 /* chroma_smooth sub-rules */
#define CS_CORE    2
#ifndef CS_ALL
#define CS_ALL     (CS_VERT | CS_CORE)
#endif
#ifndef CS_CORE_K
#define CS_CORE_K  0.25f             /* chroma noise power taken off the saturation: (K x noise)^2, Cb/Cr codes */
#endif
#ifndef CS_AGREE
#define CS_AGREE   0.94f             /* rows average only where their burst references agree (cos 20 deg) */
#endif
#ifndef CS_TY
#define CS_TY      12                /* luma gate, codes per pixel pair: full weight below, none above 2x ... */
#endif
#ifndef CS_TY_K
#define CS_TY_K    2.0f              /* ... + K x noise (Y codes) */
#endif
#ifndef CS_TC
#define CS_TC      16                /* chroma gate |dCb| + |dCr|, codes */
#endif
#ifndef CS_TC_K
#define CS_TC_K    3.0f
#endif
void   cvbs_blit_640x360_yuv(const cvbs_t *d, uint32_t *dst, int aspect_16_9);

static inline float clampf(float x, float lo, float hi) { return x < lo ? lo : (x > hi ? hi : x); }
static inline int   clampi(int x, int lo, int hi) { return x < lo ? lo : (x > hi ? hi : x); }

#endif
