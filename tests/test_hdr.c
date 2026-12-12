/*
 * libdrmtap — DRM/KMS screen capture library for Linux
 * https://github.com/fxd0h/libdrmtap
 *
 * Copyright (c) 2026 Mariano Abad <weimaraner@gmail.com>
 * SPDX-License-Identifier: MIT
 */

/**
 * @file test_hdr.c
 * @brief Unit test — HDR10 (PQ/BT.2020) -> SDR tone mapping.
 *
 * No HDR hardware needed: we PQ-encode known absolute luminances (nits) into an
 * AR30 buffer, run drmtap_tonemap_hdr10(), and check the resulting 8-bit curve
 * is sane — SDR diffuse white stays bright (the bug the naive >>2 shift caused),
 * the mapping is monotonic, dark stays dark, and peak highlights reach white.
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <errno.h>
#include <math.h>

#include "drmtap.h"
#include "drmtap_internal.h"  /* drmtap_convert_rgb16, DRMTAP_EOTF_* */

#define TEST_ASSERT(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL: %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

/* Inverse PQ (nits -> normalized code [0,1]), to build known HDR inputs. */
static double pq_inverse(double nits) {
    const double m1 = 2610.0 / 16384.0;
    const double m2 = 2523.0 / 4096.0 * 128.0;
    const double c1 = 3424.0 / 4096.0;
    const double c2 = 2413.0 / 4096.0 * 32.0;
    const double c3 = 2392.0 / 4096.0 * 32.0;
    double Lp = nits / 10000.0;
    if (Lp < 0.0) Lp = 0.0;
    double Lm = pow(Lp, m1);
    return pow((c1 + c2 * Lm) / (1.0 + c3 * Lm), m2);
}

/* One gray AR30 pixel (R=G=B) at the given absolute luminance. */
static uint32_t ar30_gray(double nits) {
    double e = pq_inverse(nits);
    uint32_t c = (uint32_t)(e * 1023.0 + 0.5);
    if (c > 1023) c = 1023;
    return (c << 20) | (c << 10) | c;
}

/* Tone-map a gray HDR pixel of `nits` and return its 8-bit value. */
static int map_nits(double nits) {
    uint32_t in = ar30_gray(nits);
    uint32_t out = 0;
    int r = drmtap_tonemap_hdr10(&in, &out, 1, 1, 4, 4, 0x30335258u, 0);
    TEST_ASSERT(r == 0);
    return (int)((out >> 16) & 0xFF); /* gray -> all channels equal */
}

static void test_curve(void) {
    int n5    = map_nits(5);
    int n100  = map_nits(100);
    int n203  = map_nits(203);   /* BT.2408 SDR diffuse white */
    int n600  = map_nits(600);
    int n1000 = map_nits(1000);
    printf("  nits->8bit: 5=%d 100=%d 203(SDR white)=%d 600=%d 1000=%d\n",
           n5, n100, n203, n600, n1000);

    /* Monotonic non-decreasing. */
    TEST_ASSERT(n5 <= n100 && n100 <= n203 && n203 <= n600 && n600 <= n1000);
    /* The fix: SDR diffuse white maps bright, not crushed to mid-gray like the
     * naive top-8-of-10-bits shift did. */
    TEST_ASSERT(n203 >= 230);
    /* Dark stays dark. */
    TEST_ASSERT(n5 < 60);
    /* Peak highlight reaches white. */
    TEST_ASSERT(n1000 >= 250);
    printf("  PASS: tone-map curve sane (SDR white bright, highlights -> white)\n");
}

