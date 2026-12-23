/*
 * libdrmtap — DRM/KMS screen capture library for Linux
 * https://github.com/fxd0h/libdrmtap
 *
 * Copyright (c) 2026 Mariano Abad <weimaraner@gmail.com>
 * SPDX-License-Identifier: MIT
 */

/**
 * @file drm_layers.c
 * @brief Multi-plane scanout: validate, compose and restage the lit planes of a CRTC
 */

#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L

#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>

#include <xf86drm.h>
#include <xf86drmMode.h>

#include "drmtap_internal.h"
#include "layers_kms.h"
#include <drm_fourcc.h>
#include "drm_grab_parts.h"

/* ========================================================================= */
/* Multi-plane scanout (0.6.0)                                               */
/* ========================================================================= */

/* Minimum bytes per pixel of plane 0 of a layer, for the stride-covers-width
 * bound on input that crossed a process boundary. Unlike format_min_bpp below it
 * knows the YUV and 16-bit layouts an overlay plane can carry, so it does not
 * reject a real video plane. Unknown fourccs stay at 4. */
uint32_t drmtap_layer_min_bpp(uint32_t fourcc) {
    switch (fourcc) {
    case DRM_FORMAT_NV12: case DRM_FORMAT_NV21: case DRM_FORMAT_NV16:
    case DRM_FORMAT_NV61: case DRM_FORMAT_NV24: case DRM_FORMAT_NV42:
    case DRM_FORMAT_YUV420: case DRM_FORMAT_YVU420: case DRM_FORMAT_YUV422:
    case DRM_FORMAT_YVU422: case DRM_FORMAT_YUV444: case DRM_FORMAT_YVU444:
        return 1;
    case DRM_FORMAT_RGB888: case DRM_FORMAT_BGR888:
        return 3;
    case DRM_FORMAT_P010: case DRM_FORMAT_P012: case DRM_FORMAT_P016:
    case DRM_FORMAT_YUYV: case DRM_FORMAT_YVYU: case DRM_FORMAT_UYVY:
    case DRM_FORMAT_VYUY: case DRM_FORMAT_RGB565: case DRM_FORMAT_BGR565:
        return 2;
    case 0x38345258u: case 0x38345241u: case 0x38344258u: case 0x38344241u: /* XR48.. */
    case 0x48345258u: case 0x48345241u: case 0x48344258u: case 0x48344241u: /* XR4H.. */
        return 8;
    default:
        return 4;
    }
}

/* Rows of plane p of a known YUV layout of `height` rows, so a chroma plane is
 * bounded by its whole extent and not only by one row: since 0.6.0 a packet can
 * put it in an fd of its own, and the GPU import reads all of it. 0 for a layout
 * this does not know (a compression/clear-colour aux plane, whose extent is a
 * format-specific fraction): the caller then keeps the one-row bound. */
static uint32_t layer_plane_rows(uint32_t fourcc, uint32_t p, uint32_t height) {
    uint32_t half = (height + 1) / 2;
    switch (fourcc) {
    case DRM_FORMAT_NV12: case DRM_FORMAT_NV21:
    case DRM_FORMAT_P010: case DRM_FORMAT_P012: case DRM_FORMAT_P016:
        return p == 1 ? half : 0;
    case DRM_FORMAT_YUV420: case DRM_FORMAT_YVU420:
        return (p == 1 || p == 2) ? half : 0;
    case DRM_FORMAT_NV16: case DRM_FORMAT_NV61: case DRM_FORMAT_NV24: case DRM_FORMAT_NV42:
        return p == 1 ? height : 0;
    case DRM_FORMAT_YUV422: case DRM_FORMAT_YVU422:
    case DRM_FORMAT_YUV444: case DRM_FORMAT_YVU444:
        return (p == 1 || p == 2) ? height : 0;
    default:
        return 0;
    }
}

/* The narrowest row of plane p >= 1 of a known YUV layout `width` pixels wide, in
 * bytes; 1 for any other plane (a compression or clear-colour aux plane, whose
 * width is format-specific): a used plane has at least one byte per row. */
