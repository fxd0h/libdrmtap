/*
 * libdrmtap — DRM/KMS screen capture library for Linux
 * https://github.com/fxd0h/libdrmtap
 *
 * Copyright (c) 2026 Mariano Abad <weimaraner@gmail.com>
 * SPDX-License-Identifier: MIT
 */

/**
 * @file test_deswizzle.c
 * @brief Unit test — deswizzle tiled formats and pixel format conversion
 *
 * No hardware needed — uses synthetic tiled data to verify deswizzle
 * algorithms produce correct linear output.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <stdint.h>

#include <drm_fourcc.h>
#include "drmtap.h"
#include "drmtap_internal.h"

#define TEST_ASSERT(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL: %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

/* ========================================================================= */
/* Deswizzle tests                                                           */
/* ========================================================================= */

static void test_deswizzle_linear(void) {
    /* Linear modifier (0) should just copy row-by-row */
    uint32_t w = 64, h = 64;
    uint32_t stride = w * 4;
    uint8_t *src = calloc(1, stride * h);
    uint8_t *dst = calloc(1, stride * h);
    TEST_ASSERT(src && dst);

    /* Fill with pattern */
    for (uint32_t i = 0; i < stride * h; i++) {
        src[i] = (uint8_t)(i & 0xFF);
    }

    int ret = drmtap_deswizzle(src, dst, w, h, stride, stride, 0, (size_t)stride * h);
    TEST_ASSERT(ret == 0);
    TEST_ASSERT(memcmp(src, dst, stride * h) == 0);

    free(src);
    free(dst);
    printf("  PASS: deswizzle linear (copy)\n");
}

static void test_deswizzle_null_safety(void) {
    int ret = drmtap_deswizzle(NULL, NULL, 64, 64, 256, 256, 0, 0);
    TEST_ASSERT(ret == -22);  /* -EINVAL */
    printf("  PASS: deswizzle NULL safety\n");
}

static void test_deswizzle_intel_x_tiled_roundtrip(void) {
    /*
     * Intel X-TILED: 512 bytes wide × 8 rows per tile
     * At 32bpp: 128 pixels × 8 rows
     *
     * Create linear data, manually tile it, then deswizzle.
     * Result should match original linear data.
     */
    uint32_t w = 128, h = 16;
    uint32_t stride = w * 4;  /* 512 bytes = exactly 1 tile width */
    uint32_t tile_w = 512;
    uint32_t tile_h = 8;
    uint32_t tiles_x = stride / tile_w;
    uint32_t tiles_y = h / tile_h;

    uint8_t *linear = calloc(1, stride * h);
    uint8_t *tiled = calloc(1, stride * h);
    uint8_t *result = calloc(1, stride * h);
    TEST_ASSERT(linear && tiled && result);

    /* Create linear reference pattern */
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            uint32_t *p = (uint32_t *)(linear + y * stride + x * 4);
            *p = (y << 16) | (x << 8) | 0x42;  /* encode position */
        }
    }

    /* Manually tile the data (reverse of deswizzle) */
    for (uint32_t y = 0; y < h; y++) {
        uint32_t tile_row = y / tile_h;
        uint32_t tile_y = y % tile_h;
        for (uint32_t x = 0; x < w; x++) {
            uint32_t x_bytes = x * 4;
            uint32_t tile_col = x_bytes / tile_w;
            uint32_t tile_x_bytes = x_bytes % tile_w;
            uint32_t tile_idx = tile_row * tiles_x + tile_col;
            uint32_t tile_size = tile_w * tile_h;
            uint32_t tiled_off = tile_idx * tile_size +
                                 tile_y * tile_w + tile_x_bytes;
            memcpy(tiled + tiled_off, linear + y * stride + x * 4, 4);
        }
    }

    /* Deswizzle: I915_FORMAT_MOD_X_TILED = 0x0100000000000001 */
    uint64_t mod_x_tiled = 0x0100000000000001ULL;
    int ret = drmtap_deswizzle(tiled, result, w, h, stride, stride, mod_x_tiled, (size_t)stride * h);
    TEST_ASSERT(ret == 0);

    /* Verify result matches original linear */
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            uint32_t expected = *((uint32_t *)(linear + y * stride + x * 4));
            uint32_t got = *((uint32_t *)(result + y * stride + x * 4));
            if (expected != got) {
                fprintf(stderr,
                        "FAIL: pixel (%u,%u) expected=0x%08x got=0x%08x\n",
                        x, y, expected, got);
                exit(1);
            }
        }
    }

    (void)tiles_y;

    free(linear);
    free(tiled);
    free(result);
    printf("  PASS: Intel X-TILED roundtrip (128x16)\n");
}