static void test_unsupported(void) {
    uint32_t a = 0, b = 0;
    /* XR24 (8-bit XRGB8888) is not an HDR source -> -ENOTSUP. */
    int r = drmtap_tonemap_hdr10(&a, &b, 1, 1, 4, 4, 0x34325258u, 0);
    TEST_ASSERT(r == -ENOTSUP);
    /* Bad args. */
    TEST_ASSERT(drmtap_tonemap_hdr10(NULL, &b, 1, 1, 4, 4, 0x30335258u, 0) == -EINVAL);
    /* Strides that cannot hold a full row (2 px need 8 bytes). */
    uint32_t row[2] = {0, 0};
    TEST_ASSERT(drmtap_tonemap_hdr10(row, row, 2, 1, 4, 8, 0x30335258u, 0) == -EINVAL);
    TEST_ASSERT(drmtap_tonemap_hdr10(row, row, 2, 1, 8, 4, 0x30335258u, 0) == -EINVAL);
    printf("  PASS: unsupported format / bad args / bad stride rejected\n");
}

/* One gray XR48 pixel (16-bit, memory order B,G,R,X) at the given luminance. */
static void xr48_gray(double nits, uint16_t px[4]) {
    double e = pq_inverse(nits);
    uint16_t c = (uint16_t)(e * 65535.0 + 0.5);
    px[0] = c; px[1] = c; px[2] = c; px[3] = 0xFFFF;
}

static int map_nits_rgb16(double nits) {
    uint16_t px[4];
    xr48_gray(nits, px);
    uint32_t out = 0;
    int r = drmtap_convert_rgb16(px, &out, 1, 1, 8, 4, 0 /*RGB*/,
                                 DRMTAP_EOTF_PQ, 0);
    TEST_ASSERT(r == 0);
    return (int)((out >> 16) & 0xFF);
}

static void test_rgb16(void) {
    int n5 = map_nits_rgb16(5), n203 = map_nits_rgb16(203),
        n1000 = map_nits_rgb16(1000);
    printf("  rgb16 PQ nits->8bit: 5=%d 203=%d 1000=%d\n", n5, n203, n1000);
    /* Same shape as the AR30 curve: monotonic, SDR white bright, peak -> white. */
    TEST_ASSERT(n5 <= n203 && n203 <= n1000);
    TEST_ASSERT(n5 < 60 && n203 >= 230 && n1000 >= 250);

    /* SDR 16-bit (eotf=SDR): plain high-byte reduction, no tone-map. */
    uint16_t mid[4] = {0x8000, 0x8000, 0x8000, 0xFFFF};
    uint32_t out = 0;
    TEST_ASSERT(drmtap_convert_rgb16(mid, &out, 1, 1, 8, 4, 0,
                                     DRMTAP_EOTF_SDR, 0) == 0);
    TEST_ASSERT(((out >> 16) & 0xFF) == 0x80);  /* 0x8000 >> 8 */

    /* Stride too small (2 px need 16 source bytes). */
    TEST_ASSERT(drmtap_convert_rgb16(mid, &out, 2, 1, 8, 4, 0,
                                     DRMTAP_EOTF_SDR, 0) == -EINVAL);

    /* Channel order: same 16-bit memory, RGB (XR48) vs BGR (XB48) layout. The
     * SDR path keeps the high byte, so the result must pick the right channel. */
    uint16_t color[4] = {0x1100, 0x2200, 0x3300, 0xFFFF};  /* mem px[0..2] */
    uint32_t o_rgb = 0, o_bgr = 0;
    TEST_ASSERT(drmtap_convert_rgb16(color, &o_rgb, 1, 1, 8, 4, 0 /*RGB*/,
                                     DRMTAP_EOTF_SDR, 0) == 0);
    TEST_ASSERT(drmtap_convert_rgb16(color, &o_bgr, 1, 1, 8, 4, 1 /*BGR*/,
                                     DRMTAP_EOTF_SDR, 0) == 0);
    TEST_ASSERT(((o_rgb >> 16) & 0xFF) == 0x33);  /* RGB: R = px[2] */
    TEST_ASSERT(((o_bgr >> 16) & 0xFF) == 0x11);  /* BGR: R = px[0] */
    TEST_ASSERT(((o_rgb >> 8) & 0xFF) == 0x22 &&
                ((o_bgr >> 8) & 0xFF) == 0x22);   /* G is px[1] either way */
    TEST_ASSERT((o_rgb & 0xFF) == 0x11 && (o_bgr & 0xFF) == 0x33);  /* B swaps */

    /* Half-float FP16 (XR4H) channel order: half(1.0)=0x3C00, half(0.0)=0x0000.
     * Memory order matches the integer path (B,G,R,X for the RGB variant), so a
     * pure-red pixel must land in the output red byte, not blue. This locks in the
     * ri/bi order of drmtap_convert_rgb16f. */
    uint16_t fp[4] = {0x0000, 0x0000, 0x3C00, 0xFFFF};  /* B=0, G=0, R=1.0 */
    uint32_t f_rgb = 0, f_bgr = 0;
    TEST_ASSERT(drmtap_convert_rgb16f(fp, &f_rgb, 1, 1, 8, 4, 0 /*RGB*/) == 0);
    TEST_ASSERT(drmtap_convert_rgb16f(fp, &f_bgr, 1, 1, 8, 4, 1 /*BGR*/) == 0);
    TEST_ASSERT(((f_rgb >> 16) & 0xFF) == 0xFF);  /* RGB: R = px[2] = 1.0 */
    TEST_ASSERT((f_rgb & 0xFF) == 0x00);          /* RGB: B = px[0] = 0.0 */
    TEST_ASSERT(((f_bgr >> 16) & 0xFF) == 0x00);  /* BGR: R = px[0] = 0.0 */
    TEST_ASSERT((f_bgr & 0xFF) == 0xFF);          /* BGR: B = px[2] = 1.0 */
    printf("  PASS: rgb16/rgb16f HDR tone-map + SDR reduce + channel order\n");
}

