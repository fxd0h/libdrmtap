/*
 * libdrmtap — DRM/KMS screen capture library for Linux
 * https://github.com/fxd0h/libdrmtap
 *
 * Copyright (c) 2026 Mariano Abad <weimaraner@gmail.com>
 * SPDX-License-Identifier: MIT
 */

/**
 * @file pixel_convert.c
 * @brief Pixel format conversion, GPU tiling deswizzle, and frame differencing
 *
 * Tiling formats handled:
 *   - Intel X-TILED: 512 bytes wide × 8 rows (128 pixels × 8 rows at 32bpp)
 *   - Intel Y-TILED: 128 bytes wide × 32 rows (32 pixels × 32 rows at 32bpp)
 *   - Linear: no conversion needed
 *
 * Pixel format conversions:
 *   - AR30/XR30 (10-bit per channel) → XRGB8888
 *   - XB24/AB24, BX24/BA24, RX24/RA24 (8-bit RGB orders) → XRGB8888/ARGB8888
 */

#include <errno.h>
#include <string.h>
#include <stdint.h>
#include <stdlib.h>
#include <math.h>
#include <pthread.h>

#include <drm_fourcc.h>   /* DRM_FORMAT_MOD_INVALID */

#include "drmtap.h"
#include "drmtap_internal.h"   /* the CPU layer composer and its layer type */

/* ========================================================================= */
/* Intel tiling deswizzle                                                    */
/* ========================================================================= */

/**
 * Intel X-TILED layout:
 *   Each tile is 512 bytes wide × 8 rows.
 *   At 32bpp (4 bytes/pixel), each tile is 128 pixels × 8 rows.
 *   Tiles are laid out left-to-right, top-to-bottom in memory.
 */
#define INTEL_X_TILE_WIDTH  512   /* bytes */
#define INTEL_X_TILE_HEIGHT 8     /* rows */

static int deswizzle_intel_x_tiled(const void *src, void *dst,
                                   uint32_t width, uint32_t height,
                                   uint32_t src_stride, uint32_t dst_stride,
                                   size_t src_size) {
    uint32_t bpp = 4;  /* bytes per pixel (XRGB8888) */
    uint32_t tile_w_bytes = INTEL_X_TILE_WIDTH;
    uint32_t tile_h = INTEL_X_TILE_HEIGHT;
    uint32_t tiles_x = (src_stride + tile_w_bytes - 1) / tile_w_bytes;

    const uint8_t *s = (const uint8_t *)src;
    uint8_t *d = (uint8_t *)dst;

    for (uint32_t y = 0; y < height; y++) {
        uint32_t tile_row = y / tile_h;
        uint32_t tile_y = y % tile_h;

        for (uint32_t x = 0; x < width; x++) {
            uint32_t x_bytes = x * bpp;
            uint32_t tile_col = x_bytes / tile_w_bytes;
            uint32_t tile_x_bytes = x_bytes % tile_w_bytes;

            /* Offset in tiled memory */
            uint32_t tile_idx = tile_row * tiles_x + tile_col;
            uint32_t tile_size = tile_w_bytes * tile_h;
            uint32_t src_off = tile_idx * tile_size +
                               tile_y * tile_w_bytes + tile_x_bytes;

            /* The tiled footprint assumes ceil(height/tile_h) FULL tile rows,
             * but the source is only src_size bytes (stride*height). Bound every
             * read so a scanout whose height is not a tile multiple can never
             * read past the source; zero-fill the unbacked bottom pixels. */
            if ((size_t)src_off + bpp <= src_size) {
                memcpy(d + y * dst_stride + x * bpp, s + src_off, bpp);
            } else {
                memset(d + y * dst_stride + x * bpp, 0, bpp);
            }
        }
    }

    return 0;
}

/**
 * Intel Y-TILED layout:
 *   Each tile is 128 bytes wide × 32 rows.
 *   At 32bpp, each tile is 32 pixels × 32 rows.
 *   Within each tile, data is organized in 16-byte (OWORD) columns.
 */
#define INTEL_Y_TILE_WIDTH  128   /* bytes */
#define INTEL_Y_TILE_HEIGHT 32    /* rows */
#define INTEL_Y_OWORD       16    /* bytes per column segment */

static int deswizzle_intel_y_tiled(const void *src, void *dst,
                                   uint32_t width, uint32_t height,
                                   uint32_t src_stride, uint32_t dst_stride,
                                   size_t src_size) {
    uint32_t bpp = 4;
    uint32_t tile_w_bytes = INTEL_Y_TILE_WIDTH;
    uint32_t tile_h = INTEL_Y_TILE_HEIGHT;
    uint32_t tiles_x = (src_stride + tile_w_bytes - 1) / tile_w_bytes;
    uint32_t oword = INTEL_Y_OWORD;
    uint32_t columns_per_tile = tile_w_bytes / oword;  /* 8 columns */

    const uint8_t *s = (const uint8_t *)src;
    uint8_t *d = (uint8_t *)dst;

    for (uint32_t y = 0; y < height; y++) {
        uint32_t tile_row = y / tile_h;
        uint32_t tile_y = y % tile_h;

        for (uint32_t x = 0; x < width; x++) {
            uint32_t x_bytes = x * bpp;
            uint32_t tile_col = x_bytes / tile_w_bytes;
            uint32_t in_tile_x = x_bytes % tile_w_bytes;

            /* Y-tiled: column-major within tile */
            uint32_t column = in_tile_x / oword;
            uint32_t column_offset = in_tile_x % oword;

            uint32_t tile_idx = tile_row * tiles_x + tile_col;
            uint32_t tile_size = tile_w_bytes * tile_h;
            uint32_t src_off = tile_idx * tile_size +
                               column * (oword * tile_h) +
                               tile_y * oword +
                               column_offset;

            /* Bound the read: the tiled footprint rounds height up to tile_h,
             * but the source is only src_size bytes. Zero-fill anything past it
             * rather than reading out of bounds. */
            if ((size_t)src_off + bpp <= src_size) {
                memcpy(d + y * dst_stride + x * bpp, s + src_off, bpp);
            } else {
                memset(d + y * dst_stride + x * bpp, 0, bpp);
            }
        }
    }

    (void)columns_per_tile;
    return 0;
}

int drmtap_cpu_decodes(uint64_t modifier) {
    return modifier == DRM_FORMAT_MOD_LINEAR || modifier == DRM_FORMAT_MOD_INVALID ||
           ((modifier >> 56) == DRM_FORMAT_MOD_VENDOR_INTEL &&
            ((modifier & 0xFF) == 0x01 /* X */ || (modifier & 0xFF) == 0x02 /* Y */));
}

uint64_t drmtap_plane_bytes(uint64_t modifier, uint32_t stride, uint32_t height) {
    uint64_t tile_w = 1, tile_h = 1;
    if ((modifier >> 56) == DRM_FORMAT_MOD_VENDOR_INTEL) {
        switch (modifier & 0xFF) {   /* the layouts drmtap_deswizzle() decodes */
        case 0x01:                   /* X */
            tile_w = INTEL_X_TILE_WIDTH;
            tile_h = INTEL_X_TILE_HEIGHT;
            break;
        case 0x02:                   /* Y */
            tile_w = INTEL_Y_TILE_WIDTH;
            tile_h = INTEL_Y_TILE_HEIGHT;
            break;
        default:
            break;
        }
    }
    return (stride + tile_w - 1) / tile_w * tile_w *
           ((height + tile_h - 1) / tile_h * tile_h);
}

