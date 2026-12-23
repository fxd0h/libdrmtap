/*
 * libdrmtap — DRM/KMS screen capture library for Linux
 * https://github.com/fxd0h/libdrmtap
 *
 * Copyright (c) 2026 Mariano Abad <weimaraner@gmail.com>
 * SPDX-License-Identifier: MIT
 */

/**
 * @file drm_kms.c
 * @brief KMS queries for capture: CRTC, primary plane, HDR metadata, GAMMA_LUT, rotation, lit planes
 */

#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L

#include <string.h>
#include <errno.h>

#include <xf86drm.h>
#include <xf86drmMode.h>

#include "drmtap_internal.h"
#include "layers_kms.h"
#include <drm_fourcc.h>
#include "drm_grab_parts.h"

/* ========================================================================= */
/* Plane discovery                                                           */
/* ========================================================================= */

/* Read the HDR transfer + peak luminance from the connector driving `crtc_id`
 * into ctx->cur_hdr_eotf / cur_hdr_max_nits, for the direct (no-helper) capture
 * path. Mirrors read_hdr_metadata in the helper. Best-effort: any failure leaves
 * it SDR (0), so a non-HDR display just means no tone-mapping. */
/* Resolve the CRTC bound to a connector via the atomic CRTC_ID property; the
 * legacy encoder link (drmModeGetEncoder(conn->encoder_id)->crtc_id) reads 0 for
 * an atomically-bound connector under atomic KMS (Wayland), so an HDR display never
 * matched its CRTC and never got tone-mapped. Returns 0 if unbound/unavailable. */
static uint32_t connector_crtc_atomic(int drm_fd, uint32_t connector_id) {
    drmModeObjectProperties *props =
        drmModeObjectGetProperties(drm_fd, connector_id, DRM_MODE_OBJECT_CONNECTOR);
    if (!props) {
        return 0;
    }
    uint32_t crtc = 0;
    for (uint32_t i = 0; i < props->count_props; i++) {
        drmModePropertyRes *p = drmModeGetProperty(drm_fd, props->props[i]);
        if (!p) {
            continue;
        }
        if (strcmp(p->name, "CRTC_ID") == 0) {
            crtc = (uint32_t)props->prop_values[i];
            drmModeFreeProperty(p);
            break;
        }
        drmModeFreeProperty(p);
    }
    drmModeFreeObjectProperties(props);
    return crtc;
}

/* Read CRTC GAMMA_LUT blob when the connector advertises PQ HDR (and both
 * DEGAMMA_LUT and CTM are unset). Property ids are cached per CRTC in
 * ctx->crtc_color_cache; the blob itself is read fresh to avoid stale reuse. */
void drmtap_read_crtc_gamma_lut(drmtap_ctx *ctx, uint32_t crtc_id) {
    ctx->cur_has_gamma_lut = 0;
    if (crtc_id == 0 || ctx->cur_hdr_eotf != DRMTAP_EOTF_PQ) {
        return;
    }
    int degamma_or_ctm = 0;
    if (drmtap_kms_read_crtc_gamma_lut(ctx->drm_fd, &ctx->crtc_color_cache, crtc_id,
                                       ctx->cur_gamma_lut, &degamma_or_ctm)) {
        ctx->cur_has_gamma_lut = 1;
    } else if (degamma_or_ctm && !ctx->logged_crtc_color_pipeline) {
        ctx->logged_crtc_color_pipeline = 1;
        drmtap_debug_log(ctx, "direct: CRTC %u has DEGAMMA_LUT or CTM set; skipping "
                         "GAMMA_LUT pre-PQ correction (said once per context)", crtc_id);
    }
}

/* Find the connected connector bound to crtc_id and the ids of its CRTC_ID and
 * HDR_OUTPUT_METADATA properties. Fills the hdr_conn_* cache; 0 when none. */
