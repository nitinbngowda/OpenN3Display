/* SPDX-License-Identifier: GPL-3.0-or-later */
/* test_cvbs.c - host tests with exact ground truth: a standard composite generator (525i / 625i half-line VBI)
 * at the levels measured on a real FPV link (sync 22 codes, burst + chroma at 0.6 x standard), optional FM noise
 * and 6 ms gap-fill holes, fed through a ring exactly as the daemon does.
 *   cc -O2 test_cvbs.c cvbs.c cvbs_sync.c cvbs_line.c cvbs_field.c cvbs_yuv.c -lm -o test_cvbs && ./test_cvbs
 * On x86 the AArch64 kernels of cvbs_yuv.c also run here, on test_neon_shim.h, against their scalar references. */
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cvbs_int.h"
#include "cvbs_math.h"
#include "channel.h"
#include "../video_lock.h"
#if !defined(__aarch64__)
/* the AArch64 kernels of cvbs_yuv.c, on a C model of the intrinsics: checked against the scalar references here too */
#include "test_neon_shim.h"
#define W  CVBS_W
#define C2 (CVBS_W / 2)
#define RB CVBS_YUV_ROW
#include "cvbs_yuv_neon.h"
#undef W
#undef C2
#undef RB
#define HAVE_NEON_MODEL 1
#endif

