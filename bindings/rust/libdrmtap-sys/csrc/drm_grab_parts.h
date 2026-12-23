/*
 * libdrmtap — DRM/KMS screen capture library for Linux
 * https://github.com/fxd0h/libdrmtap
 *
 * Copyright (c) 2026 Mariano Abad <weimaraner@gmail.com>
 * SPDX-License-Identifier: MIT
 */

/* Functions shared by drm_grab.c, drm_kms.c and drm_layers.c. Internal. */

#ifndef DRMTAP_DRM_GRAB_PARTS_H
#define DRMTAP_DRM_GRAB_PARTS_H

#include "drmtap_internal.h"
#include "layers_kms.h"

/* drm_grab.c */
void drmtap_gem_close(drmtap_ctx *ctx, uint32_t handle);
int drmtap_dmabuf_sync_start(int fd);
int drmtap_dmabuf_sync_end(int fd);

/* drm_kms.c */
void drmtap_read_crtc_gamma_lut(drmtap_ctx *ctx, uint32_t crtc_id);
uint32_t drmtap_select_first_active_crtc(drmtap_ctx *ctx);
uint32_t drmtap_find_primary_plane(drmtap_ctx *ctx);
void drmtap_read_hdr_for_current_crtc(drmtap_ctx *ctx);
int drmtap_read_layers(drmtap_ctx *ctx, drmtap_layer_set *set);

/* drm_layers.c */
uint32_t drmtap_layer_min_bpp(uint32_t fourcc);
int drmtap_validate_layer_fds(drmtap_ctx *ctx, const drmtap_layer_set *s);
int drmtap_compose_layers(drmtap_ctx *ctx, const drmtap_layer_set *s,
                          drmtap_frame_info *frame);
int drmtap_helper_layers(drmtap_ctx *ctx, drmtap_layer_set *s);
int drmtap_helper_cover_layer(drmtap_ctx *ctx, uint32_t plane_id, helper_grab_result_t *res);
int drmtap_helper_restage_fb(drmtap_ctx *ctx, const drmModeFB2 *asked, uint32_t fb_id);
int drmtap_grab_composed(drmtap_ctx *ctx, drmtap_frame_info *frame, int allow_helper);

#endif /* DRMTAP_DRM_GRAB_PARTS_H */