uint64_t drmtap_plane_gpu_bytes(uint64_t modifier, uint64_t row_bytes, uint32_t stride,
                                uint32_t height) {
    if ((modifier == DRM_FORMAT_MOD_LINEAR || modifier == DRM_FORMAT_MOD_INVALID) &&
        height > 0) {
        return (uint64_t)stride * (height - 1) + row_bytes;
    }
    return drmtap_plane_bytes(modifier, stride, height);
}

/* Nvidia block-linear has no CPU deswizzle: drmtap_deswizzle() answers -ENOTSUP
 * for that vendor and the EGL path detiles it. An earlier decoder here never ran
 * (it tested vendor byte 0x10, not DRM_FORMAT_MOD_VENDOR_NVIDIA) and was removed;
 * `git log -S deswizzle_nvidia_x_tiled` has it. */


/* ========================================================================= */
/* Pixel format conversion                                                   */
/* ========================================================================= */

/**
 * Convert AR30/XR30 (10-bit per channel, 2-bit alpha) to XRGB8888.
 *
 * AR30/XR30 layout (32 bits):
 *   [31:30] = alpha (2 bits)
 *   [29:20] = red   (10 bits)
 *   [19:10] = green (10 bits)
 *   [9:0]   = blue  (10 bits)
 *
 * We shift each 10-bit channel right by 2 to get 8-bit values.
 */
static void convert_ar30_to_xrgb8888(const void *src, void *dst,
                                     uint32_t width, uint32_t height,
                                     uint32_t src_stride,
                                     uint32_t dst_stride, int bgr) {
    for (uint32_t y = 0; y < height; y++) {
        const uint32_t *s = (const uint32_t *)
            ((const uint8_t *)src + y * src_stride);
        uint32_t *d = (uint32_t *)
            ((uint8_t *)dst + y * dst_stride);

        for (uint32_t x = 0; x < width; x++) {
            uint32_t pixel = s[x];
            /* Top 8 bits of each 10-bit channel. RGB: R[29:20] G[19:10] B[9:0];
             * BGR (XB30/AB30) swaps the two outer channels. */
            uint8_t c_hi = (uint8_t)((pixel >> 22) & 0xFF);  /* [29:20] >> 2 */
            uint8_t g = (uint8_t)((pixel >> 12) & 0xFF);     /* [19:10] >> 2 */
            uint8_t c_lo = (uint8_t)((pixel >> 2) & 0xFF);   /* [9:0] >> 2 */
            uint8_t r = bgr ? c_lo : c_hi;
            uint8_t b = bgr ? c_hi : c_lo;
            d[x] = (0xFFu << 24) | ((uint32_t)r << 16) |
                   ((uint32_t)g << 8) | b;
        }
    }
}

/* The 8-bit RGB orders other than X/ARGB8888, as the 32-bit word they define. */
typedef enum { DRMTAP_RGB8_XBGR, DRMTAP_RGB8_BGRX, DRMTAP_RGB8_RGBX } rgb8_order_t;

/**
 * Reorder an 8-bit RGB scanout (XB24/AB24, BX24/BA24, RX24/RA24) to ARGB8888.
 * Works in place (src == dst): each pixel is read before it is written.
 * opaque forces the alpha byte to 0xFF, for an X source shipped as ARGB.
 */
static void convert_rgb8_to_argb(const void *src, void *dst,
                                 uint32_t width, uint32_t height,
                                 uint32_t src_stride, uint32_t dst_stride,
                                 rgb8_order_t order, int opaque) {
    for (uint32_t y = 0; y < height; y++) {
        const uint32_t *s = (const uint32_t *)
            ((const uint8_t *)src + y * src_stride);
        uint32_t *d = (uint32_t *)
            ((uint8_t *)dst + y * dst_stride);

        for (uint32_t x = 0; x < width; x++) {
            uint32_t p = s[x];
            uint32_t o;
            switch (order) {
            case DRMTAP_RGB8_XBGR:  /* [A][B][G][R] -> [A][R][G][B] */
                o = (p & 0xFF00FF00u) | ((p >> 16) & 0xFFu) | ((p & 0xFFu) << 16);
                break;
            case DRMTAP_RGB8_BGRX:  /* [B][G][R][A] -> [A][R][G][B] */
                o = (p >> 24) | ((p >> 8) & 0xFF00u) |
                    ((p << 8) & 0xFF0000u) | (p << 24);
                break;
            default:         /* RGBX: [R][G][B][A] -> [A][R][G][B] */
                o = (p >> 8) | (p << 24);
                break;
            }
            d[x] = opaque ? (o | 0xFF000000u) : o;
        }
    }
}

/* ========================================================================= */
/* Public API — Deswizzle                                                    */
/* ========================================================================= */

static int drmtap_deswizzle_impl(const void *src, void *dst,
                     uint32_t width, uint32_t height,
                     uint32_t src_stride, uint32_t dst_stride,
                     uint64_t modifier, size_t src_size);