static void test_gamma_lut(void) {
    /* Build a KWin-style 1024-entry CRTC GAMMA_LUT: Gamma 2.2 -> PQ OETF at 418 nits. */
    uint16_t raw_lut[1024 * 4];
    uint16_t id_lut[1024 * 4];
    for (int i = 0; i < 1024; i++) {
        double x = (double)i / 1023.0;
        uint16_t id_v = (uint16_t)(x * 65535.0 + 0.5);
        id_lut[i * 4 + 0] = id_v;
        id_lut[i * 4 + 1] = id_v;
        id_lut[i * 4 + 2] = id_v;
        id_lut[i * 4 + 3] = 0;

        double pq = pq_inverse(pow(x, 2.2) * 418.0);
        uint16_t pq_v = (uint16_t)(pq * 65535.0 + 0.5);
        raw_lut[i * 4 + 0] = pq_v;
        raw_lut[i * 4 + 1] = pq_v;
        raw_lut[i * 4 + 2] = pq_v;
        raw_lut[i * 4 + 3] = 0;
    }

    uint16_t resampled[DRMTAP_GAMMA_LUT_N * 3];
    /* Identity LUT must be rejected so steady SDR/direct-PQ frames carry no trailer. */
    TEST_ASSERT(drmtap_gamma_lut_resample_u16x4(id_lut, 1024, resampled) == 0);
    TEST_ASSERT(drmtap_gamma_lut_resample_u16x4(raw_lut, 1024, resampled) == 1);

    /* Soft coral in KWin Gamma-2.2 BT.2020 (0.72, 0.45, 0.35) packed as AB30. */
    uint32_t ri = (uint32_t)(0.72 * 1023.0 + 0.5);
    uint32_t gi = (uint32_t)(0.45 * 1023.0 + 0.5);
    uint32_t bi = (uint32_t)(0.35 * 1023.0 + 0.5);
    uint32_t ab30 = (3u << 30) | (bi << 20) | (gi << 10) | ri;

    uint32_t out_bug = 0, out_fix = 0;
    TEST_ASSERT(drmtap_tonemap_hdr10_lut(&ab30, &out_bug, 1, 1, 4, 4, 0x30334241u, 391, NULL, 0u) == 0);
    TEST_ASSERT(drmtap_tonemap_hdr10_lut(&ab30, &out_fix, 1, 1, 4, 4, 0x30334241u, 391, resampled, 0u) == 0);
    int g_bug = (int)((out_bug >> 8) & 0xFF);
    int g_fix = (int)((out_fix >> 8) & 0xFF);
    int b_fix = (int)(out_fix & 0xFF);
    /* Without GAMMA_LUT, feeding Gamma 2.2 directly to pq_eotf crushes G to 0.
     * With GAMMA_LUT applied before pq_eotf, soft coral stays pastel (~252,143,116). */
    TEST_ASSERT(g_bug < 10);
    TEST_ASSERT(g_fix >= 135 && g_fix <= 150);
    TEST_ASSERT(b_fix >= 108 && b_fix <= 124);
    printf("  PASS: CRTC GAMMA_LUT resample + HDR10 pre-PQ application (coral G %d -> %d)\n",
           g_bug, g_fix);

    /* Distinct per-channel curves so a channel swap in resampling, eval_gamma_lut16,
     * or RGB/BGR unpacking cannot pass silently. For a neutral gray input (0.5,0.5,0.5):
     *   R -> ~200 nits, G -> ~90 nits, B -> ~35 nits (all non-zero after BT.2020->709). */
    uint16_t ch_raw[256 * 4];
    for (int i = 0; i < 256; i++) {
        double x = (double)i / 255.0;
        double g22 = pow(x, 2.2);
        ch_raw[i * 4 + 0] = (uint16_t)(pq_inverse(g22 * 920.0) * 65535.0 + 0.5);
        ch_raw[i * 4 + 1] = (uint16_t)(pq_inverse(g22 * 414.0) * 65535.0 + 0.5);
        ch_raw[i * 4 + 2] = (uint16_t)(pq_inverse(g22 * 160.0) * 65535.0 + 0.5);
        ch_raw[i * 4 + 3] = 0;
    }
    uint16_t ch_lut[DRMTAP_GAMMA_LUT_N * 3];
    TEST_ASSERT(drmtap_gamma_lut_resample_u16x4(ch_raw, 256, ch_lut) == 1);
    /* Verify channel separation survived resampling at the midpoint entry. */
    uint32_t mid = DRMTAP_GAMMA_LUT_N / 2u;
    TEST_ASSERT(ch_lut[mid * 3u + 0u] > ch_lut[mid * 3u + 1u] + 2000u);
    TEST_ASSERT(ch_lut[mid * 3u + 1u] > ch_lut[mid * 3u + 2u] + 2000u);

    uint32_t half10 = 512u;
    uint32_t gray_xr30 = (3u << 30) | (half10 << 20) | (half10 << 10) | half10;
    uint32_t out_xr30 = 0, out_ab30 = 0;
    TEST_ASSERT(drmtap_tonemap_hdr10_lut(&gray_xr30, &out_xr30, 1, 1, 4, 4,
                                         0x30335258u, 1000, ch_lut, 0u) == 0);
    TEST_ASSERT(drmtap_tonemap_hdr10_lut(&gray_xr30, &out_ab30, 1, 1, 4, 4,
                                         0x30334241u, 1000, ch_lut, 0u) == 0);
    int r30 = (int)((out_xr30 >> 16) & 0xFF);
    int g30 = (int)((out_xr30 >> 8) & 0xFF);
    int b30 = (int)(out_xr30 & 0xFF);
    TEST_ASSERT(out_xr30 == out_ab30);
    TEST_ASSERT(r30 > 200 && g30 > 130 && g30 < 200 && b30 > 40 && b30 < 120);

    uint16_t gray16[4] = { 0x8000u, 0x8000u, 0x8000u, 0xFFFFu };
    uint32_t out_rgb16 = 0, out_bgr16 = 0;
    TEST_ASSERT(drmtap_convert_rgb16_lut(gray16, &out_rgb16, 1, 1, 8, 4, 0,
                                         DRMTAP_EOTF_PQ, 1000, ch_lut, 0u) == 0);
    TEST_ASSERT(drmtap_convert_rgb16_lut(gray16, &out_bgr16, 1, 1, 8, 4, 1,
                                         DRMTAP_EOTF_PQ, 1000, ch_lut, 0u) == 0);
    TEST_ASSERT(out_rgb16 == out_bgr16);
    int r16 = (int)((out_rgb16 >> 16) & 0xFF);
    int g16 = (int)((out_rgb16 >> 8) & 0xFF);
    int b16 = (int)(out_rgb16 & 0xFF);
    TEST_ASSERT(r16 > 200 && g16 > 130 && g16 < 200 && b16 > 40 && b16 < 120);
    printf("  PASS: distinct per-channel LUT curves (AR30=%d,%d,%d RGB16=%d,%d,%d)\n",
           r30, g30, b30, r16, g16, b16);
}

