/*
 * libdrmtap — DRM/KMS screen capture library for Linux
 * https://github.com/fxd0h/libdrmtap
 *
 * Copyright (c) 2026 Mariano Abad <weimaraner@gmail.com>
 * SPDX-License-Identifier: MIT
 */

/**
 * @file gpu_amd.c
 * @brief AMD driver match
 *
 * A tiled or DCC-compressed AMD scanout is detiled by the EGL path (gpu_egl.c).
 * There is no CPU deswizzle for AMD modifiers: without EGL such a grab fails
 * with -ENOTSUP (drm_grab.c). A linear scanout needs nothing.
 */

#include <string.h>

#include "drmtap_internal.h"
#include "drmtap.h"

/* ========================================================================= */
/* Backend API                                                               */
/* ========================================================================= */

int drmtap_gpu_amd_match(const char *driver) {
    if (!driver) {
        return 0;
    }
    return (strcmp(driver, "amdgpu") == 0 || strcmp(driver, "radeon") == 0);
}