static uint32_t layer_plane_min_pitch(uint32_t fourcc, uint32_t p, uint32_t width) {
    uint64_t half = ((uint64_t)width + 1) / 2;
    uint64_t v = 1;
    switch (fourcc) {
    case DRM_FORMAT_NV12: case DRM_FORMAT_NV21: case DRM_FORMAT_NV16: case DRM_FORMAT_NV61:
        v = p == 1 ? half * 2 : 1;
        break;
    case DRM_FORMAT_NV24: case DRM_FORMAT_NV42:
        v = p == 1 ? (uint64_t)width * 2 : 1;
        break;
    case DRM_FORMAT_P010: case DRM_FORMAT_P012: case DRM_FORMAT_P016:
        v = p == 1 ? half * 4 : 1;
        break;
    case DRM_FORMAT_YUV420: case DRM_FORMAT_YVU420: case DRM_FORMAT_YUV422: case DRM_FORMAT_YVU422:
        v = (p == 1 || p == 2) ? half : 1;
        break;
    case DRM_FORMAT_YUV444: case DRM_FORMAT_YVU444:
        v = (p == 1 || p == 2) ? width : 1;
        break;
    default:
        break;
    }
    return v > 0xffffffffu ? 0xffffffffu : (uint32_t)v;
}

/* The size of each fd of set, which must be a DMA-BUF. */
static int layer_fd_sizes(drmtap_ctx *ctx, const drmtap_layer_set *set, off_t *size) {
    for (uint32_t idx = 0; idx < set->nfds; idx++) {
        int fd = set->fds[idx];
        if (fd < 0 || drmtap_dmabuf_sync_start(fd) != 0) {
            drmtap_set_error(ctx, "layers: fd %u is not a dma-buf", idx);
            return -EINVAL;
        }
        off_t sz = lseek(fd, 0, SEEK_END);
        if (sz <= 0) {
            struct stat st;
            if (fstat(fd, &st) == 0) {
                sz = st.st_size;
            }
        }
        drmtap_dmabuf_sync_end(fd);
        if (sz <= 0) {
            drmtap_set_error(ctx, "layers: the size of dma-buf %u is unknown", idx);
            return -EINVAL;
        }
        size[idx] = sz;
    }
    return 0;
}

/* Layer idx of set against the sizes of its fds: strides and the extent of each plane. */
static int validate_layer(drmtap_ctx *ctx, const drmtap_layer_set *set, uint32_t idx,
                          const off_t *size) {
    const drmtap_layer *l = &set->layers[idx];
    if ((uint64_t)l->fb_width * drmtap_layer_min_bpp(l->format) > l->pitches[0]) {
        drmtap_set_error(ctx, "layers: layer %u stride %u too small for width %u "
                         "(fourcc %s)", idx, l->pitches[0], l->fb_width,
                         drmtap_fourcc_str(l->format, (char[11]){0}));
        return -EINVAL;
    }
    for (uint32_t p = 0; p < l->num_planes && p < 4; p++) {
        if (p > 0 && l->pitches[p] < layer_plane_min_pitch(l->format, p, l->fb_width)) {
            drmtap_set_error(ctx, "layers: layer %u plane %u stride %u too small for "
                             "width %u (fourcc %s)", idx, p, l->pitches[p], l->fb_width,
                             drmtap_fourcc_str(l->format, (char[11]){0}));
            return -EINVAL;
        }
        uint32_t rows = (p == 0) ? l->fb_height
                                 : layer_plane_rows(l->format, p, l->fb_height);
        if (rows == 0) {
            rows = 1;
        }
        uint64_t need = (uint64_t)l->offsets[p] +
                        (p == 0 ? drmtap_plane_bytes(l->modifier, l->pitches[p], rows)
                                : (uint64_t)l->pitches[p] * rows);
        if (l->fd_index[p] >= set->nfds || need > (uint64_t)size[l->fd_index[p]]) {
            drmtap_set_error(ctx, "layers: layer %u plane %u exceeds its dma-buf "
                             "(need %llu bytes)", idx, p, (unsigned long long)need);
            return -EINVAL;
        }
    }
    return 0;
}

