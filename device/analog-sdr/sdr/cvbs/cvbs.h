/* SPDX-License-Identifier: GPL-3.0-or-later */
/* cvbs.h - analog FPV composite video decoder for the int8 FM-baseband stream (v10).
 *
 * Input: one signed byte per sample, FM discriminator output (127 codes = pi rad/sample) at 15.36, 10.24 or
 * 7.68 MSPS, read in place from the daemon's ring through a cvbs_view_t (absolute sample positions). Gap-fill
 * holes (radio DMA seizes) are blank-filled by the daemon with cvbs_fill_byte() and listed in the view.
 * Output: one field at a time (640 x 240 NTSC / 288 PAL, ARGB8888, or YUV rows in the HYBRID preset), finished strip by strip
 * (4 per field by default, cfg.n_strips up to CVBS_STRIPS_MAX), missing rows concealed per strip, so staged rows are final.
 *
 *   cvbs_init(d, &cfg);
 *   loop: wait until wr >= cvbs_need(d)  (or a present deadline passed: cvbs_close_field(d, &out))
 *         cvbs_step(d, &view, &out);  stage rows [out.rows_from, out.rows_to);  if out.field_done: present
 */
#ifndef CVBS_H
#define CVBS_H

#include <stdint.h>
#include "cvbs_std.h"

#define CVBS_W      640
#define CVBS_H_MAX  288
#define CVBS_STRIPS 4                 /* default strips per field */
#define CVBS_STRIPS_LOW 6             /* NTSC on the goggles: 64 64 32 32 24 24, a shorter wait after the last line */
#define CVBS_STRIPS_MAX 8             /* cfg.n_strips range: CVBS_STRIPS .. CVBS_STRIPS_MAX */
#define CVBS_ADJ_MAX 20               /* cfg.contrast / brightness / gamma range: -CVBS_ADJ_MAX .. +CVBS_ADJ_MAX */
#define CVBS_SHARP_MAX 3              /* cfg.sharpness range: 0 .. CVBS_SHARP_MAX */
#define CVBS_CFG_EXT_MAGIC 0x43564231u   /* "CVB1": cfg.ext_magic, enables the picture-tuning fields below it */
#define CVBS_STATE_BYTES (6u << 20)   /* >= sizeof(cvbs_t), for static storage */

enum { CVBS_AUTO = 0, CVBS_NTSC = 1, CVBS_PAL = 2 };
enum { CVBS_MODE_COLOR = 0, CVBS_MODE_MONO = 1 };
enum { CVBS_DEINT_BOB = 0, CVBS_DEINT_ELA = 1, CVBS_DEINT_WEAVE = 2, CVBS_DEINT_ADAPTIVE = 3 };
/* QUALITY: ARGB8888 fields (v10).  HYBRID: YUV fields (layout below), motion-adaptive temporal grain filter on
 * all planes (cfg.no_tnr = off), concealment held <= 2 fields. */
enum { CVBS_PRESET_QUALITY = 0, CVBS_PRESET_HYBRID = 1 };

/* HYBRID field rows (cvbs_field, and cvbs_render_native_rows at 2 * stride bytes per row): CVBS_YUV_ROW bytes,
 * Y[640] then Cb[320], Cr[320] (half width, each the mean of a pixel pair); BT.709 video range (Y 16..235). */
#define CVBS_YUV_ROW (2 * CVBS_W)

enum {                     /* cvbs_out_t.err, stable for logs */
    CVBS_OK = 0,
    CVBS_E_NOSIG = 1,      /* acquisition: no sync structure */
    CVBS_E_NOVSYNC = 2,    /* acquisition: line grid but no V-sync yet */
    CVBS_E_WEAK = 3,       /* strip: too few H edges (coasted on the grid) */
    CVBS_E_HOLE = 4,       /* strip: mostly inside gap-fill holes (rows concealed) */
    CVBS_E_SLIP = 5,       /* strip: stream discontinuity, grid re-anchored */
    CVBS_E_LOST = 6,       /* lock dropped, re-acquiring */
    CVBS_E_LATE = 7,       /* data overwritten in the ring before it was decoded */
};

typedef struct { uint64_t s, e; } cvbs_span_t;     /* absolute sample range [s, e) */

typedef struct {
    const uint8_t     *buf;    /* ring base */
    uint64_t           mask;   /* ring size - 1 (power of two) */
    uint64_t           wr;     /* samples [.., wr) are written */
    uint64_t           floor;  /* nothing before this is valid (stream start / retune) */
    const cvbs_span_t *holes;  /* gap-fill ranges, any order */
    int                n_holes;
} cvbs_view_t;

