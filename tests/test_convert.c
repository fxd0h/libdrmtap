/*
 * libdrmtap — DRM/KMS screen capture library for Linux
 * https://github.com/fxd0h/libdrmtap
 *
 * Copyright (c) 2026 Mariano Abad <weimaraner@gmail.com>
 * SPDX-License-Identifier: MIT
 */

/**
 * @file test_convert.c
 * @brief Unit tests for the split-capture convert API
 *        (drmtap_open_render + drmtap_convert_dmabuf)
 *
 * Runs without scanout hardware: argument validation runs everywhere; the
 * pixel tests run on the CPU path (DRMTAP_NO_EGL), and test_hdr_pq_xr30 runs a
 * second time with EGL allowed, which tries the shader (an import EGL refuses
 * falls back to the CPU, so that run does not prove the shader ran).
 * Prints SKIP and exits clean when no render node / DRM device exists.
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <errno.h>
#include <unistd.h>
#include <sys/mman.h>
#include <fcntl.h>

#include "drmtap.h"
#include "udmabuf_util.h"

static int failures = 0;

static void check(int cond, const char *what) {
    if (cond) {
        printf("  OK: %s\n", what);
    } else {
        printf("  FAIL: %s\n", what);
        failures++;
    }
}

/* DRM fourccs (avoid a libdrm header dependency in a unit test) */
#define FMT_XR24 0x34325258u /* XRGB8888 */
#define FMT_XR30 0x30335258u /* XRGB2101010 */

/* A REAL DMA-BUF backed by `size` bytes of `data`, via the shared udmabuf
 * helper (drmtap_udmabuf_make opens /dev/udmabuf per call). Returns the dma-buf
 * fd, or -1 when /dev/udmabuf is unavailable (the caller SKIPs). */
static int make_pixel_dmabuf(const void *data, size_t size) {
    return drmtap_udmabuf_make(data, size);
}

static void test_null_args(void) {
    printf("test_null_args:\n");
    drmtap_dmabuf_desc desc;
    drmtap_frame_info frame;
    memset(&desc, 0, sizeof(desc));
    check(drmtap_convert_dmabuf(NULL, &desc, &frame) == -EINVAL,
          "NULL ctx rejected");
    check(drmtap_grab_desc(NULL, &desc, &frame) == -EINVAL,
          "grab_desc NULL ctx rejected");
}

static void test_desc_validation(drmtap_ctx *ctx) {
    printf("test_desc_validation:\n");
    drmtap_dmabuf_desc desc;
    drmtap_frame_info frame;

    memset(&desc, 0, sizeof(desc));
    desc.dma_buf_fd = -1;
    desc.width = 64;
    desc.height = 32;
    /* pitches[0] == 0 */
    check(drmtap_convert_dmabuf(ctx, &desc, &frame) == -EINVAL,
          "zero stride rejected");

    desc.pitches[0] = 64 * 4;
    desc.num_planes = 5;
    check(drmtap_convert_dmabuf(ctx, &desc, &frame) == -EINVAL,
          "num_planes > 4 rejected");

    desc.num_planes = 1;
    desc.height = 0x20000000u; /* stride*height far past DRMTAP's FB cap */
    check(drmtap_convert_dmabuf(ctx, &desc, &frame) == -EFBIG,
          "oversized geometry rejected");

    desc.height = 32;
    desc.fb_id = 12345; /* never imported by this context */
    desc.dma_buf_fd = -1;
    check(drmtap_convert_dmabuf(ctx, &desc, &frame) == -EINVAL,
          "unknown fb_id with fd=-1 rejected");

    /* Untrusted descriptor: a stride that does not cover width*bpp must be
     * rejected before any per-pixel converter can read/write past the row. */
    memset(&desc, 0, sizeof(desc));
    desc.dma_buf_fd = -1;
    desc.width = 4096;
    desc.height = 64;
    desc.format = FMT_XR24;
    desc.num_planes = 1;
    desc.pitches[0] = 256; /* only 64 px wide, but width says 4096 */
    check(drmtap_convert_dmabuf(ctx, &desc, &frame) == -EINVAL,
          "stride smaller than width*bpp rejected");

    /* Untrusted geometry vs the real fd size: a descriptor that claims a frame
     * larger than the fd actually backs must be rejected, not mmap'd and read
     * past the fd (which faults with SIGBUS). Regression for a DoS the convert
     * fuzzer found. */
    {
        enum { SW = 64, SH = 16 };
        static uint32_t small[SW * SH]; /* fd backs only SW*SH*4 bytes */
        int fd = make_pixel_dmabuf(small, sizeof(small));
        if (fd >= 0) {
            memset(&desc, 0, sizeof(desc));
            desc.dma_buf_fd = fd;
            desc.width = SW;
            desc.height = SH * 100;   /* claims 100x the backed height */
            desc.format = FMT_XR24;
            desc.modifier = 0;
            desc.num_planes = 1;
            desc.pitches[0] = SW * 4; /* passes the width*bpp guard */
            check(drmtap_convert_dmabuf(ctx, &desc, &frame) == -EINVAL,
                  "dma-buf smaller than declared geometry rejected (no SIGBUS)");
            close(fd);
        }
    }
}

