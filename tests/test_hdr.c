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

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

#include "drmtap.h"
#include "drmtap_internal.h"  /* drmtap_convert_rgb16, DRMTAP_EOTF_* */
#include "wl_color.h"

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

static void test_sdr_white(void) {
    /* A dimmed HDR desktop (e.g. KWin brightness at ~40%: SDR white = 100 nits)
     * collapses to muddy grey (~186) under hardcoded 203 nits, but stays bright
     * white (~244) when normalized to reference_white = 100 nits. */
    uint32_t px100 = ar30_gray(100.0);
    uint32_t out_def = 0, out_100 = 0;
    TEST_ASSERT(drmtap_tonemap_hdr10_lut(&px100, &out_def, 1, 1, 4, 4,
                                         0x30335258u, 418, NULL, 0u) == 0);
    TEST_ASSERT(drmtap_tonemap_hdr10_lut(&px100, &out_100, 1, 1, 4, 4,
                                         0x30335258u, 418, NULL, 100u) == 0);
    int g_def = (int)((out_def >> 16) & 0xFF);
    int g_100 = (int)((out_100 >> 16) & 0xFF);
    TEST_ASSERT(g_def < 195);
    TEST_ASSERT(g_100 >= 240 && g_100 <= 250);

    /* Same check on 16-bit PQ path. */
    uint16_t px16[4];
    xr48_gray(100.0, px16);
    uint32_t out16 = 0;
    TEST_ASSERT(drmtap_convert_rgb16_lut(px16, &out16, 1, 1, 8, 4, 0,
                                         DRMTAP_EOTF_PQ, 418, NULL, 100u) == 0);
    int g16 = (int)((out16 >> 16) & 0xFF);
    TEST_ASSERT(g16 >= 240 && g16 <= 250);
    printf("  PASS: custom SDR white (100 nits: default=%d -> normalized=%d, rgb16=%d)\n",
           g_def, g_100, g16);
}

/* ── Mock Wayland compositor for src/wl_color.h ── */

static void mock_send_words(int fd, const uint32_t *w, size_t nwords) {
    size_t len = nwords * sizeof(uint32_t);
    const uint8_t *p = (const uint8_t *)w;
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, p + off, len - off, MSG_NOSIGNAL);
        TEST_ASSERT(n > 0);
        off += (size_t)n;
    }
}

static void mock_send_str_evt(int fd, uint32_t obj, uint16_t op,
                              const char *s) {
    size_t slen = strlen(s) + 1u;
    size_t padded = (slen + 3u) & ~3u;
    size_t total = 12u + padded;
    uint8_t buf[128];
    memset(buf, 0, total);
    uint32_t w0 = obj, w1 = ((uint32_t)total << 16) | op, sl32 = (uint32_t)slen;
    memcpy(buf + 0, &w0, 4);
    memcpy(buf + 4, &w1, 4);
    memcpy(buf + 8, &sl32, 4);
    memcpy(buf + 12, s, slen);
    mock_send_words(fd, (const uint32_t *)buf, total / 4u);
}

static void mock_send_global(int fd, uint32_t reg_id, uint32_t name,
                             const char *iface, uint32_t ver) {
    size_t slen = strlen(iface) + 1u;
    size_t padded = (slen + 3u) & ~3u;
    size_t total = 20u + padded;
    uint8_t buf[128];
    memset(buf, 0, total);
    uint32_t w0 = reg_id, w1 = ((uint32_t)total << 16) | WL_REGISTRY_EVT_GLOBAL;
    uint32_t sl32 = (uint32_t)slen;
    memcpy(buf + 0, &w0, 4);
    memcpy(buf + 4, &w1, 4);
    memcpy(buf + 8, &name, 4);
    memcpy(buf + 12, &sl32, 4);
    memcpy(buf + 16, iface, slen);
    memcpy(buf + 16 + padded, &ver, 4);
    mock_send_words(fd, (const uint32_t *)buf, total / 4u);
}