static uint32_t find_hdr_connector(drmtap_ctx *ctx, uint32_t crtc_id) {
    ctx->hdr_conn_id = 0;
    drmModeRes *res = drmModeGetResources(ctx->drm_fd);
    if (!res) {
        return 0;
    }
    uint32_t conn_id = 0;
    for (int i = 0; i < res->count_connectors && conn_id == 0; i++) {
        drmModeConnector *conn =
            drmModeGetConnectorCurrent(ctx->drm_fd, res->connectors[i]);
        if (!conn) {
            continue;
        }
        if (conn->connection == DRM_MODE_CONNECTED &&
            connector_crtc_atomic(ctx->drm_fd, conn->connector_id) == crtc_id) {
            conn_id = conn->connector_id;
        }
        drmModeFreeConnector(conn);
    }
    drmModeFreeResources(res);
    if (conn_id == 0) {
        return 0;
    }
    drmModeObjectProperties *props = drmModeObjectGetProperties(
        ctx->drm_fd, conn_id, DRM_MODE_OBJECT_CONNECTOR);
    if (!props) {
        return 0;
    }
    uint32_t crtc_prop = 0, hdr_prop = 0;
    int incomplete = 0;
    for (uint32_t p = 0; p < props->count_props; p++) {
        drmModePropertyRes *prop = drmModeGetProperty(ctx->drm_fd, props->props[p]);
        if (!prop) {
            incomplete = 1;   /* it may have been HDR_OUTPUT_METADATA */
            continue;
        }
        if (strcmp(prop->name, "CRTC_ID") == 0) {
            crtc_prop = prop->prop_id;
        } else if (strcmp(prop->name, "HDR_OUTPUT_METADATA") == 0) {
            hdr_prop = prop->prop_id;
        }
        drmModeFreeProperty(prop);
    }
    drmModeFreeObjectProperties(props);
    /* Cache only a complete scan, so a failed lookup is retried next frame
     * instead of fixing the connector as one without HDR metadata. */
    if (crtc_prop == 0 || incomplete) {
        return 0;
    }
    ctx->hdr_conn_id = conn_id;
    ctx->hdr_conn_crtc = crtc_id;
    ctx->hdr_conn_crtc_prop = crtc_prop;
    ctx->hdr_conn_hdr_prop = hdr_prop;
    return conn_id;
}
/* The HDR_OUTPUT_METADATA blob id of the connector cached for crtc_id, from one
 * OBJ_GETPROPERTIES, with *ok set when that connector still drives crtc_id
 * (blob 0 = SDR). Returns 0 with *ok 0 when the cache is stale. */
static uint64_t cached_hdr_blob(drmtap_ctx *ctx, uint32_t crtc_id, int *ok) {
    *ok = 0;
    if (ctx->hdr_conn_id == 0 || ctx->hdr_conn_crtc != crtc_id) {
        return 0;
    }
    drmModeObjectProperties *props = drmModeObjectGetProperties(
        ctx->drm_fd, ctx->hdr_conn_id, DRM_MODE_OBJECT_CONNECTOR);
    if (!props) {
        return 0;
    }
    uint64_t crtc = 0, blob = 0;
    for (uint32_t p = 0; p < props->count_props; p++) {
        if (props->props[p] == ctx->hdr_conn_crtc_prop) {
            crtc = props->prop_values[p];
        } else if (ctx->hdr_conn_hdr_prop != 0 &&
                   props->props[p] == ctx->hdr_conn_hdr_prop) {
            blob = props->prop_values[p];
        }
    }
    drmModeFreeObjectProperties(props);
    if (crtc != crtc_id) {
        return 0;
    }
    *ok = 1;
    return blob;
}
static void read_hdr_metadata_direct(drmtap_ctx *ctx, uint32_t crtc_id) {
    ctx->cur_hdr_eotf = 0;
    ctx->cur_hdr_max_nits = 0;
    ctx->cur_has_gamma_lut = 0;
    if (crtc_id == 0) {
        return;
    }
    int ok = 0;
    uint64_t blob_id = cached_hdr_blob(ctx, crtc_id, &ok);
    if (!ok) {
        if (find_hdr_connector(ctx, crtc_id) == 0) {
            return;
        }
        blob_id = cached_hdr_blob(ctx, crtc_id, &ok);
        if (!ok) {
            return;
        }
    }
    if (blob_id != 0) {
        /* Read fresh every time: the kernel reuses blob ids. */
        drmModePropertyBlobRes *blob = drmModeGetPropertyBlob(ctx->drm_fd, (uint32_t)blob_id);
#if HAVE_HDR_METADATA
        if (blob && blob->data && blob->length >= sizeof(struct hdr_output_metadata)) {
            const struct hdr_output_metadata *m = blob->data;
            const struct hdr_metadata_infoframe *inf = &m->hdmi_metadata_type1;
            ctx->cur_hdr_eotf = inf->eotf;
            ctx->cur_hdr_max_nits = inf->max_cll
                ? inf->max_cll : inf->max_display_mastering_luminance;
        }
#endif
        if (blob) {
            drmModeFreePropertyBlob(blob);
        }
    }
    if (ctx->cur_hdr_eotf == DRMTAP_EOTF_PQ || ctx->cur_hdr_eotf == DRMTAP_EOTF_HLG) {
        drmtap_debug_log(ctx, "direct: HDR scanout eotf=%u peak=%u nits",
                         ctx->cur_hdr_eotf, ctx->cur_hdr_max_nits);
    }
    drmtap_read_crtc_gamma_lut(ctx, crtc_id);
}
/* A context opened with crtc_id 0 captures the first CRTC that has a mode. It is chosen
 * once and kept in ctx->crtc_id, so every later call answers for the same CRTC. */