/* HLG (BT.2100): grey codes through the inverse OETF and the OOTF for a 1000-nit
 * display. Code 0.75 is the BT.2408 reference white (~203 nits, ~244 like PQ
 * reference white), code 0.5 is ~51 nits (~137), and a 400-nit display maps
 * code 0.75 lower (~187). Values from the BT.2100 formulas, computed apart. */
static void test_hlg(void) {
    uint32_t p767 = (767u << 20) | (767u << 10) | 767u, p512 = (512u << 20) | (512u << 10) | 512u;
    uint32_t o767 = 0, o512 = 0, o400 = 0, opq = 0;
    TEST_ASSERT(drmtap_tonemap_hdr_lut(&p767, &o767, 1, 1, 4, 4, 0x30335258u, 1000, NULL, 0u, 3u) == 0);
    TEST_ASSERT(drmtap_tonemap_hdr_lut(&p512, &o512, 1, 1, 4, 4, 0x30335258u, 1000, NULL, 0u, 3u) == 0);
    TEST_ASSERT(drmtap_tonemap_hdr_lut(&p767, &o400, 1, 1, 4, 4, 0x30335258u, 400, NULL, 0u, 3u) == 0);
    TEST_ASSERT(drmtap_tonemap_hdr_lut(&p767, &opq, 1, 1, 4, 4, 0x30335258u, 1000, NULL, 0u, 2u) == 0);
    int r767 = (int)((o767 >> 16) & 0xFF), r512 = (int)((o512 >> 16) & 0xFF);
    int r400 = (int)((o400 >> 16) & 0xFF), g767 = (int)((o767 >> 8) & 0xFF);
    TEST_ASSERT(r767 >= 242 && r767 <= 246 && g767 == r767);
    TEST_ASSERT(r512 >= 135 && r512 <= 139);
    TEST_ASSERT(r400 >= 185 && r400 <= 189);
    TEST_ASSERT(opq != o767);   /* the same code read as PQ is another colour */
    uint16_t q[4] = { 49151, 49151, 49151, 65535 };
    uint32_t o16 = 0;
    TEST_ASSERT(drmtap_convert_rgb16_lut(q, &o16, 1, 1, 8, 4, 0, 3u, 1000, NULL, 0u) == 0);
    int r16 = (int)((o16 >> 16) & 0xFF);
    TEST_ASSERT(r16 >= 242 && r16 <= 246);
    printf("  PASS: HLG grey 0.75 -> %d, 0.5 -> %d, 0.75 at 400 nits -> %d, 16-bit 0.75 -> %d\n",
           r767, r512, r400, r16);
}
static void test_sdr_white(void) {
    /* A 100-nit SDR white pixel maps to ~186 under the default 203-nit
     * reference, and lifts to ~244 when normalized to sdr_white = 100 nits. */
    uint32_t px100 = ar30_gray(100.0);
    uint32_t out_def = 0, out_203 = 0, out_100 = 0;
    TEST_ASSERT(drmtap_tonemap_hdr10_lut(&px100, &out_def, 1, 1, 4, 4,
                                         0x30335258u, 418, NULL, 0u) == 0);
    TEST_ASSERT(drmtap_tonemap_hdr10_lut(&px100, &out_203, 1, 1, 4, 4,
                                         0x30335258u, 418, NULL, 203u) == 0);
    TEST_ASSERT(drmtap_tonemap_hdr10_lut(&px100, &out_100, 1, 1, 4, 4,
                                         0x30335258u, 418, NULL, 100u) == 0);
    TEST_ASSERT(out_def == out_203);
    int r_def = (int)((out_def >> 16) & 0xFF);
    int r_100 = (int)((out_100 >> 16) & 0xFF);
    TEST_ASSERT(r_def < 195);
    TEST_ASSERT(r_100 >= 240 && r_100 <= 250);

    /* Same check on 16-bit PQ path. */
    uint16_t px16[4];
    xr48_gray(100.0, px16);
    uint32_t out16 = 0;
    TEST_ASSERT(drmtap_convert_rgb16_lut(px16, &out16, 1, 1, 8, 4, 0,
                                         DRMTAP_EOTF_PQ, 418, NULL, 100u) == 0);
    int r16 = (int)((out16 >> 16) & 0xFF);
    TEST_ASSERT(r16 >= 240 && r16 <= 250);
    /* The public context-free variant gives the same pixels as the internal call. */
    uint32_t pub_def = 0, pub_100 = 0, pub_bad = 0;
    TEST_ASSERT(drmtap_tonemap_hdr10_white(&px100, &pub_def, 1, 1, 4, 4, 0x30335258u, 418, 0u) == 0);
    TEST_ASSERT(drmtap_tonemap_hdr10_white(&px100, &pub_100, 1, 1, 4, 4, 0x30335258u, 418, 100u) == 0);
    TEST_ASSERT(pub_def == out_def && pub_100 == out_100);
    TEST_ASSERT(drmtap_tonemap_hdr10_white(&px100, &pub_bad, 1, 1, 4, 4, 0x30335258u, 418, 9u) == -EINVAL);
    TEST_ASSERT(drmtap_tonemap_hdr10_white(&px100, &pub_bad, 1, 1, 4, 4, 0x30335258u, 418, 10001u) == -EINVAL);
    TEST_ASSERT(pub_bad == 0);
    /* Public setter validation (default, valid values, 0 reset, out-of-range). */
    drmtap_ctx *rctx = drmtap_open_render(NULL);
    if (rctx) {
        TEST_ASSERT(rctx->sdr_white_nits == DRMTAP_SDR_WHITE_DEFAULT);
        TEST_ASSERT(drmtap_set_sdr_white(rctx, 177u) == 0);
        TEST_ASSERT(rctx->sdr_white_nits == 177u);
        TEST_ASSERT(drmtap_set_sdr_white(rctx, 1u) == -EINVAL);
        TEST_ASSERT(drmtap_set_sdr_white(rctx, 9u) == -EINVAL);
        TEST_ASSERT(drmtap_set_sdr_white(rctx, 10001u) == -EINVAL);
        TEST_ASSERT(rctx->sdr_white_nits == 177u); /* unchanged on error */
        TEST_ASSERT(drmtap_set_sdr_white(rctx, 10u) == 0);
        TEST_ASSERT(drmtap_set_sdr_white(rctx, 10000u) == 0);
        TEST_ASSERT(drmtap_set_sdr_white(rctx, 0u) == 0);
        TEST_ASSERT(rctx->sdr_white_nits == DRMTAP_SDR_WHITE_DEFAULT);
        drmtap_close(rctx);
    }
    printf("  PASS: custom SDR white + drmtap_set_sdr_white (100 nits: %d -> %d, rgb16=%d)\n",
           r_def, r_100, r16);
}

int main(void) {
    printf("Running HDR tone-map tests...\n");
    test_curve();
    test_rgb16();
    test_gamma_lut();
    test_sdr_white();
    test_hlg();
    test_unsupported();
    printf("All HDR tests passed!\n");
    return 0;
}