static void mock_send_icc_fd(int fd, uint32_t info_id, int icc_fd) {
    uint32_t w[3] = { info_id, (12u << 16) | 1u /* icc_file */, 4096u };
    struct iovec iov = { .iov_base = w, .iov_len = sizeof(w) };
    union {
        struct cmsghdr align;
        uint8_t buf[CMSG_SPACE(sizeof(int))];
    } ctrl;
    memset(&ctrl, 0, sizeof(ctrl));
    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = ctrl.buf;
    msg.msg_controllen = sizeof(ctrl.buf);
    struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
    cm->cmsg_level = SOL_SOCKET;
    cm->cmsg_type = SCM_RIGHTS;
    cm->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cm), &icc_fd, sizeof(int));
    TEST_ASSERT(sendmsg(fd, &msg, MSG_NOSIGNAL) == (ssize_t)sizeof(w));
}

struct mock_wl_args {
    int fd;
    int icc_rd_fd;
    uint32_t dp1_cmo_id;
    uint32_t dp1_ref_white;
    pthread_mutex_t mu;
};

static int mock_recv_exact(int fd, void *buf, size_t len) {
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    while (got < len) {
        ssize_t n = recv(fd, p + got, len - got, 0);
        if (n <= 0) {
            return -1;
        }
        got += (size_t)n;
    }
    return 0;
}

static void *mock_wl_server(void *arg) {
    struct mock_wl_args *a = (struct mock_wl_args *)arg;
    uint32_t reg_id = 0, cm_id = 0;
    uint32_t out_dp1 = 0, out_hdmi = 0;
    uint32_t cmo_dp1 = 0, cmo_hdmi = 0;
    uint32_t desc_dp1 = 0, desc_hdmi = 0;

    for (;;) {
        uint32_t hdr[2];
        if (mock_recv_exact(a->fd, hdr, sizeof(hdr)) < 0) {
            break;
        }
        uint32_t obj = hdr[0];
        uint16_t op = (uint16_t)(hdr[1] & 0xffffu);
        uint32_t msize = hdr[1] >> 16;
        uint8_t payload[256];
        size_t plen = (msize > 8u) ? (msize - 8u) : 0u;
        TEST_ASSERT(plen <= sizeof(payload));
        if (plen > 0 && mock_recv_exact(a->fd, payload, plen) < 0) {
            break;
        }

        if (obj == WL_DISPLAY_ID && op == WL_DISPLAY_REQ_GET_REGISTRY) {
            reg_id = drmtap_wl_u32(payload);
            mock_send_global(a->fd, reg_id, 10u, "wp_color_manager_v1", 2u);
            mock_send_global(a->fd, reg_id, 20u, "wl_output", 4u);
            mock_send_global(a->fd, reg_id, 21u, "wl_output", 4u);
        } else if (obj == WL_DISPLAY_ID && op == WL_DISPLAY_REQ_SYNC) {
            uint32_t cb = drmtap_wl_u32(payload);
            uint32_t ev[3] = { cb, (12u << 16) | WL_CALLBACK_EVT_DONE, 1u };
            mock_send_words(a->fd, ev, 3);
        } else if (obj == reg_id && op == WL_REGISTRY_REQ_BIND) {
            uint32_t gname = drmtap_wl_u32(payload);
            size_t off = 4u;
            char iface[64];
            TEST_ASSERT(drmtap_wl_parse_str(payload, plen, &off, iface, sizeof(iface)) == 0);
            uint32_t new_id = drmtap_wl_u32(payload + off + 4u);
            if (gname == 10u) {
                cm_id = new_id;
            } else if (gname == 20u) {
                out_dp1 = new_id;
                uint32_t m[6] = { out_dp1, (24u << 16) | WL_OUTPUT_EVT_MODE,
                                  WL_OUTPUT_MODE_CURRENT, 3840u, 2160u, 60000u };
                mock_send_words(a->fd, m, 6);
                mock_send_str_evt(a->fd, out_dp1, WL_OUTPUT_EVT_NAME, "DP-1");
            } else if (gname == 21u) {
                out_hdmi = new_id;
                uint32_t m[6] = { out_hdmi, (24u << 16) | WL_OUTPUT_EVT_MODE,
                                  WL_OUTPUT_MODE_CURRENT, 1920u, 1080u, 60000u };
                mock_send_words(a->fd, m, 6);
                mock_send_str_evt(a->fd, out_hdmi, WL_OUTPUT_EVT_NAME, "HDMI-A-1");
            }
        } else if (obj == cm_id && op == WP_CM_REQ_GET_OUTPUT) {
            uint32_t cmo = drmtap_wl_u32(payload);
            uint32_t out = drmtap_wl_u32(payload + 4u);
            if (out == out_dp1) {
                cmo_dp1 = cmo;
                pthread_mutex_lock(&a->mu);
                a->dp1_cmo_id = cmo;
                pthread_mutex_unlock(&a->mu);
            } else if (out == out_hdmi) {
                cmo_hdmi = cmo;
            }
        } else if (obj == cmo_dp1 && op == WP_CMO_REQ_GET_IMAGE_DESC) {
            desc_dp1 = drmtap_wl_u32(payload);
            uint32_t rdy[3] = { desc_dp1, (12u << 16) | WP_IMGDESC_EVT_READY, 1u };
            mock_send_words(a->fd, rdy, 3);
        } else if (obj == cmo_hdmi && op == WP_CMO_REQ_GET_IMAGE_DESC) {
            desc_hdmi = drmtap_wl_u32(payload);
            uint32_t rdy[3] = { desc_hdmi, (12u << 16) | WP_IMGDESC_EVT_READY, 2u };
            mock_send_words(a->fd, rdy, 3);
        } else if (obj == desc_dp1 && op == WP_IMGDESC_REQ_GET_INFO) {
            uint32_t info = drmtap_wl_u32(payload);
            if (a->icc_rd_fd >= 0) {
                mock_send_icc_fd(a->fd, info, a->icc_rd_fd);
                close(a->icc_rd_fd);
                a->icc_rd_fd = -1;
            }
            pthread_mutex_lock(&a->mu);
            uint32_t rw = a->dp1_ref_white;
            pthread_mutex_unlock(&a->mu);
            uint32_t lum[5] = { info, (20u << 16) | WP_IMGINFO_EVT_LUMINANCES,
                                50u, 418u, rw };
            uint32_t tlum[4] = { info, (16u << 16) | WP_IMGINFO_EVT_TARGET_LUMINANCE,
                                 50u, 418u };
            uint32_t done[2] = { info, (8u << 16) | WP_IMGINFO_EVT_DONE };
            mock_send_words(a->fd, lum, 5);
            mock_send_words(a->fd, tlum, 4);
            mock_send_words(a->fd, done, 2);
        } else if (obj == desc_hdmi && op == WP_IMGDESC_REQ_GET_INFO) {
            uint32_t info = drmtap_wl_u32(payload);
            uint32_t lum[5] = { info, (20u << 16) | WP_IMGINFO_EVT_LUMINANCES,
                                100u, 100u, 100u };
            uint32_t done[2] = { info, (8u << 16) | WP_IMGINFO_EVT_DONE };
            mock_send_words(a->fd, lum, 5);
            mock_send_words(a->fd, done, 2);
        }
    }
    return NULL;
}

