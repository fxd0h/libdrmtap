/*
 * libdrmtap — DRM/KMS screen capture library for Linux
 * https://github.com/fxd0h/libdrmtap
 *
 * Copyright (c) 2026 Mariano Abad <weimaraner@gmail.com>
 * SPDX-License-Identifier: MIT
 */

/**
 * @file test_capture.c
 * @brief Integration test — capture a frame from vkms or real GPU
 *
 * Requires: DRM_DEVICE env var and an active display/compositor.
 * Without CAP_SYS_ADMIN, grab will return -EACCES (expected).
 * With sudo/CAP_SYS_ADMIN, grab should succeed and return frame data.
 */

#include <stdio.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <sys/wait.h>
#include <drm_fourcc.h>

#include "drmtap.h"
#include "layers.h"

#define TEST_ASSERT(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL: %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

static void test_grab_null_safety(void) {
    drmtap_frame_info frame = {0};
    TEST_ASSERT(drmtap_grab(NULL, &frame) == -EINVAL);
    TEST_ASSERT(drmtap_grab_mapped(NULL, &frame) == -EINVAL);

    drmtap_ctx *ctx = drmtap_open(NULL);
    TEST_ASSERT(ctx != NULL);
    TEST_ASSERT(drmtap_grab(ctx, NULL) == -EINVAL);
    TEST_ASSERT(drmtap_grab_mapped(ctx, NULL) == -EINVAL);
    drmtap_close(ctx);

    printf("  PASS: grab NULL safety\n");
}

static void test_frame_release_null_safety(void) {
    drmtap_frame_release(NULL, NULL);   /* must not crash */

    drmtap_frame_info frame = {0};
    drmtap_frame_release(NULL, &frame); /* must not crash */

    printf("  PASS: frame_release NULL safety\n");
}

static void test_grab_real_capture(void) {
    /* Open the DRM device */
    drmtap_config cfg = {0};
    cfg.debug = 1;
    drmtap_ctx *ctx = drmtap_open(&cfg);
    TEST_ASSERT(ctx != NULL);

    const char *driver = drmtap_gpu_driver(ctx);
    printf("  driver: %s\n", driver ? driver : "unknown");

    /* List displays first */
    drmtap_display displays[4];
    int n = drmtap_list_displays(ctx, displays, 4);
    printf("  displays: %d\n", n);

    if (n <= 0) {
        printf("  SKIP: no active displays, cannot test capture\n");
        drmtap_close(ctx);
        return;
    }

    printf("  capturing from: %s (%ux%u)\n",
           displays[0].name, displays[0].width, displays[0].height);

    /* Try zero-copy grab */
    drmtap_frame_info frame = {0};
    int ret = drmtap_grab(ctx, &frame);

    if (ret == -EACCES) {
        printf("  PASS: grab returns -EACCES (no CAP_SYS_ADMIN — expected without sudo)\n");
        drmtap_close(ctx);
        return;
    }

    if (ret == -ENODEV) {
        printf("  PASS: grab returns -ENODEV (no active plane — vkms without compositor)\n");
        drmtap_close(ctx);
        return;
    }

    /* If we got here, grab succeeded! */
    TEST_ASSERT(ret == 0);
    printf("  zero-copy grab OK: %ux%u stride=%u fmt=%.4s dma_buf_fd=%d\n",
           frame.width, frame.height, frame.stride,
           (const char *)&frame.format, frame.dma_buf_fd);

    /* The plane rotation is readable right after a grab: either the driver has the
     * property (exactly one ROTATE bit set) or it does not (-ENOTSUP). Anything
     * else means the lookup, not the hardware, is broken. */
    uint32_t rotation = 0;
    int rrc = drmtap_plane_rotation(ctx, &rotation);
    if (rrc == 0) {
        uint32_t rot_bits = rotation & 0xFu;
        TEST_ASSERT(rot_bits != 0 && (rot_bits & (rot_bits - 1)) == 0);
        printf("  plane rotation: 0x%x\n", rotation);
        /* Stable across a second read: the cached property id resolves to the same value. */
        uint32_t again = 0;
        TEST_ASSERT(drmtap_plane_rotation(ctx, &again) == 0);
        TEST_ASSERT(again == rotation);
    } else {
        TEST_ASSERT(rrc == -ENOTSUP);
        printf("  plane rotation: no property on this driver (-ENOTSUP)\n");
        TEST_ASSERT(drmtap_plane_rotation(ctx, &rotation) == -ENOTSUP);
    }
    TEST_ASSERT(drmtap_plane_rotation(NULL, &rotation) == -EINVAL);
    TEST_ASSERT(drmtap_plane_rotation(ctx, NULL) == -EINVAL);

    TEST_ASSERT(frame.width > 0);
    TEST_ASSERT(frame.height > 0);
    TEST_ASSERT(frame.stride > 0);
    /* An fd, or pixels where there is no single buffer to hand out: a screen made
     * of several planes is composed (0.6.0), and the helper pixel path copies. */
    TEST_ASSERT(frame.dma_buf_fd >= 0 || frame.data != NULL);
    if (frame.dma_buf_fd < 0) {
        printf("  zero-copy grab returned pixels (multi-plane frame or helper copy)\n");
    }

    drmtap_frame_release(ctx, &frame);
    printf("  PASS: zero-copy grab + release\n");

    /* Try mapped grab */
    memset(&frame, 0, sizeof(frame));
    ret = drmtap_grab_mapped(ctx, &frame);
    TEST_ASSERT(ret == 0);

    printf("  mapped grab OK: %ux%u data=%p\n",
           frame.width, frame.height, frame.data);

    if (frame.data) {
        /* Verify pixels are not all zero (sanity check) */
        int all_zero = 1;
        uint32_t check_len = frame.stride * 2;  /* first 2 rows */
        const uint8_t *pixels = (const uint8_t *)frame.data;
        for (uint32_t i = 0; i < check_len && all_zero; i++) {
            if (pixels[i] != 0) {
                all_zero = 0;
            }
        }
        printf("  pixel data: %s\n", all_zero ? "all zeros" : "has content ✓");
    }

    drmtap_frame_release(ctx, &frame);
    printf("  PASS: mapped grab + release\n");

    drmtap_close(ctx);
}