/* The fds of a set that crossed a process boundary (a packet, or the helper's
 * reply). Each must be a genuine DMA-BUF -- immutable in size, so the bound cannot
 * be raced by a peer that shrinks it -- and large enough for every plane that
 * indexes it, each plane against the size of its OWN fd (lseek): plane 0 needs
 * offset + pitch * height, a chroma plane of a known YUV layout offset + pitch *
 * its rows, and any other auxiliary plane (CCS, clear colour) at least offset +
 * one row, the rule drmtap_convert_dmabuf applies. Runs before any import or mmap. */
int drmtap_validate_layer_fds(drmtap_ctx *ctx, const drmtap_layer_set *s) {
    off_t size[DRMTAP_LAYERS_MAX_FDS];
    if (s->nfds == 0 || s->nfds > DRMTAP_LAYERS_MAX_FDS) {
        drmtap_set_error(ctx, "layers: %u fds", s->nfds);
        return -EINVAL;
    }
    int ret = layer_fd_sizes(ctx, s, size);
    if (ret != 0) {
        return ret;
    }
    for (uint32_t i = 0; i < s->count; i++) {
        ret = validate_layer(ctx, s, i, size);
        if (ret != 0) {
            return ret;
        }
    }
    return 0;
}

/* Whether the CPU can compose every layer of set, and the bytes to map from each fd
 * (need[] starts zeroed). -ENOTSUP when a layer needs the GPU. */
static int cpu_compose_plan(drmtap_ctx *ctx, const drmtap_layer_set *set, size_t *need) {
    int invalid_is_linear = !drmtap_gpu_egl_available(ctx);
    for (uint32_t idx = 0; idx < set->count; idx++) {
        const drmtap_layer *l = &set->layers[idx];
        if (!drmtap_compose_cpu_supported(l, invalid_is_linear)) {
            drmtap_set_error(ctx, "layer %u (fourcc %s, modifier 0x%llx, rotation 0x%x) "
                             "needs the GPU to compose and the EGL backend is unavailable "
                             "or failed", idx, drmtap_fourcc_str(l->format, (char[11]){0}),
                             (unsigned long long)l->modifier, l->rotation);
            return -ENOTSUP;
        }
    }
    for (uint32_t idx = 0; idx < set->count; idx++) {
        const drmtap_layer *l = &set->layers[idx];
        /* The CPU compose reads rows as 32-bit words. */
        if ((l->offsets[0] | l->pitches[0]) & 3u) {
            drmtap_set_error(ctx, "layers: layer %u offset %u or pitch %u is not "
                             "4-byte aligned", idx, l->offsets[0], l->pitches[0]);
            return -EINVAL;
        }
        size_t n = (size_t)l->offsets[0] + (size_t)l->pitches[0] * l->fb_height;
        if (n > need[l->fd_index[0]]) {
            need[l->fd_index[0]] = n;
        }
    }
    return 0;
}

/* CPU composition of linear RGB layers: map each fd once (read-only, inside a
 * DMA-BUF sync), compose, unmap. -ENOTSUP when a layer needs the GPU. */
static int compose_layers_cpu(drmtap_ctx *ctx, const drmtap_layer_set *s, void **out_data) {
    size_t need[DRMTAP_LAYERS_MAX_FDS] = {0};
    int ret = cpu_compose_plan(ctx, s, need);
    if (ret != 0) {
        return ret;
    }
    void *map[DRMTAP_LAYERS_MAX_FDS];
    int synced[DRMTAP_LAYERS_MAX_FDS] = {0};
    for (uint32_t i = 0; i < DRMTAP_LAYERS_MAX_FDS; i++) {
        map[i] = MAP_FAILED;
    }
    const uint8_t *bases[DRMTAP_MAX_LAYERS];
    for (uint32_t f = 0; f < s->nfds && f < DRMTAP_LAYERS_MAX_FDS; f++) {
        if (need[f] == 0) {
            continue;
        }
        synced[f] = (drmtap_dmabuf_sync_start(s->fds[f]) == 0);
        map[f] = mmap(NULL, need[f], PROT_READ, MAP_SHARED, s->fds[f], 0);
        if (map[f] == MAP_FAILED) {
            ret = errno ? -errno : -EIO;
            drmtap_set_error(ctx, "layers: mmap of %zu bytes failed: %s", need[f],
                             strerror(-ret));
            goto out;
        }
    }
    for (uint32_t i = 0; i < s->count; i++) {
        bases[i] = (const uint8_t *)map[s->layers[i].fd_index[0]] + s->layers[i].offsets[0];
    }
    void *out = NULL;
    ret = drmtap_ensure_out(ctx, (size_t)s->crtc_w * s->crtc_h * 4u, &out);
    if (ret != 0) {
        goto out;
    }
    ret = drmtap_compose_cpu(s->layers, s->count, bases, s->crtc_w, s->crtc_h, out,
                             s->crtc_w * 4u);
    if (ret == 0) {
        *out_data = out;
        drmtap_debug_log(ctx, "cpu: composed %u layers into %ux%u", s->count, s->crtc_w,
                         s->crtc_h);
    }
out:
    for (uint32_t f = 0; f < DRMTAP_LAYERS_MAX_FDS; f++) {
        if (map[f] != MAP_FAILED) {
            munmap(map[f], need[f]);
        }
        if (synced[f]) {
            drmtap_dmabuf_sync_end(s->fds[f]);
        }
    }
    return ret;
}