static void test_padded_stride_passthrough(drmtap_ctx *ctx) {
    printf("test_padded_stride_passthrough:\n");
    enum { W = 32, H = 8, PAD_PX = 16 };
    const uint32_t src_stride = (W + PAD_PX) * 4; /* padded scanout row */
    static uint32_t src[(W + PAD_PX) * H];
    for (uint32_t y = 0; y < H; y++) {
        for (uint32_t x = 0; x < W + PAD_PX; x++) {
            /* Distinct value per pixel; padding columns get a sentinel that
             * must NOT survive into the tight output. */
            src[y * (W + PAD_PX) + x] =
                (x < W) ? (0xFF000000u | (y << 8) | x) : 0xDEADBEEFu;
        }
    }
    int fd = make_pixel_dmabuf(src, sizeof(src));
    if (fd < 0) {
        printf("  SKIP: no udmabuf / dma-buf source\n");
        return;
    }

    drmtap_dmabuf_desc desc;
    drmtap_frame_info frame;
    memset(&desc, 0, sizeof(desc));
    desc.dma_buf_fd = fd;
    desc.width = W;
    desc.height = H;
    desc.format = FMT_XR24;
    desc.modifier = 0;
    desc.fb_id = 0;
    desc.num_planes = 1;
    desc.pitches[0] = src_stride;

    int ret = drmtap_convert_dmabuf(ctx, &desc, &frame);
    check(ret == 0, "padded-stride convert succeeds");
    if (ret == 0) {
        check(frame.stride == W * 4,
              "output stride normalized to width*4 (padding dropped)");
        /* Every output row must equal the first W pixels of the source row,
         * with no padding sentinel bleeding in. */
        int content_ok = 1;
        const uint32_t *out = frame.data;
        for (uint32_t y = 0; y < H && content_ok; y++) {
            for (uint32_t x = 0; x < W; x++) {
                if (out[y * W + x] != src[y * (W + PAD_PX) + x]) {
                    content_ok = 0;
                    break;
                }
            }
        }
        check(content_ok, "repacked pixels match source (no padding bleed)");
    }
    close(fd);
}

static void test_grab_guard(drmtap_ctx *ctx, int render_only) {
    printf("test_grab_guard:\n");
    if (!render_only) {
        printf("  SKIP: context is not render-only\n");
        return;
    }
    drmtap_frame_info frame;
    drmtap_dmabuf_desc desc;
    check(drmtap_grab(ctx, &frame) == -ENOTSUP,
          "grab rejected on render-only context");
    check(drmtap_grab_mapped_fast(ctx, &frame) == -ENOTSUP,
          "fast grab rejected on render-only context");
    check(drmtap_grab_desc(ctx, &desc, &frame) == -ENOTSUP,
          "grab_desc rejected on render-only context");
}