uint32_t drmtap_select_first_active_crtc(drmtap_ctx *ctx) {
    drmModeRes *res = drmModeGetResources(ctx->drm_fd);
    if (!res) {
        return 0;
    }
    uint32_t chosen = 0;
    for (int i = 0; i < res->count_crtcs && chosen == 0; i++) {
        drmModeCrtc *crtc = drmModeGetCrtc(ctx->drm_fd, res->crtcs[i]);
        if (!crtc) {
            continue;
        }
        if (crtc->mode_valid) {
            chosen = crtc->crtc_id;
        }
        drmModeFreeCrtc(crtc);
    }
    drmModeFreeResources(res);
    if (chosen != 0) {
        ctx->crtc_id = chosen;
        drmtap_debug_log(ctx, "auto-selected CRTC %u", chosen);
    }
    return chosen;
}

/* 1 when the "type" property of the plane says PRIMARY. A property that cannot
 * be read counts as not primary. */
static int plane_is_primary(int drm_fd, uint32_t plane_id) {
    int is_primary = 0;
    drmModeObjectProperties *props =
        drmModeObjectGetProperties(drm_fd, plane_id, DRM_MODE_OBJECT_PLANE);
    if (!props) {
        return 0;
    }
    for (uint32_t p = 0; p < props->count_props; p++) {
        drmModePropertyRes *prop = drmModeGetProperty(drm_fd, props->props[p]);
        if (!prop) {
            continue;
        }
        if (strcmp(prop->name, "type") == 0 &&
            props->prop_values[p] == DRM_PLANE_TYPE_PRIMARY) {
            is_primary = 1;
        }
        drmModeFreeProperty(prop);
    }
    drmModeFreeObjectProperties(props);
    return is_primary;
}

// Find the primary plane attached to the target CRTC
// Returns the plane_id or 0 on failure
uint32_t drmtap_find_primary_plane(drmtap_ctx *ctx) {
    drmModePlaneRes *planes = drmModeGetPlaneResources(ctx->drm_fd);
    if (!planes) {
        drmtap_debug_log(ctx, "drmModeGetPlaneResources failed: %s",
                         strerror(errno));
        return 0;
    }

    uint32_t target_crtc = ctx->crtc_id;
    uint32_t result = 0;

    /* If no CRTC selected, pick the first active one */
    if (target_crtc == 0) {
        target_crtc = drmtap_select_first_active_crtc(ctx);
    }

    if (target_crtc == 0) {
        drmtap_debug_log(ctx, "no active CRTC found");
        drmModeFreePlaneResources(planes);
        return 0;
    }

    /* Search for the plane currently bound to the target CRTC */
    for (uint32_t i = 0; i < planes->count_planes; i++) {
        drmModePlane *plane = drmModeGetPlane(ctx->drm_fd, planes->planes[i]);
        if (!plane) {
            continue;
        }

        /* Skip planes not bound to our target CRTC */
        if (plane->crtc_id != target_crtc) {
            drmModeFreePlane(plane);
            continue;
        }

        int is_primary = 0;

        /* Check if it has an active framebuffer (it should if bound, but let's be safe) */
        if (plane->fb_id != 0) {
            /* Check plane type to prefer PRIMARY */
            is_primary = plane_is_primary(ctx->drm_fd, plane->plane_id);

            if (is_primary || result == 0) {
                result = plane->plane_id;
                drmtap_debug_log(ctx, "find_primary_plane: matched plane=%u to crtc=%u (fb=%u, %s)",
                                 plane->plane_id, target_crtc, plane->fb_id,
                                 is_primary ? "PRIMARY" : "overlay");
            }
        }

        drmModeFreePlane(plane);
        if (result != 0 && is_primary) {
            /* Found the primary plane for this CRTC, we are done */
            break;
        }
    }

    drmModeFreePlaneResources(planes);
    return result;
}