/* Public entry: see drmtap_error_ensure (every error return leaves a message). */
int drmtap_deswizzle(const void *src, void *dst,
                     uint32_t width, uint32_t height,
                     uint32_t src_stride, uint32_t dst_stride,
                     uint64_t modifier, size_t src_size) {
    unsigned mark = drmtap_error_mark(NULL);
    return drmtap_error_ensure(NULL, mark,
                               drmtap_deswizzle_impl(src, dst, width, height, src_stride,
                                                     dst_stride, modifier, src_size),
                               "drmtap_deswizzle");
}
static int drmtap_deswizzle_impl(const void *src, void *dst,
                     uint32_t width, uint32_t height,
                     uint32_t src_stride, uint32_t dst_stride,
                     uint64_t modifier, size_t src_size) {
    if (!src || !dst || width == 0 || height == 0) {
        return -EINVAL;
    }
    /* Every layout decoded below copies 4 bytes per pixel, so a row has to fit the
     * destination stride: on a narrower one (a 2-byte format) the rows would overlap and
     * the last one would run past the end of dst. Checked per layout, so one this cannot
     * decode still answers -ENOTSUP. */
    const int row_fits = (size_t)width * 4 <= dst_stride;

    /*
     * DRM format modifiers (from drm_fourcc.h):
     *   DRM_FORMAT_MOD_LINEAR        = 0
     *   I915_FORMAT_MOD_X_TILED      = 0x0100000000000001
     *   I915_FORMAT_MOD_Y_TILED      = 0x0100000000000002
     *   (Nvidia uses vendor-specific modifiers)
     *
     * We detect the vendor from the modifier's vendor bits.
     */

    /* Linear — just memcpy row by row (bounded by src_size; a full row always
     * fits since width*4 <= src_stride, but guard the last rows defensively). */
    if (modifier == 0 /* DRM_FORMAT_MOD_LINEAR */) {
        if (!row_fits) {
            return -EINVAL;
        }
        for (uint32_t y = 0; y < height; y++) {
            size_t row_off = (size_t)y * src_stride;
            if (row_off + (size_t)width * 4 > src_size) {
                /* Zero-fill unbacked rows instead of leaving the dst buffer
                 * (malloc'd, not zeroed) with stale/uninitialized bytes. */
                memset((uint8_t *)dst + y * dst_stride, 0, (size_t)width * 4);
                continue;
            }
            memcpy((uint8_t *)dst + y * dst_stride,
                   (const uint8_t *)src + row_off,
                   width * 4);
        }
        return 0;
    }

    /* Intel modifiers: vendor = 0x01 */
    uint8_t vendor = (uint8_t)(modifier >> 56);
    uint8_t mod_type = (uint8_t)(modifier & 0xFF);

    if (vendor == DRM_FORMAT_MOD_VENDOR_INTEL) {
        if (mod_type == 0x01) {
            /* I915_FORMAT_MOD_X_TILED */
            if (!row_fits) {
                return -EINVAL;
            }
            return deswizzle_intel_x_tiled(src, dst, width, height,
                                           src_stride, dst_stride, src_size);
        } else if (mod_type == 0x02) {
            /* I915_FORMAT_MOD_Y_TILED, without compression */
            if (!row_fits) {
                return -EINVAL;
            }
            return deswizzle_intel_y_tiled(src, dst, width, height,
                                           src_stride, dst_stride, src_size);
        }
        /* Every other Intel modifier: fail closed. Values from
         * /usr/include/libdrm/drm_fourcc.h, not from memory:
         *
         *   0x03 Yf_TILED (4 KB tiles of 64-byte blocks, not the Y layout)
         *   0x04 Y_TILED_CCS          0x05 Yf_TILED_CCS
         *   0x06 Y_TILED_GEN12_RC_CCS 0x07 Y_TILED_GEN12_MC_CCS
         *   0x08 Y_TILED_GEN12_RC_CCS_CC
         *   0x09 4_TILED
         *   0x0a..0x0c 4_TILED_DG2_*  0x0d..0x0f 4_TILED_MTL_*
         *   0x10 4_TILED_LNL_CCS      0x11 4_TILED_BMG_CCS
         *
         * The CCS variants are GPU-compressed: a CPU read of the mapping
         * returns data no deswizzle can decode, and only an EGL import of the
         * DMA-BUF fd decompresses correctly. 4_TILED (0x09) is not compressed
         * but uses the Tile4 layout, for which there is no deswizzler here.
         *
         * Either way the answer is -ENOTSUP, so the caller ends the stream and
         * falls back (rustdesk demotes to PipeWire) instead of being handed
         * corruption reported as a valid frame. That is not hypothetical: this
         * used to fall through to the linear memcpy below and return 0, and on
         * a Meteor Lake scanout (0x0f) it produced a full screen of tile noise
         * that the caller had no way to tell from a real capture. */
        return -ENOTSUP;
    }

    /* Nvidia, vendor 0x03 (DRM_FORMAT_MOD_VENDOR_NVIDIA, drm_fourcc.h:470).
     *
     * This branch used to test 0x10, which is not a vendor at all: it is the low
     * byte of the block-linear encoding, fourcc_mod_code(NVIDIA, 0x10 | ...) at
     * drm_fourcc.h:1013. So no real Nvidia modifier ever reached
     * deswizzle_nvidia_x_tiled -- it has never run on a single frame -- and the
     * roundtrip test hard-coded the same wrong constant, which is why the mistake
     * survived: the test certified it.
     *
     * The constant is correct now, but the decoder is deliberately NOT wired back
     * up. Its 16x128 tile geometry has never been checked against a real Tegra
     * scanout, and turning on an unvalidated decoder would trade a clean failure
     * for pixels nobody has confirmed -- the exact defect class the rest of this
     * function was just fixed for. Fail closed until someone captures a tiled
     * Nvidia scanout with EGL disabled and compares it against the EGL output.
     * Until then the EGL path is what serves Nvidia, which is what the Jetson
     * Orin runs today. */
    if (vendor == DRM_FORMAT_MOD_VENDOR_NVIDIA) {
        return -ENOTSUP;
    }

    /* DRM_FORMAT_MOD_INVALID means the framebuffer advertised NO modifier, so the
     * layout is unstated rather than known-tiled. In practice that is a linear
     * buffer from a simple driver (virtio, embedded), and copying it row by row is
     * the historical contract of this entry point. Keep it. */
    if (modifier == DRM_FORMAT_MOD_INVALID) {
        if (!row_fits) {
            return -EINVAL;
        }
        for (uint32_t y = 0; y < height; y++) {
            size_t row_off = (size_t)y * src_stride;
            if (row_off + (size_t)width * 4 > src_size) {
                /* Zero-fill unbacked rows rather than leaking uninitialized dst. */
                memset((uint8_t *)dst + y * dst_stride, 0, (size_t)width * 4);
                continue;
            }
            memcpy((uint8_t *)dst + y * dst_stride,
                   (const uint8_t *)src + row_off,
                   width * 4);
        }
        return 0;
    }

    /* Anything else is a vendor-tagged modifier naming a real layout we do not
     * decode (AMD DCC/tiling, or a vendor added after this build). Copying it out
     * linearly would relabel a tiled buffer LINEAR and hand back corruption that
     * the caller reads as a valid frame, so fail closed and let it fall back.
     *
     * Caveat worth knowing: AMD's modifier encoding can describe a LINEAR tile
     * mode, and such a buffer is now rejected rather than copied. That trade is
     * deliberate -- silently wrong pixels are worse than a fallback -- but it is
     * the one case where this is stricter than it strictly has to be. */
    return -ENOTSUP;
}

/* ========================================================================= */
/* Public API — Format Conversion                                            */
/* ========================================================================= */

/* ========================================================================= */
/* HDR10 (PQ / BT.2020) -> SDR (BT.709 / sRGB) tone mapping                  */
/* ========================================================================= */

/* Tone-mapping normalizes linear light by sdr_white_nits (defaulting to
 * DRMTAP_SDR_WHITE_DEFAULT, BT.2408 203 nits), so SDR-range content keeps its
 * normal brightness and only true highlights above it get rolled off. */

#define DRMTAP_PQ_LUT_N   1024    /* one entry per 10-bit code value */
#define DRMTAP_PQ_LUT16_N 65536   /* one entry per 16-bit code value */
#define DRMTAP_SRGB_LUT_N 4096    /* linear [0,1] -> 8-bit sRGB */

static float   g_pq_lut[DRMTAP_PQ_LUT_N];      /* 10-bit code -> luminance (nits) */
static float   g_pq_lut16[DRMTAP_PQ_LUT16_N];  /* 16-bit code -> luminance (nits) */
static float   g_hlg_lut[DRMTAP_PQ_LUT_N];     /* 10-bit HLG code -> scene light [0,1] */
static float   g_hlg_lut16[DRMTAP_PQ_LUT16_N]; /* 16-bit HLG code -> scene light [0,1] */
static uint8_t g_srgb_lut[DRMTAP_SRGB_LUT_N];  /* linear [0,1] -> 8-bit sRGB */
static pthread_once_t g_hdr_once = PTHREAD_ONCE_INIT;

/* SMPTE ST 2084 (PQ) EOTF. Input: normalized code value [0,1].
 * Output: absolute display luminance in nits (cd/m^2), 0..10000. */
static double pq_eotf_nits(double e) {
    const double m1 = 2610.0 / 16384.0;
    const double m2 = 2523.0 / 4096.0 * 128.0;
    const double c1 = 3424.0 / 4096.0;
    const double c2 = 2413.0 / 4096.0 * 32.0;
    const double c3 = 2392.0 / 4096.0 * 32.0;
    if (e <= 0.0) return 0.0;
    double ep = pow(e, 1.0 / m2);
    double num = ep - c1;
    if (num < 0.0) num = 0.0;
    double den = c2 - c3 * ep;
    if (den <= 0.0) return 10000.0;
    return 10000.0 * pow(num / den, 1.0 / m1);
}