static void test_linear_xrgb8888(drmtap_ctx *ctx) {
    printf("test_linear_xrgb8888:\n");
    enum { W = 64, H = 32 };
    const uint32_t stride = W * 4;
    static uint32_t src[W * H];
    for (uint32_t y = 0; y < H; y++) {
        for (uint32_t x = 0; x < W; x++) {
            src[y * W + x] = 0xAA000000u | (y << 16) | x;
        }
    }
    int fd = make_pixel_dmabuf(src, sizeof(src));
    if (fd < 0) {
        printf("  SKIP: no udmabuf / dma-buf source\n");
        return;
    }

    drmtap_dmabuf_desc desc;
    drmtap_frame_info frame;
    memset(&desc, 0, sizeof(desc));
    desc.dma_buf_fd = fd;
    desc.width = W;
    desc.height = H;
    desc.format = FMT_XR24;
    desc.modifier = 0; /* linear */
    desc.fb_id = 0;    /* no caching for a stand-in fd */
    desc.num_planes = 1;
    desc.pitches[0] = stride;

    int ret = drmtap_convert_dmabuf(ctx, &desc, &frame);
    check(ret == 0, "linear XRGB8888 convert succeeds");
    if (ret == 0) {
        check(frame.data != NULL, "pixels returned");
        check(frame.format == FMT_XR24, "format stays XRGB8888");
        check(frame.stride == stride, "stride preserved");
        check(frame.width == W && frame.height == H, "geometry preserved");
        check(frame.data && memcmp(frame.data, src, sizeof(src)) == 0,
              "pixel content identical");

        /* Second convert on the same context must reuse the grow-once buffer
         * and still produce correct pixels. */
        ret = drmtap_convert_dmabuf(ctx, &desc, &frame);
        check(ret == 0 && frame.data &&
              memcmp(frame.data, src, sizeof(src)) == 0,
              "second convert (buffer reuse) identical");
    }
    close(fd);
}

/* The CPU path of a mapped frame promises X/ARGB8888. A linear BX24 (bochs under
 * KWin 6) is reordered to it; a linear RGB565 has no CPU conversion and must be
 * refused, not handed back as 4 byte pixels. The RGB565 stride is padded to
 * width*4 so the descriptor passes the stride check and reaches the CPU path. */
static void test_linear_8bit_order_and_refusal(drmtap_ctx *ctx) {
    printf("test_linear_8bit_order_and_refusal:\n");
    enum { W = 8, H = 4 };
    static uint8_t bx[W * H * 4];
    for (int i = 0; i < W * H; i++) {      /* BX24 bytes: X, R, G, B */
        bx[i * 4 + 0] = 0x00; bx[i * 4 + 1] = 0x33;
        bx[i * 4 + 2] = 0x22; bx[i * 4 + 3] = 0x11;
    }
    int fd = make_pixel_dmabuf(bx, sizeof(bx));
    if (fd < 0) {
        printf("  SKIP: no udmabuf / dma-buf source\n");
        return;
    }
    drmtap_dmabuf_desc desc;
    drmtap_frame_info frame;
    memset(&desc, 0, sizeof(desc));
    desc.dma_buf_fd = fd;
    desc.width = W;
    desc.height = H;
    desc.format = 0x34325842u; /* BX24 */
    desc.modifier = 0;
    desc.num_planes = 1;
    desc.pitches[0] = W * 4;
    int ret = drmtap_convert_dmabuf(ctx, &desc, &frame);
    check(ret == 0, "linear BX24 convert succeeds");
    if (ret == 0) {
        const uint8_t *d = frame.data;
        check(frame.format == FMT_XR24, "BX24 comes back as XRGB8888");
        check(d && d[0] == 0x11 && d[1] == 0x22 && d[2] == 0x33,
              "BX24 bytes reordered to B, G, R");
    }
    close(fd);

    static uint8_t rg[W * H * 4];      /* RGB565 rows padded to width*4 */
    memset(rg, 0x5A, sizeof(rg));
    fd = make_pixel_dmabuf(rg, sizeof(rg));
    if (fd < 0) {
        printf("  SKIP: no udmabuf / dma-buf source\n");
        return;
    }
    desc.dma_buf_fd = fd;
    desc.format = 0x36314752u; /* RG16 (RGB565) */
    ret = drmtap_convert_dmabuf(ctx, &desc, &frame);
    check(ret == -ENOTSUP, "linear RGB565 refused on the CPU path");
    close(fd);
}