static void test_deswizzle_nvidia_x_tiled_roundtrip(void) {
    /*
     * Nvidia X-TILED: 16 pixels × 128 rows per tile
     * At 32bpp: 64 bytes × 128 rows = 8192 bytes per tile
     */
    uint32_t w = 32, h = 128;
    uint32_t stride = w * 4;  /* 128 bytes */
    uint32_t tile_w = 16;     /* pixels */
    uint32_t tile_h = 128;
    uint32_t tiles_x = (w + tile_w - 1) / tile_w;
    uint32_t tile_w_bytes = tile_w * 4;

    uint8_t *linear = calloc(1, stride * h);
    /* Tiled size: tiles_x tiles × (tile_w_bytes × tile_h) bytes */
    size_t tiled_size = (size_t)tiles_x * tile_w_bytes * tile_h;
    uint8_t *tiled = calloc(1, tiled_size);
    uint8_t *result = calloc(1, stride * h);
    TEST_ASSERT(linear && tiled && result);

    /* Create linear reference */
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            uint32_t *p = (uint32_t *)(linear + y * stride + x * 4);
            *p = (y << 16) | (x << 8) | 0x99;
        }
    }

    /* Manually tile (reverse of deswizzle) */
    for (uint32_t y = 0; y < h; y++) {
        uint32_t tile_row = y / tile_h;
        uint32_t tile_y = y % tile_h;
        for (uint32_t tx = 0; tx < tiles_x; tx++) {
            uint32_t tile_idx = tile_row * tiles_x + tx;
            uint32_t src_off = tile_idx * (tile_w_bytes * tile_h) +
                               tile_y * tile_w_bytes;
            uint32_t dst_x = tx * tile_w;
            uint32_t copy_w = (dst_x + tile_w > w) ? w - dst_x : tile_w;
            memcpy(tiled + src_off,
                   linear + y * stride + dst_x * 4, copy_w * 4);
        }
    }

    /* This used to feed 0x1000000000000000 and assert the roundtrip succeeded.
     * 0x10 is not a vendor: DRM_FORMAT_MOD_VENDOR_NVIDIA is 0x03, and 0x10 is the
     * low byte of the block-linear encoding. So the constant matched nothing the
     * kernel produces, the library carried the same mistake, and this test
     * certified it -- the roundtrip passed against a modifier no driver emits
     * while every real Nvidia scanout took a different path entirely.
     *
     * What the library does now is fail closed for the whole vendor, because the
     * decoder below has never run on a real frame and its tile geometry has never
     * been checked against a Tegra scanout. Assert THAT, so the day someone wires
     * it up they have to come here and say so. The tiling loop above is kept as
     * the reference for that work. */
    uint64_t mod_nvidia =
        fourcc_mod_code(NVIDIA, 0x10);  /* 16BX2_BLOCK, a real one */
    int ret = drmtap_deswizzle(tiled, result, w, h, stride, stride, mod_nvidia, (size_t)stride * h);
    TEST_ASSERT(ret == -ENOTSUP);
    TEST_ASSERT(drmtap_deswizzle(tiled, result, w, h, stride, stride,
                                 fourcc_mod_code(NVIDIA, 1) /* TEGRA_TILED */,
                                 (size_t)stride * h) == -ENOTSUP);

    free(linear);
    free(tiled);
    free(result);
    printf("  PASS: Nvidia modifiers fail closed (no validated CPU deswizzle)\n");
}

/* ========================================================================= */
/* Format conversion tests                                                   */
/* ========================================================================= */

