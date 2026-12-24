/* SPDX-License-Identifier: GPL-3.0-or-later */
/* golden_disp.c - output-identity corpus for the renderer side of the analog stack (audit 2026-12-20).
 *
 * Our own code only (no AnalG3N file), like n3_analog_disp.c itself: the 4-tap YUV scaler (n3_scale_yuv.h) at 16:9
 * and 4:3, frames and both field parities, whole and split renders; the menu / HUD overlay composition
 * (n3_overlay_yuv.h); the MP4 box layout (n3_mp4.h); lat_us= statistics (n3_lat_stats.h) and the exp_disp_latest
 * rule (n3_disp_policy.h). Lines as golden_sdr.c: "<stage> <case> <fnv64> <extra>", checked against
 * tools/audit/golden/expected_disp.txt by tests/test_audit_golden.py.
 *
 *   gcc -O3 -I device/analog-sdr tools/audit/golden/golden_disp.c -o golden_disp */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "n3_scale_yuv.h"
#include "n3_overlay_yuv.h"
#include "n3_mp4.h"
#include "n3_lat_stats.h"
#include "n3_disp_policy.h"

#define FNV0 1469598103934665603ull
static uint64_t fnv(uint64_t h, const void *p, size_t n)
{
    const uint8_t *b = (const uint8_t *)p;
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 0x100000001b3ull;
    return h;
}
static void out(const char *stage, const char *key, uint64_t h, long extra)
{
    printf("%s %s %016llx %ld\n", stage, key, (unsigned long long)h, extra);
}
static uint32_t g_x = 2463534242u;
static uint32_t xr(void) { g_x ^= g_x << 13; g_x ^= g_x >> 17; g_x ^= g_x << 5; return g_x; }

/* ---------------------------------------------------------------- scaler + overlay */
#define OUT_W 1920
#define OUT_H 1080
#define OUT_BYTES ((size_t)OUT_W * OUT_H * 3 / 2)
#define PITCH 1344
static uint8_t g_src[600 * PITCH], g_dst[OUT_BYTES];
static uint32_t g_cv[CANVAS_W * CANVAS_H];

/* rows as the receiver publishes them: Y then interleaved UV of the same line (layout of n3_scale_yuv.h) */
static void fill_src(int h, int pic)
{
    for (int y = 0; y < h; y++)
        for (int x = 0; x < PITCH; x++) {
            uint8_t v;
            switch (pic) {
            case 0: v = (uint8_t)(16 + ((x * 7 + y * 3) % 220)); break;              /* ramps */
            case 1: v = (uint8_t)xr(); break;                                     /* noise: every clamp */
            case 2: v = ((x / 8 + y / 4) & 1) ? 235 : 16; break;                  /* edges: ringing */
            default: v = (uint8_t)(x < 640 ? 16 + (y % 220) : 128 + ((x + y) % 40) - 20); break;
            }
            g_src[(size_t)y * PITCH + x] = v;
        }
}

static void draw_canvas(int seed)
{
    g_x = 7u + (uint32_t)seed;
    memset(g_cv, 0, sizeof g_cv);
    for (int y = 30; y < 330; y++)
        for (int x = 150; x < 490; x++)
            g_cv[y * CANVAS_W + x] = ((x + y + seed) % 5) ? 0xe0202020u : 0xffffffffu;
    for (int y = 337; y < 352; y++)
        for (int x = 10; x < 140; x++)
            g_cv[y * CANVAS_W + x] = 0xff000000u | (xr() & 0xffffffu);
    for (int y = 0; y < 16; y++)
        for (int x = 0; x < 640; x++)
            if ((x + seed) % 3) g_cv[y * CANVAS_W + x] = 0x80000000u | (uint32_t)(x * 0x010101u);
}