/* BT.2100 HLG inverse OETF: normalized code [0,1] -> normalized scene light [0,1]. */
static double hlg_inv_oetf(double e) {
    const double a = 0.17883277, b = 0.28466892, c = 0.55991073;
    if (e <= 0.0) return 0.0;
    if (e <= 0.5) return e * e / 3.0;
    return (exp((e - c) / a) + b) / 12.0;
}
/* sRGB OETF: linear [0,1] -> non-linear sRGB [0,1]. */
static double srgb_oetf(double c) {
    if (c <= 0.0) return 0.0;
    if (c >= 1.0) return 1.0;
    if (c <= 0.0031308) return 12.92 * c;
    return 1.055 * pow(c, 1.0 / 2.4) - 0.055;
}

static void hdr_lut_init(void) {
    for (int i = 0; i < DRMTAP_PQ_LUT_N; i++) {
        g_pq_lut[i] = (float)pq_eotf_nits((double)i / (DRMTAP_PQ_LUT_N - 1));
    }
    for (int i = 0; i < DRMTAP_PQ_LUT16_N; i++) {
        g_pq_lut16[i] = (float)pq_eotf_nits((double)i / (DRMTAP_PQ_LUT16_N - 1));
    }
    for (int i = 0; i < DRMTAP_PQ_LUT_N; i++) {
        g_hlg_lut[i] = (float)hlg_inv_oetf((double)i / (DRMTAP_PQ_LUT_N - 1));
    }
    for (int i = 0; i < DRMTAP_PQ_LUT16_N; i++) {
        g_hlg_lut16[i] = (float)hlg_inv_oetf((double)i / (DRMTAP_PQ_LUT16_N - 1));
    }
    for (int i = 0; i < DRMTAP_SRGB_LUT_N; i++) {
        double s = srgb_oetf((double)i / (DRMTAP_SRGB_LUT_N - 1));
        int v = (int)(s * 255.0 + 0.5);
        if (v < 0) v = 0;
        if (v > 255) v = 255;
        g_srgb_lut[i] = (uint8_t)v;
    }
}

/* Highlight-preserving tone curve. Input x is linear light normalized so that
 * 1.0 == SDR diffuse white: x <= knee passes through (SDR content keeps its
 * brightness), and x in (knee, peak_n] rolls off smoothly to 1.0 (HDR
 * highlights, which an SDR display cannot show brighter than white). peak_n is
 * the content peak luminance in the same SDR-white units, so a brighter
 * mastering peak spreads the highlights over more of the top range instead of
 * clipping them all to white. */
static double tonemap_softknee(double x, double peak_n) {
    const double knee = 0.90;
    if (x <= knee) return x;
    if (peak_n < knee + 0.5) peak_n = knee + 0.5;  /* sane minimum roll-off width */
    if (x >= peak_n) return 1.0;
    double t = (x - knee) / (peak_n - knee);        /* [0,1] across the highlights */
    return knee + (1.0 - knee) * (t * (2.0 - t));   /* quadratic ease-out to 1.0 */
}

/* sRGB-encode a linear [0,inf) channel via the precomputed LUT. */
static uint8_t to_srgb8(double linear) {
    if (linear <= 0.0) return g_srgb_lut[0];
    if (linear >= 1.0) return g_srgb_lut[DRMTAP_SRGB_LUT_N - 1];
    int idx = (int)(linear * (DRMTAP_SRGB_LUT_N - 1) + 0.5);
    return g_srgb_lut[idx];
}

/* Map three BT.2020 linear-light (nits) channels through the gamut matrix, the
 * tone curve and the sRGB OETF to SDR 8-bit. */
static void tonemap_rgb_linear(double r_lin, double g_lin, double b_lin,
                               double sdr_white, double peak_n,
                               uint8_t *r8, uint8_t *g8, uint8_t *b8) {
    /* BT.2020 -> BT.709 in linear light. */
    double r =  1.660491 * r_lin - 0.587641 * g_lin - 0.072850 * b_lin;
    double g = -0.124550 * r_lin + 1.132900 * g_lin - 0.008349 * b_lin;
    double b = -0.018151 * r_lin - 0.100579 * g_lin + 1.118730 * b_lin;
    if (r < 0.0) r = 0.0;
    if (g < 0.0) g = 0.0;
    if (b < 0.0) b = 0.0;

    /* Normalize to SDR white, roll off highlights, sRGB-encode. */
    *r8 = to_srgb8(tonemap_softknee(r / sdr_white, peak_n));
    *g8 = to_srgb8(tonemap_softknee(g / sdr_white, peak_n));
    *b8 = to_srgb8(tonemap_softknee(b / sdr_white, peak_n));
}

/* BT.2100 HLG OOTF: scene light [0,1] -> display light in nits, for a display of
 * nominal peak lw nits (system gamma 1.2 at 1000 nits). */
static void hlg_ootf(double rs, double gs, double bs, double lw,
                     double *r, double *g, double *b) {
    double ys = 0.2627 * rs + 0.6780 * gs + 0.0593 * bs;
    if (ys < 1e-6) ys = 1e-6;
    double k = lw * pow(ys, 0.2 + 0.42 * log10(lw / 1000.0));
    *r = k * rs; *g = k * gs; *b = k * bs;
}
/* Effective SDR reference white in nits (0 = DRMTAP_SDR_WHITE_DEFAULT). */
static double hdr_sdr_white_nits(uint32_t sdr_white_nits) {
    return (double)(sdr_white_nits ? sdr_white_nits : DRMTAP_SDR_WHITE_DEFAULT);
}

/* content peak (nits) -> tone-curve peak in SDR-white units (default 1000). */
static double hdr_peak_units(uint32_t max_nits, double sdr_white) {
    double peak = (max_nits > 0) ? (double)max_nits : 1000.0;
    return peak / sdr_white;
}

/* Sample one channel of a DRMTAP_GAMMA_LUT_N RGB16 LUT at normalized input
 * code `code / max_code`, returning a 16-bit output index into g_pq_lut16. */
static inline uint16_t eval_gamma_lut16(const uint16_t *lut, uint32_t code,
                                        uint32_t max_code, int ch) {
    uint64_t num = (uint64_t)code * (uint64_t)(DRMTAP_GAMMA_LUT_N - 1u);
    uint64_t den = (uint64_t)max_code;
    uint32_t i0 = (uint32_t)(num / den);
    uint64_t rem = num % den;
    uint32_t i1 = (i0 + 1u < DRMTAP_GAMMA_LUT_N) ? (i0 + 1u) : i0;
    uint64_t v0 = lut[i0 * 3u + (uint32_t)ch];
    uint64_t v1 = lut[i1 * 3u + (uint32_t)ch];
    uint64_t v = (v0 * (den - rem) + v1 * rem + den / 2) / den;
    return (uint16_t)(v > 65535ull ? 65535u : v);
}

static int drmtap_tonemap_hdr10_impl(const void *src, void *dst,
                         uint32_t width, uint32_t height,
                         uint32_t src_stride, uint32_t dst_stride,
                         uint32_t src_format, uint32_t max_nits,
                         const uint16_t *gamma_lut, uint32_t sdr_white_nits,
                         uint32_t eotf);