/* Turn a set of layers (fds attached) into one CRTC-sized XRGB8888 frame: EGL
 * first, then the CPU for layers it can read. -ENOTSUP when neither can. */
int drmtap_compose_layers(drmtap_ctx *ctx, const drmtap_layer_set *s,
                          drmtap_frame_info *frame) {
    int dim = drmtap_validate_fb_dims(s->crtc_w, s->crtc_h);
    if (dim != 0) {
        drmtap_set_error(ctx, "layers: CRTC size %ux%u rejected", s->crtc_w, s->crtc_h);
        return dim;
    }
    void *out = NULL;
    size_t sz = 0;
    int ret = -ENOTSUP;
    if (drmtap_gpu_egl_available(ctx)) {
        ret = drmtap_gpu_egl_compose(ctx, s, &out, &sz);
        if (ret == -ENOSPC) {
            return ret;
        }
        if (ret != 0) {
            drmtap_debug_log(ctx, "compose: EGL failed (%d), trying the CPU", ret);
        }
    }
    if (ret != 0) {
        ret = compose_layers_cpu(ctx, s, &out);
        if (ret != 0) {
            return ret;
        }
    }
    memset(frame, 0, sizeof(*frame));
    frame->data = out;
    frame->dma_buf_fd = -1;
    frame->width = s->crtc_w;
    frame->height = s->crtc_h;
    frame->stride = s->crtc_w * 4u;
    frame->format = DRM_FORMAT_XRGB8888;
    frame->modifier = DRM_FORMAT_MOD_LINEAR;
    int pi = drmtap_layers_primary(s);
    frame->fb_id = s->layers[pi >= 0 ? pi : 0].fb_id;
    return 0;
}

/* The layers from the helper (CMD_GRAB_LAYERS), decoded and checked like any
 * other packet that crossed a process boundary. Takes over the received fds. */
int drmtap_helper_layers(drmtap_ctx *ctx, drmtap_layer_set *s) {
    uint8_t buf[DRMTAP_PKT_MAX_LEN];
    size_t len = 0;
    int fds[DRMTAP_LAYERS_MAX_FDS];
    uint32_t nfds = 0;
    int r = drmtap_helper_grab_layers(ctx, buf, sizeof(buf), &len, fds,
                                      DRMTAP_LAYERS_MAX_FDS, &nfds);
    if (r < 0) {
        return r;
    }
    r = drmtap_packet_decode(buf, len, nfds, s);
    if (r < 0) {
        for (uint32_t i = 0; i < nfds; i++) {
            close(fds[i]);
        }
        drmtap_set_error(ctx, "helper sent a malformed layer packet (%d)", r);
        return -EPROTO;
    }
    for (uint32_t i = 0; i < nfds; i++) {
        s->fds[i] = fds[i];
    }
    r = drmtap_validate_layer_fds(ctx, s);
    if (r < 0) {
        drmtap_layers_close_fds(s);
        return r;
    }
    ctx->cur_hdr_eotf = s->hdr_eotf;
    ctx->cur_hdr_max_nits = s->hdr_max_nits;
    /* CMD_GRAB_LAYERS does not carry a CRTC GAMMA_LUT on the wire; read it
     * from our own DRM fd (unprivileged KMS read) so any 0.6.0+ helper gets
     * the LUT without extending the helper protocol. */
    drmtap_read_crtc_gamma_lut(ctx, ctx->crtc_id);
    s->has_gamma_lut = ctx->cur_has_gamma_lut;
    if (s->has_gamma_lut) {
        memcpy(s->gamma_lut, ctx->cur_gamma_lut, sizeof(s->gamma_lut));
    }
    return 0;
}