static void test_cursor_capture(void) {
    drmtap_config cfg = {0};
    cfg.debug = 1;
    drmtap_ctx *ctx = drmtap_open(&cfg);
    TEST_ASSERT(ctx != NULL);

    /* NULL safety */
    TEST_ASSERT(drmtap_get_cursor(NULL, NULL) == -EINVAL);

    drmtap_cursor_info cursor = {0};
    int ret = drmtap_get_cursor(ctx, &cursor);

    /* No `-ENOENT` arm on purpose: no cursor plane bound is reported as success with
     * `visible = 0`, so accepting -ENOENT here would let a return to that older
     * contract pass this test. */
    TEST_ASSERT(ret != -ENOENT);

    if (ret == -EACCES) {
        printf("  SKIP: cursor capture needs CAP_SYS_ADMIN\n");
        drmtap_close(ctx);
        return;
    }

    TEST_ASSERT(ret == 0);
    printf("  cursor: pos=(%d,%d) hot=(%d,%d) size=%ux%u visible=%d\n",
           cursor.x, cursor.y, cursor.hot_x, cursor.hot_y,
           cursor.width, cursor.height, cursor.visible);

    if (!cursor.visible) {
        /* Valid state: a cursor plane exists but currently has no framebuffer
         * attached. This is normal when the compositor uses a software cursor
         * (composited into the primary plane, so it is already in the captured
         * frame) or when the pointer is on a different CRTC. Not an error. */
        printf("  SKIP: cursor plane has no fb (software cursor or pointer on another CRTC)\n");
        drmtap_cursor_release(ctx, &cursor);
        drmtap_close(ctx);
        return;
    }

    TEST_ASSERT(cursor.width > 0);
    TEST_ASSERT(cursor.height > 0);

    if (cursor.pixels) {
        /* Check that pixel data is not all zero */
        int has_data = 0;
        for (uint32_t i = 0; i < cursor.width * cursor.height; i++) {
            if (cursor.pixels[i] != 0) {
                has_data = 1;
                break;
            }
        }
        printf("  cursor pixels: %s\n", has_data ? "has data ✓" : "all zeros");
    }

    drmtap_cursor_release(ctx, &cursor);
    printf("  PASS: cursor capture + release\n");

    drmtap_close(ctx);
}