/* Public entry: see drmtap_error_ensure (every error return leaves a message). */
int drmtap_tonemap_hdr10(const void *src, void *dst,
                         uint32_t width, uint32_t height,
                         uint32_t src_stride, uint32_t dst_stride,
                         uint32_t src_format, uint32_t max_nits) {
    unsigned mark = drmtap_error_mark(NULL);
    return drmtap_error_ensure(NULL, mark,
                               drmtap_tonemap_hdr10_impl(src, dst, width, height, src_stride,
                                                         dst_stride, src_format, max_nits,
                                                         NULL, 0u, 2u),
                               "drmtap_tonemap_hdr10");
}
int drmtap_tonemap_hdr10_white(const void *src, void *dst,
                               uint32_t width, uint32_t height,
                               uint32_t src_stride, uint32_t dst_stride,
                               uint32_t src_format, uint32_t max_nits,
                               uint32_t sdr_white_nits) {
    unsigned mark = drmtap_error_mark(NULL);
    int r;
    if (sdr_white_nits != 0 && (sdr_white_nits < 10 || sdr_white_nits > 10000)) {
        drmtap_set_error(NULL, "drmtap_tonemap_hdr10_white: sdr_white_nits %u out of range "
                         "(0 = default 203, or 10..10000)", sdr_white_nits);
        r = -EINVAL;
    } else {
        r = drmtap_tonemap_hdr10_impl(src, dst, width, height, src_stride, dst_stride,
                                      src_format, max_nits, NULL, sdr_white_nits, 2u);
    }
    return drmtap_error_ensure(NULL, mark, r, "drmtap_tonemap_hdr10_white");
}
int drmtap_tonemap_hdr10_lut(const void *src, void *dst,
                             uint32_t width, uint32_t height,
                             uint32_t src_stride, uint32_t dst_stride,
                             uint32_t src_format, uint32_t max_nits,
                             const uint16_t *gamma_lut,
                             uint32_t sdr_white_nits) {
    return drmtap_tonemap_hdr10_impl(src, dst, width, height, src_stride,
                                     dst_stride, src_format, max_nits,
                                     gamma_lut, sdr_white_nits, 2u);
}
int drmtap_tonemap_hdr_lut(const void *src, void *dst,
                           uint32_t width, uint32_t height,
                           uint32_t src_stride, uint32_t dst_stride,
                           uint32_t src_format, uint32_t max_nits,
                           const uint16_t *gamma_lut, uint32_t sdr_white_nits,
                           uint32_t eotf) {
    return drmtap_tonemap_hdr10_impl(src, dst, width, height, src_stride,
                                     dst_stride, src_format, max_nits,
                                     gamma_lut, sdr_white_nits, eotf);
}
static int drmtap_tonemap_hdr10_impl(const void *src, void *dst,
                         uint32_t width, uint32_t height,
                         uint32_t src_stride, uint32_t dst_stride,
                         uint32_t src_format, uint32_t max_nits,
                         const uint16_t *gamma_lut, uint32_t sdr_white_nits,
                         uint32_t eotf) {
    if (!src || !dst || width == 0 || height == 0) {
        return -EINVAL;
    }
    /* XR30/AR30 = X/ARGB2101010 (RGB order), XB30/AB30 = X/ABGR2101010 (BGR). */
    int is_rgb = (src_format == 0x30335258u || src_format == 0x30335241u);
    int is_bgr = (src_format == 0x30334258u || src_format == 0x30334241u);
    if (!is_rgb && !is_bgr) {
        return -ENOTSUP;
    }
    /* Both buffers are 4 bytes/pixel; a stride that cannot hold a full row
     * would make the per-row indexing below over-read or over-write. */
    size_t row_bytes = (size_t)width * 4u;
    if (row_bytes > UINT32_MAX || src_stride < row_bytes ||
        dst_stride < row_bytes) {
        return -EINVAL;
    }

    pthread_once(&g_hdr_once, hdr_lut_init);
    double sdr_white = hdr_sdr_white_nits(sdr_white_nits);
    double peak_n = hdr_peak_units(max_nits, sdr_white);
    /* HLG: scene light through the BT.2100 OOTF for a display of max_nits (1000
     * when unknown). The CRTC GAMMA_LUT is a PQ (KWin) thing and is not used. */
    int hlg = (eotf == 3u /* DRMTAP_EOTF_HLG */);
    double lw = max_nits ? (double)max_nits : 1000.0;
    if (hlg) {
        gamma_lut = NULL;
    }

    for (uint32_t y = 0; y < height; y++) {
        const uint32_t *s = (const uint32_t *)
            ((const uint8_t *)src + (size_t)y * src_stride);
        uint32_t *d = (uint32_t *)((uint8_t *)dst + (size_t)y * dst_stride);
        for (uint32_t x = 0; x < width; x++) {
            uint32_t pixel = s[x];
            /* 10-bit channels. RGB: R[29:20] G[19:10] B[9:0]; BGR swaps the two
             * outer channels (B[29:20] R[9:0]). */
            uint32_t c_hi = (pixel >> 20) & 0x3FF;
            uint32_t c_lo = (pixel)       & 0x3FF;
            uint32_t cr = is_bgr ? c_lo : c_hi;
            uint32_t cg = (pixel >> 10) & 0x3FF;
            uint32_t cb = is_bgr ? c_hi : c_lo;
            uint8_t r, g, b;
            if (hlg) {
                double rl, gl, bl;
                hlg_ootf(g_hlg_lut[cr], g_hlg_lut[cg], g_hlg_lut[cb], lw, &rl, &gl, &bl);
                tonemap_rgb_linear(rl, gl, bl, sdr_white, peak_n, &r, &g, &b);
            } else if (gamma_lut) {
                tonemap_rgb_linear(g_pq_lut16[eval_gamma_lut16(gamma_lut, cr, 1023u, 0)],
                                   g_pq_lut16[eval_gamma_lut16(gamma_lut, cg, 1023u, 1)],
                                   g_pq_lut16[eval_gamma_lut16(gamma_lut, cb, 1023u, 2)],
                                   sdr_white, peak_n, &r, &g, &b);
            } else {
                tonemap_rgb_linear(g_pq_lut[cr], g_pq_lut[cg], g_pq_lut[cb],
                                   sdr_white, peak_n, &r, &g, &b);
            }
            d[x] = (0xFFu << 24) | ((uint32_t)r << 16) |
                   ((uint32_t)g << 8) | b;
        }
    }
    return 0;
}

int drmtap_convert_rgb16(const void *src, void *dst,
                         uint32_t width, uint32_t height,
                         uint32_t src_stride, uint32_t dst_stride,
                         int bgr, uint32_t eotf, uint32_t max_nits) {
    return drmtap_convert_rgb16_lut(src, dst, width, height, src_stride, dst_stride,
                                    bgr, eotf, max_nits, NULL, 0u);
}