typedef void (*cvbs_slice_fn)(int i0, int i1, int slice, void *ctx);
typedef void (*cvbs_parfor_fn)(int n, cvbs_slice_fn fn, void *ctx);   /* cover [0,n) once, <= 4 concurrent slice IDs */

typedef struct {
    uint32_t fs;               /* sample rate, Hz */
    int      std;              /* CVBS_AUTO / NTSC / PAL */
    int      mode;             /* CVBS_MODE_* */
    int      deint;            /* CVBS_DEINT_* */
    int      invert;           /* 1 = inverted FM polarity */
    int      ntsc_vsign;       /* +1 (SMPTE 170M) or -1 */
    cvbs_parfor_fn parfor;     /* optional worker threads (slice ids 0..3) */
    int      no_tnr;           /* 1: no temporal noise reduction (default 0 = on) */
    int      sat_pct;          /* colour saturation, % of the standard (burst-referenced) level; 0 = 100 */
    int      channel_filter;   /* reconstruct normalized I/Q from the CP FM stream on noisy links */
    int      preset;           /* CVBS_PRESET_* */
    int      fp16;             /* 1: render in half precision (AArch64 FEAT_FP16 only: check HWCAP_ASIMDHP) */
    int      auto_level;       /* 1: OpenGoggles 32-bin p2/p98 fast auto-exposure / contrast stretch */
    /* Picture tuning (Phase 1A). Every field below is ignored (treated as 0 = off / neutral, output bit-identical to
     * the decoder without them) unless ext_magic == CVBS_CFG_EXT_MAGIC: a caller that fills the struct field by field
     * without clearing it (the daemon) must not pick up stack garbage here. Out-of-range values are clamped. */
    uint32_t ext_magic;        /* CVBS_CFG_EXT_MAGIC to apply the fields below */
    uint8_t  despike;          /* 1: remove one-line FM streaks (dark / light dashes >= 6 px) before the comb */
    uint8_t  mono_comb;        /* 1: adaptive line comb on luma when colour is off (MONO, colour killer, 7.68 MSPS) */
    int8_t   contrast;         /* luma gain about mid grey, percent, +-CVBS_ADJ_MAX (0 = neutral) */
    int8_t   brightness;       /* luma offset, BT.709 video-range codes, +-CVBS_ADJ_MAX (0 = neutral) */
    int8_t   gamma;            /* HYBRID native rows: Y' = Y^(1 / (1 + gamma / 100)), +-CVBS_ADJ_MAX (0 = neutral; > 0 lifts mids) */
    uint8_t  sharpness;        /* 0 = [1 4 1] / 6 soften (default); 1..3: cored horizontal peaking instead */
    uint8_t  n_strips;         /* strips per field: 0 = CVBS_STRIPS; CVBS_STRIPS .. CVBS_STRIPS_MAX (smaller strips, earlier rows) */
    /* Weak-signal experiments (overnight Goal 4), off by default; also behind ext_magic. With both 0 the output is
     * byte-identical to the decoder without them (test_cvbs_quality.c checks golden hashes). */
    uint8_t  weak_adapt;       /* 1: thresholds that follow the measured picture noise (ADAPTIVE motion test, grain filter, comb match) */
    uint8_t  sideband;         /* colour gain follows luma where the 10 MHz channel cuts one chroma sideband: 0 off,
                                * 1 FM made on the CP (its [1 1] / 2 IF filter), 2 FM made on the A55 (n3_iq_demod.h),
                                * 3 A55, but only made to look like the uncorrected CP picture, 4 20 MHz with FM made on
                                * the A55, made to look like the uncorrected 10 MHz picture. NTSC only */
    uint8_t  old_way;          /* CVBS_OLD_* bits: that step as before 2026-12-23, to compare on the goggles; 0 = all new */
    uint8_t  chroma_smooth;    /* 1: HYBRID vertical chroma average on weak colour (burst-reference gated) + noise-power coring */
    /* Called while the last strip of a field is drawn, each time more rows are final: field rows [0, rows) are. From
     * any slice, one call at a time, all of them before cvbs_step returns. HYBRID only; 0 = off. */
    void   (*rows_done)(int rows);
} cvbs_cfg_t;
#define CVBS_OLD_DEINT   1u    /* ADAPTIVE tests only the rows around, not the woven row itself */
#define CVBS_OLD_DEPTH   2u    /* contrast from the average sync depth, not from the deep lines */
#define CVBS_OLD_COMB    4u    /* line comb with its brightness error at medium line differences */
#define CVBS_OLD_VDETAIL 8u    /* the line average also removes vertical detail above the noise */
#define CVBS_OLD_ALL     15u
#define CVBS_EXP_FLAGS 1       /* cvbs_cfg_t has weak_adapt / chroma_smooth */