static void scaler(void)
{
    static cubic_geometry g;
    static cubic_rows c;
    static const int H[] = { 240, 288, 480, 576, 243, 5 };
    char key[64];
    for (unsigned hi = 0; hi < sizeof H / sizeof *H; hi++)
        for (int pic = 0; pic < 4; pic++) {
            g_x = 11u + hi * 4u + (uint32_t)pic;
            fill_src(H[hi], pic);
            for (int mode = 0; mode < 4; mode++)          /* frame, field 0, field 1, frame + vlinear */
                for (int aspect = 0; aspect < 2; aspect++) {
                    const int field = mode == 1 || mode == 2, parity = mode == 2;
                    memset(&g, 0, sizeof g);
                    g.vlinear = mode == 3;
                    cubic_setup(&g, H[hi], aspect, field, parity);
                    cubic_cache_reset(&c);
                    memset(g_dst, 0xa5, sizeof g_dst);
                    cubic_render_rows(&g, &c, g_src, PITCH, g_dst, OUT_W, 0, OUT_H, NULL, NULL);
                    const uint64_t whole = fnv(FNV0, g_dst, sizeof g_dst);
                    /* the renderer's prestage + tail split: same frame from strips, fresh cache per helper */
                    static const int cuts[] = { 0, 2, 454, (1080 * 42 / 100) & ~1, (1080 * 71 / 100) & ~1, 1010, 1080 };
                    memset(g_dst, 0x5a, sizeof g_dst);
                    for (unsigned k = 0; k + 1 < sizeof cuts / sizeof *cuts; k++) {
                        cubic_cache_reset(&c);
                        cubic_render_rows(&g, &c, g_src, PITCH, g_dst, OUT_W, cuts[k], cuts[k + 1], NULL, NULL);
                    }
                    const uint64_t split = fnv(FNV0, g_dst, sizeof g_dst);
                    snprintf(key, sizeof key, "h%d/p%d/m%d/%s", H[hi], pic, mode, aspect ? "16x9" : "4x3");
                    out("scale", key, whole, split == whole ? 1 : 0);
                    const int ready[] = { 0, 1, 37, H[hi] / 2, H[hi] - 1, H[hi] };
                    uint64_t hr = FNV0;
                    for (unsigned r = 0; r < sizeof ready / sizeof *ready; r++) {
                        const int o = cubic_out_rows_ready(&g, ready[r]);
                        hr = fnv(hr, &o, sizeof o);
                    }
                    /* hlinear (Low Latency) is 0 here; left out so that main's hashes still apply */
                    const size_t skip = offsetof(cubic_geometry, hlinear), next = skip + sizeof g.hlinear;
                    hr = fnv(hr, &g, skip);
                    hr = fnv(hr, (const char *)&g + next, sizeof g - next);
                    out("scale.geom", key, hr, g.x);
                }
        }
    /* overlay composed over a scaled picture: menu + HUD + translucent bar, then a redraw of part of it */
    yuv_overlay ov = { .canvas = g_cv };
    const overlay_rect menu = { 30, 330, 150, 490 }, osd = { 337, 352, 10, 140 }, bar = { 0, 16, 0, 640 };
    fill_src(480, 0);
    memset(&g, 0, sizeof g);
    cubic_setup(&g, 480, 1, 1, 0);
    for (int step = 0; step < 4; step++) {
        draw_canvas(step < 2 ? 0 : step);
        ov.count = 0;
        ov.rect[ov.count++] = menu;
        if (step != 1) ov.rect[ov.count++] = osd;
        ov.rect[ov.count++] = bar;
        overlay_yuv_prepare(&ov);
        cubic_cache_reset(&c);
        cubic_render_rows(&g, &c, g_src, PITCH, g_dst, OUT_W, 0, OUT_H, compose_yuv_row, &ov);
        snprintf(key, sizeof key, "step%d", step);
        out("overlay", key, fnv(FNV0, g_dst, sizeof g_dst), (long)overlay_cache.converted);
    }
}