static void test_convert_ar30_to_xrgb8888(void) {
    /*
     * AR30 format: [2:alpha][10:red][10:green][10:blue]
     * Test: pure red at max (0x3FF << 20)
     */
    uint32_t w = 4, h = 1;
    uint32_t stride = w * 4;
    uint32_t src[4];
    uint32_t dst[4];

    /* Pure red: alpha=3, R=1023, G=0, B=0 */
    src[0] = (3u << 30) | (1023u << 20) | (0u << 10) | 0u;
    /* Pure green: R=0, G=1023, B=0 */
    src[1] = (3u << 30) | (0u << 20) | (1023u << 10) | 0u;
    /* Pure blue: R=0, G=0, B=1023 */
    src[2] = (3u << 30) | (0u << 20) | (0u << 10) | 1023u;
    /* Mid gray: R=512, G=512, B=512 */
    src[3] = (3u << 30) | (512u << 20) | (512u << 10) | 512u;

    /* XR30 fourcc = 0x30335258 */
    /* XRGB8888 fourcc = 0x34325258 */
    int ret = drmtap_convert_format(src, dst, w, h, stride, stride,
                                    0x30335258u, 0x34325258u);
    TEST_ASSERT(ret == 0);

    /* Check red channel of pixel 0: (1023 >> 2) = 255 */
    uint8_t r0 = (uint8_t)((dst[0] >> 16) & 0xFF);
    TEST_ASSERT(r0 == 255);

    /* Check green channel of pixel 1: (1023 >> 2) = 255 */
    uint8_t g1 = (uint8_t)((dst[1] >> 8) & 0xFF);
    TEST_ASSERT(g1 == 255);

    /* Check blue channel of pixel 2: (1023 >> 2) = 255 */
    uint8_t b2 = (uint8_t)(dst[2] & 0xFF);
    TEST_ASSERT(b2 == 255);

    /* BGR variant XBGR2101010 (XB30, 0x30334258) = [2:A][10:B][10:G][10:R], so a
     * pure-red pixel has R in the LOW 10 bits; the output red byte must be 255 and
     * blue 0 (locks in the RGB/BGR swap of convert_ar30_to_xrgb8888). */
    uint32_t bsrc[2], bdst[2];
    bsrc[0] = (3u << 30) | (0u << 20) | (0u << 10) | 1023u;   /* R=1023 (low bits) */
    bsrc[1] = (3u << 30) | (1023u << 20) | (0u << 10) | 0u;   /* B=1023 (high bits) */
    TEST_ASSERT(drmtap_convert_format(bsrc, bdst, 2, 1, 8, 8,
                                      0x30334258u, 0x34325258u) == 0);
    TEST_ASSERT(((bdst[0] >> 16) & 0xFF) == 255);  /* pixel0 red = 255 */
    TEST_ASSERT((bdst[0] & 0xFF) == 0);            /* pixel0 blue = 0 */
    TEST_ASSERT((bdst[1] & 0xFF) == 255);          /* pixel1 blue = 255 */
    TEST_ASSERT(((bdst[1] >> 16) & 0xFF) == 0);    /* pixel1 red = 0 */

    printf("  PASS: AR30/AB30 → XRGB8888 conversion\n");
}

static void test_convert_abgr_to_argb(void) {
    uint32_t w = 2, h = 1;
    uint32_t stride = w * 4;
    uint32_t src[2];
    uint32_t dst[2];

    /* ABGR: [A=0xFF][B=0x11][G=0x22][R=0x33] */
    src[0] = 0xFF112233u;
    src[1] = 0x80AABBCC;

    /* ABGR8888 fourcc = 0x34324241 */
    /* ARGB8888 fourcc = 0x34325241 */
    int ret = drmtap_convert_format(src, dst, w, h, stride, stride,
                                    0x34324241u, 0x34325241u);
    TEST_ASSERT(ret == 0);

    /* ARGB: [A=0xFF][R=0x33][G=0x22][B=0x11] */
    TEST_ASSERT(dst[0] == 0xFF332211u);
    TEST_ASSERT(dst[1] == 0x80CCBB00 + 0xAA);

    printf("  PASS: ABGR8888 → ARGB8888 conversion\n");
}

/* The 8-bit orders KWin 6 scans out on vkms (XB24/AB24) and bochs (BX24), plus
 * their siblings, to X/ARGB8888. Pixels are written as bytes, the way the DRM
 * fourccs define them, so the test does not share the converter's word logic.
 * Pixel 0 is R=0x33 G=0x22 B=0x11 A=0x80, pixel 1 is R=0xCC G=0xBB B=0xAA A=0x40;
 * a padded source stride checks the row step, and each case also runs in place. */