typedef struct {
    int rows_from, rows_to;    /* field rows finished by this call */
    int field_done;            /* 1 = field closed, ready to present */
    int err;                   /* CVBS_E_* of this call */
    int locked;
    uint64_t field_start_sample, field_end_sample;
    int field_parity, mono_rows;
    int hsync_on_time;         /* percentage of active lines with an accepted H edge */
} cvbs_out_t;

typedef struct {               /* telemetry, cumulative */
    uint32_t fields, strips, rows_concealed, cuts, reacq, slips, weak, late, vsync_fix;
    float    sync_h, blank, burst;
    float    click_rate;       /* fraction of samples that were FM clicks (EMA over fields) */
    double   line_len;
    int      std, interlaced, parity, color;
} cvbs_stats_t;

typedef struct cvbs cvbs_t;

uint32_t cvbs_sizeof(void);
void     cvbs_init(cvbs_t *d, const cvbs_cfg_t *cfg);
void     cvbs_config(cvbs_t *d, const cvbs_cfg_t *cfg);
void     cvbs_reset(cvbs_t *d);                         /* drop lock (retune, epoch restart) */
void     cvbs_restart(cvbs_t *d);                       /* the same for another antenna: one camera, so auto_level goes on where it was */

int      cvbs_has_grid(const cvbs_t *d);
int      cvbs_field_open(const cvbs_t *d);   /* strips of a field are out and it is not closed yet: a new deint or preset
                                             now drops it and the lock; between fields it does not */
uint64_t cvbs_need(const cvbs_t *d);
void     cvbs_step(cvbs_t *d, const cvbs_view_t *v, cvbs_out_t *o);
void     cvbs_close_field(cvbs_t *d, cvbs_out_t *o);    /* deadline: conceal the rest, close now */
int      cvbs_fill_byte(const cvbs_t *d);                /* raw ring byte for blank (gap fill) */
int      cvbs_carrier_khz(const cvbs_t *d);              /* transmitter channel minus tuned frequency, about +-300 */
typedef struct {
    uint32_t sequence, missing_ms;
    uint32_t tried, detected, coherent;
    int accepted;
    int32_t phase_ns, correction_ns;
} cvbs_resume_t;
typedef enum {
    CVBS_RESET_EXTERNAL,
    CVBS_RESET_NEW_GRID, CVBS_RESET_RING
} cvbs_reset_reason_t;

typedef struct {
    uint32_t sequence, inliers, span_lines, residual_rms_ns;
    int32_t observed_ppb, applied_ppb;
} cvbs_clock_fit_t;

/* Horizontal timing state, independent of whether a field is displayed. */
typedef struct {
    int has_grid;
    uint32_t resets, vertical_realigns, blanking_corrections;
    int32_t vertical_shift_lines, trusted_ppb, blanking_phase_ns, blanking_delta_ns;
    int stable_clock_used;
    cvbs_reset_reason_t reset_reason;
    cvbs_resume_t resume;
    cvbs_clock_fit_t clock_fit;
} cvbs_timing_t;
cvbs_timing_t cvbs_timing(const cvbs_t *d);
const cvbs_stats_t *cvbs_stats(const cvbs_t *d);

const uint32_t *cvbs_field(const cvbs_t *d, int *rows, int *parity);   /* HYBRID: YUV rows, cast to bytes */
int      cvbs_is_yuv(const cvbs_t *d);                                  /* fields hold YUV rows (HYBRID) */
void     cvbs_native_geometry(const cvbs_t *d, int *rows, int *frame_h, int *full_frame);
int      cvbs_native_rows_ready(const cvbs_t *d, int field_rows_done);
void     cvbs_render_native_rows(const cvbs_t *d, uint32_t *dst, int stride, int r0, int r1);   /* dst = frame row 0 */
void     cvbs_blit_640x360(const cvbs_t *d, uint32_t *dst, int aspect_16_9);                  /* ARGB in both presets */

#endif