/* ---------------------------------------------------------------- MP4 */
static const uint8_t T_SPS[] = { 0x67, 0x64, 0x00, 0x28, 0xac, 0xd9, 0x40, 0x78, 0x02, 0x27, 0xe5, 0x84 };
static const uint8_t T_PPS[] = { 0x68, 0xeb, 0xe3, 0xcb, 0x22, 0xc0 };
static size_t au_make(uint8_t *p, int key, int sets, unsigned i, unsigned body)
{
    size_t n = 0;
    if (sets) {
        memcpy(p + n, "\0\0\0\1", 4); n += 4; memcpy(p + n, T_SPS, sizeof T_SPS); n += sizeof T_SPS;
        memcpy(p + n, "\0\0\0\1", 4); n += 4; memcpy(p + n, T_PPS, sizeof T_PPS); n += sizeof T_PPS;
    }
    memcpy(p + n, "\0\0\0\1", 4); n += 4;
    p[n++] = key ? 0x65 : 0x41;
    for (unsigned k = 0; k < body; k++) p[n++] = (uint8_t)(0x88 + i * 31 + k * 7) | 1u;
    return n;
}
static uint64_t file_hash(FILE *f, long *size)
{
    static uint8_t buf[1 << 16];
    uint64_t h = FNV0;
    fflush(f);
    fseek(f, 0, SEEK_END);
    *size = ftell(f);
    fseek(f, 0, SEEK_SET);
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) h = fnv(h, buf, n);
    return h;
}
static n3_mp4 mov;
static void mp4_stage(void)
{
    static uint8_t au[4096];
    for (int sc = 0; sc < 3; sc++) {
        FILE *f = tmpfile();
        if (!f || mp4_begin(&mov, f)) { out("mp4", "begin", 0, -1); return; }
        uint64_t hr = FNV0;
        uint32_t t = 0;
        for (unsigned i = 0; i < 400; i++) {
            const int key = i % 60 == 0 || (sc == 2 && i == 7);
            t += sc == 1 ? 1500u + (i % 3) * 300u : 1500u;
            const size_t n = au_make(au, key, key && (sc != 2 || i == 0), i, 20u + (i * 37u) % 900u);
            const int r = mp4_nals(&mov, au, n, t, 0);
            hr = fnv(hr, &r, sizeof r);
            if (i == 120 || i == 300) { const int c = mp4_checkpoint(&mov); hr = fnv(hr, &c, sizeof c); }
        }
        const int fin = mp4_finish(&mov);
        hr = fnv(hr, &fin, sizeof fin);
        long size;
        const uint64_t hf = file_hash(f, &size);
        uint32_t msz = 0;
        /* Hashed below, so a fixed size: long has 4 bytes on Windows and 8 on 64-bit Linux. */
        const int32_t at = (int32_t)mp4_locate(f, &msz);
        char key[16];
        snprintf(key, sizeof key, "sc%d", sc);
        out("mp4.file", key, hf, size);
        out("mp4.ret", key, fnv(fnv(hr, &at, sizeof at), &msz, sizeof msz), (long)mov.count);
        fclose(f);
    }
}

/* ---------------------------------------------------------------- lat_us= and exp_disp_latest */
static void lat_policy(void)
{
    static n3_lat_stats s;
    uint64_t h = FNV0;
    g_x = 5u;
    for (int w = 0; w < 50; w++) {
        n3_lat_reset(&s);
        const int n = w == 0 ? 0 : w == 1 ? 1 : (int)(xr() % 700);
        for (int i = 0; i < n; i++) {
            const uint64_t cap = (xr() & 15) ? 1000000ull + (xr() & 0xfffff) : 0ull;
            const uint64_t push = cap + ((xr() & 31) ? (xr() % 30000u) : (uint64_t)xr() * 4u);
            const int k = n3_lat_add(&s, cap, (xr() & 63) ? push : cap - 5u);
            h = fnv(h, &k, sizeof k);
        }
        uint32_t p50 = 0, p95 = 0;
        const uint32_t m = n3_lat_report(&s, &p50, &p95);
        h = fnv(fnv(fnv(h, &m, 4), &p50, 4), &p95, 4);
    }
    for (int i = 0; i < 20000; i++) {
        const uint64_t a = 1000000ull + (xr() & 0xfffff), nw = 1000000ull + (xr() & 0xfffff);
        const uint64_t c = n3_lat_capture_us((xr() & 7) ? a : 0ull, nw);
        h = fnv(h, &c, sizeof c);
    }
    out("lat_stats", "sweep", h, 0);
    static const char *TXT[] = { "", "3", "1", "9 99999", "2 1500", "# 3", "x2y4000", "3 #4", "\n\n2\n7\n",
                                 "99999999999999 5", "2 20001" };
    h = FNV0;
    for (unsigned t = 0; t < sizeof TXT / sizeof *TXT; t++)
        for (int present = 0; present < 2; present++) {
            const n3_dp_cfg c = n3_dp_parse(present, TXT[t], strlen(TXT[t]));
            h = fnv(h, &c, sizeof c);
            for (int32_t depth = -2; depth < 6; depth++)
                for (int nc = 0; nc < 2; nc++)
                    for (uint64_t wu = 0; wu < 25000; wu += 1999)
                        for (uint32_t cd = 0; cd < 3; cd++) {
                            const int a = (int)n3_dp_decide(c, depth, nc, wu, cd);
                            h = fnv(h, &a, sizeof a);
                        }
        }
    out("disp_policy", "sweep", h, 0);
}

int main(void)
{
    lat_policy();
    mp4_stage();
    scaler();
    return 0;
}