/* grab_desc and grab_packet never load the GPU userspace into the capturing
 * process: RustDesk runs them in its root service and relies on it. On one LINEAR
 * plane that is the whole screen (not scaled, not placed) grab_mapped does not either (0.6.2 broke that on i915,
 * libdrmtap#86; this catches it only on i915/xe with capture rights, the unit test
 * in test_deswizzle.c pins the order everywhere). drmtap_grab is left out: it
 * composes several planes on the GPU. Run in a child, before any other test maps
 * libEGL here. */
static int egl_maps(void) {
    FILE *f = fopen("/proc/self/maps", "r");
    char line[512];
    int n = 0;
    if (!f) {
        return -1;
    }
    while (fgets(line, sizeof(line), f)) {
        if (strstr(line, "libEGL") || strstr(line, "libGLESv2")) {
            n++;
        }
    }
    fclose(f);
    return n;
}
static void test_export_paths_load_no_egl(void) {
    pid_t pid = fork();
    TEST_ASSERT(pid >= 0);
    if (pid == 0) {
        drmtap_config cfg = {0};
        drmtap_ctx *ctx = drmtap_open(&cfg);
        if (!ctx) {
            _exit(77);
        }
        drmtap_frame_info f;
        drmtap_dmabuf_desc d;
        memset(&d, 0, sizeof(d));
        memset(&f, 0, sizeof(f));
        int dr = drmtap_grab_desc(ctx, &d, &f);
        uint64_t mod = d.modifier;
        if (dr >= 0) {
            drmtap_frame_release(ctx, &f);
        }
        drmtap_packet p;
        memset(&p, 0, sizeof(p));
        int one_plane = 0;
        if (drmtap_grab_packet(ctx, &p) >= 0) {
            /* One lit plane that is the screen as it is: anything else is composed
             * on the GPU and loads EGL by design. */
            drmtap_layer_set s;
            if (drmtap_packet_decode(p.bytes, p.len, p.nfds, &s) == 0 && s.count == 1 &&
                drmtap_layer_is_screen(&s.layers[0], s.crtc_w, s.crtc_h)) {
                one_plane = 1;
            }
            drmtap_packet_release(&p);
        }
        if (egl_maps() != 0) {
            _exit(1);
        }
        if (dr < 0) {
            _exit(4);
        }
        /* virtio-gpu with virgl reads back on the GPU through the helper by design. */
        const char *drv = drmtap_gpu_driver(ctx);
        int virtio = drv && strstr(drv, "virtio") != NULL;
        if (one_plane && mod == DRM_FORMAT_MOD_LINEAR && !virtio) {
            memset(&f, 0, sizeof(f));
            if (drmtap_grab_mapped(ctx, &f) < 0) {
                _exit(5);
            }
            if (egl_maps() != 0) {
                _exit(2);
            }
        }
        drmtap_close(ctx);
        _exit(one_plane && mod == DRM_FORMAT_MOD_LINEAR && !virtio ? 0 : 3);
    }
    int st = 0;
    TEST_ASSERT(waitpid(pid, &st, 0) == pid && WIFEXITED(st));
    int code = WEXITSTATUS(st);
    if (code == 77) {
        printf("  SKIP: no capture device for the EGL check\n");
        return;
    }
    if (code == 4) {
        printf("  SKIP: no capture rights for the EGL check (needs root or the helper)\n");
        return;
    }
    if (code == 5) {
        printf("  SKIP: grab_mapped failed, EGL of the mapped path not checked\n");
        return;
    }
    TEST_ASSERT(code != 1);   /* grab_desc or grab_packet mapped libEGL */
    TEST_ASSERT(code != 2);   /* grab_mapped of one LINEAR plane mapped libEGL */
    printf("  PASS: grab_desc and grab_packet load no EGL%s\n",
           code == 0 ? ", nor grab_mapped of this one LINEAR screen plane"
                     : " (not one LINEAR screen plane, or virtio-gpu: grab_mapped not checked)");
}
int main(void) {
    printf("Running capture tests...\n");
    test_grab_null_safety();
    test_frame_release_null_safety();
    test_export_paths_load_no_egl();
    test_grab_real_capture();
    test_cursor_capture();
    printf("All capture tests passed!\n");
    return 0;
}