/* A plane that starts at a non-zero offsets[0] that is not a page multiple, with
 * other bytes before it. The CPU path must read from the offset: mmap takes only
 * a page-aligned file offset, and some exporters ignore the file offset anyway,
 * so the library maps the buffer from its start and adds the offset. */
static void test_plane_offset(drmtap_ctx *ctx) {
    printf("test_plane_offset:\n");
    enum { W = 64, H = 16, OFF = 33024 }; /* 8 pages + 256 bytes */
    const uint32_t stride = W * 4;
    static uint32_t buf[(OFF + W * H * 4) / 4];
    for (size_t i = 0; i < sizeof(buf) / 4; i++) {
        buf[i] = 0xFFFF00FFu;  /* filler: what a capture ignoring the offset reads */
    }
    uint32_t *plane = buf + OFF / 4;
    for (uint32_t y = 0; y < H; y++) {
        for (uint32_t x = 0; x < W; x++) {
            plane[y * W + x] = 0xFF000000u | (x << 16) | (y << 8) | 0x42u;
        }
    }
    int fd = make_pixel_dmabuf(buf, sizeof(buf));
    if (fd < 0) {
        printf("  SKIP: no udmabuf / dma-buf source\n");
        return;
    }
    drmtap_dmabuf_desc desc;
    drmtap_frame_info frame;
    memset(&desc, 0, sizeof(desc));
    desc.dma_buf_fd = fd;
    desc.width = W;
    desc.height = H;
    desc.format = FMT_XR24;
    desc.modifier = 0;
    desc.num_planes = 1;
    desc.pitches[0] = stride;
    desc.offsets[0] = OFF;
    int ret = drmtap_convert_dmabuf(ctx, &desc, &frame);
    check(ret == 0, "plane at an unaligned offset converts");
    if (ret == 0) {
        check(frame.data && memcmp(frame.data, plane, (size_t)W * H * 4) == 0,
              "pixels read from offsets[0], not from the start of the buffer");
    }
    desc.offsets[0] = OFF - 2;  /* in bounds, but rows would be read as misaligned 32-bit words */
    ret = drmtap_convert_dmabuf(ctx, &desc, &frame);
    check(ret == -EINVAL, "an offset that is not 4-byte aligned is refused");
    close(fd);
}