/* The exact refresh of the captured CRTC, from its current mode. No connector probe:
 * once the CRTC is known it is one GETCRTC, so a caller can ask again to follow a
 * mode change. */
static int drmtap_crtc_refresh_impl(drmtap_ctx *ctx, uint64_t *num, uint64_t *den);
/* Public entry: see drmtap_error_ensure (every error return leaves a message). */
int drmtap_crtc_refresh(drmtap_ctx *ctx, uint64_t *num, uint64_t *den) {
    unsigned mark = drmtap_error_mark(ctx);
    return drmtap_error_ensure(ctx, mark, drmtap_crtc_refresh_impl(ctx, num, den), "drmtap_crtc_refresh");
}
static int drmtap_crtc_refresh_impl(drmtap_ctx *ctx, uint64_t *num, uint64_t *den) {
    if (!ctx || !num || !den) {
        return -EINVAL;
    }
    if (ctx->is_render_only) {
        drmtap_set_error(ctx, "crtc refresh: a render-only context has no CRTC");
        return -ENOTSUP;
    }
    uint32_t crtc_id = ctx->crtc_id ? ctx->crtc_id : drmtap_select_first_active_crtc(ctx);
    if (crtc_id == 0) {
        drmtap_set_error(ctx, "crtc refresh: no CRTC with a mode to pick");
        return -ENOENT;
    }
    drmModeCrtc *crtc = drmModeGetCrtc(ctx->drm_fd, crtc_id);
    if (!crtc) {
        int err = errno ? errno : EIO;
        drmtap_set_error(ctx, "crtc %u: %s", crtc_id, strerror(err));
        return -err;
    }
    int rc = crtc->mode_valid ? drmtap_mode_refresh(&crtc->mode, num, den) : -ENODATA;
    drmModeFreeCrtc(crtc);
    if (rc != 0) {
        drmtap_set_error(ctx, "crtc %u has no mode with timings", crtc_id);
        return -ENODATA;
    }
    return 0;
}

/* The DRM "rotation" property of the plane the last grab read from. Read now,
 * so a consumer calls it right after the grab it wants to describe. The plane is
 * the one do_grab or the fast path recorded (before any grab: the one a grab would
 * use), never a fresh sweep, so the answer is for the same plane the frame came
 * from. The property id is looked up by name once per plane and reused. */
static int drmtap_plane_rotation_impl(drmtap_ctx *ctx, uint32_t *rotation);
/* Public entry: see drmtap_error_ensure (every error return leaves a message). */
int drmtap_plane_rotation(drmtap_ctx *ctx, uint32_t *rotation) {
    unsigned mark = drmtap_error_mark(ctx);
    return drmtap_error_ensure(ctx, mark, drmtap_plane_rotation_impl(ctx, rotation), "drmtap_plane_rotation");
}
/* The value of the "rotation" property in props, the plane property set of
 * ctx->rot_prop_plane_id. Looks the property up by name the first time and by its
 * remembered id after that, updating ctx->rot_prop_state. Returns 1 when found;
 * *read_failed is set when a property could not be read. */
static int rotation_prop_value(drmtap_ctx *ctx, const drmModeObjectProperties *props,
                               uint64_t *value, int *read_failed) {
    int found = 0;
    if (ctx->rot_prop_state == 0) {
        /* First look at this plane: find the property by name and remember its id. */
        for (uint32_t i = 0; i < props->count_props && !found; i++) {
            drmModePropertyRes *p = drmModeGetProperty(ctx->drm_fd, props->props[i]);
            if (!p) {
                /* Unreadable, so "absent" cannot be concluded: keep the lookup pending. */
                *read_failed = errno ? errno : EIO;
                continue;
            }
            if (strcmp(p->name, "rotation") == 0) {
                ctx->rot_prop_id = props->props[i];
                *value = props->prop_values[i];
                found = 1;
            }
            drmModeFreeProperty(p);
        }
        if (found) {
            ctx->rot_prop_state = 1;
        } else if (!*read_failed) {
            ctx->rot_prop_state = -1;
        }
    } else {
        for (uint32_t i = 0; i < props->count_props; i++) {
            if (props->props[i] == ctx->rot_prop_id) {
                *value = props->prop_values[i];
                found = 1;
                break;
            }
        }
        if (!found) {
            /* The property set changed under us: look it up by name next time. */
            ctx->rot_prop_state = 0;
            ctx->rot_prop_id = 0;
        }
    }
    return found;
}