static void test_convert_rgb8_orders(void) {
    static const struct {
        uint32_t fourcc;
        const char *name;
        int has_alpha;
        uint8_t px[2][4];
    } cases[] = {
        {0x34324258u, "XB24", 0, {{0x33, 0x22, 0x11, 0x80}, {0xCC, 0xBB, 0xAA, 0x40}}},
        {0x34324241u, "AB24", 1, {{0x33, 0x22, 0x11, 0x80}, {0xCC, 0xBB, 0xAA, 0x40}}},
        {0x34325842u, "BX24", 0, {{0x80, 0x33, 0x22, 0x11}, {0x40, 0xCC, 0xBB, 0xAA}}},
        {0x34324142u, "BA24", 1, {{0x80, 0x33, 0x22, 0x11}, {0x40, 0xCC, 0xBB, 0xAA}}},
        {0x34325852u, "RX24", 0, {{0x80, 0x11, 0x22, 0x33}, {0x40, 0xAA, 0xBB, 0xCC}}},
        {0x34324152u, "RA24", 1, {{0x80, 0x11, 0x22, 0x33}, {0x40, 0xAA, 0xBB, 0xCC}}},
    };
    static const uint8_t want[2][4] = {{0x11, 0x22, 0x33, 0x80}, {0xAA, 0xBB, 0xCC, 0x40}};
    const uint32_t xr24 = 0x34325258u, ar24 = 0x34325241u;
    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        uint8_t src[2 * 12];   /* 2 rows of 2 pixels, stride 12 (4 bytes padding) */
        uint8_t dst[2 * 8];
        memset(src, 0xEE, sizeof(src));
        for (int row = 0; row < 2; row++) {
            for (int p = 0; p < 2; p++) {
                memcpy(src + row * 12 + p * 4, cases[c].px[p], 4);
            }
        }
        for (int to_ar = 0; to_ar < 2; to_ar++) {
            memset(dst, 0, sizeof(dst));
            TEST_ASSERT(drmtap_convert_format(src, dst, 2, 2, 12, 8, cases[c].fourcc,
                                              to_ar ? ar24 : xr24) == 0);
            for (int row = 0; row < 2; row++) {
                for (int p = 0; p < 2; p++) {
                    const uint8_t *d = dst + row * 8 + p * 4;
                    TEST_ASSERT(d[0] == want[p][0] && d[1] == want[p][1] && d[2] == want[p][2]);
                    if (to_ar) {
                        TEST_ASSERT(d[3] == (cases[c].has_alpha ? want[p][3] : 0xFF));
                    }
                }
            }
        }
        /* In place, the way the deswizzle path calls it. */
        uint8_t buf[8];
        memcpy(buf, cases[c].px, 8);
        TEST_ASSERT(drmtap_convert_format(buf, buf, 2, 1, 8, 8, cases[c].fourcc, xr24) == 0);
        TEST_ASSERT(buf[0] == 0x11 && buf[1] == 0x22 && buf[2] == 0x33);
        TEST_ASSERT(buf[4] == 0xAA && buf[5] == 0xBB && buf[6] == 0xCC);
        /* In place with a different dst stride would overwrite unread rows. */
        uint8_t big[2 * 12];
        TEST_ASSERT(drmtap_convert_format(big, big, 2, 2, 8, 12, cases[c].fourcc, xr24) == -EINVAL);
        printf("  PASS: %s -> XRGB8888/ARGB8888\n", cases[c].name);
    }
}

static void test_convert_same_format(void) {
    uint32_t w = 4, h = 1;
    uint32_t stride = w * 4;
    uint32_t src[4] = {0x11223344, 0x55667788, 0x99AABBCC, 0xDDEEFF00};
    uint32_t dst[4] = {0};

    int ret = drmtap_convert_format(src, dst, w, h, stride, stride,
                                    0x34325258u, 0x34325258u);
    TEST_ASSERT(ret == 0);
    TEST_ASSERT(memcmp(src, dst, sizeof(src)) == 0);
    /* In place: a no-op, not a self-overlapping memcpy. */
    TEST_ASSERT(drmtap_convert_format(src, src, w, h, stride, stride,
                                      0x34325258u, 0x34325258u) == 0);
    TEST_ASSERT(src[0] == 0x11223344 && src[3] == 0xDDEEFF00);

    printf("  PASS: same format copy\n");
}

static void test_convert_unsupported(void) {
    uint32_t src[4] = {0};
    uint32_t dst[4] = {0};
    int ret = drmtap_convert_format(src, dst, 4, 1, 16, 16,
                                    0x12345678u, 0x87654321u);
    TEST_ASSERT(ret == -95);  /* -ENOTSUP */
    printf("  PASS: unsupported format returns -ENOTSUP\n");
}