static void test_linear_xr30(drmtap_ctx *ctx) {
    printf("test_linear_xr30:\n");
    enum { W = 16, H = 8 };
    const uint32_t stride = W * 4;
    /* XRGB2101010: X[31:30] R[29:20] G[19:10] B[9:0]. Full-scale R and B,
     * zero G — exact under both truncating and rounding 10->8 reductions. */
    const uint32_t px = (1023u << 20) | (0u << 10) | 1023u;
    static uint32_t src[W * H];
    for (int i = 0; i < W * H; i++) {
        src[i] = px;
    }
    int fd = make_pixel_dmabuf(src, sizeof(src));
    if (fd < 0) {
        printf("  SKIP: no udmabuf / dma-buf source\n");
        return;
    }

    drmtap_dmabuf_desc desc;
    drmtap_frame_info frame;
    memset(&desc, 0, sizeof(desc));
    desc.dma_buf_fd = fd;
    desc.width = W;
    desc.height = H;
    desc.format = FMT_XR30;
    desc.modifier = 0;
    desc.fb_id = 0;
    desc.num_planes = 1;
    desc.pitches[0] = stride;

    int ret = drmtap_convert_dmabuf(ctx, &desc, &frame);
    check(ret == 0, "linear XR30 convert succeeds");
    if (ret == 0) {
        check(frame.format == FMT_XR24, "XR30 reduced to XRGB8888");
        uint32_t out = frame.data ? ((const uint32_t *)frame.data)[0] : 0;
        check((out & 0x00FFFFFFu) == 0x00FF00FFu,
              "10-bit magenta reduces to 8-bit magenta");
    }
    close(fd);
}

static void test_hdr_pq_xr30(drmtap_ctx *ctx) {
    printf("test_hdr_pq_xr30:\n");
    enum { W = 16, H = 8 };
    const uint32_t stride = W * 4;
    const uint32_t px = (512u << 20) | (512u << 10) | 512u;
    static uint32_t src[W * H];
    for (int i = 0; i < W * H; i++) {
        src[i] = px;
    }
    int fd = make_pixel_dmabuf(src, sizeof(src));
    if (fd < 0) {
        printf("  SKIP: no udmabuf / dma-buf source\n");
        return;
    }

    drmtap_dmabuf_desc desc;
    drmtap_frame_info frame;
    memset(&desc, 0, sizeof(desc));
    desc.dma_buf_fd = fd;
    desc.width = W;
    desc.height = H;
    desc.format = FMT_XR30;
    desc.modifier = 0;
    desc.fb_id = 0;
    desc.num_planes = 1;
    desc.pitches[0] = stride;
    desc.hdr_eotf = DRMTAP_EOTF_PQ;
    desc.hdr_max_nits = 1000;

    /* Baseline: the SAME 10-bit pixel reduced WITHOUT HDR (plain 10->8). Keep
     * a copy — the next convert overwrites the ctx-owned output buffer. */
    desc.hdr_eotf = DRMTAP_EOTF_SDR;
    desc.hdr_max_nits = 0;
    int r_sdr = drmtap_convert_dmabuf(ctx, &desc, &frame);
    uint32_t sdr_px = (r_sdr == 0 && frame.data)
                          ? (((const uint32_t *)frame.data)[0] & 0x00FFFFFFu) : 0;

    /* HDR10 (PQ) tone-map of the same pixel. */
    desc.hdr_eotf = DRMTAP_EOTF_PQ;
    desc.hdr_max_nits = 1000;
    int ret = drmtap_convert_dmabuf(ctx, &desc, &frame);
    check(ret == 0, "HDR10 (PQ) XR30 convert succeeds");
    if (ret == 0) {
        check(frame.format == FMT_XR24, "tone-mapped output is XRGB8888");
        check(frame.data != NULL, "tone-mapped pixels returned");
        uint32_t pq_px = frame.data
                             ? (((const uint32_t *)frame.data)[0] & 0x00FFFFFFu) : 0;
        /* The whole point of the PQ path: it must NOT collapse to the plain
         * bit-depth reduction. If HDR metadata were ignored, pq_px == sdr_px
         * and this fails — which is exactly the broken-HDR regression to catch. */
        check(r_sdr == 0 && pq_px != sdr_px,
              "PQ tone-map differs from the plain SDR reduction (HDR path engaged)");

        /* drmtap_set_sdr_white(): 10-bit PQ code 512 (~93 nits) maps to ~180
         * under default 203-nit white and lifts to ~244 at 100 nits; 0 resets. */
        int r_def = (int)((pq_px >> 16) & 0xFFu);
        check(r_def >= 175 && r_def <= 185,
              "default SDR white (203 nits) maps PQ code 512 near 180");

        check(drmtap_set_sdr_white(ctx, 100u) == 0,
              "drmtap_set_sdr_white(100) succeeds");
        int ret100 = drmtap_convert_dmabuf(ctx, &desc, &frame);
        uint32_t pq_100_px = (ret100 == 0 && frame.data)
                                 ? (((const uint32_t *)frame.data)[0] & 0x00FFFFFFu) : 0;
        int r_100 = (int)((pq_100_px >> 16) & 0xFFu);
        check(ret100 == 0 && r_100 >= 240 && r_100 <= 248,
              "drmtap_set_sdr_white(100) lifts PQ code 512 near 244");

        check(drmtap_set_sdr_white(ctx, 0u) == 0,
              "drmtap_set_sdr_white(0) resets to default");
        int ret_rst = drmtap_convert_dmabuf(ctx, &desc, &frame);
        uint32_t pq_rst_px = (ret_rst == 0 && frame.data)
                                 ? (((const uint32_t *)frame.data)[0] & 0x00FFFFFFu) : 0;
        check(ret_rst == 0 && pq_rst_px == pq_px,
              "drmtap_set_sdr_white(0) restores the default 203-nit output");
    }
    close(fd);
}