static int drmtap_plane_rotation_impl(drmtap_ctx *ctx, uint32_t *rotation) {
    if (!ctx || !rotation) {
        return -EINVAL;
    }
    /* A composed frame is the CRTC raster: every plane was drawn with its own
     * rotation applied, so it is in screen orientation, like a framebuffer the
     * compositor rotated in software. Answer ROTATE_0 for it, whichever plane it
     * came from and on a render-only context too (convert_packet). */
    if (ctx->last_frame_composed == DRMTAP_FRAME_ONE_LAYER) {
        /* convert_packet converted one layer as its buffer, unrotated: the answer is
         * that plane's rotation, which the packet carries (also on a render-only
         * context, and where the exporter assumed a composed frame). */
        *rotation = ctx->packet_rotation;
        return 0;
    }
    if (ctx->last_frame_composed) {
        *rotation = DRMTAP_ROT_0;
        return 0;
    }
    if (ctx->is_render_only) {
        return -ENOTSUP;
    }
    uint32_t plane_id = ctx->grab_plane_id ? ctx->grab_plane_id : drmtap_find_primary_plane(ctx);
    if (plane_id == 0) {
        return -ENOENT;
    }
    if (plane_id != ctx->rot_prop_plane_id) {
        /* A different plane may have a different property set: look it up again. */
        ctx->rot_prop_plane_id = plane_id;
        ctx->rot_prop_id = 0;
        ctx->rot_prop_state = 0;
    }
    if (ctx->rot_prop_state < 0) {
        return -ENOTSUP;
    }
    drmModeObjectProperties *props =
        drmModeObjectGetProperties(ctx->drm_fd, plane_id, DRM_MODE_OBJECT_PLANE);
    if (!props) {
        int err = errno ? errno : EIO;
        drmtap_set_error(ctx, "plane %u properties: %s", plane_id, strerror(err));
        return -err;
    }
    int read_failed = 0;
    uint64_t value = 0;
    int found = rotation_prop_value(ctx, props, &value, &read_failed);
    drmModeFreeObjectProperties(props);
    if (found) {
        *rotation = (uint32_t)value;
        return 0;
    }
    if (read_failed) {
        drmtap_set_error(ctx, "plane %u property read: %s", plane_id, strerror(read_failed));
        return -read_failed;
    }
    return -ENOTSUP;
}

/* The connector HDR metadata for this CRTC, so the conversion path can tone-map.
 * Used to live at the end of drmtap_find_primary_plane, which made a plane LOOKUP rewrite
 * ctx->cur_hdr_eotf as a side effect. That was invisible until the scanout-width
 * decision started looking up the plane too: a pure geometry query then clobbered
 * the HDR state, and on the helper path (where these values arrive over the wire,
 * see drmtap_helper_grab) only the order of two assignments kept the wire values
 * from being replaced by a direct read that an unprivileged process cannot even
 * make. Called explicitly by the paths that want it now. */
void drmtap_read_hdr_for_current_crtc(drmtap_ctx *ctx) {
    read_hdr_metadata_direct(ctx, ctx->crtc_id);
}

/* The lit non-cursor planes of this context's CRTC (layers_kms.h), picking the
 * CRTC first when the context has none yet, the way drmtap_find_primary_plane does.
 * Returns the lit count, 0 when nothing scans out, -ENOTSUP when the plane
 * properties are hidden (no atomic cap: the caller keeps the legacy path), or
 * another -errno. Costs one OBJ_GETPROPERTIES per plane that can drive the CRTC. */
int drmtap_read_layers(drmtap_ctx *ctx, drmtap_layer_set *set) {
    if (ctx->crtc_id == 0 && drmtap_select_first_active_crtc(ctx) == 0) {
        memset(set, 0, sizeof(*set));
        return 0;
    }
    int n = drmtap_kms_read_layers(ctx->drm_fd, &ctx->layer_cache, ctx->crtc_id, set);
    if (n >= 0) {
        if ((uint32_t)n != ctx->last_layer_count) {
            drmtap_debug_log(ctx, "crtc %u: %d lit plane%s", ctx->crtc_id, n,
                             n == 1 ? "" : "s");
        }
        ctx->last_layer_count = (uint32_t)n;
    }
    return n;
}