int drmtap_convert_rgb16_lut(const void *src, void *dst,
                             uint32_t width, uint32_t height,
                             uint32_t src_stride, uint32_t dst_stride,
                             int bgr, uint32_t eotf, uint32_t max_nits,
                             const uint16_t *gamma_lut,
                             uint32_t sdr_white_nits) {
    if (!src || !dst || width == 0 || height == 0) {
        return -EINVAL;
    }
    /* Source is 4x16-bit (8 B/px), destination is XRGB8888 (4 B/px). */
    size_t src_row = (size_t)width * 8u;
    size_t dst_row = (size_t)width * 4u;
    if (src_row > UINT32_MAX || dst_row > UINT32_MAX ||
        src_stride < src_row || dst_stride < dst_row) {
        return -EINVAL;
    }

    int hlg = (eotf == 3u /* DRMTAP_EOTF_HLG */);
    int hdr = (eotf == 2u /* DRMTAP_EOTF_PQ */) || hlg;
    double lw = max_nits ? (double)max_nits : 1000.0;
    if (hlg) {
        gamma_lut = NULL;
    }
    if (hdr) {
        pthread_once(&g_hdr_once, hdr_lut_init);
    }
    double sdr_white = hdr_sdr_white_nits(sdr_white_nits);
    double peak_n = hdr_peak_units(max_nits, sdr_white);
    /* Memory order of the 16-bit quad is little-endian: XR48 (RGB) lays out
     * B,G,R,X; XB48 (BGR) lays out R,G,B,X. */
    int ri = bgr ? 0 : 2;
    int bi = bgr ? 2 : 0;

    for (uint32_t y = 0; y < height; y++) {
        const uint16_t *s = (const uint16_t *)
            ((const uint8_t *)src + (size_t)y * src_stride);
        uint32_t *d = (uint32_t *)((uint8_t *)dst + (size_t)y * dst_stride);
        for (uint32_t x = 0; x < width; x++) {
            const uint16_t *px = s + (size_t)x * 4;
            uint16_t cr = px[ri], cg = px[1], cb = px[bi];
            uint8_t r8, g8, b8;
            if (hdr) {
                /* 16-bit PQ -> BT.2020 linear nits -> tone-map -> SDR. */
                if (gamma_lut) {
                    cr = eval_gamma_lut16(gamma_lut, cr, 65535u, 0);
                    cg = eval_gamma_lut16(gamma_lut, cg, 65535u, 1);
                    cb = eval_gamma_lut16(gamma_lut, cb, 65535u, 2);
                }
                if (hlg) {
                    double rl, gl, bl;
                    hlg_ootf(g_hlg_lut16[cr], g_hlg_lut16[cg], g_hlg_lut16[cb], lw, &rl, &gl, &bl);
                    tonemap_rgb_linear(rl, gl, bl, sdr_white, peak_n, &r8, &g8, &b8);
                } else {
                    tonemap_rgb_linear(g_pq_lut16[cr],
                                       g_pq_lut16[cg],
                                       g_pq_lut16[cb],
                                       sdr_white, peak_n, &r8, &g8, &b8);
                }
            } else {
                /* Plain SDR 16-bit -> 8-bit (keep the high byte). */
                r8 = (uint8_t)(cr >> 8);
                g8 = (uint8_t)(cg >> 8);
                b8 = (uint8_t)(cb >> 8);
            }
            d[x] = (0xFFu << 24) | ((uint32_t)r8 << 16) |
                   ((uint32_t)g8 << 8) | b8;
        }
    }
    return 0;
}

/* IEEE 754 binary16 -> binary32. */
static float half_to_float(uint16_t h) {
    uint32_t sign = (uint32_t)(h & 0x8000u) << 16;
    uint32_t exp = (h >> 10) & 0x1Fu;
    uint32_t mant = h & 0x3FFu;
    uint32_t bits;
    if (exp == 0) {
        if (mant == 0) {
            bits = sign;                       /* +/-0 */
        } else {                               /* subnormal */
            exp = 127u - 15u + 1u;
            while ((mant & 0x400u) == 0) { mant <<= 1; exp--; }
            mant &= 0x3FFu;
            bits = sign | (exp << 23) | (mant << 13);
        }
    } else if (exp == 0x1Fu) {                 /* Inf / NaN */
        bits = sign | 0x7F800000u | (mant << 13);
    } else {
        bits = sign | ((exp - 15u + 127u) << 23) | (mant << 13);
    }
    float out;
    memcpy(&out, &bits, sizeof(out));
    return out;
}

/* Linear light [0,1] -> 8-bit sRGB via the shared OETF LUT (caller runs the
 * pthread_once). Clamps out-of-range (HDR highlights, NaN) into [0,255]. */
static uint8_t srgb8_from_linear(float f) {
    if (!(f > 0.0f)) {           /* <= 0 or NaN */
        return 0;
    }
    if (f >= 1.0f) {
        return 255;
    }
    int i = (int)(f * (float)(DRMTAP_SRGB_LUT_N - 1) + 0.5f);
    return g_srgb_lut[i];
}

/* Convert a half-float scanout (XRGB16161616F and its BGR/alpha siblings, fourcc
 * 'XR4H' etc., 8 bytes/pixel) to 8-bit XRGB8888. FP16 scanouts carry LINEAR light,
 * so each half is decoded to linear and re-encoded through the sRGB OETF -- unlike
 * the integer 16-bit path, which treats its samples as already sRGB-encoded. HDR
 * values above 1.0 clip to white: a faithful HDR tone-map needs the FP16 colorimetry
 * the caller does not carry here, so this favors a correct, viewable SDR-range
 * result over a speculative remap (and is still far better than the raw 16-bit bytes
 * a consumer would otherwise misread as XRGB8888). */
int drmtap_convert_rgb16f(const void *src, void *dst,
                          uint32_t width, uint32_t height,
                          uint32_t src_stride, uint32_t dst_stride, int bgr) {
    if (!src || !dst || width == 0 || height == 0) {
        return -EINVAL;
    }
    size_t src_row = (size_t)width * 8u;
    size_t dst_row = (size_t)width * 4u;
    if (src_row > UINT32_MAX || dst_row > UINT32_MAX ||
        src_stride < src_row || dst_stride < dst_row) {
        return -EINVAL;
    }
    pthread_once(&g_hdr_once, hdr_lut_init);   /* fills g_srgb_lut */
    /* Memory order of the 16-bit quad is B,G,R,X for the RGB variants (XR4H/AR4H)
     * and R,G,B,X for the BGR variants (XB4H/AB4H) -- identical to the integer
     * drmtap_convert_rgb16 path, so red sits at unit 2 unless bgr. */
    int ri = bgr ? 0 : 2;
    int bi = bgr ? 2 : 0;
    for (uint32_t y = 0; y < height; y++) {
        const uint16_t *s = (const uint16_t *)
            ((const uint8_t *)src + (size_t)y * src_stride);
        uint32_t *d = (uint32_t *)((uint8_t *)dst + (size_t)y * dst_stride);
        for (uint32_t x = 0; x < width; x++) {
            const uint16_t *px = s + (size_t)x * 4;
            uint8_t r8 = srgb8_from_linear(half_to_float(px[ri]));
            uint8_t g8 = srgb8_from_linear(half_to_float(px[1]));
            uint8_t b8 = srgb8_from_linear(half_to_float(px[bi]));
            d[x] = (0xFFu << 24) | ((uint32_t)r8 << 16) |
                   ((uint32_t)g8 << 8) | b8;
        }
    }
    return 0;
}

static int drmtap_convert_format_impl(const void *src, void *dst,
                          uint32_t width, uint32_t height,
                          uint32_t src_stride, uint32_t dst_stride,
                          uint32_t src_format, uint32_t dst_format);