#define RING (1u << 20)
static uint8_t ring[RING];
static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("  FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

typedef struct {
    const cvbs_std_t *S;
    double fs, cnr_db, chroma_att;
    double hole_every_ms;          /* 0 = no holes */
    int    picture;                /* 0 bars/gradient/step, 1 moving bar */
} gen_t;

static const float BARS[8][3] = { {.75f,.75f,.75f}, {.75f,.75f,0}, {0,.75f,.75f}, {0,.75f,0},
                                  {.75f,0,.75f}, {.75f,0,0}, {0,0,.75f}, {0,0,0} };
/* noise tests: bars clear of 0 and 1, so RGB clipping of the noise does not bias the measured colour */
static const float BARS_LOW[8][3] = { {.6f,.6f,.6f}, {.6f,.6f,.3f}, {.3f,.6f,.6f}, {.3f,.6f,.3f},
                                      {.6f,.3f,.6f}, {.6f,.3f,.3f}, {.3f,.3f,.6f}, {.3f,.3f,.3f} };
static const float (*bars)[3] = BARS;

/* picture 8: one-line FM-style dashes (both field parities, field rows DASH_R dark / DASH_R2 light), moving every field;
 * picture 9: static OSD, an outlined white bar one line high at OSD_R (MAX7456 style) and a thin dark line at OSD_R2 */
#define DASH_R  100
#define DASH_R2 150
#define DASH_LEN 24
#define OSD_R   120
#define OSD_R2  60
/* picture 14: a 2-row dark bar at field rows BAR2_R.., a 3-row light bar at BAR3_R.., a one-line dark dash at DASH_R2;
 * all three move every field (no persistence veto) */
#define BAR2_R  100
#define BAR3_R  200

/* reference picture at frame row fr (0 .. 2*rows-1), pixel x, field index f */
static void picture(const gen_t *g, int fr, int x, int f, float *y, float *u, float *v)
{
    int rows2 = 2 * g->S->active_rows;
    *u = *v = 0.0f;
    if (g->picture >= 100) { *y = (float)(g->picture - 100) / 100.0f; return; }    /* even, 0 .. 100 % white */
    if (g->picture == 1) { *y = (x / 40 == f % 14 + 1) ? 0.9f : 0.1f; return; }   /* bar sweeping right, 40 px/field */
    if (g->picture == 5) { *y = (x < 320) ? 0.25f : 0.55f; return; }
    if (g->picture == 6) { *y = (x < 320) ? 0.00f : 0.96f; return; }
    if (g->picture == 7) { *y = 0.65f; return; }
    if (g->picture == 8) {
        const int row = fr >> 1, xd = 40 + (f * 37) % 520, xl = 40 + (f * 53 + 200) % 520;
        *y = 0.7f;
        if (row == DASH_R && x >= xd && x < xd + DASH_LEN) *y = 0.05f;
        if (row == DASH_R2 && x >= xl && x < xl + DASH_LEN) *y = 1.0f;
        return;
    }
    if (g->picture == 9) {
        const int row = fr >> 1;
        *y = 0.45f;
        if (row >= OSD_R - 1 && row <= OSD_R + 1 && x >= 296 && x < 364) *y = 0.0f;
        if (row == OSD_R && x >= 300 && x < 360) *y = 1.0f;
        if (row == OSD_R2 && x >= 100 && x < 200) *y = 0.1f;
        return;
    }
    if (g->picture == 10) { *y = (x < 320) ? 0.10f : 0.90f; return; }
    if (g->picture == 14) {                                 /* PAL despiker: moving multi-row bars next to a one-line dash */
        const int row = fr >> 1, xb = 40 + (f * 37) % 520, x3 = 40 + (f * 53 + 200) % 520, xd = 40 + (f * 41 + 100) % 520;
        *y = 0.7f;
        if (row >= BAR2_R && row <= BAR2_R + 1 && x >= xb && x < xb + DASH_LEN) *y = 0.05f;   /* 2-row dark bar */
        if (row >= BAR3_R && row <= BAR3_R + 2 && x >= x3 && x < x3 + DASH_LEN) *y = 1.0f;    /* 3-row light bar */
        if (row == DASH_R2 && x >= xd && x < xd + DASH_LEN) *y = 0.05f;                         /* one-line dash */
        return;
    }
    /* quality bench scenes (test_cvbs_quality.c), frame row fr of rows2 */
    if (g->picture == 11) {                                 /* motion: panning bars above, a moving block on static lines below */
        if (fr < rows2 / 2) { *y = (((x - 4 * f) % 64 + 64) % 64) < 32 ? 0.8f : 0.2f; return; }
        const int bx = 40 + (f * 6) % 480, by = rows2 / 2 + 60;
        *y = (fr % 6 == 0) ? 0.62f : 0.40f;                 /* one-frame-row lines: static vertical detail */
        if (x >= bx && x < bx + 80 && fr >= by && fr < by + 120) *y = 0.88f;
        return;
    }
    if (g->picture == 12) {                                 /* bright sky over dark ground, static */
        if (fr < rows2 * 45 / 100) { *y = 0.86f - 0.10f * fr / rows2; *u = 0.05f; *v = -0.04f; return; }
        *y = 0.17f + (((x / 16) + (fr / 8)) & 1) * 0.07f;   /* textured ground */
        if (fr % 24 == 0) *y = 0.50f;                       /* thin field-boundary lines */
        if (x % 97 < 3) *y = 0.55f;                         /* poles */
        *u = -0.03f; *v = 0.04f;
        return;
    }
    if (g->picture == 13) {                                 /* black-and-white resolution chart, static (run with no burst) */
        if (x < 213) {
            if (fr >= 40 && fr < 160) { *y = (fr & 1) ? 0.85f : 0.15f; return; }      /* one-frame-row pairs */
            if (fr >= 200 && fr < 320) { *y = (fr & 2) ? 0.85f : 0.15f; return; }     /* two-row pairs */
            *y = 0.5f;
            return;
        }
        if (x < 426) {                                      /* horizontal frequency sweep */
            const double xx = x - 213, ph = 2.0 * M_PI * xx * xx / 1400.0;
            *y = sin(ph) > 0 ? 0.8f : 0.2f;
            return;
        }
        const int dx = x - 533, dy = fr - rows2 / 2;        /* disc and a diagonal line */
        *y = dx * dx + 4 * dy * dy < 80 * 80 ? 0.75f : 0.25f;
        if (abs((x - 426) - fr) < 2) *y = 0.95f;
        return;
    }
    if (fr < rows2 / 3) {
        const float *c = bars[x * 8 / 640];
        *y = 0.299f * c[0] + 0.587f * c[1] + 0.114f * c[2];
        *u = 0.492f * (c[2] - *y);
        *v = 0.877f * (c[0] - *y);
    } else if (x < 320) {
        *y = (fr & 1) ? 0.8f : 0.2f;                        /* odd frame rows bright: parity check */
    } else {
        *y = x < 480 ? 0.2f : 0.8f;                         /* step at x = 480: horizontal position */
    }
}

/* VBI pulse width (us) of half line h of the frame (0 = none); *vbi: no picture on this half line */
static double pulse(const gen_t *g, int h, int *vbi, int *field2)
{
    const int pal = g->S->id == CVBS_PAL;
    if (!pal) {
        *field2 = h >= 525 && h < 1049 - 0 ? (h >= 525) : 0;
        *field2 = h >= 525;
        if (h < 6 || (h >= 12 && h < 18) || (h >= 525 && h < 531) || (h >= 537 && h < 543)) { *vbi = 1; return 2.3; }
        if ((h >= 6 && h < 12) || (h >= 531 && h < 537)) { *vbi = 1; return 31.778 - 4.7; }
        *vbi = (h < 40) || (h >= 525 && h < 566);
    } else {
        *field2 = h >= 625 && h < 1245;
        if ((h >= 5 && h < 10) || (h >= 620 && h < 625) || (h >= 630 && h < 635) || h >= 1245) { *vbi = 1; return 2.35; }
        if (h < 5 || (h >= 625 && h < 630)) { *vbi = 1; return 32.0 - 4.7; }
        *vbi = (h < 44) || (h >= 620 && h < 670);
    }
    return (h & 1) ? 0.0 : 4.7;
}

/* composite at time t (s): blank 0, white 1 */
static double g_white, g_white_s;        /* a white picture from g_white s on, for g_white_s: what lies below g_cut is noise then */
static float level(const gen_t *g, double t)
{
    const cvbs_std_t *S = g->S;
    const int pal = S->id == CVBS_PAL, nl = pal ? 625 : 525;
    const double TH = 1.0 / S->fh, hus = TH * 0.5e6;
    double hp = t / TH * 2.0;
    long hall = (long)floor(hp), frame = hall / (2 * nl);
    int h = (int)(hall - frame * 2 * nl);
    double u = (hp - hall) * hus;
    int vbi, f2;
    double w = pulse(g, h, &vbi, &f2);
    const double tip = -1.0 / S->span_ratio, e = 0.15;
    /* Every fourth field after lock, replace the VBI with a burst
     * resembling a valid broad-pulse train displaced by three lines. */
    if (g->picture == 2 && frame >= 2 && frame % 2 == 0 && h < 20) {
        int start = pal ? 6 : 12;
        w = h >= start && h < start + S->broad_n ? hus - 4.7 : 2.3;
    }
    double low = 0.0;
    if (w > 0.0) {
        low = fmin((u + e / 2) / e, (w + e / 2 - u) / e);
        low = low < 0.0 ? 0.0 : (low > 1.0 ? 1.0 : low);
    }
    int vbn, f2n;
    if (pulse(g, (h + 1) % (2 * nl), &vbn, &f2n) > 0.0 && u > hus - e / 2) low = fmax(low, (u - (hus - e / 2)) / e);
    if (vbi) return (float)(low * tip);
    int line = h / 2 + 1;                                   /* frame line, 1-based */
    double ul = u + ((h & 1) ? hus : 0.0);
    double ph = 2.0 * M_PI * S->fsc * t;
    double sw = pal ? ((line & 1) ? 1.0 : -1.0) : 1.0;
    double a = g->chroma_att, lvl = 0.0;
    if (ul >= (pal ? 5.6 : 5.3) && ul < (pal ? 7.85 : 7.81)) {                 /* standard burst position */
        if (pal) lvl += a * S->burst_amp * (-sin(ph) + sw * cos(ph)) * M_SQRT1_2;
        else     lvl += a * -S->burst_amp * sin(ph);
    }
    /* A coherent interferer across the burst and porch must not turn
     * a camera without chroma into a false color source. */
    if (g->picture == 4 && ul >= 5.4 && ul < 9.3)
        lvl += 0.13 * -sin(ph);
    int row = f2 ? line - (pal ? 336 : 284) : line - (pal ? 23 : 21);
    int par = f2;
    if (row >= 0 && row < S->active_rows && ul >= S->act_us0 && ul < S->act_us0 + S->act_us) {
        int x = (int)((ul - S->act_us0) / S->act_us * 640.0);
        float yy, uu, vv;
        picture(g, 2 * row + par, x, (int)(frame * 2 + f2), &yy, &uu, &vv);
        lvl += yy + a * (uu * sin(ph) + sw * vv * cos(ph));
        if (g_white_s > 0.0 && t >= g_white && t < g_white + g_white_s) lvl = 1.0;
    }
    return (float)(lvl * (1.0 - low) + low * tip);
}

typedef struct { int fields, il, par_ok, par_seen, corrections; double conc; } run_t;

/* generate n samples, feed through ring + decoder; cb gets each closed field */
static unsigned g_seed = 12345;
static double (*g_cnr_at)(double);
static double g_tilt;                    /* drift of all levels along a field (AC-coupled transmitter), +- codes */
static double g_detune;                  /* raw steps of 60 kHz that the transmitter is above the tuning */
/* A change of light on an AC-coupled transmitter: all levels jump by g_step codes at g_step_at s, and come back with g_step_tau */
static double g_step, g_step_at, g_step_tau;
/* The end of the receiver's filter: a level below g_cut comes out a little above it, as measured on the goggles */
static double g_cut;
/* The radio's DC offset jumps on its 1 ms clock: for 50 samples the carrier is off centre by g_dc_jump of its own size */
static double g_dc_jump;
static double g_gap;                     /* lines missing from the stream after 0.15 s, without a mark */
/* one-line timing glitch (the Sparrow2 RFIC DC update landing on a line's H sync and burst): every g_glitch_every
 * lines, line n with n % g_glitch_every == 7 arrives g_glitch_dt seconds late, sync, burst and picture alike. 0 = off. */
static int g_glitch_every;
static double g_glitch_dt;
/* decoder settings on top of run()'s own (g_tune_on): preset, deint, mode, auto_level, no_tnr and the picture tuning */
static int g_tune_on;
static cvbs_cfg_t g_tune;
/* last word on the decoder settings, after g_tune (test_cvbs_quality.c: saturation, channel filter, experiments) */
static void (*g_cfg_fix)(cvbs_cfg_t *);
/* Radio front end of the CP hook (s2_cp_hook_n3.c) in front of the discriminator, off = the plain generator:
 * I/Q at amplitude 1024 halved by the DC subtraction (shsub16), the [1,1]/2 IF pre-filter (shadd16), dot / cross
 * of consecutive samples, and the click blank: |dot| | |cross| < click_thr holds the previous output. click_thr =
 * (ma * ma) >> click_shift, ma = mean (|I| + |Q|) / 2 of the raw samples per 4096-sample block (16 probes, as
 * cp_update_dc), 0 below ma 24. click_shift 0: no blank. */
static struct { int on, if_lpf, click_shift; } g_cpm;
/* strip bookkeeping of the last run: rows of each cvbs_step in order, contiguous from 0 to the field's end */
static struct { int field, next, fbad, steps, bad, smin, smax, max_rows, last_rows, cut_128, direct_swaps; } g_cov;

/* The same signal is generated once for back-to-back runs that differ only in the decoder settings. The key is
 * everything the generator reads (a time-varying CNR, g_cnr_at, may depend on more: never cached). */
static struct { const cvbs_std_t *S; double fs, cnr, att, tilt, detune, gap, glitch_dt; int picture; long n; unsigned seed;
                const float (*bars)[3]; int ok, cpm_on, cpm_lpf, cpm_shift, glitch_every; } g_sig_key;

/* g_cpm: one sample through the CP front end, i / q at unit carrier amplitude; returns the output code */
static struct { int zr, zi, fr, fi, out, ma, es, cnt; long k; } g_cps;
static double cpm_step(double i, double q)
{
    const int vi = (int)lround(fmax(-32768.0, fmin(32767.0, 1024.0 * i)));
    const int vq = (int)lround(fmax(-32768.0, fmin(32767.0, 1024.0 * q)));
    if (g_cps.k % 256 == 0) {                               /* 16 probes per 4096-sample block, as cp_update_dc */
        g_cps.es += abs(vi) + abs(vq);
        if (++g_cps.cnt == 16) {
            const int ma = g_cps.es / (16 << 1);
            g_cps.ma = g_cps.ma ? (g_cps.ma * 7 + ma) >> 3 : ma;
            g_cps.es = g_cps.cnt = 0;
        }
    }
    g_cps.k++;
    int zr = vi >> 1, zi = vq >> 1;                         /* shsub16 against a zero DC */
    if (g_cpm.if_lpf) {                                     /* shadd16 with the previous halved sample */
        const int r = (zr + g_cps.zr) >> 1, m = (zi + g_cps.zi) >> 1;
        g_cps.zr = zr; g_cps.zi = zi;
        zr = r; zi = m;
    }
    const long long dot = (long long)zr * g_cps.fr + (long long)zi * g_cps.fi;
    const long long crs = (long long)g_cps.fr * zi - (long long)g_cps.fi * zr;
    g_cps.fr = zr; g_cps.fi = zi;
    const int ma = g_cps.ma > 2048 ? 2048 : g_cps.ma;
    const uint32_t thr = (g_cpm.click_shift && ma >= 24) ? (uint32_t)((ma * ma) >> g_cpm.click_shift) : 0u;
    const uint32_t ad = (uint32_t)(dot ^ (dot >> 63)), ac = (uint32_t)(crs ^ (crs >> 63));
    if ((ad | ac) < thr) return g_cps.out;                  /* click blank: hold the previous output */
    long c = lround(atan2((double)crs, (double)dot) * 127.0 / M_PI);
    g_cps.out = (int)(c < -127 ? -127 : (c > 127 ? 127 : c));
    return g_cps.out;
}

static run_t run(const gen_t *g, long n, void (*cb)(const cvbs_t *, int, void *), void *ctx)
{
    static int8_t sig[16 << 20];
    const double blank = -29.0 + g_detune, sync = 22.0, gain = sync * g->S->span_ratio;
    double sig_n = g->cnr_db != 0 ? pow(10.0, -g->cnr_db / 20.0) / sqrt(2.0) : 0.0, phase = 0, pi_ = 1, pq_ = 0;
    unsigned seed = g_seed;
    const int cached = g_sig_key.ok && !g_cnr_at && g_dc_jump == 0.0 && g_sig_key.S == g->S && g_sig_key.fs == g->fs &&
                       g_sig_key.cnr == g->cnr_db && g_sig_key.att == g->chroma_att && g_sig_key.picture == g->picture &&
                       g_sig_key.n == n && g_sig_key.seed == g_seed && g_sig_key.bars == bars && g_sig_key.tilt == g_tilt &&
                       g_sig_key.detune == g_detune && g_sig_key.gap == g_gap && g_sig_key.cpm_on == g_cpm.on &&
                       g_sig_key.cpm_lpf == g_cpm.if_lpf && g_sig_key.cpm_shift == g_cpm.click_shift &&
                       g_sig_key.glitch_every == g_glitch_every && g_sig_key.glitch_dt == g_glitch_dt;
    g_sig_key.ok = 0;
    memset(&g_cps, 0, sizeof g_cps);
    for (long k = 0; k < n && !cached; k++) {
        double tk = 3e-3 + k / g->fs + (k >= (long)(0.15 * g->fs) ? g_gap / g->S->fh : 0.0);
        if (g_glitch_every > 0 && (long)floor(tk * g->S->fh) % g_glitch_every == 7) tk -= g_glitch_dt;
        double code = blank + gain * level(g, tk);
        code += g_tilt * sin(2 * M_PI * g->S->fh * 2.0 / (g->S->id == CVBS_PAL ? 625 : 525) * k / g->fs);
        if (g_step != 0.0 && tk >= g_step_at) code += g_step * exp(-(tk - g_step_at) / g_step_tau);
        if (g_cnr_at && k % 1024 == 0) sig_n = pow(10.0, -g_cnr_at(k / g->fs) / 20.0) / sqrt(2.0);
        if (sig_n > 0.0) {
            phase += M_PI * code / 127.0;
            double gn1, gn2;
            seed = seed * 1103515245u + 12345u; double r1 = ((seed >> 8) & 0xffffff) / 16777216.0 + 1e-9;
            seed = seed * 1103515245u + 12345u; double r2 = ((seed >> 8) & 0xffffff) / 16777216.0;
            gn1 = sqrt(-2 * log(r1)) * cos(2 * M_PI * r2); gn2 = sqrt(-2 * log(r1)) * sin(2 * M_PI * r2);
            double i = cos(phase) + sig_n * gn1, q = sin(phase) + sig_n * gn2;
            if (g_dc_jump > 0 && k > 1500000 && k % 15360 < 50) { const double an = (double)(k / 15360) * 2.4; i += g_dc_jump * cos(an); q += g_dc_jump * sin(an); }
            if (g_cpm.on) code = cpm_step(i, q);
            else code = atan2(q * pi_ - i * pq_, i * pi_ + q * pq_) * 127.0 / M_PI;
            pi_ = i; pq_ = q;
        }
        if (g_cut != 0.0 && code < g_cut) code = g_white_s > 0.0 ? g_cut - 24 + (double)((uint32_t)(k * 2654435761u) >> 27) : g_cut + 12;
        long c = lround(code);
        sig[k] = (int8_t)(c < -127 ? -127 : (c > 127 ? 127 : c));
    }
    if (!g_cnr_at && g_step == 0.0 && g_dc_jump == 0.0) {
        g_sig_key.S = g->S; g_sig_key.fs = g->fs; g_sig_key.cnr = g->cnr_db; g_sig_key.att = g->chroma_att;
        g_sig_key.picture = g->picture; g_sig_key.n = n; g_sig_key.seed = g_seed; g_sig_key.bars = bars;
        g_sig_key.tilt = g_tilt; g_sig_key.detune = g_detune; g_sig_key.gap = g_gap; g_sig_key.ok = 1;
        g_sig_key.cpm_on = g_cpm.on; g_sig_key.cpm_lpf = g_cpm.if_lpf; g_sig_key.cpm_shift = g_cpm.click_shift;
        g_sig_key.glitch_every = g_glitch_every; g_sig_key.glitch_dt = g_glitch_dt;
    }
    cvbs_t *d = calloc(1, cvbs_sizeof());
    cvbs_cfg_t cfg = { (uint32_t)g->fs, CVBS_AUTO, CVBS_MODE_COLOR, CVBS_DEINT_BOB, 0, 1, 0 };
    cfg.channel_filter = g->picture == 2;
    cfg.sat_pct = 100;                   /* measure against the standard level */
    if (g->picture == 3 || g->picture == 4 || g->picture == 5 || g->picture == 6 || g->picture == 7) {
        cfg.preset = CVBS_PRESET_HYBRID;
        cfg.deint = CVBS_DEINT_WEAVE;
    }
    if (g->picture == 5 || g->picture == 6) cfg.auto_level = 1;
    if (g_tune_on) {
        cfg.preset = g_tune.preset; cfg.deint = g_tune.deint; cfg.mode = g_tune.mode;
        cfg.auto_level = g_tune.auto_level; cfg.no_tnr = g_tune.no_tnr;
        cfg.ext_magic = g_tune.ext_magic; cfg.despike = g_tune.despike; cfg.mono_comb = g_tune.mono_comb;
        cfg.contrast = g_tune.contrast; cfg.brightness = g_tune.brightness; cfg.gamma = g_tune.gamma;
        cfg.sharpness = g_tune.sharpness; cfg.n_strips = g_tune.n_strips;
    }
    if (g_cfg_fix) g_cfg_fix(&cfg);
    cvbs_init(d, &cfg);
    memset(&g_cov, 0, sizeof g_cov);
    g_cov.smin = 1 << 30;
    cvbs_span_t holes[64];
    int nh = 0;
    if (g->hole_every_ms > 0) {
        for (double t = 7.3e-3; t * g->fs + 0.006 * g->fs < n && nh < 64; t += g->hole_every_ms * 1e-3 * (0.8 + 0.4 * (nh % 3) / 2.0)) {
            holes[nh].s = (uint64_t)(t * g->fs); holes[nh].e = holes[nh].s + (uint64_t)(0.006 * g->fs); nh++;
        }
    }
    cvbs_view_t v = { ring, RING - 1, 0, 0, holes, 0 };
    run_t r = {0};
    int last_par = -1;
    for (long off = 0; off < n; off += 16384) {
        long m = n - off < 16384 ? n - off : 16384;
        uint8_t fill = (uint8_t)cvbs_fill_byte(d);
        for (long i = 0; i < m; i++) {
            uint64_t p = (uint64_t)(off + i);
            uint8_t b = (uint8_t)sig[off + i];
            for (int k = 0; k < nh; k++) if (p >= holes[k].s && p < holes[k].e) { b = fill; break; }
            ring[p & (RING - 1)] = b;
        }
        v.wr = (uint64_t)(off + m);
        v.n_holes = 0;
        for (int k = 0; k < nh; k++) if (holes[k].s < v.wr) v.n_holes = k + 1;
        for (int it = 0; it < 64 && cvbs_need(d) <= v.wr; it++) {
            cvbs_out_t o;
            cvbs_step(d, &v, &o);
            if (o.err == CVBS_E_SLIP) {
                CHECK(o.locked && cvbs_has_grid(d) && d->vs_done && d->strip == 0,
                      "confirmed replacement installs the grid and VBI immediately");
                g_cov.direct_swaps++;
            }
            if (o.rows_to > o.rows_from) {
                g_cov.fbad |= o.rows_from != g_cov.next;
                g_cov.next = o.rows_to;
                g_cov.steps++;
                g_cov.last_rows = o.rows_to - o.rows_from;
                g_cov.cut_128 += o.rows_to == 128;
                if (g_cov.field >= 2 && o.rows_to - o.rows_from > g_cov.max_rows) g_cov.max_rows = o.rows_to - o.rows_from;
            }
            if (o.field_done) {
                int rows, par;
                cvbs_field(d, &rows, &par);
                if (g_cov.field >= 2) {                      /* from the third field: whole fields, strip by strip */
                    g_cov.bad += g_cov.fbad || g_cov.next != rows;
                    if (g_cov.steps < g_cov.smin) g_cov.smin = g_cov.steps;
                    if (g_cov.steps > g_cov.smax) g_cov.smax = g_cov.steps;
                }
                g_cov.field++;
                g_cov.next = g_cov.fbad = g_cov.steps = 0;
                r.fields++;
                if (last_par >= 0) { r.par_seen++; r.par_ok += par != last_par; }
                last_par = par;
                if (cb) cb(d, r.fields, ctx);
            }
            if (o.rows_to == o.rows_from && !o.field_done) break;
        }
    }
    r.corrections = cvbs_stats(d)->vsync_fix;
    r.il = cvbs_stats(d)->interlaced;
    r.conc = r.fields ? (double)cvbs_stats(d)->rows_concealed / (r.fields * g->S->active_rows) : 0.0;
    free(d);
    return r;
}

/* ---------------------------------------------------------------- checks on each field */

typedef struct { const gen_t *g; int checked; double bar_err, grad_err, step_x; int nstep; double cgain, chue; int nc; } chk_t;

static void px(uint32_t p, float *r, float *gg, float *b) { *r = (p >> 16 & 255) / 255.0f; *gg = (p >> 8 & 255) / 255.0f; *b = (p & 255) / 255.0f; }

static int g_verbose;
static void check_field(const cvbs_t *d, int idx, void *ctx)
{
    chk_t *c = (chk_t *)ctx;
    if (idx < (c->g->hole_every_ms > 0 ? 8 : 4)) return;     /* settle (ACC, levels; 4-field concealment history) */
    int rows, par;
    const uint32_t *fb = cvbs_field(d, &rows, &par);
    c->checked++;
    if (g_verbose && idx == 6) {
        for (int b = 0; b < 8; b++) {
            float r, gg, bb; px(fb[20 * 640 + b * 80 + 40], &r, &gg, &bb);
            printf("    bar %d got %.2f %.2f %.2f want %.2f %.2f %.2f\n", b, r, gg, bb, bars[b][0], bars[b][1], bars[b][2]);
        }
        for (int y = rows / 3 + 6; y < rows; y += 30) {
            float r, gg, bb; px(fb[y * 640 + 160], &r, &gg, &bb);
            printf("    row %3d par %d Y %.3f want %.3f\n", y, par, 0.299f * r + 0.587f * gg + 0.114f * bb, 0.1f + 0.8f * (float)(2 * y + par) / (float)(2 * rows));
        }
        const cvbs_stats_t *st = cvbs_stats(d);
        printf("    sync %.2f blank %.2f burst %.2f L %.3f\n", st->sync_h, st->blank, st->burst, st->line_len);
    }
    for (int b = 0; b < 8; b++) {                           /* bar centres, rows 10..30 */
        float er = 0;
        for (int y = 10; y < 30; y++) {
            float r, gg, bb;
            px(fb[y * 640 + b * 80 + 40], &r, &gg, &bb);
            er += fabsf(r - bars[b][0]) + fabsf(gg - bars[b][1]) + fabsf(bb - bars[b][2]);
        }
        er /= 20 * 3;
        if (er > c->bar_err) c->bar_err = er;
    }
    for (int y = rows / 3 + 6; y < rows - 4; y += 7) {      /* frame row 2y + par: dark if even, bright if odd */
        float acc = 0;
        for (int x = 120; x < 200; x++) { float r, gg, bb; px(fb[y * 640 + x], &r, &gg, &bb); acc += 0.299f * r + 0.587f * gg + 0.114f * bb; }
        float want = par ? 0.8f : 0.2f, e = fabsf(acc / 80 - want);
        if (e > c->grad_err) c->grad_err = e;
        if (g_verbose > 1 && e > 0.3f) printf("    field %d par %d row %d pattern %.2f (want %.2f) cuts %u\n", idx, par, y, acc / 80, want, cvbs_stats(d)->cuts);
    }
    {   /* chroma: decoded U/V of the 6 coloured bars vs truth -> gain and hue error (least squares, complex) */
        double nr = 0, ni = 0, dd = 0;
        for (int b = 1; b < 7; b++) {
            float y0 = 0.299f * bars[b][0] + 0.587f * bars[b][1] + 0.114f * bars[b][2];
            double tu = 0.492 * (bars[b][2] - y0), tv = 0.877 * (bars[b][0] - y0), du = 0, dv = 0;
            for (int x = b * 80 + 30; x < b * 80 + 50; x++) {
                float r, gg, bb; px(fb[20 * 640 + x], &r, &gg, &bb);
                float yy = 0.299f * r + 0.587f * gg + 0.114f * bb;
                du += 0.492 * (bb - yy) / 20; dv += 0.877 * (r - yy) / 20;
            }
            nr += du * tu + dv * tv; ni += dv * tu - du * tv; dd += tu * tu + tv * tv;
        }
        c->cgain += sqrt(nr * nr + ni * ni) / dd; c->chue += atan2(ni, nr) * 180 / M_PI; c->nc++;
    }
    int y = rows - 10;                                      /* 50 % crossing of the step */
    for (int x = 440; x < 520; x++) {
        float r0, g0, b0, r1, g1, b1;
        px(fb[y * 640 + x], &r0, &g0, &b0);
        px(fb[y * 640 + x + 1], &r1, &g1, &b1);
        if (g0 < 0.5f && g1 >= 0.5f) { c->step_x += x + (0.5f - g0) / (g1 - g0) + 0.5f; c->nstep++; break; }
    }
}

static void test_standard(const char *name, const cvbs_std_t *S, double cnr, double holes)
{
    bars = cnr > 0 ? BARS_LOW : BARS;
    gen_t g = { S, 15.36e6, cnr, 0.6, holes, 0 };
    chk_t c = { &g, 0, 0, 0, 0, 0, 0, 0, 0 };
    run_t r = run(&g, (long)(0.25 * 15.36e6), check_field, &c);
    double sx = c.nstep ? c.step_x / c.nstep : -1;
    printf("%-22s fields %2d il %d par %d/%d conc %4.1f%%  bars %.3f  chroma gain %.3f hue %+5.1f deg  parity-rows %.3f  step x %.2f\n",
           name, r.fields, r.il, r.par_ok, r.par_seen, 100 * r.conc, c.bar_err, c.nc ? c.cgain / c.nc : 0, c.nc ? c.chue / c.nc : 0, c.grad_err, sx);
    double want_fields = 0.25 * (S->id == CVBS_PAL ? 50.0 : 59.94);
    CHECK(r.fields >= want_fields - 4, "%s: %d fields (want ~%.0f)", name, r.fields, want_fields);
    CHECK(r.il == 1 && r.par_ok == r.par_seen, "%s: interlace/parity", name);
    CHECK(c.bar_err < (cnr > 0 ? 0.15 : 0.04), "%s: colour bars off by %.3f", name, c.bar_err);   /* noise: RGB clipping bias */
    CHECK(c.grad_err < 0.12, "%s: frame-row parity pattern off by %.3f", name, c.grad_err);
    CHECK(c.nc && fabs(c.cgain / c.nc - 1.0) < (cnr > 0 ? 0.12 : 0.04) && fabs(c.chue / c.nc) < 3.0, "%s: chroma gain %.3f hue %.1f", name, c.cgain / c.nc, c.chue / c.nc);
    CHECK(fabs(sx - 480.0) < 1.0, "%s: horizontal step at %.2f (want 480)", name, sx);
}

/* moving bar + holes: concealed rows must follow the motion (newest field), never a black band */
typedef struct { int checked; double worst; } mv_t;
static void check_motion(const cvbs_t *d, int idx, void *ctx)
{
    mv_t *m = (mv_t *)ctx;
    if (idx < 6) return;
    int rows, par;
    const uint32_t *fb = cvbs_field(d, &rows, &par);
    int f = idx - 1;                                         /* not exact: compare row profiles instead */
    (void)f;
    double worst = 0;
    for (int y = 0; y < rows; y += 3) {                      /* every row has the bar somewhere: one bright run */
        int bright = 0;
        for (int x = 0; x < 640; x++) bright += ((fb[y * 640 + x] >> 8) & 255) > 128;
        double e = fabs(bright - 40.0) / 40.0;
        if (e > worst) worst = e;
    }
    if (worst > m->worst) {
        m->worst = worst;
        if (g_verbose) printf("    motion worst %.2f at field %d\n", worst, idx);
    }
    m->checked++;
}

static void check_yuv(const cvbs_t *d, int field, void *ctx)
{
    if (field < 4) return;
    int color = *(const int *)ctx;
    CHECK(cvbs_is_yuv(d) && cvbs_stats(d)->color == color, "HYBRID color gate");
    int rows, frame_h, full;
    unsigned native[640];
    cvbs_native_geometry(d, &rows, &frame_h, &full);
    CHECK(full && rows == frame_h && (rows == 480 || rows == 576), "HYBRID weave geometry");
    cvbs_render_native_rows(d, native, 640, 0, 1);
    const uint8_t *line = (const uint8_t *)native;
    for (int x = 0; x < 640; ++x) CHECK(line[x] >= 16 && line[x] <= 235, "studio-range luma");
    if (!color) {
        for (int x = 640; x < 1280; ++x) CHECK(line[x] == 128, "monochrome chroma");
    }
}

typedef struct { int full_scale; float gain, black; int lo_y, hi_y; } ae_chk_t;
static void check_ae(const cvbs_t *d, int idx, void *ctx)
{
    ae_chk_t *c = (ae_chk_t *)ctx;
    if (idx < 10) return;
    int rows, frame_h, full;
    unsigned native[640];
    cvbs_native_geometry(d, &rows, &frame_h, &full);
    cvbs_render_native_rows(d, native, 640, 0, 1);
    const uint8_t *line = (const uint8_t *)native;
    c->gain = d->ae_gain;
    c->black = d->ae_black;
    c->lo_y = line[160];
    c->hi_y = line[480];
}

/* A transmitter's levels drift along each field. An even picture must stay even: no brightness edge where one
 * strip ends and the next begins, and the same contrast in the whole field. */
typedef struct { double sum[CVBS_H_MAX]; int n, rows; } even_t;
static void add_rows(const cvbs_t *d, int idx, void *ctx)
{
    even_t *e = (even_t *)ctx;
    int rows, par;
    if (idx < 10) return;
    const uint8_t *f = (const uint8_t *)cvbs_field(d, &rows, &par);
    e->rows = rows;
    e->n++;
    for (int y = 0; y < rows; y++)
        for (int x = 100; x < 540; x++) e->sum[y] += f[y * CVBS_YUV_ROW + x] / 440.0;
}

static void test_level_drift(void)
{
    const cvbs_std_t *const std[2] = { &CVBS_STD_NTSC_M, &CVBS_STD_PAL_BG };
    for (int s = 0; s < 2; s++)
        for (int sign = -1; sign <= 1; sign++) {
            gen_t g = { std[s], 15.36e6, 25, 0.0, 0, 7 };
            even_t e = {{0}, 0, 0};
            g_tilt = 0.7 * sign;
            run(&g, (long)(0.6 * g.fs), add_rows, &e);
            double edge = 0.0, lo = 1e9, hi = -1e9;
            for (int y = 4; y < e.rows - 4; y++) { double m = e.sum[y] / e.n; lo = fmin(lo, m); hi = fmax(hi, m); }
            for (int k = 1; k < CVBS_STRIPS; k++) {
                const int b = k * e.rows / CVBS_STRIPS;
                double up = 0.0, dn = 0.0;
                for (int i = 0; i < 4; i++) { up += e.sum[b - 1 - i] / (4.0 * e.n); dn += e.sum[b + i] / (4.0 * e.n); }
                edge = fmax(edge, fabs(dn - up));
            }
            printf("%s level drift %+.1f: strip edge %.2f, whole field %.2f of 219\n", s ? "PAL" : "NTSC", g_tilt, edge, hi - lo);
            CHECK(e.n > 10 && edge < 0.6, "brightness edge between strips: %.2f", edge);
            CHECK(hi - lo < 3.0, "even picture rendered uneven: %.2f", hi - lo);
        }
    g_tilt = 0.0;
}

/* The levels move with the tuning: that tells how far off the channel is. */
static void saw_carrier(const cvbs_t *d, int idx, void *ctx) { if (idx > 10) *(int *)ctx = cvbs_carrier_khz(d); }
static void test_carrier(void)
{
    const cvbs_std_t *const std[2] = { &CVBS_STD_NTSC_M, &CVBS_STD_PAL_BG };
    for (int s = 0; s < 2; s++)
        for (int mhz = -1; mhz <= 5; mhz++) {
            gen_t g = { std[s], 15.36e6, 0, 0.6, 0, 0 };
            int khz = 99999;
            bars = BARS;
            g_detune = mhz * 256.0 / 15.36;
            run(&g, (long)(0.6 * g.fs), saw_carrier, &khz);
            CHECK(abs(khz - 1000 * mhz) < 350, "%s, transmitter %+d MHz: %d kHz", s ? "PAL" : "NTSC", mhz, khz);
        }
    g_detune = 0;
    cvbs_t *d = calloc(1, cvbs_sizeof());
    cvbs_cfg_t cfg = { 15360000u, CVBS_AUTO, CVBS_MODE_COLOR, CVBS_DEINT_BOB, 1, 1, 0 };
    cvbs_init(d, &cfg);
    d->blank = -42.4f; d->sync_h = 34.8f;    /* a drone on A1, bench recording, with the polarity turned over */
    CHECK(d->cfg.invert && abs(cvbs_carrier_khz(d)) < 100, "%d", cvbs_carrier_khz(d));
    d->blank += 16.67f;
    CHECK(abs(cvbs_carrier_khz(d) + 1000) < 100, "%d", cvbs_carrier_khz(d));
    free(d);
}

/* The stream can miss a piece without a mark (a short radio dropout, a capture). The old line grid then fits by
 * chance: half a line off it still meets the equalizing pulses, a whole number of lines off it meets every line,
 * but the picture is shifted. Both have to end. */
typedef struct { const gen_t *g; double off; int on, fields, back; uint32_t vertical, resets; } gap_t;
static void see_gap(const cvbs_t *d, int idx, void *ctx)
{
    gap_t *c = (gap_t *)ctx;
    const int nl = c->g->S->id == CVBS_PAL ? 625 : 525;
    const double t = cvbs_gt(d, d->lam0);
    if (t < 0.15 * c->g->fs) return;
    /* half lines from where line 0 of this field belongs */
    const double h = ((t / c->g->fs + 3e-3) * c->g->S->fh + g_gap) * 2.0 - (d->par ? nl + 1 : 0);
    (void)idx;
    c->fields++;
    c->vertical = d->vertical_realigns;
    c->resets = d->resets;
    c->off = remainder(h, 2.0 * nl);
    c->on = 100 * d->active_h_edges / d->rows;
    if (fabs(c->off) > 0.3 || c->on < 90) c->back = c->fields;      /* the last field that was wrong */
}

static double h_fade(double t)
{
    return t >= 0.130 && t < 0.150 ? -60.0 : 36.0;
}

/* A phase step of two microseconds puts sync outside the tracking window.
 * Recover on the existing grid without waiting for a full reacquisition. */
static void test_h_return(void)
{
    for (int pal = 0; pal < 2; pal++) {
        gen_t g = { pal ? &CVBS_STD_PAL_BG : &CVBS_STD_NTSC_M, 15.36e6, 0, 0.6, 0, 0 };
        for (int sign = -1; sign <= 1; sign++) {
            /* Also test a 20 ms loss with an unchanged transmitter clock. */
            g_cnr_at = sign == 0 ? h_fade : NULL;
            gap_t c = { .g = &g };
            g_gap = sign * 2e-6 * g.S->fh;
            run(&g, (long)(0.35 * g.fs), see_gap, &c);
            g_cnr_at = NULL;
            printf("%s H step %+d us: %d affected fields, %d%% final sync\n",
                   pal ? "PAL" : "NTSC", sign * 2, c.back, c.on);
            CHECK(c.fields >= 8 && c.back <= 2 && c.on >= 95 && fabs(c.off) < 0.005,
                  "H recovery pal=%d sign=%d fields=%d last_bad=%d offset=%g", pal, sign, c.fields, c.back, c.off);
        }
    }
    g_gap = 0.0;
}

static void test_gaps(void)
{
    const cvbs_std_t *const std[2] = { &CVBS_STD_NTSC_M, &CVBS_STD_PAL_BG };
    static const double gaps[] = { 0.0, 80.25, 37.5, 120.5, 12.0, 100.0, 262.0, 263.0, 312.0, 313.0 };
    for (int s = 0; s < 2; s++)
        for (unsigned i = 0; i < sizeof gaps / sizeof *gaps; i++) {
            gen_t g = { std[s], 15.36e6, 0, 0.6, 0, 0 };
            gap_t c = { .g = &g };
            g_gap = gaps[i];
            run(&g, (long)(0.5 * g.fs), see_gap, &c);
            printf("%s gap of %.2f lines: right after %d fields, V realign=%u H resets=%u\n",
                   s ? "PAL" : "NTSC", gaps[i], c.back, c.vertical, c.resets);
            if (gaps[i] == 37.5)
                CHECK(g_cov.direct_swaps == 1 || (c.vertical == 1 && c.resets == 1 && c.back <= 5),
                      "half-line jump must recover by confirmed replacement or phase correction");
            if (gaps[i] == 12.0 || gaps[i] == 100.0)
                CHECK(c.vertical == 1 && c.resets == 1 && c.back <= 4,
                      "whole-line gap must recover within four fields on the same H grid");
            CHECK(c.fields > 8 && c.on >= 90, "%s, gap of %.2f lines: %d%% of the lines in sync", s ? "PAL" : "NTSC", gaps[i], c.on);
            CHECK(fabs(c.off) < 0.3, "%s, gap of %.2f lines: picture off by %.1f half lines", s ? "PAL" : "NTSC", gaps[i], c.off);
        }
    g_gap = 0.0;
}

/* ================================================================ Phase 1A: picture tuning, kernels, strips */

#define YR CVBS_YUV_ROW
static unsigned k_seed = 99;
static int krand(void) { k_seed = 1664525u * k_seed + 1013904223u; return (int)(k_seed >> 24); }

static void tune_base(int preset, int deint, int mode)
{
    memset(&g_tune, 0, sizeof g_tune);
    g_tune.preset = preset;
    g_tune.deint = deint;
    g_tune.mode = mode;
    g_tune_on = 1;
}

static uint64_t fnv(uint64_t h, const void *p, size_t n)
{
    const uint8_t *b = (const uint8_t *)p;
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 0x100000001b3ull;
    return h;
}

/* every output of each field: the field rows, all native (deinterlaced) rows and the 640x360 canvas */
typedef struct { uint64_t h; int fields; } fhash_t;
static uint32_t g_nat[2 * CVBS_H_MAX * CVBS_W], g_canvas[640 * 360];
static void hash_fields(const cvbs_t *d, int idx, void *ctx)
{
    fhash_t *hs = (fhash_t *)ctx;
    int rows, par, nrows, frame_h, full;
    const size_t rb = cvbs_is_yuv(d) ? YR : CVBS_W * 4;
    const uint8_t *f = (const uint8_t *)cvbs_field(d, &rows, &par);
    (void)idx;
    hs->h = fnv(hs->h, f, (size_t)rows * rb);
    hs->h = fnv(hs->h, &par, sizeof par);
    cvbs_native_geometry(d, &nrows, &frame_h, &full);
    cvbs_render_native_rows(d, g_nat, CVBS_W, 0, nrows);
    hs->h = fnv(hs->h, g_nat, (size_t)nrows * rb);
    cvbs_blit_640x360(d, g_canvas, 1);
    hs->h = fnv(hs->h, g_canvas, sizeof g_canvas);
    hs->fields++;
}

static uint64_t hash_run(const gen_t *g, long n, int *fields)
{
    fhash_t hs = { 1469598103934665603ull, 0 };
    run(g, n, hash_fields, &hs);
    if (fields) *fields = hs.fields;
    return hs.h;
}

/* HYBRID fields CAP_FIRST .. CAP_FIRST + CAP_N - 1 of a run into slot g_cap_slot: field rows and native rows */
#define CAP_N 6
#define CAP_FIRST 6
static uint8_t g_cap[2][CAP_N][CVBS_H_MAX * YR];
static uint32_t g_capn[2][CAP_N][CVBS_H_MAX * YR / 2];
static int g_cap_slot, g_cap_cnt[2], g_cap_rows[2], g_cap_nrows[2], g_cap_par[2][CAP_N];
static void capture(const cvbs_t *d, int idx, void *ctx)
{
    const int k = idx - CAP_FIRST, s = g_cap_slot;
    int rows, par, nrows, frame_h, full;
    (void)ctx;
    if (k < 0 || k >= CAP_N || !cvbs_is_yuv(d)) return;
    const uint8_t *f = (const uint8_t *)cvbs_field(d, &rows, &par);
    memcpy(g_cap[s][k], f, (size_t)rows * YR);
    cvbs_native_geometry(d, &nrows, &frame_h, &full);
    cvbs_render_native_rows(d, g_capn[s][k], CVBS_W, 0, nrows);       /* YUV: rows 2 * 640 bytes apart */
    g_cap_rows[s] = rows;
    g_cap_nrows[s] = nrows;
    g_cap_par[s][k] = par;
    g_cap_cnt[s] = k + 1;
}

static run_t capture_run(const gen_t *g, double seconds, int slot)
{
    g_cap_slot = slot;
    g_cap_cnt[slot] = 0;
    return run(g, (long)(seconds * g->fs), capture, NULL);
}

static const cvbs_std_t *std_of(int pal) { return pal ? &CVBS_STD_PAL_BG : &CVBS_STD_NTSC_M; }

/* --- cfg: magic gate, clamping, strip count only at a field boundary */
static void test_cfg_sanitize(void)
{
    cvbs_t *d = calloc(1, cvbs_sizeof());
    cvbs_cfg_t c = { .fs = 15360000, .std = CVBS_NTSC };
    c.ext_magic = CVBS_CFG_EXT_MAGIC;
    c.contrast = 100; c.brightness = -100; c.gamma = 127; c.sharpness = 9; c.n_strips = 2; c.despike = 7; c.mono_comb = 2;
    cvbs_init(d, &c);
    CHECK(d->cfg.contrast == CVBS_ADJ_MAX && d->cfg.brightness == -CVBS_ADJ_MAX && d->cfg.gamma == CVBS_ADJ_MAX &&
          d->cfg.sharpness == CVBS_SHARP_MAX && d->cfg.despike == 1 && d->cfg.mono_comb == 1 && d->n_str == CVBS_STRIPS &&
          d->gamma_on, "cfg clamped to the documented ranges");
    c.n_strips = 99;
    cvbs_config(d, &c);
    CHECK(d->n_str == CVBS_STRIPS_MAX, "n_strips clamped to %d (got %d)", CVBS_STRIPS_MAX, d->n_str);
    c.n_strips = 6;
    d->strip = 2;                                            /* mid-field: the new count waits for the next field */
    cvbs_config(d, &c);
    CHECK(d->n_str == CVBS_STRIPS_MAX && d->n_str_req == 6, "strip count changed inside a field");
    d->strip = 0;
    cvbs_reset(d);
    CHECK(d->n_str == 6, "strip count not taken at the field boundary");
    d->strip = 2;                                            /* Low Latency on or off: no field in two geometries */
    c.deint = CVBS_DEINT_ADAPTIVE;
    cvbs_config(d, &c);
    CHECK(d->strip == 0, "deinterlacer changed inside a field");
    d->strip = 2;
    cvbs_config(d, &c);
    CHECK(d->strip == 2, "the same cfg restarted the field");
    d->strip = 0;
    c.ext_magic = 0;                                         /* no magic: every tuning field off / neutral */
    cvbs_config(d, &c);
    CHECK(!d->cfg.despike && !d->cfg.mono_comb && !d->cfg.contrast && !d->cfg.brightness && !d->cfg.gamma &&
          !d->cfg.sharpness && d->cfg.n_strips == CVBS_STRIPS && !d->gamma_on, "tuning fields honoured without the magic");
    free(d);
}

/* --- default off: all new fields 0, explicitly neutral with the magic, or garbage without it: identical output */
static void test_default_off(void)
{
    static const struct { int pal, preset, deint, mode; } C[] = {
        { 0, CVBS_PRESET_QUALITY, CVBS_DEINT_ELA, CVBS_MODE_COLOR },
        { 1, CVBS_PRESET_QUALITY, CVBS_DEINT_ADAPTIVE, CVBS_MODE_COLOR },
        { 0, CVBS_PRESET_HYBRID, CVBS_DEINT_ADAPTIVE, CVBS_MODE_COLOR },
        { 1, CVBS_PRESET_HYBRID, CVBS_DEINT_BOB, CVBS_MODE_COLOR },
        { 0, CVBS_PRESET_HYBRID, CVBS_DEINT_WEAVE, CVBS_MODE_MONO },
    };
    bars = BARS;
    for (unsigned i = 0; i < sizeof C / sizeof *C; i++) {
        gen_t g = { std_of(C[i].pal), 15.36e6, 0, 0.6, 0, 0 };
        uint64_t h[3];
        int nf[3];
        for (int v = 0; v < 3; v++) {
            tune_base(C[i].preset, C[i].deint, C[i].mode);
            if (v == 1) { g_tune.ext_magic = CVBS_CFG_EXT_MAGIC; g_tune.n_strips = CVBS_STRIPS; }
            if (v == 2) {
                g_tune.ext_magic = 0x12345678u; g_tune.despike = 1; g_tune.mono_comb = 1; g_tune.contrast = 17;
                g_tune.brightness = -9; g_tune.gamma = 13; g_tune.sharpness = 3; g_tune.n_strips = 8;
            }
            h[v] = hash_run(&g, (long)(0.2 * g.fs), &nf[v]);
        }
        g_tune_on = 0;
        CHECK(nf[0] >= 8 && nf[1] == nf[0] && nf[2] == nf[0] && h[1] == h[0] && h[2] == h[0],
              "default-off case %u: outputs differ (%d/%d/%d fields)", i, nf[0], nf[1], nf[2]);
    }
}

/* --- deinterlacer kernels: vector == scalar reference, bit for bit; the edges of the motion test */
static void fill_rows(int mode, uint8_t *A, uint8_t *B, uint8_t *A2, uint8_t *B2, uint8_t *pr)
{
    for (int x = 0; x < YR; x++) {
        int a, b;
        if (mode == 0 || mode == 2) {                        /* random; only the extremes (16-bit costs, ties) */
            for (int k = 0; k < 5; k++) {
                uint8_t *p = k == 0 ? A : k == 1 ? B : k == 2 ? A2 : k == 3 ? B2 : pr;
                p[x] = (uint8_t)(mode ? (krand() & 1 ? 255 : 0) : krand());
            }
            continue;
        }
        if (mode == 1) { a = (x * 3 + 40) & 255; b = ((x + 2) * 3 + 40) & 255; }   /* diagonal ramps */
        else if (mode == 3) { a = 100 + krand() % 3; b = 100 + krand() % 3; }       /* cost ties */
        else { a = krand(); b = krand(); }
        A[x] = (uint8_t)a;
        B[x] = (uint8_t)b;
        pr[x] = (uint8_t)krand();
        const int m = mode == 4 ? (x % CVBS_W) / 40 * 3 - 12 : krand() % 7 - 3;   /* 4: motion across all weights */
        A2[x] = (uint8_t)clampi(a - m, 0, 255);
        B2[x] = (uint8_t)clampi(b - (mode == 4 ? m : krand() % 7 - 3), 0, 255);
    }
    if (mode == 5) { memcpy(A2, A, YR); memcpy(B2, B, YR); }   /* still: the woven row, exactly */
}

static void adaptive_impl(int impl, const uint8_t *A, const uint8_t *B, const uint8_t *A2, const uint8_t *B2,
                          const uint8_t *pr, uint8_t *o)
{
    memset(o, 0xa5, YR);
    if (impl == 0) cvbs_adaptive_row_ref(A, B, A2, B2, pr, o);
    else if (impl == 1) cvbs_adaptive_row(A, B, A2, B2, pr, o);
#ifdef HAVE_NEON_MODEL
    else adaptive_row_neon(A, B, A2, B2, pr, o);
#endif
}

static void ela_impl(int impl, const uint8_t *A, const uint8_t *B, uint8_t *o)
{
    memset(o, 0x5a, YR);
    if (impl == 0) cvbs_ela_row_ref(A, B, o);
    else if (impl == 1) cvbs_ela_row(A, B, o);
#ifdef HAVE_NEON_MODEL
    else ela_row_neon(A, B, o);
#endif
}

#ifdef HAVE_NEON_MODEL
#define N_IMPL 3
#else
#define N_IMPL 2
#endif

static void test_deint_kernels(void)
{
    static uint8_t A[YR], B[YR], A2[YR], B2[YR], pr[YR], ref[YR], out[YR];
    int bad_ela = 0, bad_ad = 0, bad_still = 0, bad_div = 0;
    for (int t = 0; t < 600; t++) {
        const int mode = t % 6;
        fill_rows(mode, A, B, A2, B2, pr);
        ela_impl(0, A, B, ref);
        for (int i = 1; i < N_IMPL; i++) { ela_impl(i, A, B, out); bad_ela += memcmp(ref, out, YR) != 0; }
        adaptive_impl(0, A, B, A2, B2, pr, ref);
        for (int i = 1; i < N_IMPL; i++) { adaptive_impl(i, A, B, A2, B2, pr, out); bad_ad += memcmp(ref, out, YR) != 0; }
        if (mode == 5) bad_still += memcmp(ref, pr, YR) != 0;
    }
    printf("deinterlacer kernels: %d implementations x 600 rows, ELA %d / ADAPTIVE %d differ\n", N_IMPL, bad_ela, bad_ad);
    CHECK(!bad_ela, "ELA row: vector differs from the scalar reference in %d rows", bad_ela);
    CHECK(!bad_ad, "ADAPTIVE row: vector differs from the scalar reference in %d rows", bad_ad);
    CHECK(!bad_still, "ADAPTIVE on a still picture is not the woven row");
    /* the vector arithmetic: m = S / 5 as a doubling multiply-high, ((o - p) * 32 j) >> 8 == ((o - p) * j) >> 3 */
    for (int S = 0; S <= 2550; S++) bad_div += ((2 * S * 6554) >> 16) != S / 5;
    for (int dd = -255; dd <= 255; dd++)
        for (int j = 0; j <= 8; j++) bad_div += ((dd * 32 * j) >> 8) != ((dd * j) >> 3);
    CHECK(!bad_div, "ADAPTIVE vector arithmetic identities fail %d times", bad_div);
    /* motion test at the row ends: the 5-px sum repeats the edge pixel. A change of 40 at pixel 0 (and W-1) only:
     * sums 120 / 80 / 40 / 0 at x = 0 / 1 / 2 / 3 -> weights 256 / 256 / 64 / 0 of ELA (100) over the woven row (50) */
    memset(A, 100, YR); memset(B, 100, YR); memset(pr, 50, YR);
    memcpy(A2, A, YR); memcpy(B2, B, YR);
    A2[0] = A2[CVBS_W - 1] = 60;
    static const int ex[4] = { 100, 100, 62, 50 };
    for (int i = 0; i < N_IMPL; i++) {
        adaptive_impl(i, A, B, A2, B2, pr, out);
        int ok = 1;
        for (int k = 0; k < 4; k++) {
            ok &= out[k] == ex[k] && out[CVBS_W - 1 - k] == ex[k];
            if (k < 3) {                                       /* chroma pairs (0,1) (2,3) (4,5): stronger weight */
                const int w = k == 0 ? 100 : k == 1 ? 62 : 50, c = CVBS_W / 2;
                ok &= out[CVBS_W + k] == w && out[CVBS_W + c + k] == w;
                ok &= out[CVBS_W + c - 1 - k] == w && out[CVBS_W + 2 * c - 1 - k] == w;
            }
        }
        CHECK(ok, "ADAPTIVE edge pixels (implementation %d): %d %d %d %d", i, out[0], out[1], out[2], out[3]);
    }
}

/* --- weak_adapt: the woven row tested against the frame before (cvbs_adaptive_row_p) */
static void test_deint_prev(void)
{
    static uint8_t A[YR], B[YR], A2[YR], B2[YR], pr[YR], p3[YR], ref[YR], out[YR];
    static const int THR[] = { 6, 7, 12, 40 };
    int bad = 0, bad_same = 0;
    for (int t = 0; t < 600; t++) {
        fill_rows(t % 6, A, B, A2, B2, pr);
        for (int k = 0; k < 4; k++) {
            for (int x = 0; x < YR; x++) p3[x] = (uint8_t)(t & 1 ? krand() : clampi(pr[x] + (x % CVBS_W) / 40 * 3 - 20, 0, 255));
            cvbs_adaptive_row_p_ref(A, B, A2, B2, pr, p3, ref, THR[k]);
            memset(out, 0x5a, YR);
            cvbs_adaptive_row_p(A, B, A2, B2, pr, p3, out, THR[k]);
            bad += memcmp(ref, out, YR) != 0;
#ifdef HAVE_NEON_MODEL
            memset(out, 0x5a, YR);
            adaptive_row_neon_p(A, B, A2, B2, pr, p3, out, THR[k]);
            bad += memcmp(ref, out, YR) != 0;
#endif
            /* the woven row unchanged since the frame before: exactly the test of the rows around alone */
            cvbs_adaptive_row_t_ref(A, B, A2, B2, pr, ref, THR[k]);
            cvbs_adaptive_row_p_ref(A, B, A2, B2, pr, pr, out, THR[k]);
            bad_same += memcmp(ref, out, YR) != 0;
        }
    }
    printf("ADAPTIVE with the woven row's own test: %d differ, %d differ on an unchanged row\n", bad, bad_same);
    CHECK(!bad, "ADAPTIVE + previous frame: vector differs from the scalar reference in %d rows", bad);
    CHECK(!bad_same, "ADAPTIVE + previous frame: an unchanged woven row changes the result in %d rows", bad_same);
    /* a dark branch that crossed the other field only: rows around still, woven row changed -> interpolated */
    memset(A, 150, YR); memset(pr, 150, YR); memset(p3, 150, YR);
    memset(pr + 300, 40, 4);
    cvbs_adaptive_row_ref(A, A, A, A, pr, out);
    CHECK(out[301] == 40, "the shipped test weaves the ghost (%d)", out[301]);
    cvbs_adaptive_row_p(A, A, A, A, pr, p3, out, 6);
    CHECK(out[300] == 150 && out[303] == 150, "ghost of the other field left: %d %d", out[300], out[303]);
}

/* --- gamma table and its row kernel */
static void test_gamma_lut(void)
{
    uint8_t lut[256], a[640], b[640], c[640];
    cvbs_gamma_lut(0, lut);
    int id = 1;
    for (int v = 0; v < 256; v++) id &= lut[v] == v;
    CHECK(id, "gamma 0 is not the identity");
    for (int gm = -CVBS_ADJ_MAX; gm <= CVBS_ADJ_MAX; gm += 5) {
        cvbs_gamma_lut(gm, lut);
        int mono = 1, dir = 1, bad = 0;
        for (int v = 1; v < 256; v++) mono &= lut[v] >= lut[v - 1];
        for (int v = 0; v < 256; v++) dir &= gm > 0 ? lut[v] >= v : gm < 0 ? lut[v] <= v : lut[v] == v;
        const int ends = lut[0] == 0 && lut[16] == 16 && lut[235] == 235 && lut[255] == 255;
        CHECK(mono && dir && ends, "gamma %d table: monotonic %d, direction %d, ends %d", gm, mono, dir, ends);
        if (gm == CVBS_ADJ_MAX) CHECK(lut[125] >= 135, "gamma +%d lifts mid grey 125 to %d only", gm, lut[125]);
        if (gm == -CVBS_ADJ_MAX) CHECK(lut[125] <= 115, "gamma -%d lowers mid grey 125 to %d only", -gm, lut[125]);
        for (int x = 0; x < 640; x++) a[x] = b[x] = c[x] = (uint8_t)krand();
        cvbs_gamma_row_ref(lut, a, 640);
        cvbs_gamma_row(lut, b, 640);
        bad += memcmp(a, b, sizeof a) != 0;
#ifdef HAVE_NEON_MODEL
        gamma_row_neon(lut, c, 640);
        bad += memcmp(a, c, sizeof a) != 0;
#endif
        CHECK(!bad, "gamma %d row kernel differs from the table", gm);
    }
}

#ifdef CVBS_CS_KERNELS
/* --- chroma_smooth kernels: vector == scalar reference bit for bit; the integer arithmetic against the first
 * (float, divide) version: gate weight at most 1 above the division, coring within 1 code of the square root */
static void cs_fill(int mode, uint8_t *row)
{
    for (int x = 0; x < YR; x++) {
        int v;
        if (mode == 0) v = krand();                                           /* anything */
        else if (mode == 1) v = (x < CVBS_W ? 110 : 140) + krand() % 9 - 4;  /* weak colour, grain */
        else if (mode == 2) v = (x < CVBS_W ? 60 : 128) + krand() % 41 - 20; /* around the gates */
        else v = krand() & 1 ? 0 : 255;                                       /* extremes */
        row[x] = (uint8_t)v;
    }
}

static void test_cs_kernels(void)
{
    static uint8_t y[YR], up[YR], dn[YR], ref[YR], out[YR];
    static const float NZ[] = { 0.0f, 1.5f, 4.0f, 10.0f, 40.0f, 120.0f };
    int bad_v = 0, bad_c = 0, bad_w = 0, bad_g = 0, worst_g = 0;
    for (int t = 0; t < 720; t++) {
        cvbs_cs_gate_t g;
        cvbs_cs_gate(NZ[t % 6], &g);
        cs_fill((t / 6) % 4, y);
        cs_fill((t / 24) % 4, up);
        cs_fill((t / 3) % 4, dn);
        if (t % 5 == 0) memcpy(up, y, YR);                                    /* full weight */
        const int which = t % 3;                                              /* 0 both, 1 up only, 2 down only */
        const uint8_t *uy = which != 2 ? up : 0, *uc = which != 2 ? up + CVBS_W : 0;
        const uint8_t *dy = which != 1 ? dn : 0, *dc = which != 1 ? dn + CVBS_W : 0;
        memcpy(ref, y, YR);
        cvbs_cs_vert_row_ref(ref + CVBS_W, ref, uy, uc, dy, dc, &g);
        memcpy(out, y, YR);
        cvbs_cs_vert_row(out + CVBS_W, out, uy, uc, dy, dc, &g);
        bad_v += memcmp(ref, out, YR) != 0;
#ifdef HAVE_NEON_MODEL
        memcpy(out, y, YR);
        cs_vert_row_neon(out + CVBS_W, out, uy, uc, dy, dc, &g);
        bad_v += memcmp(ref, out, YR) != 0;
#endif
    }
    /* coring: every (Cb, Cr) pair, strengths up to the table's 30 codes */
    static const float S[] = { 0.0625f, 0.5f, 1.0f, 2.5f, 5.0f, 10.0f, 30.0f };
    static int16_t lut[CS_GLUT];
    for (int k = 0; k < (int)(sizeof S / sizeof *S); k++) {
        cvbs_cs_core_lut(S[k], lut);
        for (int b0 = 0; b0 < 256; b0 += CVBS_W / 2 / 256 + 1) {
            uint8_t c0[CVBS_W], c1[CVBS_W], c2[CVBS_W];
            for (int i = 0; i < CVBS_W / 2; i++) {             /* Cb = b0 + i / 256 .., Cr = all values */
                c0[i] = (uint8_t)((b0 + i / 256) & 255);
                c0[CVBS_W / 2 + i] = (uint8_t)((i * 37 + b0) & 255);
            }
            memcpy(c1, c0, sizeof c0); cvbs_cs_core_row_ref(c1, lut);
            memcpy(c2, c0, sizeof c0); cvbs_cs_core_row(c2, lut);
            bad_c += memcmp(c1, c2, sizeof c1) != 0;
#ifdef HAVE_NEON_MODEL
            memcpy(c2, c0, sizeof c0); cs_core_row_neon(c2, lut);
            bad_c += memcmp(c1, c2, sizeof c1) != 0;
#endif
            for (int i = 0; i < CVBS_W / 2; i++) {             /* the float rule of the first version */
                const int u = c0[i] - 128, v = c0[CVBS_W / 2 + i] - 128, m2 = u * u + v * v;
                const double s2 = (double)S[k] * S[k], gf = m2 > s2 ? sqrt((m2 - s2) / m2) : 0.0;
                const int eu = abs(c1[i] - (128 + (int)lround(u * gf))), ev = abs(c1[CVBS_W / 2 + i] - (128 + (int)lround(v * gf)));
                const int e = eu > ev ? eu : ev;
                worst_g = e > worst_g ? e : worst_g;
                bad_g += e > 1;
            }
        }
    }
    /* gate: the multiply by ceil(16384 / t) against the division of the first version */
    for (int n10 = 0; n10 <= 1200; n10 += 7) {
        cvbs_cs_gate_t g;
        cvbs_cs_gate(n10 / 10.0f, &g);
        const int T[2] = { g.ty, g.tc }, K[2] = { g.ky, g.kc };
        for (int j = 0; j < 2; j++)
            for (int dd = 0; dd <= 510; dd++) {
                const int t = T[j];
                const int wd = dd <= t ? 64 : dd >= 2 * t ? 0 : ((2 * t - dd) * 64) / t;
                int r = 2 * t - dd;
                r = r < 0 ? 0 : r > t ? t : r;
                bad_w += r * K[j] > 32767;
                r = (r * K[j]) >> 8;
                bad_w += r > 64;
                bad_w += r < wd || r > wd + 1;
            }
    }
    printf("chroma_smooth kernels: vertical %d / coring %d rows differ; gate %d off; coring %d pairs > 1 code (worst %d)\n",
           bad_v, bad_c, bad_w, bad_g, worst_g);
    CHECK(!bad_v, "chroma_smooth vertical row: vector differs from the scalar reference in %d rows", bad_v);
    CHECK(!bad_c, "chroma_smooth coring row: vector differs from the scalar reference in %d rows", bad_c);
    CHECK(!bad_w, "chroma_smooth gate weight off the division by more than +1 (or 16-bit overflow) %d times", bad_w);
    CHECK(!bad_g, "chroma_smooth coring more than 1 code off the square root in %d pairs", bad_g);
}
#endif

#ifdef CVBS_EXP_FLAGS
/* --- weak_adapt grain filter (motion sums scaled by q / 256): the NEON kernel == cvbs_grain_row_t_ref bit for bit,
 * from still to full-scale motion, for every q the wrapper sends it (0 .. 255; 256 is cvbs_grain_row) */
static void test_grain_t_kernel(void)
{
    static uint8_t prev[YR], cur[YR], ref[YR], out[YR];
    int bad_k = 0, bad_q = 0, rows = 0;
    for (int s = -1275; s <= 1275; s++)          /* SQDMULH by 128 q == the reference's (s * q) >> 8 */
        for (int q = 0; q < 256; q++) bad_q += ((2 * s * (q * 128)) >> 16) != ((s * q) >> 8);
    static const int Q[] = { 0, 1, 63, 64, 100, 128, 200, 255, 256 };
    const int nq = (int)(sizeof Q / sizeof *Q);
    for (int t = 0; t < 360; t++) {
        const int mode = t % 4, amp = mode == 0 ? 3 : mode == 1 ? 12 : mode == 2 ? 40 : 255;   /* still .. full motion */
        for (int x = 0; x < YR; x++) {
            prev[x] = (uint8_t)krand();
            cur[x] = (uint8_t)clampi(prev[x] + (int)(krand() % (2 * amp + 1)) - amp, 0, 255);
        }
        if (mode == 3 && (t & 4)) for (int x = 0; x < YR; x++) { prev[x] = x & 1 ? 255 : 0; cur[x] = 255 - prev[x]; }
        const int qy = Q[t % nq], qc = Q[(t / nq + t) % nq];
        memcpy(ref, cur, YR); cvbs_grain_row_t_ref(ref, prev, qy, qc);
        memcpy(out, cur, YR); cvbs_grain_row_t(out, prev, qy, qc);
        bad_k += memcmp(ref, out, YR) != 0;
#ifdef HAVE_NEON_MODEL
        if (qy < 256 || qc < 256) {
            memcpy(out, cur, YR); grain_row_t_neon(out, prev, qy, qc);
            bad_k += memcmp(ref, out, YR) != 0;
        }
#endif
        rows++;
    }
    printf("weak_adapt grain kernel: %d rows, %d differ; q scaling identity %d off\n", rows, bad_k, bad_q);
    CHECK(!bad_k, "weak_adapt grain row: vector differs from the scalar reference in %d rows", bad_k);
    CHECK(!bad_q, "weak_adapt grain q scaling: SQDMULH form off the reference %d times", bad_q);
}
#endif

/* --- cored peaking on one chunk: +-3 code grain untouched, real edges peaked, overshoot bounded */
static void test_sharpen_unit(void)
{
    float yb[64 + 6], Yb[64 + 4], *y = yb + 3, *Y = Yb + 2;   /* y[-3 .. 66], Y[-2 .. 65] */
    const float thr = SHARP_CORE, pk = SHARP_PEAK, k = 0.5f;   /* span 219: one unit = one code */
    int bad = 0;
    for (int t = 0; t < 200; t++) {
        for (int i = -3; i < 64 + 3; i++) y[i] = 120.0f + (float)(krand() % 7 - 3);
        cvbs_sharpen_chunk_f32(y, Y, thr, k, pk);
        for (int i = -2; i < 64 + 2; i++) bad += Y[i] != y[i];
    }
    CHECK(!bad, "cored sharpness changed %d pixels of +-3 code grain", bad);
    for (int i = -3; i < 64 + 3; i++) y[i] = i < 32 ? 60.0f : 160.0f;
    cvbs_sharpen_chunk_f32(y, Y, thr, k, pk);
    CHECK(Y[31] < 60.0f && Y[32] > 160.0f && Y[31] >= 60.0f - k * pk && Y[32] <= 160.0f + k * pk &&
          Y[10] == 60.0f && Y[50] == 160.0f, "peaking of a 100-code step: %.1f %.1f", Y[31], Y[32]);
}

/* --- despiker */
static int row_dev(const uint8_t *row, const uint8_t *ref, int thr, int *maxdev)   /* sum |row - ref|; count > thr */
{
    int sum = 0, n = 0;
    *maxdev = 0;
    for (int x = 0; x < CVBS_W; x++) {
        const int e = abs(row[x] - ref[x]);
        sum += e;
        n += e > thr;
        if (e > *maxdev) *maxdev = e;
    }
    return sum | (n << 20);
}

static void test_despike_dash(void)
{
    for (int pal = 0; pal < 2; pal++) {
        gen_t g = { std_of(pal), 15.36e6, 0, 0.6, 0, 8 };
        for (int on = 0; on < 2; on++) {
            tune_base(CVBS_PRESET_HYBRID, CVBS_DEINT_WEAVE, CVBS_MODE_COLOR);
            g_tune.ext_magic = CVBS_CFG_EXT_MAGIC;
            g_tune.despike = (uint8_t)on;
            capture_run(&g, 0.25, on);
        }
        g_tune_on = 0;
        const int n = g_cap_cnt[0] < g_cap_cnt[1] ? g_cap_cnt[0] : g_cap_cnt[1], rows = g_cap_rows[0];
        int others = 0, ok_off = 1, ok_on = 1, worst_sum = 0, worst_n = 0, worst_max = 0;
        for (int k = 0; k < n; k++) {
            for (int y = 0; y < rows; y++)
                if (y != DASH_R && y != DASH_R2) others += memcmp(g_cap[0][k] + y * YR, g_cap[1][k] + y * YR, YR) != 0;
            for (int t = 0; t < 2; t++) {
                const int r = t ? DASH_R2 : DASH_R;
                const uint8_t *sky = g_cap[1][k] + (r + 6) * YR;          /* a row of plain sky */
                int mx_off, mx_on;
                const int off = row_dev(g_cap[0][k] + r * YR, sky, 32, &mx_off), on = row_dev(g_cap[1][k] + r * YR, sky, 32, &mx_on);
                const int sum_on = on & 0xfffff, n_on = on >> 20, sum_off = off & 0xfffff;
                ok_off &= mx_off >= (t ? 40 : 100);                     /* the dash is there without the despiker */
                ok_on &= n_on <= 2 && sum_on <= 480 && 5 * sum_on < sum_off;
                if (sum_on > worst_sum) worst_sum = sum_on;
                if (n_on > worst_n) worst_n = n_on;
                if (mx_on > worst_max) worst_max = mx_on;
            }
        }
        printf("%s despiker, moving dashes: %d fields, residual worst sum %d, max %d, px > 32: %d; other rows changed: %d\n",
               pal ? "PAL" : "NTSC", n, worst_sum, worst_max, worst_n, others);
        CHECK(n >= 4 && ok_off, "%s: test dashes missing from the decoded picture", pal ? "PAL" : "NTSC");
        CHECK(ok_on, "%s: one-line dashes not removed (worst residual sum %d, max %d)", pal ? "PAL" : "NTSC", worst_sum, worst_max);
        CHECK(!others, "%s: despiker changed %d rows without a streak", pal ? "PAL" : "NTSC", others);
    }
}

/* PAL (comb_d = 2): a moving 2-row or 3-row bar differs from lam +- 2 like a dash does, but not from lam +- 1; the
 * despiker must leave it alone (every row but the dash's byte-identical to despike off) and still remove the dash */
static void test_despike_pal_bar(void)
{
    gen_t g = { &CVBS_STD_PAL_BG, 15.36e6, 0, 0.6, 0, 14 };
    for (int on = 0; on < 2; on++) {
        tune_base(CVBS_PRESET_HYBRID, CVBS_DEINT_WEAVE, CVBS_MODE_COLOR);
        g_tune.ext_magic = CVBS_CFG_EXT_MAGIC;
        g_tune.despike = (uint8_t)on;
        capture_run(&g, 0.25, on);
    }
    g_tune_on = 0;
    const int n = g_cap_cnt[0] < g_cap_cnt[1] ? g_cap_cnt[0] : g_cap_cnt[1], rows = g_cap_rows[0];
    int bar_rows = 0, others = 0, ok_off = 1, ok_on = 1, worst_sum = 0, worst_max = 0, bar_seen = 1;
    for (int k = 0; k < n; k++) {
        for (int y = 0; y < rows; y++) {
            if (y == DASH_R2) continue;
            const int diff = memcmp(g_cap[0][k] + y * YR, g_cap[1][k] + y * YR, YR) != 0;
            if ((y >= BAR2_R && y <= BAR2_R + 1) || (y >= BAR3_R && y <= BAR3_R + 2)) bar_rows += diff;
            else others += diff;
        }
        int mx;
        bar_seen &= (row_dev(g_cap[0][k] + BAR2_R * YR, g_cap[0][k] + (BAR2_R + 6) * YR, 32, &mx), mx >= 100);
        bar_seen &= (row_dev(g_cap[0][k] + (BAR3_R + 1) * YR, g_cap[0][k] + (BAR3_R + 6) * YR, 32, &mx), mx >= 40);
        const uint8_t *sky = g_cap[1][k] + (DASH_R2 + 6) * YR;
        int mx_off, mx_on;
        const int off = row_dev(g_cap[0][k] + DASH_R2 * YR, sky, 32, &mx_off), on = row_dev(g_cap[1][k] + DASH_R2 * YR, sky, 32, &mx_on);
        const int sum_on = on & 0xfffff, n_on = on >> 20, sum_off = off & 0xfffff;
        ok_off &= mx_off >= 100;
        ok_on &= n_on <= 2 && sum_on <= 480 && 5 * sum_on < sum_off;
        if (sum_on > worst_sum) worst_sum = sum_on;
        if (mx_on > worst_max) worst_max = mx_on;
    }
    printf("PAL despiker, moving 2-/3-row bars: %d fields, bar rows changed %d, other rows changed %d; "
           "dash residual worst sum %d, max %d\n", n, bar_rows, others, worst_sum, worst_max);
    CHECK(n >= 4 && ok_off && bar_seen, "PAL: test bars or dash missing from the decoded picture");
    CHECK(!bar_rows, "PAL: despiker changed %d rows of a moving multi-row bar", bar_rows);
    CHECK(!others, "PAL: despiker changed %d rows without a streak", others);
    CHECK(ok_on, "PAL: one-line dash not removed (worst residual sum %d, max %d)", worst_sum, worst_max);
}

/* static OSD (outlined white bar, thin dark line): never touched, so the whole output is identical */
static void test_despike_osd(void)
{
    for (int pal = 0; pal < 2; pal++)
        for (int q = 0; q < 2; q++) {
            gen_t g = { std_of(pal), 15.36e6, 0, 0.6, 0, 9 };
            uint64_t h[2];
            int nf[2];
            for (int on = 0; on < 2; on++) {
                tune_base(q ? CVBS_PRESET_HYBRID : CVBS_PRESET_QUALITY, q ? CVBS_DEINT_WEAVE : CVBS_DEINT_ELA, CVBS_MODE_COLOR);
                g_tune.ext_magic = CVBS_CFG_EXT_MAGIC;
                g_tune.despike = (uint8_t)on;
                h[on] = hash_run(&g, (long)(0.25 * g.fs), &nf[on]);
            }
            g_tune_on = 0;
            CHECK(nf[0] >= 8 && nf[1] == nf[0] && h[1] == h[0], "%s %s: static OSD changed by the despiker",
                  pal ? "PAL" : "NTSC", q ? "HYBRID" : "QUALITY");
        }
}

typedef struct { double s, s2; long n; } ystat_t;
static void ystat_cb(const cvbs_t *d, int idx, void *ctx)
{
    ystat_t *st = (ystat_t *)ctx;
    int rows, par;
    const uint8_t *f = (const uint8_t *)cvbs_field(d, &rows, &par);
    if (idx < 6) return;
    for (int y = 8; y < rows - 8; y++)
        for (int x = 16; x < CVBS_W - 16; x++) { const double v = f[y * YR + x]; st->s += v; st->s2 += v * v; st->n++; }
}

/* plain FM noise on an even grey: the despiker must not bias it nor add to it */
static void test_despike_noise(void)
{
    gen_t g = { &CVBS_STD_NTSC_M, 15.36e6, 18, 0.6, 0, 150 };
    ystat_t st[2];
    memset(st, 0, sizeof st);
    g_seed = 4321u;
    for (int on = 0; on < 2; on++) {
        tune_base(CVBS_PRESET_HYBRID, CVBS_DEINT_WEAVE, CVBS_MODE_COLOR);
        g_tune.ext_magic = CVBS_CFG_EXT_MAGIC;
        g_tune.despike = (uint8_t)on;
        run(&g, (long)(0.25 * g.fs), ystat_cb, &st[on]);
    }
    g_tune_on = 0;
    g_seed = 12345;
    const double m0 = st[0].n ? st[0].s / st[0].n : 0, m1 = st[1].n ? st[1].s / st[1].n : 0;
    const double sd0 = st[0].n ? sqrt(st[0].s2 / st[0].n - m0 * m0) : 0, sd1 = st[1].n ? sqrt(st[1].s2 / st[1].n - m1 * m1) : 0;
    printf("despiker on FM noise (18 dB): mean %.2f -> %.2f, sd %.2f -> %.2f\n", m0, m1, sd0, sd1);
    CHECK(st[0].n > 0 && st[1].n == st[0].n, "noise run: no fields");
    CHECK(fabs(m1 - m0) < 0.5 && sd1 <= sd0 * 1.02 + 0.02, "despiker degrades plain noise: mean %.2f -> %.2f, sd %.2f -> %.2f",
          m0, m1, sd0, sd1);
}

/* --- colour off: luma comb against the subcarrier left in the picture (dot crawl) */
static double bar_ripple(const uint8_t *f)
{
    double s = 0.0;
    int n = 0;
    for (int y = 10; y < 30; y++)
        for (int b = 1; b < 7; b++)
            for (int x = b * 80 + 16; x < b * 80 + 64; x++) { s += abs(f[y * YR + x] - f[y * YR + x - 1]); n++; }
    return s / n;
}

static void test_mono_comb(void)
{
    bars = BARS;
    for (int pal = 0; pal < 2; pal++) {
        gen_t g = { std_of(pal), 15.36e6, 0, 0.6, 0, 0 };
        for (int mc = 0; mc < 2; mc++) {
            tune_base(CVBS_PRESET_HYBRID, CVBS_DEINT_WEAVE, CVBS_MODE_MONO);
            g_tune.ext_magic = CVBS_CFG_EXT_MAGIC;
            g_tune.mono_comb = (uint8_t)mc;
            capture_run(&g, 0.25, mc);
        }
        g_tune_on = 0;
        const int n = g_cap_cnt[0] < g_cap_cnt[1] ? g_cap_cnt[0] : g_cap_cnt[1];
        double r0 = 0.0, r1 = 0.0;
        int grey = 1;
        for (int k = 0; k < n; k++) {
            r0 += bar_ripple(g_cap[0][k]) / n;
            r1 += bar_ripple(g_cap[1][k]) / n;
            for (int y = 0; y < g_cap_rows[1]; y++)
                for (int x = CVBS_W; x < YR; x++) grey &= g_cap[1][k][y * YR + x] == 128;
        }
        printf("%s colour off, bars: subcarrier ripple %.2f codes/px, with the luma comb %.2f\n", pal ? "PAL" : "NTSC", r0, r1);
        CHECK(n >= 4 && r0 > 2.0 && r1 < 0.35 * r0, "%s: luma comb does not remove the dot crawl (%.2f -> %.2f)",
              pal ? "PAL" : "NTSC", r0, r1);
        CHECK(grey, "%s: luma comb put colour into a monochrome picture", pal ? "PAL" : "NTSC");
    }
}

/* --- contrast / brightness: the expected move of both halves of a two-level picture, clamped without wrapping */
typedef struct { double sd, sb; long nd, nb; int dmin, dmax, bmin, bmax; } halves_t;
static void halves_cb(const cvbs_t *d, int idx, void *ctx)
{
    halves_t *h = (halves_t *)ctx;
    int rows, par;
    const uint8_t *f = (const uint8_t *)cvbs_field(d, &rows, &par);
    if (idx < 6) return;
    for (int y = 20; y < rows - 20; y++)
        for (int x = 40; x < 600; x++) {
            if (x >= 280 && x < 360) continue;
            const int v = f[y * YR + x];
            if (x < 320) { h->sd += v; h->nd++; if (v < h->dmin) h->dmin = v; if (v > h->dmax) h->dmax = v; }
            else { h->sb += v; h->nb++; if (v < h->bmin) h->bmin = v; if (v > h->bmax) h->bmax = v; }
        }
}

static halves_t halves_run(int picture, int contrast, int brightness, int sharp)
{
    gen_t g = { &CVBS_STD_NTSC_M, 15.36e6, 0, 0.6, 0, picture };
    halves_t h = { 0, 0, 0, 0, 255, 0, 255, 0 };
    tune_base(CVBS_PRESET_HYBRID, CVBS_DEINT_WEAVE, CVBS_MODE_COLOR);
    g_tune.ext_magic = CVBS_CFG_EXT_MAGIC;
    g_tune.contrast = (int8_t)contrast;
    g_tune.brightness = (int8_t)brightness;
    g_tune.sharpness = (uint8_t)sharp;
    run(&g, (long)(0.2 * g.fs), halves_cb, &h);
    g_tune_on = 0;
    if (h.nd) h.sd /= h.nd;
    if (h.nb) h.sb /= h.nb;
    return h;
}

static void test_contrast_brightness(void)
{
    const halves_t base = halves_run(10, 0, 0, 0);
    static const int cb[4][2] = { { 0, 20 }, { 0, -20 }, { 20, 0 }, { -20, 0 } };
    CHECK(base.nd && base.nb, "two-level picture: no fields");
    for (int i = 0; i < 4; i++) {
        const halves_t h = halves_run(10, cb[i][0], cb[i][1], 0);
        const double g1 = 0.01 * cb[i][0];                        /* Y' - Y = (g - 1) (Y - 16.5 - 109.5) + brightness */
        const double wd = g1 * (base.sd - 126.0) + cb[i][1], wb = g1 * (base.sb - 126.0) + cb[i][1];
        printf("contrast %+d brightness %+d: dark %.1f -> %.1f (want %+.1f), bright %.1f -> %.1f (want %+.1f)\n",
               cb[i][0], cb[i][1], base.sd, h.sd, wd, base.sb, h.sb, wb);
        CHECK(fabs(h.sd - base.sd - wd) < 1.5 && fabs(h.sb - base.sb - wb) < 1.5,
              "contrast %d brightness %d moved luma by %.1f / %.1f (want %.1f / %.1f)", cb[i][0], cb[i][1],
              h.sd - base.sd, h.sb - base.sb, wd, wb);
    }
    const halves_t lo = halves_run(6, 20, -20, 0), hi = halves_run(6, 20, 20, 0);   /* black 0 % / white 96 % */
    CHECK(lo.nd && lo.dmax <= 4, "black pushed below 0 must clamp to 0, not wrap (max %d)", lo.dmax);
    CHECK(hi.nb && hi.bmin >= 250, "white pushed above 255 must clamp to 255, not wrap (min %d)", hi.bmin);
}

/* --- sharpness in the decoder: a steeper edge with an overshoot, flat areas as they were */
static void edge_cb(const cvbs_t *d, int idx, void *ctx)
{
    double *e = (double *)ctx;                                  /* steepest step, highest overshoot, flat mean, n */
    int rows, par;
    const uint8_t *f = (const uint8_t *)cvbs_field(d, &rows, &par);
    if (idx < 6) return;
    for (int y = 20; y < rows - 20; y++) {
        const uint8_t *r = f + y * YR;
        for (int x = 300; x < 340; x++) { const int s = r[x + 1] - r[x]; if (s > e[0]) e[0] = s; if (r[x] > e[1]) e[1] = r[x]; }
        for (int x = 400; x < 600; x++) { e[2] += r[x]; e[3] += 1; }
    }
}

static void test_sharpness(void)
{
    double e[2][4];
    memset(e, 0, sizeof e);
    for (int s = 0; s < 2; s++) {
        gen_t g = { &CVBS_STD_NTSC_M, 15.36e6, 0, 0.6, 0, 10 };
        tune_base(CVBS_PRESET_HYBRID, CVBS_DEINT_WEAVE, CVBS_MODE_COLOR);
        g_tune.ext_magic = CVBS_CFG_EXT_MAGIC;
        g_tune.sharpness = (uint8_t)(2 * s);
        run(&g, (long)(0.2 * g.fs), edge_cb, e[s]);
    }
    g_tune_on = 0;
    const double f0 = e[0][3] ? e[0][2] / e[0][3] : 0, f1 = e[1][3] ? e[1][2] / e[1][3] : 0;
    printf("sharpness 2: edge step %.0f -> %.0f codes/px, peak %.0f -> %.0f, flat %.2f -> %.2f\n", e[0][0], e[1][0], e[0][1],
           e[1][1], f0, f1);
    CHECK(e[1][0] > e[0][0] + 2 && e[1][1] > e[0][1] && fabs(f1 - f0) < 0.5, "sharpness does not peak the edge cleanly");
}

/* --- gamma in the decoder: field rows (grain filter, TNR, motion test) untouched, native rows = table of the plain ones */
static void test_gamma_pipeline(void)
{
    uint8_t lut[256];
    cvbs_gamma_lut(CVBS_ADJ_MAX, lut);
    gen_t g = { &CVBS_STD_NTSC_M, 15.36e6, 0, 0.6, 0, 1 };      /* moving bar: the ADAPTIVE motion test at work */
    for (int s = 0; s < 2; s++) {
        tune_base(CVBS_PRESET_HYBRID, CVBS_DEINT_ADAPTIVE, CVBS_MODE_COLOR);
        g_tune.ext_magic = CVBS_CFG_EXT_MAGIC;
        g_tune.gamma = (int8_t)(s ? CVBS_ADJ_MAX : 0);
        capture_run(&g, 0.25, s);
    }
    g_tune_on = 0;
    const int n = g_cap_cnt[0] < g_cap_cnt[1] ? g_cap_cnt[0] : g_cap_cnt[1];
    int field_same = 1, mapped = 1, moved = 0;
    for (int k = 0; k < n; k++) {
        field_same &= !memcmp(g_cap[0][k], g_cap[1][k], (size_t)g_cap_rows[0] * YR);
        const uint8_t *a = (const uint8_t *)g_capn[0][k], *b = (const uint8_t *)g_capn[1][k];
        for (int y = 0; y < g_cap_nrows[0]; y++)
            for (int x = 0; x < YR; x++) {
                const int va = a[y * YR + x], vb = b[y * YR + x];
                mapped &= x < CVBS_W ? vb == lut[va] : vb == va;
                moved += vb != va;
            }
    }
    CHECK(n >= 4 && field_same, "gamma changed the field rows (it belongs after the grain filter / TNR / motion test)");
    CHECK(mapped && moved > 0, "gamma: native rows are not the table applied to the plain ones");
}

/* --- strip count: the same fields, decoded in 4, 6 or 8 strips. The H grid is refitted after each strip (it is a
 * tracking loop), so smaller strips fit at other times and the line positions can differ by a tiny fraction of a
 * sample: the planes are compared to within that, the strip structure exactly. */
static void test_strips(void)
{
    bars = BARS;
    for (int pal = 0; pal < 2; pal++) {
        gen_t g = { std_of(pal), 15.36e6, 0, 0.6, 0, 0 };
        int fields0 = 0;
        for (int si = 0; si < 3; si++) {
            const int ns = si == 0 ? 4 : si == 1 ? 6 : 8;
            tune_base(CVBS_PRESET_HYBRID, CVBS_DEINT_ADAPTIVE, CVBS_MODE_COLOR);
            g_tune.ext_magic = CVBS_CFG_EXT_MAGIC;
            g_tune.n_strips = (uint8_t)ns;
            const run_t r = capture_run(&g, 0.25, si ? 1 : 0);
            const int rows = g_cap_rows[si ? 1 : 0];
            /* NTSC in 4: 64 64 64 48, in CVBS_STRIPS_LOW: 64 64 32 32 24 24 */
            const int most = (ns == 4 || ns == CVBS_STRIPS_LOW) && !pal ? 64 : (rows + ns - 1) / ns;
            CHECK(g_cov.field > 4 && !g_cov.bad && g_cov.smin == ns && g_cov.smax == ns && g_cov.max_rows == most,
                  "%s %d strips: %d bad fields, %d..%d steps per field, %d rows per strip", pal ? "PAL" : "NTSC", ns,
                  g_cov.bad, g_cov.smin, g_cov.smax, g_cov.max_rows);
            if (ns == CVBS_STRIPS_LOW && !pal)
                CHECK(g_cov.last_rows == 24 && g_cov.cut_128 >= g_cov.field, "low latency strips: the last has %d rows, %d of %d fields stop at row 128",
                      g_cov.last_rows, g_cov.cut_128, g_cov.field);
            if (!si) { fields0 = r.fields; continue; }
            CHECK(r.fields == fields0 && r.par_ok == r.par_seen, "%s %d strips: field cadence", pal ? "PAL" : "NTSC", ns);
            const int n = g_cap_cnt[0] < g_cap_cnt[1] ? g_cap_cnt[0] : g_cap_cnt[1];
            double sum[2] = { 0, 0 };
            long cnt[2] = { 0, 0 }, same = 0;
            int mx[2] = { 0, 0 }, par_ok = n >= 4;
            for (int k = 0; k < n; k++) {
                par_ok &= g_cap_par[0][k] == g_cap_par[1][k];
                for (int i = 0; i < rows * YR; i++) {
                    const int p = i % YR >= CVBS_W, e = abs(g_cap[0][k][i] - g_cap[1][k][i]);
                    sum[p] += e; cnt[p]++; same += !e;
                    if (e > mx[p]) mx[p] = e;
                }
            }
            printf("%s %d strips vs 4: %.4f%% of bytes identical, Y mean %.4f max %d, CbCr mean %.4f max %d\n",
                   pal ? "PAL" : "NTSC", ns, 100.0 * same / (cnt[0] + cnt[1] + 1e-9), sum[0] / (cnt[0] + 1e-9), mx[0],
                   sum[1] / (cnt[1] + 1e-9), mx[1]);
            CHECK(par_ok && sum[0] <= 0.1 * cnt[0] && sum[1] <= 0.1 * cnt[1] && mx[0] <= 6 && mx[1] <= 12,
                  "%s %d strips: planes differ from 4 strips (Y mean %.3f max %d)", pal ? "PAL" : "NTSC", ns,
                  sum[0] / (cnt[0] + 1e-9), mx[0]);
        }
    }
    g_tune_on = 0;
}

/* --- cheaper decoding, same bytes: the vector and integer forms against the plain ones, bit for bit */
static int cmp_f(const void *a, const void *b) { const float x = *(const float *)a, y = *(const float *)b; return (x > y) - (x < y); }

/* cvbs_measure as it was: float samples, a sorted median */
static int measure_ref(const cvbs_t *d, const cvbs_view_t *v, double pred, double win, double *edge, float *tip, float *blank)
{
    const double spu = d->spu;
    const int64_t s0 = (int64_t)m_floor(pred - win) - 2;
    const int n = (int)(2.0 * win + 9.0 * spu) + 6, r0 = (int)(1.2 * spu), r1 = (int)(3.4 * spu);
    float x[LRAW], t[160];
    for (int i = 0; i < n; i++) x[i] = cvbs_vget(d, v, (uint64_t)(s0 + i));
    const float thr = d->tip + 0.5f * d->sync_h;
    const double c = pred - (double)s0;
    int lo = (int)(c - win), hi = (int)(c + win) + 1;
    if (lo < 2) lo = 2;
    if (hi > n - (int)(9.0 * spu)) hi = n - (int)(9.0 * spu);
    double best = -1.0, bestd = 1e9;
    float prev = (x[lo - 2] + 2.0f * x[lo - 1] + x[lo]) * 0.25f;
    for (int i = lo; i <= hi; i++) {
        const float cur = (x[i - 1] + 2.0f * x[i] + x[i + 1]) * 0.25f;
        if (prev >= thr && cur < thr) {
            const double e = (double)(i - 1) + (double)((prev - thr) / (prev - cur)), dd = m_fabs(e - c);
            float m = 0.0f;
            for (int k = i + r0; k < i + r1; k++) m += x[k];
            if (dd < bestd && m / (float)(r1 - r0) < thr) { bestd = dd; best = e; }
        }
        prev = cur;
    }
    if (best < 0.0 || bestd > win) return 0;
    int a = (int)(best + 1.0 * spu), b = (int)(best + 3.8 * spu), k = 0;
    for (int i = a; i < b; i++) t[k++] = x[i];
    qsort(t, (size_t)k, sizeof *t, cmp_f);
    *tip = t[k / 2];
    a = (int)(best + 5.0 * spu); b = (int)(best + 8.8 * spu); k = 0;
    for (int i = a; i < b && i < n; i++) t[k++] = x[i];
    if (k < 8) return 0;
    qsort(t, (size_t)k, sizeof *t, cmp_f);
    *blank = t[k / 2];
    *edge = (double)s0 + best;
    const float sh = *blank - *tip;
    return sh > 0.55f * d->sync_h && sh < 1.6f * d->sync_h && fabsf(*blank - d->blank) < 0.6f * d->sync_h;
}

static void test_measure(void)
{
    static cvbs_t d;
    int8_t x[LRAW], a[176];
    int bad = 0, found = 0, kbad = 0;
    for (int n = 1; n <= 160; n += 3)
        for (int r = 0; r < 8; r++) {
            float s[160];
            for (int i = 0; i < 176; i++) a[i] = (int8_t)(r & 1 ? krand() - 128 : (r & 4 ? 126 : -120) + krand() % 9 - 4 - (r & 4 ? 2 : 0));
            for (int i = 0; i < n; i++) s[i] = a[i];
            qsort(s, (size_t)n, sizeof *s, cmp_f);
            for (int k = 0; k < n; k += 1 + n / 7) kbad += cvbs_kth_s8(a, n, k) != (int)s[k];
        }
    CHECK(!kbad, "cvbs_kth_s8: %d values are not the k-th smallest", kbad);
    d.spu = 15.36;
    d.tip = -51.0f; d.blank = -29.0f; d.sync_h = 22.0f;
    for (int t = 0; t < 4000; t++) {                        /* one H sync at 300 in noise, both polarities, over the ring wrap */
        const int inv = t & 1, amp = 1 + t % 40, at = t % 5 ? 4096 : 300;
        const cvbs_view_t v = { ring, 4095, 1 << 20, 0, 0, 0 };
        d.cfg.invert = inv;
        d.tip = -51.0f + (float)(t % 13) * 0.07f;           /* the edge level between two codes too */
        for (int i = -200; i < 200; i++) {
            const int c = clampi((i >= 0 && i < 72 ? -51 : -29) + krand() % amp - amp / 2, -128, 127);
            ring[(at + i) & 4095] = (uint8_t)(inv ? (c == -128 ? 127 : -c) : c);
        }
        if (t % 7 == 0) ring[(at + 90) & 4095] = 0x80;      /* -128: its opposite is no int8 */
        double e0 = 0, e1 = 0;
        float t0 = 0, t1 = 0, b0 = 0, b1 = 0;
        const double pred = at + 0.37 + t % 9 - 4, win = (t % 3 ? 1.0 : 3.0) * d.spu;
        const int r0 = measure_ref(&d, &v, pred, win, &e0, &t0, &b0), r1 = cvbs_measure(&d, &v, pred, win, &e1, &t1, &b1, x);
        if (r1 != 1) { bad += r0; continue; }               /* 2: found at the line's own level, which the reference does not try */
        bad += r0 != r1 || memcmp(&e0, &e1, sizeof e0) || memcmp(&t0, &t1, sizeof t0) || memcmp(&b0, &b1, sizeof b0);
        found += r1;
    }
    CHECK(!bad && found > 2000, "cvbs_measure: %d of 4000 lines differ from the float form (%d found)", bad, found);
}

static void test_carrier_row(void)
{
    float c[PX_N], s[PX_N];
    int bad = 0;
    for (int t = 0; t < 400; t++) {
        const double dth = t == 0 ? 0.0 : (t & 1 ? 1.0 : -1.0) * (t < 300 ? 1.0 + t * 0.0031 : t * 0.013);
        cvbs_carrier_row(dth, c, s);
        for (int j = 0; j < PX_N; j++) {
            double sn, cs;
            m_sincos(dth * (double)(j - PXO), &sn, &cs);
            const float fc = (float)cs, fs = (float)sn;
            bad += memcmp(&fc, &c[j], sizeof fc) || memcmp(&fs, &s[j], sizeof fs);
        }
    }
    CHECK(!bad, "cvbs_carrier_row: %d values differ from m_sincos", bad);
}

/* --- cfg.rows_done: the last strip's rows, given out while three threads draw it, are the finished ones, and the field's
 * bytes do not change */
static struct { const cvbs_t *d; int n_strips, on, smooth, rows, calls, back, fields, bad; uint8_t row[CVBS_H_MAX][CVBS_YUV_ROW];
                int full, drawn, frames; uint32_t pic[2][2 * CVBS_H_MAX][CVBS_W]; } g_rd;   /* full: frames of the ADAPTIVE deinterlacer */
typedef struct { cvbs_slice_fn fn; void *ctx; int i0, i1, sl; } rd_part_t;
static void *rd_thread(void *p) { rd_part_t *t = p; t->fn(t->i0, t->i1, t->sl, t->ctx); return NULL; }
static void rd_parfor(int n, cvbs_slice_fn fn, void *ctx)
{
    rd_part_t part[3];
    pthread_t t[2];
    for (int i = 0; i < 3; i++) part[i] = (rd_part_t){ fn, ctx, n * i / 3, n * (i + 1) / 3, i };
    for (int i = 0; i < 2; i++) pthread_create(&t[i], NULL, rd_thread, &part[i + 1]);
    rd_thread(&part[0]);
    for (int i = 0; i < 2; i++) pthread_join(t[i], NULL);
}
static void rd_rows(int rows)
{
    g_rd.calls++;
    if (rows <= g_rd.rows) g_rd.back++;
    for (int y = g_rd.rows; g_rd.d && y < rows; y++)
        memcpy(g_rd.row[y], (const uint8_t *)g_rd.d->fb + y * CVBS_YUV_ROW, CVBS_YUV_ROW);
    g_rd.rows = rows;
    if (g_rd.full && g_rd.d) {                         /* as video_tail_rows() of the receiver draws them */
        const int ready = cvbs_native_rows_ready(g_rd.d, rows), from = g_rd.drawn ? g_rd.drawn : 2 * (g_rd.d->rows - 24);
        if (ready > from) cvbs_render_native_rows(g_rd.d, g_rd.pic[0][0], CVBS_W, from, ready);
        if (ready > from) g_rd.drawn = ready;
    }
}
static void rd_cfg(cvbs_cfg_t *c)
{
    c->ext_magic = CVBS_CFG_EXT_MAGIC;
    c->n_strips = (uint8_t)g_rd.n_strips;
    c->parfor = rd_parfor;
    c->rows_done = g_rd.on ? rd_rows : NULL;
    c->chroma_smooth = (uint8_t)g_rd.smooth;
}
static void rd_field(const cvbs_t *d, int idx, void *ctx)
{
    hash_fields(d, idx, ctx);
    const int from = d->rows == 240 && g_rd.n_strips == 8 ? 210 : g_rd.n_strips == CVBS_STRIPS_LOW && d->rows == 240 ? 216 : d->rows == 240 ? 192 : 216;
    for (int y = from; g_rd.d && y < g_rd.rows; y++)
        g_rd.bad += d->row_ok[y] != 1 || memcmp(g_rd.row[y], (const uint8_t *)d->fb + y * CVBS_YUV_ROW, CVBS_YUV_ROW) != 0;
    g_rd.fields += g_rd.rows == d->rows;
    if (g_rd.full && g_rd.drawn == 2 * d->rows) {
        const int top = 2 * (d->rows - 24);
        cvbs_render_native_rows(d, g_rd.pic[1][0], CVBS_W, top, 2 * d->rows);
        g_rd.bad += memcmp(g_rd.pic[0][top], g_rd.pic[1][top], sizeof g_rd.pic[0][0] * 48) != 0;
        g_rd.frames++;
    }
    g_rd.drawn = 0;
    g_rd.d = d;
    g_rd.rows = 0;
}
static void test_rows_done(void)
{
    static const struct { int pal, strips; double cnr, holes; int deint, smooth; } C[] = {
        { 0, 6, 18, 0, CVBS_DEINT_BOB }, { 0, 6, 20, 21, CVBS_DEINT_BOB }, { 0, 4, 20, 0, CVBS_DEINT_BOB },
        { 1, 4, 20, 0, CVBS_DEINT_BOB }, { 0, 6, 18, 0, CVBS_DEINT_ADAPTIVE },
        { 0, 6, 18, 0, CVBS_DEINT_ADAPTIVE, 1 }, { 0, 6, 20, 21, CVBS_DEINT_BOB, 1 }, { 1, 4, 20, 0, CVBS_DEINT_BOB, 1 },
        { 0, 8, 18, 0, CVBS_DEINT_ADAPTIVE, 1 }, { 0, 8, 19, 21, CVBS_DEINT_BOB } };   /* rows ahead of the scan */
    uint64_t plain = 0;
    bars = BARS;
    g_cfg_fix = rd_cfg;
    for (unsigned i = 0; i < sizeof C / sizeof *C; i++) {
        gen_t g = { std_of(C[i].pal), 15.36e6, C[i].cnr, 0.6, C[i].holes, 0 };
        fhash_t h[2] = { { 0, 0 }, { 0, 0 } };
        for (int on = 0; on < 2; on++) {
            tune_base(CVBS_PRESET_HYBRID, C[i].deint, CVBS_MODE_COLOR);
            memset(&g_rd, 0, sizeof g_rd);
            g_rd.full = C[i].deint == CVBS_DEINT_ADAPTIVE;
            g_rd.n_strips = C[i].strips;
            g_rd.smooth = C[i].smooth;
            g_rd.on = on;
            run(&g, (long)(0.25 * g.fs), rd_field, &h[on]);
        }
        printf("rows_done %s, %d strips, %.0f dB%s: %d calls, %d of %d fields whole\n", C[i].pal ? "PAL" : "NTSC", C[i].strips,
               C[i].cnr, C[i].smooth ? ", chroma_smooth" : "", g_rd.calls, g_rd.fields, h[1].fields);
        if (i && C[i].cnr == C[i - 1].cnr && C[i].smooth > C[i - 1].smooth)
            CHECK(h[1].h != plain, "rows_done case %u: chroma_smooth did nothing", i);
        plain = h[1].h;
        CHECK(h[0].fields > 7 && h[0].fields == h[1].fields && h[0].h == h[1].h, "rows_done changes the picture (case %u)", i);
        CHECK(!g_rd.bad && !g_rd.back, "rows_done case %u: %d rows changed after they were given, %d calls without a new row", i, g_rd.bad, g_rd.back);
        CHECK(!g_rd.full || g_rd.frames > 7, "rows_done case %u: %d frames compared", i, g_rd.frames);
        CHECK(C[i].holes > 0 ? g_rd.fields > 0 && g_rd.fields < h[1].fields : g_rd.fields >= h[1].fields - 1, "rows_done case %u: %d of %d fields whole",
              i, g_rd.fields, h[1].fields);
    }
    g_cfg_fix = NULL;
    g_tune_on = 0;
}

/* --- Low Latency on / off between two fields: no field lost, no new lock, colour and levels kept */
#define SWAP_AT 9
typedef struct { cvbs_cfg_t to; int at, n, unlocked, grey; uint32_t resets; uint64_t h[24];
                 uint8_t first[CVBS_H_MAX * CVBS_W * 4]; } swap_t;
static void swap_field(const cvbs_t *d, int idx, void *ctx)
{
    swap_t *s = (swap_t *)ctx;
    int rows;
    const uint8_t *f = (const uint8_t *)cvbs_field(d, &rows, NULL);
    if (idx > 24) return;
    s->h[idx - 1] = fnv(1469598103934665603ull, f, (size_t)rows * (cvbs_is_yuv(d) ? YR : CVBS_W * 4));
    s->n = idx;
    if (idx == SWAP_AT + 1) memcpy(s->first, f, (size_t)rows * (cvbs_is_yuv(d) ? YR : CVBS_W * 4));
    if (idx >= 4) { s->unlocked += !d->locked; s->grey += !d->color_on; }
    if (idx == s->at) {
        s->resets = d->resets;
        cvbs_config((cvbs_t *)d, &s->to);
    }
    if (idx > s->at) s->resets += d->resets - s->resets ? 1000u : 0u;
}

static void test_mode_swap(void)
{
    static const struct { int pal, preset, deint, preset2, deint2; } C[] = {
        { 0, CVBS_PRESET_HYBRID, CVBS_DEINT_ADAPTIVE, CVBS_PRESET_HYBRID, CVBS_DEINT_BOB },
        { 0, CVBS_PRESET_HYBRID, CVBS_DEINT_BOB, CVBS_PRESET_HYBRID, CVBS_DEINT_ADAPTIVE },
        { 1, CVBS_PRESET_HYBRID, CVBS_DEINT_ADAPTIVE, CVBS_PRESET_HYBRID, CVBS_DEINT_BOB },
        { 0, CVBS_PRESET_QUALITY, CVBS_DEINT_ADAPTIVE, CVBS_PRESET_HYBRID, CVBS_DEINT_BOB },
        { 0, CVBS_PRESET_HYBRID, CVBS_DEINT_BOB, CVBS_PRESET_QUALITY, CVBS_DEINT_ADAPTIVE },
        { 1, CVBS_PRESET_QUALITY, CVBS_DEINT_ADAPTIVE, CVBS_PRESET_HYBRID, CVBS_DEINT_BOB },
    };
    static swap_t ref, sw, want;
    bars = BARS;
    for (unsigned i = 0; i < sizeof C / sizeof *C; i++) {
        gen_t g = { std_of(C[i].pal), 15.36e6, 34, 0.6, 0, 0 };
        const long n = (long)(0.34 * g.fs);
        memset(&ref, 0, sizeof ref); memset(&sw, 0, sizeof sw); memset(&want, 0, sizeof want);
        tune_base(C[i].preset, C[i].deint, CVBS_MODE_COLOR);
        const run_t a = run(&g, n, swap_field, &ref);
        sw.at = SWAP_AT;
        sw.to = (cvbs_cfg_t){ .fs = (uint32_t)g.fs, .std = CVBS_AUTO, .mode = CVBS_MODE_COLOR, .deint = C[i].deint2,
                              .ntsc_vsign = 1, .sat_pct = 100, .preset = C[i].preset2 };
        const run_t b = run(&g, n, swap_field, &sw);
        tune_base(C[i].preset2, C[i].deint2, CVBS_MODE_COLOR);
        run(&g, n, swap_field, &want);                      /* in the second mode from the start */
        int same = 0, settled = 0;
        for (int f = SWAP_AT; f < sw.n; f++) {
            same += sw.h[f] == ref.h[f];
            settled += sw.h[f] == want.h[f];
        }
        const size_t nb = (size_t)g.S->active_rows * (C[i].preset2 == CVBS_PRESET_HYBRID ? YR : CVBS_W * 4);
        double diff = 0;                                    /* first field after the change, against that mode all along */
        for (size_t k = 0; k < nb; k++) diff += abs(sw.first[k] - want.first[k]);
        diff /= (double)nb;
        printf("mode swap %u: %d fields of %d, resets %u, unlocked %d, grey %d, as before %d, as the new mode %d of %d, "
               "first field off by %.2f\n", i, b.fields, a.fields, sw.resets, sw.unlocked, sw.grey, same, settled,
               sw.n - SWAP_AT, diff);
        CHECK(diff < 3.0, "mode swap %u: first field off by %.2f codes", i, diff);
        CHECK(a.fields >= 14 && b.fields == a.fields && b.par_ok == b.par_seen, "mode swap %u: %d fields, %d without it",
              i, b.fields, a.fields);
        CHECK(sw.resets < 1000u && !sw.unlocked && !sw.grey, "mode swap %u: lock or colour lost", i);
        if (C[i].preset == C[i].preset2) CHECK(same == sw.n - SWAP_AT, "mode swap %u: the field itself changed", i);
    }
    g_tune_on = 0;
}

static void test_phase1a(void)
{
    test_measure();
    test_carrier_row();
    test_cfg_sanitize();
    test_mode_swap();
    test_deint_kernels();
    test_deint_prev();
    test_gamma_lut();
#ifdef CVBS_CS_KERNELS
    test_cs_kernels();
#endif
#ifdef CVBS_EXP_FLAGS
    test_grain_t_kernel();
#endif
    test_sharpen_unit();
    test_default_off();
    test_despike_dash();
    test_despike_pal_bar();
    test_despike_osd();
    test_despike_noise();
    test_mono_comb();
    test_contrast_brightness();
    test_sharpness();
    test_gamma_pipeline();
    test_strips();
    test_rows_done();
    bars = BARS;
}

static void test_clock_fit_telemetry(void)
{
    cvbs_t *d = calloc(1, cvbs_sizeof());
    CHECK(d, "clock fit test allocation");
    cvbs_cfg_t cfg = {.fs = 15360000, .std = CVBS_NTSC};
    cvbs_init(d, &cfg);
    d->gb = d->L_nom;
    d->ga = 1000.0;
    for (int i = 0; i < 160; i++)
        cvbs_grid_add(d, i, 1000.0 + (double)i * d->L_nom * 1.00005);
    cvbs_grid_fit(d);
    const cvbs_clock_fit_t f = cvbs_timing(d).clock_fit;
    CHECK(f.sequence == 1 && f.inliers >= 120 && f.span_lines >= 120,
          "clean clock fit must report its support");
    CHECK(f.observed_ppb >= 49998 && f.observed_ppb <= 50002 &&
          f.applied_ppb >= 12498 && f.applied_ppb <= 12502 && f.residual_rms_ns < 2,
          "clock fit must distinguish the measured 50 ppm from the applied 12.5 ppm");
    free(d);
}

static void test_blanking_recenter(void)
{
    cvbs_t *d = calloc(1, cvbs_sizeof());
    const size_t size = 1u << 23;
    int8_t *samples = malloc(size);
    CHECK(d && samples, "blanking test allocation");
    if (!d || !samples) {
        free(samples);
        free(d);
        return;
    }
    const cvbs_cfg_t cfg = {.fs = 15360000u, .std = CVBS_NTSC};
    const cvbs_view_t view = {.buf = (const uint8_t *)samples, .mask = size - 1, .wr = size};
    for (int sign = -1; sign <= 1; sign += 2) {
        cvbs_init(d, &cfg);
        d->gb = d->L_nom;
        d->ga = 2000;
        d->blank = -20;
        d->sync_h = 30;
        for (size_t i = 0; i < size; ++i) {
            double phase = fmod((double)i - d->ga - sign * 28.0 * d->spu, d->gb);
            if (phase < 0.0) phase += d->gb;
            const double us = phase / d->spu;
            samples[i] = us < 4.7 ? -50 : (us < 9.4 || us > 62.0 ? -20 : 25);
        }

        cvbs_coast_blanking(d, &view, 0, 60);
        cvbs_coast_blanking(d, &view, 60, 120);
        CHECK(d->blanking_pending == 0.0, "two strips in one field are one observation");

        d->lam0 += d->std->field_lines;
        cvbs_coast_blanking(d, &view, 0, 60);
        CHECK(sign * d->blanking_pending >= 0.74 * d->spu &&
              sign * d->blanking_pending <= 0.75 * d->spu,
              "two fields permit only the slow phase step (%d)", sign);

        /* Model the pending step applied before the next field is sampled. */
        d->ga += d->blanking_pending;
        d->blanking_candidate -= d->blanking_pending;
        d->blanking_pending = 0.0;
        d->lam0 += d->std->field_lines + 1;
        cvbs_coast_blanking(d, &view, 0, 60);
        CHECK(sign * d->blanking_pending >= 6.0 * d->spu &&
              sign * d->blanking_pending <= 12.0 * d->spu,
              "three coherent fields permit faster recentering near half a line (%d)", sign);
        for (int field = 0; field < 20; field++) {
            d->ga += d->blanking_pending;
            d->blanking_candidate -= d->blanking_pending;
            d->blanking_pending = 0.0;
            d->lam0 += d->std->field_lines + (field & 1);
            cvbs_coast_blanking(d, &view, 0, 60);
        }
        CHECK(fabs((d->ga - 2000) / d->spu - sign * 28.0) <= 1.0,
              "stationary blanking near half a line converges within 23 fields (%d)", sign);

    }
    free(samples);
    free(d);
}

static void test_coast_vertical_realign(void)
{
    const size_t size = 1u << 20;
    int8_t *samples = malloc(size);
    cvbs_t *d = calloc(1, cvbs_sizeof());
    CHECK(samples && d, "joint H/V recovery allocation");
    if (!samples || !d) {
        free(samples);
        free(d);
        return;
    }

    const cvbs_cfg_t cfg = {.fs = 15360000u, .std = CVBS_NTSC};
    const gen_t g = {&CVBS_STD_NTSC_M, cfg.fs, 0, 0, 0, 0};
    const cvbs_view_t view = {.buf = (const uint8_t *)samples, .mask = size - 1, .wr = size};
    cvbs_init(d, &cfg);
    d->gb = d->L_nom;
    d->blank = -20;
    d->tip = -50;
    d->sync_h = 30;
    const double true_anchor = 2000;
    const int64_t true_field = 525;
    for (size_t i = 0; i < size; i++) {
        const double t = ((double)i - true_anchor) / cfg.fs;
        samples[i] = t < 0 ? -20 : (int8_t)lround(-20 + 100 * level(&g, t));
    }

    d->ga = true_anchor - 20 * d->spu;
    const double active_anchor = d->ga;
    d->lam0 = true_field + 17;
    d->v_miss = 3;
    d->v_matches = 2;
    d->v_period = 525;
    d->il_score = 2;
    d->step[0] = 263;
    d->step[1] = 262;
    d->blanking_candidate = 20 * d->spu;
    d->blanking_field = d->lam0 - d->std->field_lines;
    d->blanking_strong_votes = 2;
    cvbs_vsync_check(d, &view);
    CHECK(d->lam0 == true_field + 17, "weak H evidence must not move V");

    d->blanking_strong_votes = 3;
    cvbs_vsync_check(d, &view);
    CHECK(d->lam0 == true_field && d->vertical_realigns == 1,
          "aligned blanking evidence recovers V with no tracked H edges (line %lld)",
          (long long)d->lam0);
    CHECK(d->v_matches == 2 && d->il_score >= 2 && d->step[0] == 263 && d->step[1] == 262,
          "weak-signal V recovery must retain the confirmed field cadence");
    CHECK(d->ga == active_anchor && d->gb == d->L_nom,
          "weak-signal V recovery must preserve the live H phase and period");
    d->lam0 = true_field + 17;
    d->v_miss = 3;
    d->raw_blanking_votes = 2;
    d->raw_blanking_field = d->lam0 - d->std->field_lines;
    d->raw_blanking_phase = 20 * d->spu;
    cvbs_view_t missing_vbi = view;
    missing_vbi.floor = view.wr;
    cvbs_vsync_check(d, &missing_vbi);
    CHECK(d->ga == active_anchor && d->lam0 == true_field + 17,
          "raw band alone must not move the grid");

    d->v_miss = 3;
    cvbs_vsync_check(d, &view);
    CHECK(fabs(d->ga - true_anchor) < 0.01 && d->lam0 == true_field &&
          d->v_matches == 2 && d->blanking_corrections == 1,
          "a raw band with two matching VBIs must recover both axes");
    free(d);
    free(samples);
}

/* Reconstruct the locked NTSC grid from two N3 captures. By default
 * synthesize just the dark porch and 22-line blanking interval, without
 * broad pulses. Optional BBD1 input exercises the identical checks. */
static void test_raw_grid(int second, const char *path, int intervals)
{
    const int size = 1 << 22, start = second ? 4 : 9;
    const double anchor = second ? -960760 : -2062543;
    const double period = 255765.0 / 262, phase = second ? 22.84 : 31.28;
    const int shift = second ? 128 : -15;
    uint8_t *data = malloc(size);
    if (!data) abort();
    if (path) {
        FILE *f = fopen(path, "rb");
        uint32_t h[10];
        int ok = f && fread(h, sizeof h, 1, f) == 1 && h[0] == 0x31444242 &&
                 h[2] == (unsigned)size && h[4] == (second ? 2443231232u : 1627832320u) &&
                 h[6] <= 4096 && !fseek(f, 24L * h[6], SEEK_CUR) &&
                 fread(data, 1, size, f) == size;
        if (f) fclose(f);
        CHECK(ok, "invalid N3 capture: %s", path);
        if (!ok) { free(data); return; }
    } else {
        /* Put the ideal step 0.5 us before the measured bin.
         * This keeps the +31 us case on the positive side of half a line. */
        const double edge = (phase - 0.5) * 15.36;
        for (int i = 0; i < size; i++) {
            double x = (i - anchor - edge) / period;
            int line = (int)x - shift;
            int field = (2 * line + 1) / 525;
            int dark = field >= start + 2 && field < start + 2 + intervals &&
                       line - field * 525 / 2 < 22;
            data[i] = dark || x - floor(x) < 0.15 ? -10 : 35;
        }
    }
    for (int level = -35; level <= -25; level += 5) {
        cvbs_t *d = calloc(1, cvbs_sizeof());
        cvbs_cfg_t cfg = {.fs = 15360000, .std = CVBS_NTSC};
        cvbs_init(d, &cfg);
        d->ga = anchor;
        d->gb = period;
        d->blank = level + 20;
        d->tip = level - 20;
        d->sync_h = 40;
        d->v_matches = 2;
        d->v_period = 525;
        d->il_score = 2;
        d->step[0] = 263;
        d->step[1] = 262;
        cvbs_view_t v = {.buf = data, .mask = size - 1};
        for (int k = start; ; k++) {
            d->lam0 = k * 525 / 2;
            d->par = 1 ^ (k & 1);
            v.wr = (uint64_t)(anchor + (d->lam0 + 100) * period);
            if (v.wr > (unsigned)size) break;
            cvbs_vsync_check(d, &v);
            if (d->ga != anchor) break;
            v.wr = (uint64_t)(anchor + (d->lam0 + 261) * period);
            if (v.wr > (unsigned)size) break;
            cvbs_coast_blanking(d, &v, 0, d->rows);
        }
        double us = (d->ga - anchor) / d->spu;
        if (intervals >= 2) {
            CHECK(fabs(us - phase) < 1 && d->vertical_shift_lines == shift &&
                  d->vertical_realigns == 1 && d->blanking_corrections == 1 &&
                  d->v_period == 525 && d->gb == period,
                  "%s case %d level %d: %.2f us / %d lines", path ? path : "model", second, level, us, d->vertical_shift_lines);
        } else {
            CHECK(d->raw_blanking_votes == 2 && us == 0 && !d->vertical_realigns,
                  "repeated H band with %d VBI must not shift grid", intervals);
        }
        free(d);
    }
    free(data);
}

/* No field may lose its sync when the light changes, and the picture comes back to its brightness. */
static struct { int n, poor; double before, worst, at, moved; } g_sc;
static void step_field(const cvbs_t *d, int idx, void *ctx)
{
    (void)ctx;
    if (idx < 6) return;
    double y = 0;
    for (int r = 40; r < 200; r += 4)
        for (int x = 200; x < 440; x += 8) {
            float R, G, B;
            px(((const uint32_t *)d->fb)[r * CVBS_W + x], &R, &G, &B);
            y += (0.3 * R + 0.59 * G + 0.11 * B) / 1200;
        }
    g_sc.n++;
    g_sc.poor += d->active_h_edges * 2 < d->rows;
    const double line = d->gb * (d->std->id == CVBS_PAL ? 15625 : 15734.2657) / d->cfg.fs, t = cvbs_gt(d, d->lam0 + 100) * line / d->gb;
    if (idx < 9) { g_sc.before = y; g_sc.at = t - floor(t); }
    double moved = fabs(t - floor(t) - g_sc.at);
    if (moved > 0.5) moved = 1 - moved;
    if (moved > g_sc.moved) g_sc.moved = moved;
    if (idx >= 12 && fabs(y - g_sc.before) > g_sc.worst) g_sc.worst = fabs(y - g_sc.before);
}

static void test_light_step(void)
{
    const double jump[] = { -1.4, -1.0, 1.0, 1.4 };
    for (int i = 0; i < 4; i++) {
        gen_t g = { &CVBS_STD_NTSC_M, 15.36e6, 20, 0.6, 0, 0 };
        memset(&g_sc, 0, sizeof g_sc);
        g_step = 22 * jump[i]; g_step_at = 0.205; g_step_tau = 0.1;
        run(&g, (long)(0.33 * g.fs), step_field, 0);
        g_step = 0.0;
        printf("light step %+.1f sync: %d fields, %d without sync, brightness off by %.3f\n", jump[i], g_sc.n, g_sc.poor,
               g_sc.worst);
        CHECK(g_sc.n >= 8 && g_sc.poor == 0, "a change of light loses no field");
        CHECK(g_sc.worst < 0.3, "the picture follows the new level");
    }
}

/* A strong light moves the sync tips out of the receiver's filter for a few fields: the line grid must go on by itself. */
static void test_strong_light(void)
{
    const double jump[] = { -1.5, -2.0, -2.5 };
    for (int pal = 0; pal < 2; pal++)
        for (int i = 0; i < 3; i++) {
            gen_t g = { std_of(pal), 15.36e6, 24, 0.6, 0, 0 };
            memset(&g_sc, 0, sizeof g_sc);
            g_step = 22 * jump[i]; g_step_at = pal ? 0.245 : 0.205; g_step_tau = 0.1; g_cut = -75;
            run(&g, (long)((pal ? 0.55 : 0.45) * g.fs), step_field, 0);
            g_step = g_cut = 0.0;
            printf("%s strong light %+.1f sync: %d fields, %d without sync, lines moved by %.2f us, brightness off by %.3f\n",
                   pal ? "PAL" : "NTSC", jump[i], g_sc.n, g_sc.poor, g_sc.moved * (pal ? 64.0 : 63.556), g_sc.worst);
            CHECK(g_sc.n >= 8 && g_sc.poor == 0, "a strong light loses no field");
            CHECK(g_sc.moved * 64 < 0.4, "the lines stay in place");
        }
}

/* A strong light that stays: lines kept at predicted places are no new edges, and the grid must not be fitted to the old ones again and
 * again. That moved the lines by 0.04 us here, and by 2 us in recordings of a 15 Hz strobe. */
static void test_grid_waits(void)
{
    for (int pal = 0; pal < 2; pal++) {
        gen_t g = { std_of(pal), 15.36e6, 24, 0.6, 0, 0 };
        memset(&g_sc, 0, sizeof g_sc);
        g_step = 22 * -2.5; g_step_at = pal ? 0.245 : 0.205; g_step_tau = 1.0; g_cut = -75;
        run(&g, (long)((pal ? 0.55 : 0.45) * g.fs), step_field, 0);
        g_step = g_cut = 0.0;
        printf("%s light that stays: %d fields, lines moved by %.3f us\n", pal ? "PAL" : "NTSC", g_sc.n, g_sc.moved * (pal ? 64.0 : 63.556));
        CHECK(g_sc.n >= 8 && g_sc.moved * 64 < 0.025, "the line grid waits for new edges");
    }
}

/* Another antenna on a weak signal: the decoder starts over in the middle of the noise. It looks for the rhythm it knows, where a
 * search from nothing finds no line. */
#ifndef CARRY_DB
#define CARRY_DB 3.0
#endif
static double carry_cnr(double t) { return t < 0.15 ? 24.0 : CARRY_DB; }
static struct { double at, first, last, off; int fields, wrong; } g_ca;
static void carry_field(const cvbs_t *d, int idx, void *ctx)
{
    const double per = (double)*(const int *)ctx * 0.5 * d->L_nom, now = cvbs_gt(d, d->lam0) - 0.5 * d->par * d->gb;
    if (idx == 12) { g_ca.at = now; cvbs_restart((cvbs_t *)d); return; }
    if (idx < 12) return;
    const double n = (now - g_ca.at) / per, e = (n - floor(n + 0.5)) * per / d->spu;
    if (!g_ca.fields++) g_ca.first = n;
    g_ca.last = n;
    if (fabs(e) > fabs(g_ca.off)) g_ca.off = e;
    g_ca.wrong += fabs(e) > 1.0;
}
static void test_another_antenna(void)
{
    for (int pal = 0; pal < 2; pal++) {
        gen_t g = { std_of(pal), 15.36e6, 24, 0.6, 0, 0 };
        int half_lines = pal ? 625 : 525;
        memset(&g_ca, 0, sizeof g_ca);
        g_cnr_at = carry_cnr;
        run(&g, (long)((pal ? 0.55 : 0.45) * g.fs), carry_field, &half_lines);
        g_cnr_at = 0;
        printf("%s another antenna at %.0f dB: back after %.0f fields, %d fields, %d out of place, at most %.2f us\n", pal ? "PAL" : "NTSC",
               CARRY_DB, g_ca.first, g_ca.fields, g_ca.wrong, g_ca.off);
        CHECK(g_ca.fields >= 8 && g_ca.first <= 3.5, "the lock is back after an antenna change on a weak signal");
        CHECK(!g_ca.wrong, "the field is where it was");
    }
}

/* The brightest light: the picture is white and the whole blanking interval is out of the filter, noise in its place. */
static void test_blanking_gone(void)
{
    for (int pal = 0; pal < 2; pal++) {
        gen_t g = { std_of(pal), 15.36e6, 30, 0.6, 0, 0 };
        memset(&g_sc, 0, sizeof g_sc);
        g_step = -22 * 3.0; g_step_at = g_white = pal ? 0.245 : 0.205; g_step_tau = 0.3; g_cut = -75; g_white_s = 0.1;
        run(&g, (long)((pal ? 0.55 : 0.45) * g.fs), step_field, 0);
        g_step = g_cut = g_white_s = 0.0;
        printf("%s blanking gone: %d fields, %d without sync, lines moved by %.2f us\n", pal ? "PAL" : "NTSC", g_sc.n, g_sc.poor,
               g_sc.moved * (pal ? 64.0 : 63.556));
        CHECK(g_sc.n >= 8 && g_sc.poor <= 1, "the brightest light costs one field at most");
        CHECK(g_sc.moved * 64 < 0.6, "the lines stay in place");
    }
}

/* Short light or dark lines: 12-pixel pieces that stand out of an even picture, a field */
static struct { int n, pieces; } g_dl;
static void dc_field(const cvbs_t *d, int idx, void *ctx)
{
    (void)ctx;
    int rows, par;
    const uint8_t *y = (const uint8_t *)cvbs_field(d, &rows, &par);
    if (idx < 10) return;
    long sum = 0;
    for (int r = 2; r < rows - 2; r++) for (int x = 16; x < 616; x++) sum += y[r * YR + x];
    const double mean = (double)sum / ((rows - 4) * 600.0);
    for (int r = 2; r < rows - 2; r++)
        for (int x = 16; x < 616; x += 12) {
            int t = 0;
            for (int k = 0; k < 12; k++) t += y[r * YR + x + k];
            g_dl.pieces += fabs(t / 12.0 - mean) > 12;
        }
    g_dl.n++;
}

static void test_dc_lines(void)
{
    /* { grey %, jump, most pieces a field }; without the repair 40 to 56 in every case */
    static const struct { int grey; double dc, most; } C[] = { {5, 0.9, 2}, {100, 0.9, 2}, {5, 1.2, 5}, {100, 1.2, 5} };
    for (int pal = 0; pal < 2; pal++)
        for (int i = 0; i < 4; i++) {
            gen_t g = { std_of(pal), 15.36e6, 34, 1.0, 0, 100 + C[i].grey };
            tune_base(CVBS_PRESET_HYBRID, CVBS_DEINT_BOB, CVBS_MODE_COLOR);
            g_tune.ext_magic = CVBS_CFG_EXT_MAGIC; g_tune.mono_comb = 1; g_tune.n_strips = CVBS_STRIPS_MAX;
            memset(&g_dl, 0, sizeof g_dl);
            g_dc_jump = C[i].dc;
            run(&g, (long)(0.4 * g.fs), dc_field, 0);
            g_dc_jump = 0; g_tune_on = 0;
            const double got = g_dl.n ? (double)g_dl.pieces / g_dl.n : 1e9;
            printf("%s DC jump %.1f, grey %3d%%: %d fields, %.1f pieces of line a field\n", pal ? "PAL" : "NTSC", C[i].dc, C[i].grey, g_dl.n, got);
            CHECK(g_dl.n >= 6 && got <= C[i].most, "short lines left in the picture");
        }
}

int main(int argc, char **argv)
{
    for (int i = 0; i < 2; i++) {
        test_raw_grid(i, NULL, 0);
        test_raw_grid(i, NULL, 1);
        test_raw_grid(i, NULL, 20);
    }
    if (argc > 1 && !strcmp(argv[1], "--raw")) {
        if (argc != 4) return 2;
        test_raw_grid(0, argv[2], 20);
        test_raw_grid(1, argv[3], 20);
        if (!fails) puts("N3 grid models and BBD1 replays: PASS");
        return fails != 0;
    }
    test_clock_fit_telemetry();
    test_blanking_recenter();
    test_coast_vertical_realign();
    n3_video_lock video = {0};
    for (uint64_t t = 20000; t < 3000000; t += 20000)
        n3_video_lock_field(&video, t, 0, 50);
    CHECK(!n3_video_lock_recent(&video, 2999999), "startup guard / 2-second qualification");
    n3_video_lock_field(&video, 3000000, 0, 50);
    CHECK(n3_video_lock_recent(&video, 3000000), "half the lines qualify");
    n3_video_lock_field(&video, 3020000, 0, 49);
    CHECK(n3_video_lock_recent(&video, 3250000) && !n3_video_lock_recent(&video, 3250001),
          "hold only through a short fade");
    uint8_t before[CVBS_YUV_ROW], scalar[CVBS_YUV_ROW], simd[CVBS_YUV_ROW];
    unsigned seed = 7;
    for (int i = 0; i < 48; ++i) {
        for (int x = 0; x < CVBS_YUV_ROW; ++x) {
            seed = 1664525u * seed + 1013904223u;
            before[x] = (uint8_t)(seed >> 24);
            scalar[x] = simd[x] = (uint8_t)clampi(before[x] + (int)((seed >> 16) % (1 + i)) - i/2, 0, 255);
        }
        cvbs_grain_row_ref(scalar, before);
        cvbs_grain_row(simd, before);
        CHECK(!memcmp(scalar, simd, sizeof scalar), "grain parity %d", i);
    }
    /* Feed an erased raster beyond the former 30-second limit. */
    cvbs_t *d = calloc(1, cvbs_sizeof());
    cvbs_cfg_t cfg = {.fs = 15360000, .std = CVBS_NTSC};
    cvbs_init(d, &cfg);
    d->gb = d->L_nom;
    d->ga = 1000;
    float scattered[] = { -42, -32, -22, -12, 12, 22, 32, 42 };
    CHECK(!cvbs_grid_resume(d, scattered, 8, 32) && d->ga == 1000 && d->gb == d->L_nom,
          "scattered pulses must not steer H timing");
    cvbs_resume_t attempt = cvbs_timing(d).resume;
    CHECK(attempt.detected == 8 && attempt.tried == 32 && attempt.coherent < 6 &&
          !attempt.accepted && attempt.correction_ns == 0,
          "rejected H timing diagnostics");
    float aligned[] = {15, 15, 15, 15, 15, 15, 15, 15};
    CHECK(cvbs_grid_resume(d, aligned, 8, 32), "coherent H pulses recover");
    attempt = cvbs_timing(d).resume;
    CHECK(attempt.accepted && attempt.coherent == 8 && attempt.phase_ns > 900 &&
          attempt.correction_ns > 700 && attempt.correction_ns < attempt.phase_ns,
          "accepted H timing diagnostics");
    d->ga = 1000;
    d->tip = -51;
    d->blank = -29;
    d->sync_h = 22;
    d->have_grid = d->locked = d->vs_done = 1;
    d->step[0] = 262;
    cvbs_view_t view = {ring, RING-1, 0, 0, NULL, 0};
    for (int i = 0; i < 11000 && d->have_grid && view.wr < 35ULL * cfg.fs; ++i) {
        cvbs_out_t o;
        if (cvbs_need(d)) view.wr = cvbs_need(d);
        cvbs_step(d, &view, &o);
        CHECK(d->have_grid, "continuous erased samples must preserve the H grid");
        if (view.wr > cfg.fs) {
            CHECK(!o.locked, "false lock on erased raster");
            if (o.field_done) {
                CHECK(o.mono_rows > 0 && o.hsync_on_time == 0, "COAST emits predicted mono without asserting sync");
                CHECK(o.field_end_sample > o.field_start_sample, "predicted field boundaries");
            }
        }
    }
    CHECK(d->have_grid && view.wr >= 35ULL * cfg.fs, "COAST must continue past 30 seconds");
    CHECK(d->blanking_corrections == 0, "flat input must not steer horizontal phase");
    d->ae_black = 0.2f;
    d->ae_gain = 1.7f;
    cvbs_restart(d);
    CHECK(d->ae_black == 0.2f && d->ae_gain == 1.7f && !d->have_grid, "another antenna: a new grid, the same auto level");
    cvbs_reset(d);
    CHECK(d->ae_black == 0.0f && d->ae_gain == 1.0f, "another channel: auto level from the start");
    d->hist_n = 1;
    d->hist_par[d->hh] = 0;
    d->hist[d->hh][CVBS_W] = 0xff00ff00u;
    d->row_ok[0] = d->row_ok[2] = 1;
    for (int i = 0; i < 3; ++i) {
        d->row_ok[1] = 0;
        hold_lost_lines(d, 1, 2);
        CHECK((d->fb[CVBS_W] == 0xff00ff00u) == (i < 2), "hold limit frame %d", i);
    }
    free(d);
    int8_t spike[] = {-25, 55, -105, -25, -25, 50, 50};
    CHECK(repair_phase(spike, 7, 55) == 1 && spike[1] == -25 && spike[2] == -25 && spike[5] == 50,
          "one phase impulse repaired, step preserved");
    for (int k = 0; k <= 768; ++k) {
        int16_t wave[17];
        for (int j = -8; j <= 8; ++j) wave[j + 8] = (int16_t)lround(16000 * cos(M_PI*k*j/768));
        double gain = fabs(channel_fir(wave + 8, 1) / 16000.0);
        if (k <= 360) CHECK(fabs(gain - 1) < 0.01, "passband %.3f", gain);
        if (k == 600) CHECK(gain > 0.68 && gain < 0.72, "corner %.3f", gain);
        if (k >= 700) CHECK(gain < 0.18, "stopband %.3f", gain);
    }
    g_verbose = argc > 1 ? atoi(argv[1]) : 0;
    if (g_verbose) setvbuf(stdout, 0, _IONBF, 0);
    test_standard("NTSC clean", &CVBS_STD_NTSC_M, 0, 0);
    test_standard("NTSC holes 6ms/35ms", &CVBS_STD_NTSC_M, 0, 35);
    test_standard("NTSC CNR 20 dB", &CVBS_STD_NTSC_M, 20, 0);
    test_standard("PAL clean", &CVBS_STD_PAL_BG, 0, 0);
    test_standard("PAL holes 6ms/35ms", &CVBS_STD_PAL_BG, 0, 35);
    test_standard("PAL CNR 20 dB", &CVBS_STD_PAL_BG, 20, 0);
    for (int pal = 0; pal < 2; ++pal) {
        for (int color = 0; color <= 1; ++color) {
            gen_t yuv = {pal ? &CVBS_STD_PAL_BG : &CVBS_STD_NTSC_M, 15.36e6, 0,
                         color ? 0.6 : 0, 0, color ? 3 : 4};
            run_t r = run(&yuv, (long)(0.25 * yuv.fs), check_yuv, &color);
            CHECK(r.fields >= 9 && r.par_ok == r.par_seen, "HYBRID field cadence");
        }
    }
    {
        gen_t g = { &CVBS_STD_NTSC_M, 15.36e6, 0, 0.6, 30, 1 };
        mv_t m = {0, 0};
        run_t r = run(&g, (long)(0.3 * 15.36e6), check_motion, &m);
        printf("%-26s fields %2d conc %4.1f%%  worst bar-width error %.2f\n", "NTSC motion + holes", r.fields, 100 * r.conc, m.worst);
        CHECK(m.worst < 0.6, "motion concealment (held one field): bar width off by %.2f", m.worst);
    }
    for (int pal = 0; pal < 2; ++pal) {
        gen_t g = { pal ? &CVBS_STD_PAL_BG : &CVBS_STD_NTSC_M, 15.36e6, 20, 0.6, 0, 2 };
        run_t r = run(&g, (long)(0.45 * g.fs), NULL, NULL);
        printf("%s VBI burst: %d fields, %d false origin/parity corrections\n",
               pal ? "PAL" : "NTSC", r.fields, r.corrections);
        CHECK(r.fields >= (pal ? 20 : 24) && !r.corrections && r.par_ok == r.par_seen, "VBI burst flywheel");
    }
    {
        gen_t dim = { &CVBS_STD_NTSC_M, 15.36e6, 0, 0.0, 0, 5 };
        ae_chk_t ac = {0};
        run(&dim, (long)(0.35 * dim.fs), check_ae, &ac);
        CHECK(ac.gain > 1.7f && ac.black > 0.12f, "auto-level stretch low contrast (g=%.2f b=%.2f)", ac.gain, ac.black);
        CHECK(ac.lo_y < 55 && ac.hi_y >= 180, "auto-level rendered Y spread lo=%d hi=%d", ac.lo_y, ac.hi_y);
        gen_t full = { &CVBS_STD_NTSC_M, 15.36e6, 0, 0.0, 0, 6 };
        ae_chk_t fc = {1, 0, 0, 0, 0};
        run(&full, (long)(0.35 * full.fs), check_ae, &fc);
        CHECK(fc.gain < 1.05f && fc.black < 0.02f, "auto-level passthrough full contrast (g=%.2f b=%.2f)", fc.gain, fc.black);
    }
    test_gaps();
    test_h_return();
    test_level_drift();
    test_light_step();
    test_strong_light();
    test_grid_waits();
    test_another_antenna();
    test_blanking_gone();
    test_dc_lines();
    test_carrier();
    test_phase1a();
    printf(fails ? "cvbs: %d FAILED\n" : "cvbs: ALL PASS\n", fails);
    return fails != 0;
}