/* The CPU detile of an Intel X/Y scanout whose height is not a whole number of tiles
 * (1080 and 900 are not): the last tile row is complete in the buffer, so every pixel
 * has to come out, and a buffer that does not hold that row is refused. */
static void test_tiled_partial_last_row(drmtap_ctx *ctx) {
    static const struct {
        const char *name;
        uint64_t modifier;
        uint32_t w, h, stride, tile_w, tile_h, column;
    } cases[] = {
        {"Y 1920x1080", 0x0100000000000002ULL, 1920, 1080, 7680, 128, 32, 16},
        {"X 1600x900", 0x0100000000000001ULL, 1600, 900, 6656, 512, 8, 512},
    };
    const char *driver = drmtap_gpu_driver(ctx);
    printf("test_tiled_partial_last_row:\n");
    if (!driver || strcmp(driver, "i915") != 0) {
        printf("  SKIP: not an i915 device\n");
        return;
    }
    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        const uint32_t w = cases[c].w, h = cases[c].h, stride = cases[c].stride;
        const uint32_t tw = cases[c].tile_w, th = cases[c].tile_h, col = cases[c].column;
        const size_t full = (size_t)stride * ((h + th - 1) / th * th);
        uint8_t *src = calloc(1, full);
        if (!src) {
            check(0, "allocation");
            return;
        }
        for (uint32_t y = 0; y < h; y++) {
            for (uint32_t x = 0; x < w; x++) {
                uint32_t b = x * 4, px = 0xFF000000u | (y << 12) | x;
                size_t off = ((size_t)(y / th) * (stride / tw) + b / tw) * tw * th +
                             (size_t)(b % tw / col) * col * th + (size_t)(y % th) * col +
                             b % col;
                memcpy(src + off, &px, 4);
            }
        }
        drmtap_dmabuf_desc desc;
        memset(&desc, 0, sizeof(desc));
        desc.width = w;
        desc.height = h;
        desc.format = FMT_XR24;
        desc.modifier = cases[c].modifier;
        desc.num_planes = 1;
        desc.pitches[0] = stride;
        desc.dma_buf_fd = make_pixel_dmabuf(src, full);
        if (desc.dma_buf_fd < 0) {
            printf("  SKIP: no udmabuf / dma-buf source\n");
            free(src);
            return;
        }
        drmtap_frame_info frame;
        int ret = drmtap_convert_dmabuf(ctx, &desc, &frame);
        uint32_t wrong = 0;
        for (uint32_t y = 0; ret == 0 && y < h; y++) {
            const uint32_t *row =
                (const uint32_t *)((const uint8_t *)frame.data + (size_t)y * frame.stride);
            for (uint32_t x = 0; x < w; x++) {
                wrong += row[x] != (0xFF000000u | (y << 12) | x);
            }
        }
        printf("  %s: ret %d, %u wrong pixels\n", cases[c].name, ret, wrong);
        check(ret == 0 && wrong == 0, "every pixel of the partial last tile row");
        close(desc.dma_buf_fd);

        desc.dma_buf_fd = make_pixel_dmabuf(src, (size_t)stride * h);
        if (desc.dma_buf_fd < 0) {
            printf("  SKIP: no udmabuf / dma-buf source\n");
            free(src);
            return;
        }
        ret = drmtap_convert_dmabuf(ctx, &desc, &frame);
        printf("  %s, short buffer: ret %d\n", cases[c].name, ret);
        check(ret < 0, "a buffer without the whole last tile row is refused");
        close(desc.dma_buf_fd);
        free(src);
    }
}