/* Public entry: see drmtap_error_ensure (every error return leaves a message). */
int drmtap_convert_format(const void *src, void *dst,
                          uint32_t width, uint32_t height,
                          uint32_t src_stride, uint32_t dst_stride,
                          uint32_t src_format, uint32_t dst_format) {
    unsigned mark = drmtap_error_mark(NULL);
    return drmtap_error_ensure(NULL, mark,
                               drmtap_convert_format_impl(src, dst, width, height, src_stride,
                                                          dst_stride, src_format, dst_format),
                               "drmtap_convert_format");
}
static int drmtap_convert_format_impl(const void *src, void *dst,
                          uint32_t width, uint32_t height,
                          uint32_t src_stride, uint32_t dst_stride,
                          uint32_t src_format, uint32_t dst_format) {
    if (!src || !dst || width == 0 || height == 0) {
        return -EINVAL;
    }
    /* Every format this converter handles (10-bit and 8-bit RGB sources,
     * X/ARGB8888 dest, and the same-format copy) is 4 bytes/pixel, so a stride narrower than width*4
     * would read or write past each row. Reject like drmtap_convert_rgb16 does. */
    if ((size_t)src_stride < (size_t)width * 4u ||
        (size_t)dst_stride < (size_t)width * 4u) {
        return -EINVAL;
    }
    /* In place only row for row: a different dst stride would overwrite source
     * rows that have not been read yet. */
    if (src == dst && src_stride != dst_stride) {
        return -EINVAL;
    }

    /* Same format — just copy (nothing to do in place: the strides are equal) */
    if (src_format == dst_format) {
        if (src == dst) {
            return 0;
        }
        for (uint32_t y = 0; y < height; y++) {
            memcpy((uint8_t *)dst + y * dst_stride,
                   (const uint8_t *)src + y * src_stride,
                   width * 4);
        }
        return 0;
    }

    /*
     * DRM fourcc values (from drm_fourcc.h):
     *   XRGB8888 = 0x34325258  ('XR24')
     *   ARGB8888 = 0x34325241  ('AR24')
     *   ABGR8888 = 0x34324241  ('AB24')
     *   XRGB2101010 = 0x30335258  ('XR30')
     *   ARGB2101010 = 0x30335241  ('AR30')
     */
    #define DRMTAP_FMT_XRGB8888    0x34325258u
    #define DRMTAP_FMT_ARGB8888    0x34325241u
    #define DRMTAP_FMT_ABGR8888    0x34324241u
    #define DRMTAP_FMT_XBGR8888    0x34324258u
    #define DRMTAP_FMT_BGRA8888    0x34324142u
    #define DRMTAP_FMT_BGRX8888    0x34325842u
    #define DRMTAP_FMT_RGBA8888    0x34324152u
    #define DRMTAP_FMT_RGBX8888    0x34325852u
    #define DRMTAP_FMT_XRGB2101010 0x30335258u
    #define DRMTAP_FMT_ARGB2101010 0x30335241u
    #define DRMTAP_FMT_XBGR2101010 0x30334258u
    #define DRMTAP_FMT_ABGR2101010 0x30334241u

    /* X/AR30 (RGB) and X/AB30 (BGR) 10-bit → XRGB8888/ARGB8888 */
    if ((src_format == DRMTAP_FMT_XRGB2101010 ||
         src_format == DRMTAP_FMT_ARGB2101010 ||
         src_format == DRMTAP_FMT_XBGR2101010 ||
         src_format == DRMTAP_FMT_ABGR2101010) &&
        (dst_format == DRMTAP_FMT_XRGB8888 ||
         dst_format == DRMTAP_FMT_ARGB8888)) {
        int bgr = (src_format == DRMTAP_FMT_XBGR2101010 ||
                   src_format == DRMTAP_FMT_ABGR2101010);
        convert_ar30_to_xrgb8888(src, dst, width, height,
                                 src_stride, dst_stride, bgr);
        return 0;
    }

    /* The other 8-bit RGB orders → XRGB8888/ARGB8888. KWin 6 scans out
     * XB24/AB24 on vkms and BX24 on bochs (the default VGA of qemu and Proxmox). */
    if (dst_format == DRMTAP_FMT_XRGB8888 || dst_format == DRMTAP_FMT_ARGB8888) {
        rgb8_order_t order;
        int has_alpha;
        switch (src_format) {
        case DRMTAP_FMT_ABGR8888:    order = DRMTAP_RGB8_XBGR; has_alpha = 1; break;
        case DRMTAP_FMT_XBGR8888:    order = DRMTAP_RGB8_XBGR; has_alpha = 0; break;
        case DRMTAP_FMT_BGRA8888:    order = DRMTAP_RGB8_BGRX; has_alpha = 1; break;
        case DRMTAP_FMT_BGRX8888:    order = DRMTAP_RGB8_BGRX; has_alpha = 0; break;
        case DRMTAP_FMT_RGBA8888:    order = DRMTAP_RGB8_RGBX; has_alpha = 1; break;
        case DRMTAP_FMT_RGBX8888:    order = DRMTAP_RGB8_RGBX; has_alpha = 0; break;
        default:                  return -ENOTSUP;
        }
        convert_rgb8_to_argb(src, dst, width, height, src_stride, dst_stride,
                             order, !has_alpha && dst_format == DRMTAP_FMT_ARGB8888);
        return 0;
    }

    /* Unsupported conversion */
    return -ENOTSUP;
}

/* ========================================================================= */
/* Public API — Frame Differencing                                           */
/* ========================================================================= */

static int drmtap_diff_frames_impl(const void *frame_a, const void *frame_b,
                       uint32_t width, uint32_t height, uint32_t stride,
                       drmtap_rect *rects_out, int max_rects,
                       int tile_size);
/* Public entry: see drmtap_error_ensure (every error return leaves a message). */
int drmtap_diff_frames(const void *frame_a, const void *frame_b,
                       uint32_t width, uint32_t height, uint32_t stride,
                       drmtap_rect *rects_out, int max_rects,
                       int tile_size) {
    unsigned mark = drmtap_error_mark(NULL);
    return drmtap_error_ensure(NULL, mark,
                               drmtap_diff_frames_impl(frame_a, frame_b, width, height, stride,
                                                       rects_out, max_rects, tile_size),
                               "drmtap_diff_frames");
}
static int drmtap_diff_frames_impl(const void *frame_a, const void *frame_b,
                       uint32_t width, uint32_t height, uint32_t stride,
                       drmtap_rect *rects_out, int max_rects,
                       int tile_size) {
    if (!frame_a || !frame_b || !rects_out || max_rects <= 0 || tile_size <= 0) {
        return -EINVAL;
    }

    int dirty_count = 0;
    uint32_t tiles_x = (width + (uint32_t)tile_size - 1) / (uint32_t)tile_size;
    uint32_t tiles_y = (height + (uint32_t)tile_size - 1) / (uint32_t)tile_size;

    for (uint32_t ty = 0; ty < tiles_y; ty++) {
        for (uint32_t tx = 0; tx < tiles_x; tx++) {
            uint32_t rx = tx * (uint32_t)tile_size;
            uint32_t ry = ty * (uint32_t)tile_size;
            uint32_t rw = (rx + (uint32_t)tile_size > width)
                          ? width - rx : (uint32_t)tile_size;
            uint32_t rh = (ry + (uint32_t)tile_size > height)
                          ? height - ry : (uint32_t)tile_size;

            int dirty = 0;
            for (uint32_t row = ry; row < ry + rh && !dirty; row++) {
                const uint8_t *a = (const uint8_t *)frame_a +
                                   row * stride + rx * 4;
                const uint8_t *b = (const uint8_t *)frame_b +
                                   row * stride + rx * 4;
                if (memcmp(a, b, rw * 4) != 0) {
                    dirty = 1;
                }
            }

            if (dirty) {
                if (dirty_count < max_rects) {
                    rects_out[dirty_count].x = rx;
                    rects_out[dirty_count].y = ry;
                    rects_out[dirty_count].w = rw;
                    rects_out[dirty_count].h = rh;
                }
                dirty_count++;
            }
        }
    }

    return dirty_count;
}