/* ========================================================================= */
/* Main                                                                      */
/* ========================================================================= */

/* Height not a multiple of the tile height WITH more than one tile column: the
 * tiled footprint (ceil(h/tile_h) full tile rows) exceeds the stride*height
 * source, so the bottom-right pixels index past it. drmtap_deswizzle must
 * zero-fill those instead of reading out of bounds. The source is allocated at
 * EXACTLY src_size so ASan (the CI debug build) aborts on any over-read. */
static void test_deswizzle_bounds_non_tile_multiple(void) {
    uint32_t w = 256, h = 13;          /* 2 X-tile columns, partial last row */
    uint32_t stride = w * 4;           /* 1024 = two 512-byte tile columns */
    size_t src_size = (size_t)stride * h;
    uint8_t *src = malloc(src_size);   /* exact size: ASan red-zones catch OOB */
    uint8_t *dst = malloc((size_t)stride * h);
    TEST_ASSERT(src && dst);
    memset(src, 0xCD, src_size);       /* non-zero, so a zero-filled px stands out */
    memset(dst, 0xAB, (size_t)stride * h);

    uint64_t mod_x_tiled = 0x0100000000000001ULL;
    int ret = drmtap_deswizzle(src, dst, w, h, stride, stride, mod_x_tiled, src_size);
    TEST_ASSERT(ret == 0);             /* completed without an OOB read */

    /* Bottom-right pixel maps into the unbacked second tile row/column, so it
     * must be zero-filled — neither the 0xAB sentinel (unwritten) nor 0xCDCDCDCD
     * (would mean it was read from the source). */
    uint32_t last = *(uint32_t *)(dst + (size_t)(h - 1) * stride + (w - 1) * 4);
    TEST_ASSERT(last == 0);

    free(src);
    free(dst);
    printf("  PASS: deswizzle bounds (non-tile-multiple height, zero-filled, no OOB)\n");
}

static void test_deswizzle_leaves_the_row_padding_alone(void) {
    /* A 60-pixel row (240 bytes) on a wider pitch: the deswizzle writes 240 bytes of each
     * destination row and leaves bytes [240, pitch) as they were, so dst can be a rectangle
     * inside a wider image. */
    const uint64_t mods[4] = {0, 0x0100000000000001ULL, 0x0100000000000002ULL,
                              DRM_FORMAT_MOD_INVALID}; /* linear, X, Y, no modifier */
    const uint32_t pitches[4] = {256, 512, 256, 256};
    const uint32_t heights[4] = {4, 8, 32, 4};
    for (int m = 0; m < 4; m++) {
        uint32_t w = 60, h = heights[m], stride = pitches[m];
        size_t size = (size_t)stride * h;
        uint8_t *src = malloc(size);
        uint8_t *dst = malloc(size);
        TEST_ASSERT(src && dst);
        memset(src, 0xCD, size);
        memset(dst, 0xAA, size);
        TEST_ASSERT(drmtap_deswizzle(src, dst, w, h, stride, stride, mods[m], size) == 0);
        for (uint32_t y = 0; y < h; y++) {
            for (uint32_t b = w * 4; b < stride; b++) {
                TEST_ASSERT(dst[(size_t)y * stride + b] == 0xAA);
            }
        }
        free(src);
        free(dst);
    }
    printf("  PASS: deswizzle leaves the row padding alone\n");
}

/* The deswizzle copies 4-byte pixels. A destination stride narrower than a row (a 2-byte
 * format: 60 pixels on 120 bytes) must fail before writing anything, not run past dst, and
 * a layout it cannot decode must still say so. */
static void test_deswizzle_refuses_a_stride_narrower_than_a_row(void) {
    const uint64_t mods[4] = {0, 0x0100000000000001ULL, 0x0100000000000002ULL,
                              DRM_FORMAT_MOD_INVALID}; /* linear, X, Y, no modifier */
    const uint32_t w = 60, h = 32, src_stride = 512, dst_stride = 120;
    const size_t src_size = (size_t)src_stride * h, dst_size = (size_t)dst_stride * h + 4096;
    uint8_t *src = malloc(src_size);
    uint8_t *dst = malloc(dst_size);
    TEST_ASSERT(src && dst);
    memset(src, 0xCD, src_size);
    for (int m = 0; m < 4; m++) {
        memset(dst, 0xAA, dst_size);
        TEST_ASSERT(drmtap_deswizzle(src, dst, w, h, src_stride, dst_stride, mods[m],
                                     src_size) == -EINVAL);
        for (size_t i = 0; i < dst_size; i++) {
            TEST_ASSERT(dst[i] == 0xAA);
        }
    }
    TEST_ASSERT(drmtap_deswizzle(src, dst, w, h, src_stride, dst_stride,
                                 0x0100000000000004ULL /* Y_TILED_CCS */, src_size) == -ENOTSUP);
    free(src);
    free(dst);
    printf("  PASS: deswizzle refuses a stride narrower than a row\n");
}

