/*
 * libdrmtap — DRM/KMS screen capture library for Linux
 * https://github.com/fxd0h/libdrmtap
 *
 * Copyright (c) 2026 Mariano Abad <weimaraner@gmail.com>
 * SPDX-License-Identifier: MIT
 */

/**
 * @file gpu_intel.c
 * @brief Intel driver match and the GTT read of a bit-6 swizzled buffer
 *
 * X/Y-tiled Intel scanouts are detiled on the CPU by drmtap_deswizzle() or on
 * the GPU by the EGL path; CCS and Tile4 need EGL (drm_grab.c). What lives here
 * is the i915/xe match and the GTT mapping that old Intel needs when the
 * memory controller swizzles address bit 6 of a tiled buffer.
 */

#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <stdint.h>
#include <stdatomic.h>
#include <sys/mman.h>
#include <xf86drm.h>
/* i915_drm.h has a zero-size array further down, which -Wpedantic rejects. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#include <i915_drm.h>
#pragma GCC diagnostic pop

#include "drmtap_internal.h"
#include "drmtap.h"


/* ========================================================================= */
/* Backend API                                                               */
/* ========================================================================= */

int drmtap_gpu_intel_match(const char *driver) {
    if (!driver) {
        return 0;
    }
    return (strcmp(driver, "i915") == 0 || strcmp(driver, "xe") == 0);
}

/* On i915 up to gen7 the memory controller can swap address bit 6 of a tiled
 * buffer depending on how the memory channels are populated. On gen3/gen4 with
 * unequal channels ("L-shaped" memory) the swap differs page by page, so the
 * kernel reports it as none and only phys_swizzle_mode says unknown (see
 * detect_bit_6_swizzle in the kernel's intel_ggtt_fencing.c). The CPU detile
 * does not undo the swap, so its output is garbage with no error. A GTT mapping
 * reads through a fence, which detiles and unswizzles in hardware, so the bytes
 * come out linear.
 */
/* Logged once per process, from any thread. */
static atomic_int g_no_tiling_logged;

int drmtap_intel_bo_swizzled(drmtap_ctx *ctx, int drm_fd, uint32_t handle) {
    if (drm_fd < 0 || handle == 0) {
        return 0;
    }
    struct drm_i915_gem_get_tiling gt;
    memset(&gt, 0, sizeof(gt));
    gt.handle = handle;
    if (drmIoctl(drm_fd, DRM_IOCTL_I915_GEM_GET_TILING, &gt) != 0) {
        if (atomic_exchange(&g_no_tiling_logged, 1) == 0) {
            drmtap_debug_log(ctx, "intel: GET_TILING unsupported (%s), no swizzle check",
                             strerror(errno));
        }
        return 0;   /* no fences (xe, i915 without an aperture): nothing is swizzled */
    }
    if (gt.tiling_mode == I915_TILING_NONE ||
        (gt.swizzle_mode == I915_BIT_6_SWIZZLE_NONE &&
         gt.phys_swizzle_mode == I915_BIT_6_SWIZZLE_NONE)) {
        return 0;
    }
    drmtap_debug_log(ctx, "intel: tiling %u, bit-6 swizzle %u (phys %u)",
                     gt.tiling_mode, gt.swizzle_mode, gt.phys_swizzle_mode);
    return 1;
}

int drmtap_intel_gtt_wanted(int (*swizzled)(const void *), int (*egl_available)(const void *),
                            const void *arg) {
    /* GET_TILING first: the EGL probe loads libEGL and the GPU driver into this
     * process, and a buffer that is not swizzled never needs the GTT read. */
    if (!swizzled(arg)) {
        return 0;
    }
    return !egl_available(arg);
}

int drmtap_intel_gtt_map(drmtap_ctx *ctx, int drm_fd, uint32_t handle,
                         size_t len, void **out, size_t *map_len) {
    *out = NULL;
    *map_len = 0;
    if (drm_fd < 0 || handle == 0 || len == 0) {
        return 0;
    }
    /* A GTT fault on a snooped (cached) object is a SIGBUS, and the buffer may come
     * from an untrusted peer. A scanout is always uncached, so require that. */
    struct drm_i915_gem_caching gc;
    memset(&gc, 0, sizeof(gc));
    gc.handle = handle;
    if (drmIoctl(drm_fd, DRM_IOCTL_I915_GEM_GET_CACHING, &gc) != 0 ||
        gc.caching != I915_CACHING_NONE) {
        drmtap_set_error(ctx, "intel: bit-6 swizzled tiled buffer that is not uncached "
                         "(caching %u); refusing a GTT read and a CPU detile", gc.caching);
        return -ENOTSUP;
    }
    struct drm_i915_gem_mmap_gtt mg;
    memset(&mg, 0, sizeof(mg));
    mg.handle = handle;
    if (drmIoctl(drm_fd, DRM_IOCTL_I915_GEM_MMAP_GTT, &mg) != 0) {
        int e = errno;
        drmtap_set_error(ctx, "intel: bit-6 swizzled tiled scanout and the GTT mapping "
                         "failed: %s; a CPU detile would be garbage", strerror(e));
        return e ? -e : -EIO;
    }
    void *p = mmap(NULL, len, PROT_READ, MAP_SHARED, drm_fd, (off_t)mg.offset);
    if (p == MAP_FAILED) {
        int e = errno;
        drmtap_set_error(ctx, "intel: GTT mmap of a bit-6 swizzled scanout failed: %s",
                         strerror(e));
        return e ? -e : -EIO;
    }
    /* Wait for rendering and flush CPU writes before reading, as libdrm_intel's
     * map_gtt does; a GTT fault alone does neither. */
    struct drm_i915_gem_set_domain sd;
    memset(&sd, 0, sizeof(sd));
    sd.handle = handle;
    sd.read_domains = I915_GEM_DOMAIN_GTT;
    if (drmIoctl(drm_fd, DRM_IOCTL_I915_GEM_SET_DOMAIN, &sd) != 0) {
        int e = errno;
        munmap(p, len);
        drmtap_set_error(ctx, "intel: SET_DOMAIN(GTT) on a bit-6 swizzled scanout failed: %s",
                         strerror(e));
        return e ? -e : -EIO;
    }
    *out = p;
    *map_len = len;
    return 1;
}

/* Returns 1 with *out mapped (linear, munmap(*out, *map_len) when done), 0 when
 * the buffer needs nothing special (no fences on this GPU, linear, or no
 * swizzle), or a negative errno with an error set when it is swizzled and the
 * GTT mapping cannot be used. */
int drmtap_intel_gtt_map_if_swizzled(drmtap_ctx *ctx, int drm_fd, uint32_t handle,
                                     size_t len, void **out, size_t *map_len) {
    *out = NULL;
    *map_len = 0;
    if (len == 0 || drmtap_intel_bo_swizzled(ctx, drm_fd, handle) != 1) {
        return 0;
    }
    return drmtap_intel_gtt_map(ctx, drm_fd, handle, len, out, map_len);
}