/* grab_desc after a long underlay, through the helper. CMD_GRAB answers for the
 * primary plane, which in an underlay is the window, so the covering layer comes
 * from CMD_GRAB_LAYERS, with its own buffer and its own layout staged in ctx->fb2_*.
 * When that is not possible the answer stays -EAGAIN, as during the first
 * DRMTAP_UNDERLAY_EAGAIN_MS: a descriptor never pairs one plane's metadata with the
 * buffer of another plane. */
int drmtap_helper_cover_layer(drmtap_ctx *ctx, uint32_t plane_id, helper_grab_result_t *res) {
    drmtap_layer_set s;
    int r = drmtap_helper_layers(ctx, &s);
    if (r < 0) {
        drmtap_set_error(ctx, "crtc %u: underlay, and the helper could not export the "
                         "covering plane %u (%s). Keep the previous frame, or capture "
                         "with drmtap_grab_packet()", ctx->crtc_id, plane_id, strerror(-r));
        return -EAGAIN;
    }
    const drmtap_layer *l = NULL;
    for (uint32_t i = 0; i < s.count; i++) {
        if (s.layers[i].plane_id == plane_id) {
            l = &s.layers[i];
        }
    }
    if (l && !drmtap_layer_covers(l, s.crtc_w, s.crtc_h)) {
        l = NULL;   /* the helper read a newer commit: that plane no longer covers */
    }
    int one_fd = l != NULL;
    for (uint32_t p = 1; l && p < l->num_planes; p++) {
        one_fd = one_fd && l->fd_index[p] == l->fd_index[0];
    }
    int fd = (l && one_fd) ? fcntl(s.fds[l->fd_index[0]], F_DUPFD_CLOEXEC, 0) : -1;
    if (fd < 0) {
        drmtap_layers_close_fds(&s);
        drmtap_set_error(ctx, "crtc %u: underlay, and the helper's planes do not give the "
                         "covering plane %u as one buffer (%s). Keep the previous frame, "
                         "or capture with drmtap_grab_packet()", ctx->crtc_id, plane_id,
                         !l ? "it no longer covers the CRTC"
                            : !one_fd ? "its planes span buffers" : strerror(errno));
        return -EAGAIN;
    }
    memset(res, 0, sizeof(*res));
    res->dmabuf_fd = fd;
    res->wire.width = l->fb_width;
    res->wire.height = l->fb_height;
    res->wire.stride = l->pitches[0];
    res->wire.format = l->format;
    res->wire.modifier = l->modifier;
    res->wire.fb_id = l->fb_id;
    res->wire.flags = HELPER_FLAG_HAS_DMABUF;
    res->wire.hdr_eotf = s.hdr_eotf;
    res->wire.hdr_max_nits = s.hdr_max_nits;
    ctx->fb2_num_planes = (int)l->num_planes;
    ctx->fb2_fb_id = l->fb_id;
    for (uint32_t p = 0; p < 4; p++) {
        ctx->fb2_pitches[p] = p < l->num_planes ? l->pitches[p] : 0;
        ctx->fb2_offsets[p] = p < l->num_planes ? l->offsets[p] : 0;
    }
    /* the crop rect of the buffer the helper sent, not of our earlier read */
    drmtap_layer_plane_rect(l, &ctx->sw_override);
    drmtap_layers_close_fds(&s);
    return 0;
}

/* The helper read its own framebuffer, which is a newer one when the compositor
 * flipped since our GetFB2: stage the layout of the fb it actually sent. Only a
 * flip of the same buffer chain (same size, format and modifier) is taken; any
 * other fb is another plane's buffer, and that frame is skipped. */