static void test_wl_color_protocol(void) {
    int sv[2] = { -1, -1 };
    int icc_pipe[2] = { -1, -1 };
    TEST_ASSERT(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    TEST_ASSERT(pipe(icc_pipe) == 0);

    struct mock_wl_args args;
    memset(&args, 0, sizeof(args));
    args.fd = sv[1];
    args.icc_rd_fd = icc_pipe[0];
    args.dp1_ref_white = 177u;
    TEST_ASSERT(pthread_mutex_init(&args.mu, NULL) == 0);

    pthread_t th;
    TEST_ASSERT(pthread_create(&th, NULL, mock_wl_server, &args) == 0);

    drmtap_wl_color_t st;
    memset(&st, 0, sizeof(st));
    TEST_ASSERT(drmtap_wl_color_connect_fd(&st, sv[0], 1000) == 1);

    /* Client must have closed the SCM_RIGHTS icc_file fd immediately -> write end
     * sees EPIPE/POLLERR once the server also closed its copy. */
    struct pollfd pfd = { .fd = icc_pipe[1], .events = POLLOUT, .revents = 0 };
    TEST_ASSERT(poll(&pfd, 1, 100) == 1 && (pfd.revents & POLLERR));
    close(icc_pipe[1]);

    /* Tier 1: exact connector name match. */
    TEST_ASSERT(drmtap_wl_color_lookup(&st, "DP-1", 0, 0, 0) == 177u);
    TEST_ASSERT(drmtap_wl_color_lookup(&st, "HDMI-A-1", 0, 0, 0) == 100u);
    TEST_ASSERT(drmtap_wl_color_lookup(&st, "DP-9", 0, 0, 0) == 0u);

    /* Tier 2/3: render-only lookup by mode (normal and rotated) and peak nits. */
    TEST_ASSERT(drmtap_wl_color_lookup(&st, NULL, 3840u, 2160u, 418u) == 177u);
    TEST_ASSERT(drmtap_wl_color_lookup(&st, NULL, 2160u, 3840u, 418u) == 177u);
    TEST_ASSERT(drmtap_wl_color_lookup(&st, NULL, 0u, 0u, 418u) == 177u);

    /* Live brightness change: server fires image_description_changed, pump updates. */
    pthread_mutex_lock(&args.mu);
    args.dp1_ref_white = 115u;
    uint32_t cmo_id = args.dp1_cmo_id;
    pthread_mutex_unlock(&args.mu);
    TEST_ASSERT(cmo_id != 0);
    uint32_t chg[2] = { cmo_id, (8u << 16) | WP_CMO_EVT_DESC_CHANGED };
    mock_send_words(sv[1], chg, 2);
    drmtap_wl_color_pump(&st, 1000);
    TEST_ASSERT(drmtap_wl_color_lookup(&st, "DP-1", 0, 0, 0) == 115u);

    /* Malformed frame size (< 8 bytes) on an otherwise ignored object/opcode
     * isolates the framing check (must not collide with wl_display.error). */
    uint32_t bad[2] = { 999u, (4u << 16) | 7u };
    mock_send_words(sv[1], bad, 2);
    drmtap_wl_color_pump(&st, 200);
    TEST_ASSERT(st.connected == 0);

    drmtap_wl_color_close(&st);
    shutdown(sv[1], SHUT_RDWR);
    close(sv[1]);
    pthread_join(th, NULL);
    pthread_mutex_destroy(&args.mu);

    /* Consensus vs ambiguous render-only lookup with two identical HDR outputs. */
    memset(&st, 0, sizeof(st));
    st.connected = 1;
    st.fd = -1;
    st.n_outputs = 2;
    snprintf(st.outputs[0].name, sizeof(st.outputs[0].name), "DP-1");
    st.outputs[0].mode_w = 3840; st.outputs[0].mode_h = 2160;
    st.outputs[0].max_lum = 418; st.outputs[0].ref_white = 177; st.outputs[0].have_lum = 1;
    snprintf(st.outputs[1].name, sizeof(st.outputs[1].name), "DP-2");
    st.outputs[1].mode_w = 3840; st.outputs[1].mode_h = 2160;
    st.outputs[1].max_lum = 418; st.outputs[1].ref_white = 177; st.outputs[1].have_lum = 1;
    TEST_ASSERT(drmtap_wl_color_lookup(&st, NULL, 3840, 2160, 418) == 177u);
    st.outputs[1].ref_white = 120;
    TEST_ASSERT(drmtap_wl_color_lookup(&st, NULL, 3840, 2160, 418) == 0u);
    /* Second plausible output lacking valid white still blocks unnamed lookup. */
    st.outputs[1].have_lum = 0;
    st.outputs[1].max_lum = 0;
    st.outputs[1].ref_white = 0;
    TEST_ASSERT(drmtap_wl_color_lookup(&st, NULL, 3840, 2160, 418) == 0u);
    /* Truncated discovery blocks unnamed lookup, while exact connector match still works. */
    st.outputs[1].have_lum = 1;
    st.outputs[1].max_lum = 418;
    st.outputs[1].ref_white = 177;
    st.outputs_truncated = 1;
    TEST_ASSERT(drmtap_wl_color_lookup(&st, NULL, 3840, 2160, 418) == 0u);
    TEST_ASSERT(drmtap_wl_color_lookup(&st, "DP-1", 0, 0, 0) == 177u);
    printf("  PASS: Wayland wp_color_manager_v1 handshake, icc fd close, live update, matching\n");
}

int main(void) {
    printf("Running HDR tone-map tests...\n");
    test_curve();
    test_rgb16();
    test_gamma_lut();
    test_sdr_white();
    test_wl_color_protocol();
    test_unsupported();
    printf("All HDR tests passed!\n");
    return 0;
}