/* ========================================================================= */
/* CPU composition of linear RGB layers (multi-plane scanout, 0.6.0)         */
/* ========================================================================= */
/*
 * The fallback for a composed frame when there is no EGL backend (a
 * -Degl=disabled build, a host without libEGL, or a setuid process that does not
 * load GL). Only the layers a CPU can read as they are: one linear 8-bit RGB
 * plane, no rotation. Tiled or compressed layers need the GPU; the callers fall
 * back to one plane alone for those (the primary if it covers the CRTC, else the
 * topmost plane that does) and say so. Nearest-neighbour when
 * a plane scales: the point is a correct picture of what is on screen, not a
 * filtered one, and a scaling plane is rare outside video overlays.
 */

int drmtap_compose_cpu_supported(const drmtap_layer *l, int invalid_is_linear) {
    if (!l) {
        return 0;
    }
    switch (l->format) {
    case DRM_FORMAT_XRGB8888:
    case DRM_FORMAT_ARGB8888:
    case DRM_FORMAT_XBGR8888:
    case DRM_FORMAT_ABGR8888:
        break;
    default:
        return 0;
    }
    if (l->num_planes != 1 || l->rotation != DRMTAP_ROT_0) {
        return 0;
    }
    if (!(l->modifier == DRM_FORMAT_MOD_LINEAR ||
          (invalid_is_linear && l->modifier == DRM_FORMAT_MOD_INVALID))) {
        return 0;
    }
    if (l->fb_width == 0 || l->fb_height == 0 ||
        (uint64_t)l->fb_width * 4u > l->pitches[0]) {
        return 0;
    }
    return 1;
}

/* Source texel index for destination index d (0-based inside the CRTC rect of
 * length dst_len), sampling at the destination pixel centre. src_pos/src_len are
 * 16.16. Clamped to the source rect and the framebuffer. */
static uint32_t compose_src_index(uint64_t d, uint32_t dst_len, uint32_t src_pos,
                                  uint32_t src_len, uint32_t fb_len) {
    uint64_t s = (uint64_t)src_pos + ((d * 2u + 1u) * (uint64_t)src_len) / (2u * (uint64_t)dst_len);
    uint64_t lo = src_pos >> 16;
    uint64_t hi = ((uint64_t)src_pos + src_len + 0xffffu) >> 16;  /* exclusive */
    uint64_t i = s >> 16;
    if (hi > fb_len) {
        hi = fb_len;
    }
    if (hi == 0) {
        return 0;
    }
    if (i >= hi) {
        i = hi - 1;
    }
    if (i < lo) {
        i = lo;
    }
    return (uint32_t)i;
}

int drmtap_compose_cpu(const drmtap_layer *layers, uint32_t n,
                       const uint8_t *const *bases,
                       uint32_t out_w, uint32_t out_h, uint8_t *out, uint32_t out_stride) {
    if (!layers || !bases || !out || n == 0 || out_w == 0 || out_h == 0 ||
        out_w > DRMTAP_MAX_DIM || out_h > DRMTAP_MAX_DIM ||
        (uint64_t)out_w * 4u > out_stride) {
        return -EINVAL;
    }
    for (uint32_t i = 0; i < n; i++) {
        if (!bases[i] || !drmtap_compose_cpu_supported(&layers[i], 1) ||
            layers[i].crtc_w == 0 || layers[i].crtc_h == 0 ||
            layers[i].src_w == 0 || layers[i].src_h == 0) {
            return -EINVAL;
        }
    }
    /* Black, with the X byte the EGL readback leaves (opaque). */
    for (uint32_t y = 0; y < out_h; y++) {
        uint8_t *row = out + (size_t)y * out_stride;
        for (uint32_t x = 0; x < out_w; x++) {
            row[x * 4 + 0] = 0;
            row[x * 4 + 1] = 0;
            row[x * 4 + 2] = 0;
            row[x * 4 + 3] = 0xff;
        }
    }
    for (uint32_t i = 0; i < n; i++) {
        const drmtap_layer *l = &layers[i];
        int bgr = (l->format == DRM_FORMAT_XBGR8888 || l->format == DRM_FORMAT_ABGR8888);
        int has_alpha = (l->format == DRM_FORMAT_ARGB8888 ||
                         l->format == DRM_FORMAT_ABGR8888);
        int64_t x0 = l->crtc_x, y0 = l->crtc_y;
        int64_t x1 = x0 + (int64_t)l->crtc_w, y1 = y0 + (int64_t)l->crtc_h;
        int64_t cx0 = x0 < 0 ? 0 : x0, cy0 = y0 < 0 ? 0 : y0;
        int64_t cx1 = x1 > (int64_t)out_w ? (int64_t)out_w : x1;
        int64_t cy1 = y1 > (int64_t)out_h ? (int64_t)out_h : y1;
        if (cx0 >= cx1 || cy0 >= cy1) {
            continue;
        }
        uint64_t pa = l->alpha > 0xffffu ? 0xffffu : l->alpha;
        for (int64_t y = cy0; y < cy1; y++) {
            uint32_t sy = compose_src_index((uint64_t)(y - y0), l->crtc_h, l->src_y,
                                            l->src_h, l->fb_height);
            const uint8_t *srow = bases[i] + (size_t)sy * l->pitches[0];
            uint8_t *drow = out + (size_t)y * out_stride;
            for (int64_t x = cx0; x < cx1; x++) {
                uint32_t sx = compose_src_index((uint64_t)(x - x0), l->crtc_w, l->src_x,
                                                l->src_w, l->fb_width);
                const uint8_t *s = srow + (size_t)sx * 4u;
                uint64_t c[3];
                c[0] = bgr ? s[2] : s[0];   /* B */
                c[1] = s[1];                /* G */
                c[2] = bgr ? s[0] : s[2];   /* R */
                uint64_t a = has_alpha ? s[3] : 255u;
                /* sa: effective source alpha in 0..65535; sc: premultiplied colour
                 * scaled by 65535 (see the formulas in gpu_egl.c). */
                uint64_t sa;
                uint64_t mul;   /* what each colour channel is multiplied by, x65535 */
                if (l->blend == DRMTAP_BLEND_NONE) {
                    sa = pa;
                    mul = pa;
                } else if (l->blend == DRMTAP_BLEND_COVERAGE) {
                    sa = (a * pa + 127u) / 255u;
                    mul = sa;
                } else {
                    sa = (a * pa + 127u) / 255u;
                    mul = pa;
                }
                uint8_t *d = drow + (size_t)x * 4u;
                for (int k = 0; k < 3; k++) {
                    uint64_t v = (c[k] * mul + (uint64_t)d[k] * (65535u - sa) + 32767u) / 65535u;
                    d[k] = (uint8_t)(v > 255u ? 255u : v);
                }
            }
        }
    }
    return 0;
}