/* The CPU detile copies 4-byte pixels, so a tiled 16 bits per channel scanout is refused. */
static void test_tiled_64bpp_refused(drmtap_ctx *ctx) {
    static const uint32_t formats[] = {0x38345258u /* XR48 */, 0x48345258u /* XR4H */};
    const uint32_t w = 960, h = 64, stride = 7680;
    const char *driver = drmtap_gpu_driver(ctx);
    printf("test_tiled_64bpp_refused:\n");
    if (!driver || strcmp(driver, "i915") != 0) {
        printf("  SKIP: not an i915 device\n");
        return;
    }
    uint8_t *src = calloc(h, stride);
    int fd = src ? make_pixel_dmabuf(src, (size_t)stride * h) : -1;
    free(src);
    if (fd < 0) {
        printf("  SKIP: no udmabuf / dma-buf source\n");
        return;
    }
    for (int i = 0; i < 2; i++) {
        drmtap_dmabuf_desc desc;
        drmtap_frame_info frame;
        memset(&desc, 0, sizeof(desc));
        desc.dma_buf_fd = fd;
        desc.width = w;
        desc.height = h;
        desc.format = formats[i];
        desc.modifier = 0x0100000000000001ULL; /* X */
        desc.num_planes = 1;
        desc.pitches[0] = stride;
        check(drmtap_convert_dmabuf(ctx, &desc, &frame) == -ENOTSUP,
              i ? "tiled XR4H refused" : "tiled XR48 refused");

        /* A caller buffer, first sized for 8-bit output and then for the source
         * stride: the same error both times, and nothing written. */
        size_t full = (size_t)stride * h;
        uint8_t *out = malloc(full);
        if (!out) {
            check(0, "output buffer allocated");
            break;
        }
        memset(out, 0xAA, full);
        check(drmtap_set_output_buffer(ctx, out, (size_t)w * h * 4) == 0 &&
              drmtap_convert_dmabuf(ctx, &desc, &frame) == -ENOTSUP,
              "refused with an 8-bit sized output buffer");
        check(drmtap_set_output_buffer(ctx, out, full) == 0 &&
              drmtap_convert_dmabuf(ctx, &desc, &frame) == -ENOTSUP,
              "refused with a stride sized output buffer");
        size_t touched = 0;
        for (size_t b = 0; b < full; b++) {
            touched += out[b] != 0xAA;
        }
        check(touched == 0, "output buffer not written");
        drmtap_set_output_buffer(ctx, NULL, 0);
        free(out);
    }
    close(fd);
}

/* A layout nobody can read is -ENOTSUP whatever the output buffer, and a buffer too
 * small for one that EGL reads is still -ENOSPC. */