int drmtap_helper_restage_fb(drmtap_ctx *ctx, const drmModeFB2 *asked, uint32_t fb_id) {
    drmModeFB2 *f = drmModeGetFB2(ctx->drm_fd, fb_id);
    if (!f) {
        drmtap_set_error(ctx, "the helper sent fb %u, which is already gone: frame "
                         "skipped", fb_id);
        return -EAGAIN;
    }
    if (f->width != asked->width || f->height != asked->height ||
        f->pixel_format != asked->pixel_format || f->modifier != asked->modifier) {
        drmtap_set_error(ctx, "the helper sent fb %u (%ux%u %s), not a flip of the "
                         "fb %u asked for (%ux%u %s): frame skipped", fb_id, f->width,
                         f->height, drmtap_fourcc_str(f->pixel_format, (char[11]){0}), asked->fb_id,
                         asked->width, asked->height, drmtap_fourcc_str(asked->pixel_format, (char[11]){0}));
        for (int p = 0; p < 4; p++) {
            int seen = 0;
            for (int q = 0; q < p; q++) {
                seen = seen || f->handles[q] == f->handles[p];
            }
            if (f->handles[p] && !seen) {
                drmtap_gem_close(ctx, f->handles[p]);
            }
        }
        drmModeFreeFB2(f);
        return -EAGAIN;
    }
    ctx->fb2_num_planes = 0;
    ctx->fb2_fb_id = fb_id;
    for (int p = 0; p < 4; p++) {
        ctx->fb2_pitches[p] = f->pitches[p];
        ctx->fb2_offsets[p] = f->offsets[p];
        if (f->handles[p] || f->pitches[p]) {
            ctx->fb2_num_planes = p + 1;
        }
    }
    uint32_t closed[4] = {0, 0, 0, 0};
    for (int p = 0; p < 4; p++) {
        uint32_t h = f->handles[p];
        int seen = 0;
        for (int q = 0; q < p; q++) {
            seen = seen || closed[q] == h;
        }
        if (h && !seen) {
            drmtap_gem_close(ctx, h);
        }
        closed[p] = h;
    }
    drmModeFreeFB2(f);
    return 0;
}

/* Capture every lit layer and compose them, for the in-process consumers. Exports
 * the buffers itself with CAP_SYS_ADMIN; otherwise asks the helper when
 * allow_helper. -E2BIG: more lit planes than a frame carries. */
int drmtap_grab_composed(drmtap_ctx *ctx, drmtap_frame_info *frame, int allow_helper) {
    drmtap_layer_set s;
    int retried = 0;
    int n = drmtap_kms_capture_layers(ctx->drm_fd, &ctx->layer_cache, ctx->crtc_id, &s,
                                      &retried);
    if (n == -EACCES) {
        if (!allow_helper) {
            return -EACCES;
        }
        int r = drmtap_helper_layers(ctx, &s);
        if (r < 0) {
            return r;
        }
    } else if (n < 0) {
        drmtap_set_error(ctx, "reading the planes of crtc %u: %s", ctx->crtc_id,
                         strerror(-n));
        return n;
    } else if (n == 0) {
        drmtap_set_error(ctx, "No active plane found for capture");
        return -ENODEV;
    } else if (s.lit > s.count) {
        return -E2BIG;
    } else {
        int r = drmtap_kms_crtc_size(ctx->drm_fd, ctx->crtc_id, &s.crtc_w, &s.crtc_h);
        if (r < 0) {
            drmtap_layers_close_fds(&s);
            drmtap_set_error(ctx, "crtc %u has no mode to compose into", ctx->crtc_id);
            return r;
        }
        s.hdr_eotf = ctx->cur_hdr_eotf;
        s.hdr_max_nits = ctx->cur_hdr_max_nits;
        s.has_gamma_lut = ctx->cur_has_gamma_lut;
        if (s.has_gamma_lut) {
            memcpy(s.gamma_lut, ctx->cur_gamma_lut, sizeof(s.gamma_lut));
        }
    }
    if (retried) {
        drmtap_debug_log(ctx, "layers: a plane flipped during the export; read them again");
    }
    int ret = drmtap_compose_layers(ctx, &s, frame);
    if (ret == 0) {
        int pi = drmtap_layers_primary(&s);
        ctx->grab_plane_id = s.layers[pi >= 0 ? pi : 0].plane_id;
        ctx->last_frame_composed = 1;
    }
    drmtap_layers_close_fds(&s);
    return ret;
}