/* drmtap_intel_gtt_wanted: the EGL probe loads libEGL and the GPU driver into the
 * calling process (in RustDesk, the root service), so it must run only for a buffer
 * that is swizzled. A linear or unswizzled buffer never reaches it. */
static int g_swz, g_egl, g_swz_calls, g_egl_calls;
static int fake_swizzled(const void *a) { (void)a; g_swz_calls++; return g_swz; }
static int fake_egl(const void *a) { (void)a; g_egl_calls++; return g_egl; }
static void test_gtt_wanted_order(void) {
    for (int swz = 0; swz < 2; swz++) {
        for (int egl = 0; egl < 2; egl++) {
            g_swz = swz; g_egl = egl; g_swz_calls = g_egl_calls = 0;
            int w = drmtap_intel_gtt_wanted(fake_swizzled, fake_egl, NULL);
            TEST_ASSERT(g_swz_calls == 1);
            TEST_ASSERT(g_egl_calls == (swz ? 1 : 0));   /* no EGL probe unless swizzled */
            TEST_ASSERT(w == (swz && !egl));
        }
    }
    printf("  PASS: GTT decision asks GET_TILING first, EGL only for a swizzled buffer\n");
}
/* The kernel accepts a linear framebuffer whose last row has no padding. */
static void test_plane_gpu_bytes(void) {
    const uint64_t linear = (uint64_t)8192 * 63 + 3840;

    TEST_ASSERT(drmtap_plane_gpu_bytes(DRM_FORMAT_MOD_LINEAR, 3840, 8192, 64) == linear);
    TEST_ASSERT(drmtap_plane_gpu_bytes(DRM_FORMAT_MOD_INVALID, 3840, 8192, 64) == linear);
    TEST_ASSERT(drmtap_plane_gpu_bytes(I915_FORMAT_MOD_Y_TILED, 7680, 7680, 1080) ==
                (uint64_t)7680 * 1088);
    printf("  PASS: the GPU size of a linear plane ends at its last visible pixel\n");
}

/* drmtap_cpu_decodes() has to agree with what drmtap_deswizzle() decodes. */
static void test_cpu_decodes_matches_deswizzle(void) {
    enum { W = 64, H = 64, S = W * 4 };
    static uint8_t src[S * H], dst[S * H];
    const uint64_t other[] = {DRM_FORMAT_MOD_LINEAR, DRM_FORMAT_MOD_INVALID,
                              0x0200000004801a01ULL /* AMD */, 0x0300000000000010ULL /* Nvidia */};
    for (uint64_t v = 0; v < 0x12 + 4; v++) {
        const uint64_t mod = v < 0x12 ? (0x0100000000000000ULL | v) : other[v - 0x12];
        int ret = drmtap_deswizzle(src, dst, W, H, S, S, mod, sizeof(src));
        TEST_ASSERT(drmtap_cpu_decodes(mod) == (ret != -ENOTSUP));
    }
    printf("  PASS: the list of CPU-decodable layouts matches the decoder\n");
}

int main(void) {
    printf("Running deswizzle/conversion tests...\n");
    test_deswizzle_null_safety();
    test_gtt_wanted_order();
    test_plane_gpu_bytes();
    test_cpu_decodes_matches_deswizzle();
    test_deswizzle_linear();
    test_deswizzle_intel_x_tiled_roundtrip();
    test_deswizzle_nvidia_x_tiled_roundtrip();
    test_deswizzle_bounds_non_tile_multiple();
    test_deswizzle_leaves_the_row_padding_alone();
    test_deswizzle_refuses_a_stride_narrower_than_a_row();
    test_convert_ar30_to_xrgb8888();
    test_convert_abgr_to_argb();
    test_convert_rgb8_orders();
    test_convert_same_format();
    test_convert_unsupported();
    printf("All deswizzle/conversion tests passed!\n");
    return 0;
}
