/*
 * libdrmtap — DRM/KMS screen capture library for Linux
 * https://github.com/fxd0h/libdrmtap
 *
 * Copyright (c) 2026 Mariano Abad <weimaraner@gmail.com>
 * SPDX-License-Identifier: MIT
 */

/**
 * @file gpu_nvidia.c
 * @brief Nvidia driver match
 *
 * Nvidia block-linear scanouts are detiled by the EGL path (gpu_egl.c). There
 * is no CPU decoder for them: without EGL such a grab fails with -ENOTSUP.
 */

#include <string.h>

#include "drmtap_internal.h"
#include "drmtap.h"

/* ========================================================================= */
/* Backend API                                                               */
/* ========================================================================= */

int drmtap_gpu_nvidia_match(const char *driver) {
    if (!driver) {
        return 0;
    }
    return (strcmp(driver, "nvidia-drm") == 0 ||
            strcmp(driver, "nvidia") == 0 ||
            strcmp(driver, "nouveau") == 0);
}
