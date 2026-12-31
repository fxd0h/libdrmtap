/*
 * libdrmtap — DRM/KMS screen capture library for Linux
 * https://github.com/fxd0h/libdrmtap
 *
 * Copyright (c) 2026 Mariano Abad <weimaraner@gmail.com>
 * SPDX-License-Identifier: MIT
 */

/**
 * @file test_eglrefuse.c
 * @brief Integration test — the software Mesa refusal holds past the display table
 *
 * egl_init() refuses llvmpipe and softpipe of Mesa before 23.1. The per-device
 * display table remembers that for four device paths; a fifth path must still
 * answer "no EGL" after its first convert. The same card is opened through five
 * spellings of its path, so the table fills without a second GPU.
 *
 * Requires: DRM_DEVICE, a lit display and root (grab_desc). Skips on any system
 * where the refusal does not happen.
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "drmtap.h"
#include "drmtap_internal.h"

#define TEST_ASSERT(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL: %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

#define PATHS 5

int main(void) {
    printf("Running EGL refusal tests...\n");
    const char *dev = getenv("DRM_DEVICE");
    if (!dev || !dev[0]) {
        dev = "/dev/dri/card0";
    }
    const char *name = strrchr(dev, '/');
    if (!name || strlen(dev) > 200) {
        printf("  SKIP: DRM_DEVICE is not a usable path\n");
        return 77;
    }
    name++;
    /* The extra spellings match no EGL device, so they get EGL_DEFAULT_DISPLAY;
     * without a windowing system that needs the surfaceless platform. */
    setenv("EGL_PLATFORM", "surfaceless", 0);

    drmtap_config cfg = {0};
    cfg.device_path = dev;
    drmtap_ctx *grab = drmtap_open(&cfg);
    if (!grab) {
        printf("  SKIP: cannot open %s\n", dev);
        return 77;
    }
    drmtap_dmabuf_desc desc;
    drmtap_frame_info frame;
    int r = drmtap_grab_desc(grab, &desc, &frame);
    for (int tries = 0; r == -EAGAIN && tries < 300; tries++) {
        usleep(10000);
        r = drmtap_grab_desc(grab, &desc, &frame);
    }
    if (r != 0) {
        printf("  SKIP: grab_desc failed (%d), needs root and a lit display\n", r);
        drmtap_close(grab);
        return 77;
    }

    char paths[PATHS][300];
    drmtap_ctx *conv[PATHS];
    int before[PATHS], after[PATHS], ret[PATHS];
    for (int k = 0; k < PATHS; k++) {
        /* "/dev/dri/card0", "/dev/dri/./card0", "/dev/dri/././card0", ... */
        int n = snprintf(paths[k], sizeof(paths[k]), "%.*s", (int)(name - dev), dev);
        for (int i = 0; i < k; i++) {
            n += snprintf(paths[k] + n, sizeof(paths[k]) - (size_t)n, "./");
        }
        snprintf(paths[k] + n, sizeof(paths[k]) - (size_t)n, "%s", name);
        cfg.device_path = paths[k];
        conv[k] = drmtap_open(&cfg);
        TEST_ASSERT(conv[k] != NULL);
        before[k] = drmtap_gpu_egl_available(conv[k]);
        drmtap_frame_info out;
        memset(&out, 0, sizeof(out));
        ret[k] = drmtap_convert_dmabuf(conv[k], &desc, &out);
        after[k] = drmtap_gpu_egl_available(conv[k]);
        printf("  %s: egl before %d, convert %d, egl after %d\n", paths[k], before[k],
               ret[k], after[k]);
    }

    int code = 0;
    if (!(before[0] == 1 && after[0] == 0)) {
        printf("  SKIP: EGL is not refused here\n");
        code = 77;
    } else if (before[PATHS - 1] != 1) {
        printf("  SKIP: the fifth path got no EGL display\n");
        code = 77;
    } else {
        TEST_ASSERT(ret[PATHS - 1] == 0);   /* the CPU path converted the frame */
        TEST_ASSERT(after[PATHS - 1] == 0); /* and the refusal stuck past the table */
        printf("  PASS: the refusal holds for a path past the display table\n");
    }

    for (int k = PATHS - 1; k >= 0; k--) {
        drmtap_close(conv[k]);
    }
    drmtap_frame_release(grab, &frame); /* also closes desc.dma_buf_fd, its alias */
    drmtap_close(grab);
    return code;
}