static void test_undecodable_before_output_size(drmtap_ctx *ctx) {
    static const uint8_t mods[] = {0x03 /* Yf */, 0x04 /* Y CCS */, 0x09 /* Tile4 */};
    const uint32_t w = 960, h = 64, stride = 4096;
    const size_t full = (size_t)stride * h, packed = (size_t)w * h * 4;

    printf("test_undecodable_before_output_size:\n");
    uint8_t *buf = calloc(1, full);
    int fd = buf ? make_pixel_dmabuf(buf, full) : -1;
    if (fd < 0) {
        printf("  SKIP: no udmabuf / dma-buf source\n");
        free(buf);
        return;
    }
    for (size_t i = 0; i < sizeof(mods); i++) {
        drmtap_dmabuf_desc desc;
        drmtap_frame_info frame;
        memset(&desc, 0, sizeof(desc));
        desc.dma_buf_fd = fd;
        desc.width = w;
        desc.height = h;
        desc.format = FMT_XR24;
        desc.modifier = 0x0100000000000000ULL | mods[i];
        desc.num_planes = 1;
        desc.pitches[0] = stride;
        drmtap_set_output_buffer(ctx, NULL, 0);
        int own = drmtap_convert_dmabuf(ctx, &desc, &frame);
        /* Enough for EGL, less than stride * height. */
        drmtap_set_output_buffer(ctx, buf, packed);
        int tight = drmtap_convert_dmabuf(ctx, &desc, &frame);
        drmtap_set_output_buffer(ctx, buf, packed - 4);
        int small = drmtap_convert_dmabuf(ctx, &desc, &frame);
        printf("  modifier 0x%02x: own %d, width*height*4 %d, 4 bytes less %d\n",
               mods[i], own, tight, small);
        check(own == 0 || own == -ENOTSUP, "detiled by EGL, or not supported");
        check(tight == own, "a buffer of width*height*4 does not change the answer");
        check(small == (own == 0 ? -ENOSPC : -ENOTSUP),
              "a smaller one is -ENOSPC only if the layout can be read");
    }
    drmtap_set_output_buffer(ctx, NULL, 0);
    close(fd);
    free(buf);
}

int main(void) {
    printf("test_convert: split-capture convert API\n");

    /* Force the CPU deswizzle/convert path: it is where the untrusted-descriptor
     * handling under test lives. A udmabuf-backed dma-buf is a real dma-buf EGL
     * would otherwise import and detile on the GPU, bypassing this code. */
    setenv("DRMTAP_NO_EGL", "1", 1);

    test_null_args();

    /* Prefer a render-only context (the split-model consumer); fall back to a
     * full context — convert works on any ctx with a usable backend. */
    int render_only = 1;
    drmtap_ctx *ctx = drmtap_open_render(NULL);
    if (!ctx) {
        render_only = 0;
        ctx = drmtap_open(NULL);
    }
    if (!ctx) {
        printf("  SKIP: no render node or DRM device available\n");
        printf("test_convert: %d failures\n", failures);
        return failures ? 1 : 0;
    }
    printf("  using %s context\n", render_only ? "render-only" : "full");

    test_desc_validation(ctx);
    test_grab_guard(ctx, render_only);
    test_linear_xrgb8888(ctx);
    test_linear_8bit_order_and_refusal(ctx);
    test_plane_offset(ctx);
    test_padded_stride_passthrough(ctx);
    test_linear_xr30(ctx);
    test_hdr_pq_xr30(ctx);
    test_tiled_partial_last_row(ctx);

    /* Re-run the HDR convert check with EGL enabled (when available) so both
     * the CPU tone-map and the EGL shader u_sdr_white upload are covered. */
    test_tiled_64bpp_refused(ctx);
    test_undecodable_before_output_size(ctx);
    unsetenv("DRMTAP_NO_EGL");
    printf("(again with EGL allowed)\n");
    test_hdr_pq_xr30(ctx);
    test_tiled_partial_last_row(ctx);
    test_undecodable_before_output_size(ctx);

    drmtap_close(ctx);

    printf("test_convert: %d failures\n", failures);
    return failures ? 1 : 0;
}
