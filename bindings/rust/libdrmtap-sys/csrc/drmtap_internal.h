/*
 * libdrmtap — DRM/KMS screen capture library for Linux
 * https://github.com/fxd0h/libdrmtap
 *
 * Copyright (c) 2026 Mariano Abad <weimaraner@gmail.com>
 * SPDX-License-Identifier: MIT
 */

/**
 * @file drmtap_internal.h
 * @brief Internal header — shared between library modules, NOT public
 *
 * This header exposes the drmtap_ctx struct and internal helper functions
 * so that library modules (enumerate, grab, helper, etc.) can access
 * context fields directly. It is NOT installed with the public header.
 */

#ifndef DRMTAP_INTERNAL_H
#define DRMTAP_INTERNAL_H

#include <stdarg.h>
#include <pthread.h>
#include "drmtap.h"
/* drmtap_ctx.last_frame_composed: drmtap_convert_packet converted ONE layer (a
 * one-layer packet, or the stand-in of a packet it could not compose). */
#define DRMTAP_FRAME_ONE_LAYER 2
#include "layers.h"

/* ========================================================================= */
/* Context structure (shared across modules)                                 */
/* ========================================================================= */

/* Upper bound on any CPU-side framebuffer buffer we allocate from a GetFB2
 * report. Doubles as a DoS guard: a bogus or hostile width/height/stride
 * (the framebuffer geometry is not under our control) cannot force an
 * unbounded allocation. Sized for one 8K BGRA frame (7680 x 4320 x 4 bytes,
 * ~126 MB). */
#define DRMTAP_MAX_FB_BYTES ((size_t)7680 * 4320 * 4)

/* Per-dimension ceiling, used to make width*height wrap-proof before the multiply.
 * Far above any real scanout; the byte cap above is what actually binds. */
#define DRMTAP_MAX_DIM 32768u

/* Default BT.2408 reference graphics/diffuse white (nits). Unless overridden
 * via drmtap_set_sdr_white(), this luminance maps to SDR 1.0 during HDR10 ->
 * SDR tone-mapping so SDR-range content keeps normal brightness and only true
 * highlights above it roll off. */
#define DRMTAP_SDR_WHITE_DEFAULT 203u

/* The primary plane rectangle: which region of the framebuffer the plane reads and
 * where it lands on the CRTC. Whole pixels (the kernel SRC_* properties are 16.16
 * fixed point; the fractional part is dropped by the reader). `valid` is 0 when the
 * properties could not be read, which is a distinct case from "no scaling" and must
 * not be treated as one. */
typedef struct {
    int      valid;
    uint32_t src_x, src_y, src_w, src_h;
    uint32_t crtc_w, crtc_h;
} drmtap_plane_rect;

struct drmtap_ctx {
    /* DRM device */
    int drm_fd;
    char device_path[256];
    char driver_name[64];
    /* Render node of THIS device, resolved lazily by drmtap_render_node().
     * Empty until first asked (the device has none, or it was never queried). */
    char render_node[256];

    /* Selected display */
    uint32_t crtc_id;

    /* 1 = context from drmtap_open_render(): render node only, no KMS.
     * Grab entry points reject it; only drmtap_convert_dmabuf() applies. */
    int is_render_only;

    /* Cached resources for hotplug detection */
    uint64_t cached_topology_hash;  /* per-connector state fold; hotplug/modeset signal */

    /* Helper binary */
    char helper_path[512];
    int helper_pid;
    int helper_fd;          /* socket to helper */

    /* Error handling */
    char error_msg[512];
    unsigned error_seq;     /* bumped by every drmtap_set_error on this ctx */

    /* Debug */
    int debug;

    /* ── Persistent fast-grab state (double-buffer cache) ── */
    /* Cache up to 4 buffer slots indexed by fb_id.
     * Compositor typically uses 2-3 buffers (double/triple buffering).
     * Each slot keeps its GEM handle + mmap alive across frames,
     * eliminating GetFB2 + PrimeHandleToFD + mmap/munmap per frame. */
    #define DRMTAP_FAST_SLOTS 4
    struct {
        uint32_t fb_id;         /* KMS framebuffer id (0 = slot unused) */
        uint32_t gem_handle;    /* GEM handle from GetFB2 import */
        int      prime_fd;      /* DMA-BUF fd */
        void    *mmap_ptr;      /* persistent mmap, pointing at the plane */
        size_t   mmap_size;     /* plane bytes readable at mmap_ptr */
        void    *map_base;      /* what munmap takes: the page-aligned start */
        size_t   map_len;       /* and its length */
        uint32_t width, height, stride;
        /* The framebuffer OBJECT width, kept alongside `width` (which is the
         * SCANNED-OUT width and may be narrower on a padded scanout). Transfer and
         * allocation geometry must use this one: a virtio transfer box describes the
         * buffer being made coherent, not the visible sub-region of it. */
        uint32_t fb_width;
        uint32_t format;
        uint64_t modifier;
        /* Full plane layout captured at cache-miss (GetFB2) time. Restaged
         * into ctx->fb2_* on every cache HIT so the EGL detile / CCS import
         * sees THIS fb's planes, not whatever the last GetFB2 left there. */
        int      fb2_num_planes;
        uint32_t fb2_pitches[4];
        uint32_t fb2_offsets[4];
        /* 1 = a DMA_BUF_SYNC_START is open on prime_fd and still owes its END.
         * The fast path keeps its mapping across frames, so the CPU-access
         * window closes at the next grab, not at frame release -- a fast frame
         * carries no _priv and is never released. Without this flag each slot
         * accumulated one unmatched START per frame for its whole lifetime. */
        int      sync_started;
    } fast_slots[DRMTAP_FAST_SLOTS];
    uint32_t fast_plane_id;         /* cached primary plane id */
    uint32_t fast_last_fb_id;       /* fb_id from last capture (change detect) */
    int      fast_initialized;      /* 1 = plane found, slots ready */
    /* 1 = this device's scanout refused a CPU mmap, so the fast path serves
     * every frame through the EGL fd fallback and caches no slot. Sticky per
     * context: whether a scanout BO is CPU-mappable is a property of the driver
     * and the placement (amdgpu GFX9+ keeps it in VRAM), not of one frame, so
     * retrying the mmap on every frame only buys a failing syscall. Also makes
     * the per-frame "miss" honest in the log: nothing was ever cached to hit. */
    int      fast_no_cpu_map;
    /* 1 = egl_init() refused this device (software Mesa before 23.1, see
     * software_mesa_crashes). Sticky per context: the per-device display table
     * forgets it past DRMTAP_EGL_DISPLAY_SLOTS paths, and the answer must hold
     * there too, or the CPU compose plan keeps waiting for an EGL that never comes. */
    int      egl_refused;

    /* Set once drmtap_grab_mapped_fast has established that this process cannot
     * export the scanout itself (drmModeGetFB2 returns handles[0]==0 without
     * CAP_SYS_ADMIN). Unlike drmtap_grab_mapped, the fast path has no helper
     * fallback -- caching a persistent CPU mapping per framebuffer is its whole
     * purpose, and a helper hands over a fresh fd per grab, so there is nothing
     * stable to cache. It therefore cannot work for an unprivileged caller on
     * any GPU. Sticky so the diagnosis is stated once instead of once per frame:
     * reported as pages of "CACHE MISS ... cold start" with the real reason only
     * in drmtap_error(), it read as a broken cache (issue #36). */
    int      fast_no_privilege;
    /* Latched when the spawned helper does not know CMD_GET_CURSOR2, so the
     * cursor path stops paying a refused command plus a respawn on every poll.
     * A property of that helper BINARY, so it survives a respawn of it.
     * `helper_cursor2_ok` records that the command HAS worked on this context,
     * which is what keeps a later transient failure (a crashed helper, a killed
     * one) from being mistaken for an old binary and silently giving up the
     * provenance for the rest of the context's life. */
    int      helper_no_cursor2;
    int      helper_cursor2_ok;
    /* Set once the extended command has already been retried on a FRESH helper,
     * so the two reasons a first reply can fail stay distinguishable: a helper
     * that does not know the command refuses it again, one that merely died does
     * not. Without this a single transient death would latch. */
    int      helper_cursor2_retried;

    /* Set once the CRTC mode and the scanout framebuffer have been found to
     * disagree on width, so the reason a frame is narrower than the fb (or is
     * deliberately NOT narrowed) is stated once per context instead of per
     * frame. See drmtap_scanout_width() in drm_grab.c. */
    int      logged_scanout_crop;

    /* 1 = DRM_CLIENT_CAP_ATOMIC has been requested on drm_fd. Set LAZILY, only when
     * a scanout framebuffer turns out to be wider than its mode, because the plane
     * SRC_W/CRTC_W properties that settle whether that is pitch padding or a scaling
     * plane are hidden from a non-atomic client (measured: the same plane reports
     * SRC_W with the cap and nothing without it). Per-fd, needs no privilege, no
     * atomic commit is ever made, and no other client is affected. Sticky so the
     * cap is requested once rather than per frame. */
    int      atomic_cap_tried;

    /* Memoized scanout-width decision for a PADDED scanout. Reading the plane rect
     * costs a plane-resource sweep plus one drmModeGetProperty per property, and the
     * answer only changes when the CRTC, the mode, the framebuffer width or the
     * layout changes -- not per page flip. Keyed on all four so a modeset invalidates
     * it (a mode change with an identical fb width and modifier would otherwise be
     * served the stale answer). The cheap drmModeGetCrtc gate still runs per grab: it
     * is the ioctl the code always did, and it supplies hdisplay for this key. */
    uint32_t sw_key_crtc;
    uint32_t sw_key_hdisplay;
    uint32_t sw_key_fb_width;
    uint64_t sw_key_modifier;
    uint32_t sw_cached_width;
    int      sw_cached;

    /* Caller-supplied destination for converted pixels (drmtap_set_output_buffer).
     * NULL means "use the ctx-owned deswizzle_buf". Set once by the caller, who
     * owns the memory and must keep it alive; libdrmtap never frees or reallocates
     * it, and refuses a frame that would not fit rather than writing short. Every
     * path that produces converted pixels resolves its destination through
     * drmtap_ensure_out(), so the EGL detile and the CPU conversions behave
     * identically -- a caller must not have to know which one ran. */
    void   *user_out;
    size_t  user_out_len;

    /* Deswizzle shadow buffer (for read-only mmap'd DMA-BUFs).
     * Grow-once and reused across grabs; capped at DRMTAP_MAX_FB_BYTES;
     * freed in drmtap_close(). */
    void *deswizzle_buf;
    size_t deswizzle_buf_size;
    unsigned out_gen;          /* bumped by every drmtap_ensure_out() */

    /* Helper-mode (V2) pixel receive buffer. Same model as deswizzle_buf:
     * ctx-owned, grow-once, reused across grabs, capped, freed in
     * drmtap_close() — never a per-frame malloc/free. */
    void *pixel_buf;
    size_t pixel_buf_size;

    /* Cached FB2 multi-plane info (for EGL CCS import) */
    uint32_t fb2_pitches[4];
    uint32_t fb2_offsets[4];
    int      fb2_num_planes;  /* number of active planes (1..4) */
    uint32_t fb2_fb_id;       /* the fb these fb2_* describe: grab_desc never pairs
                               * them with the buffer of another fb */

    /* HDR state of the frame currently being processed. Set per grab from the
     * connector HDR_OUTPUT_METADATA (helper sends it on the wire; direct mode
     * reads it itself) and consumed by the conversion path to decide whether to
     * tone-map (DRMTAP_EOTF_PQ or DRMTAP_EOTF_HLG) or do a plain bit-depth reduction. */
    /* The plane the last grab read its framebuffer from (do_grab and the fast
     * path both record it), so drmtap_plane_rotation() answers for the plane the
     * frame came from and never for another one. 0 before the first grab. */
    uint32_t grab_plane_id;
    /* The "rotation" property id of rot_prop_plane_id, looked up by name once per
     * plane (the id is stable for the life of the plane), so a call costs one
     * OBJ_GETPROPERTIES and no GETPROPERTY per property. rot_prop_state: 0 = not
     * looked up for that plane yet (also after a failed read, so it is retried),
     * 1 = found, -1 = the plane has no such property. */
    uint32_t rot_prop_plane_id;
    uint32_t rot_prop_id;
    int      rot_prop_state;
    uint32_t cur_hdr_eotf;     /* DRMTAP_EOTF_* */
    uint32_t cur_hdr_max_nits; /* peak luminance, 0 = unknown */
    uint32_t sdr_white_nits;   /* effective SDR white in nits (default DRMTAP_SDR_WHITE_DEFAULT) */
    /* CRTC color-pipeline property-id cache (GAMMA_LUT, DEGAMMA_LUT, CTM) and
     * current-frame GAMMA_LUT payload for PQ HDR scanouts (KWin 6 renders
     * Gamma 2.2 into the plane and encodes PQ in the CRTC GAMMA_LUT). */
    drmtap_crtc_color_cache crtc_color_cache;
    int      logged_crtc_color_pipeline; /* said once when DEGAMMA_LUT or CTM is set */
    /* The connector that drives crtc_id and the ids of its CRTC_ID and
     * HDR_OUTPUT_METADATA properties, so a per-frame HDR read is one
     * OBJ_GETPROPERTIES. hdr_conn_id 0 = not found yet. */
    uint32_t hdr_conn_id, hdr_conn_crtc, hdr_conn_crtc_prop, hdr_conn_hdr_prop;
    uint8_t  cur_has_gamma_lut;
    uint16_t cur_gamma_lut[DRMTAP_GAMMA_LUT_N * 3];

    /* ── Multi-plane scanout (0.6.0) ── */
    /* Plane property ids of this device, looked up once (layers_kms.h). */
    drmtap_kms_cache layer_cache;
    /* Lit non-cursor planes of the CRTC at the last grab (diagnostics). */
    uint32_t last_layer_count;
    /* Said once per context, not per frame: more lit planes than a frame carries,
     * and a composed frame that had to fall back to one plane alone. */
    int      logged_layer_overflow;
    int      logged_layer_fallback;
    int      logged_one_layer_fallback;   /* 0.6.1: a single plane not composed */
    uint64_t one_nocompose_key;           /* 0.6.1: shape of a single plane that could */
    int64_t  one_nocompose_until_ms;      /*   not be composed, and until when to skip */
    /* The CMD_GRAB_LAYERS latches, with the same meaning as the cursor2 ones above:
     * a helper that does not know the command (older than 0.6.0), a helper that has
     * answered it, and the one retry on a fresh helper before concluding it is old. */
    int      helper_no_layers;
    int      helper_layers_ok;
    int      helper_layers_retried;
    /* CLOCK_MONOTONIC ms until which CMD_GRAB_LAYERS is not asked again, after the
     * helper answered that it could not export the layers. Without it such a state
     * cost a failed request, a CMD_GRAB fallback and a helper stderr line on every
     * frame. */
    uint64_t helper_layers_backoff_ms;
    uint32_t helper_layers_backoff_crtc;   /* the CRTC that backoff is for */
    /* What the last frame this context produced was, for drmtap_plane_rotation:
     * 0 = one plane's buffer (the answer is that plane's KMS property), 1 = composed
     * from several planes (CRTC orientation: ROTATE_0), DRMTAP_FRAME_ONE_LAYER =
     * drmtap_convert_packet converted one layer as its buffer, unrotated (a one-layer
     * packet, or the stand-in of a packet it could not compose): the answer is that
     * layer's rotation as the exporter read it, kept in packet_rotation. */
    int      last_frame_composed;
    uint32_t packet_rotation;
    /* CLOCK_MONOTONIC ms when grab_desc first saw the current underlay, 0 = none
     * (see drmtap_underlay_decide in layers.h). */
    int64_t  underlay_since_ms;
    int      underlay_cover_logged;   /* the switch to the covering layer was logged */
    /* Set by do_grab for the frame it is building when that frame comes from a layer
     * other than the primary (grab_desc's covering layer after a long underlay):
     * drmtap_scanout_width then narrows from THIS rect, not from the primary plane's,
     * and neither reads nor fills its memo. Cleared at the start of every grab. */
    int      sw_override_on;
    drmtap_plane_rect sw_override;
};

/* ========================================================================= */
/* Internal API (used across modules)                                        */
/* ========================================================================= */

// Set error message on context (or global static if ctx is NULL)
void drmtap_set_error(drmtap_ctx *ctx, const char *fmt, ...);
/* Every error return of the public API leaves a message (drmtap_error). The
 * public entry points take a mark on entry and, on a negative return that set
 * no message of its own during the call, write "<function>: <strerror>".
 * ctx NULL = the calling thread's static message. */
unsigned drmtap_error_mark(const drmtap_ctx *ctx);
int drmtap_error_ensure(drmtap_ctx *ctx, unsigned mark, int ret, const char *fn);

/* Debug log to stderr, only when ctx->debug is set. Takes a CONST ctx so a
 * read-only helper can still report -- gpu_egl.c used to pass NULL from twenty
 * sites for want of that, which silenced every EGL failure diagnostic it had. */
void drmtap_debug_log(const drmtap_ctx *ctx, const char *fmt, ...);

/* The command frame (helper_cmd_grab_t), its CMD_* types and the magic/version
 * validation are defined in wire.h, shared with the helper so the two ends of
 * the protocol cannot drift. The library client includes wire.h directly. */

/* Result from helper v2 grab — helper reads pixels and sends via socket.
 * Must match struct grab_metadata in drmtap-helper.c */
/* DRMTAP_EOTF_* moved to the public header (drmtap.h): the split-capture
 * descriptor carries the scanout EOTF across the process boundary. */

/* Flags for helper_grab_result_t.flags */
#define HELPER_FLAG_HAS_DMABUF  0x01  /* DMA-BUF fd follows via SCM_RIGHTS */
#define HELPER_FLAG_VIRGL       0x02  /* DMA-BUF is a host-rendered virgl scanout:
                                       * read it back on the GPU (EGL), not via a
                                       * CPU mmap (which is black for it) */

typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t format;
    uint32_t fb_id;
    uint32_t data_size;     /* 0 = error, >0 = pixel data follows (unless FLAG_HAS_DMABUF) */
    uint64_t modifier;
    uint32_t seq;           /* frame sequence number from helper */
    uint64_t timestamp_ms;  /* unix ms when helper read the frame */
    uint32_t flags;         /* HELPER_FLAG_* bits */
    uint32_t hdr_eotf;      /* DRM EOTF of the scanout: 0=SDR, 2=PQ (ST2084), 3=HLG */
    uint32_t hdr_max_nits;  /* mastering/content peak luminance (cd/m2), 0=unknown */
} helper_grab_wire_t;  /* wire-format: this is what goes over the socket */

typedef struct {
    helper_grab_wire_t wire;  /* wire-format fields */
    int dmabuf_fd;            /* DMA-BUF fd received via SCM_RIGHTS (-1 if none) */
} helper_grab_result_t;

/* Helper lifecycle (privilege_helper.c) */
int drmtap_helper_spawn(drmtap_ctx *ctx);
void drmtap_helper_stop(drmtap_ctx *ctx);
/* Fast-grab persistent state cleanup (drm_grab.c) */
void drmtap_fast_cleanup(drmtap_ctx *ctx);

int drmtap_helper_grab(drmtap_ctx *ctx, helper_grab_result_t *result,
                        void *pixel_buf, size_t buf_size);

/* Ask the helper for every lit layer of ctx->crtc_id (CMD_GRAB_LAYERS): the reply
 * is a libdrmtap packet (layers.h) in buf plus its fds. Returns 0, -ENOTSUP when
 * the helper predates the command (latched in ctx->helper_no_layers; the caller
 * then captures the primary plane through CMD_GRAB), or another -errno. On error
 * no fd is left open. */
int drmtap_helper_grab_layers(drmtap_ctx *ctx, uint8_t *buf, size_t cap, size_t *len,
                              int *fds, uint32_t max_fds, uint32_t *nfds);

/* The cursor reply struct (helper_cursor_wire_t) lives in wire.h, defined once
 * for both ends of the protocol. It used to be duplicated here with a comment
 * asking that it be kept identical to the helper's own copy by hand. */

/* Flags packed into drmtap_cursor_info::_priv. A cursor owns no private
 * allocation (unlike a frame, whose _priv is a frame_priv_t*), so the slot is a
 * small bitfield rather than a pointer, and nothing has to free it.
 *
 * ANSWERED exists so "nobody recorded the provenance" stays distinguishable from
 * "recorded, and it was not measured": a cursor struct filled by a build that
 * did not carry the bit reads 0 for both, and drmtap_cursor_hotspot_valid()
 * answers -ENOTSUP for it rather than asserting the hotspot was guessed. */
#define CURSOR_PRIV_HOT_ANSWERED 0x1u
#define CURSOR_PRIV_HOT_MEASURED 0x2u

/* Record the hotspot provenance on a cursor being filled. `measured` is 1 only
 * when BOTH hotspot properties were read. */
static inline void drmtap_cursor_set_hot_provenance(drmtap_cursor_info *cursor,
                                                    int measured) {
    uintptr_t flags = CURSOR_PRIV_HOT_ANSWERED;
    if (measured) {
        flags |= CURSOR_PRIV_HOT_MEASURED;
    }
    cursor->_priv = (void *)flags;
}

/* Capture the cursor via the privileged helper (used when the library process
 * lacks CAP_SYS_ADMIN). Populates `cursor` (allocates cursor->pixels). */
int drmtap_helper_get_cursor(drmtap_ctx *ctx, drmtap_cursor_info *cursor);

/* Classify a direct cursor-framebuffer read that produced no pixels: 1 if the
 * privileged helper should be tried, 0 if this is transient and the poll should
 * be skipped. `fb2_ok` is whether drmModeGetFB2 returned a struct; `err` is errno
 * captured right after a NULL return (used only when !fb2_ok); `had_handle` is
 * whether that struct carried a GEM handle (used only when fb2_ok). Pure, so the
 * privilege-vs-race decision is unit-tested without a DRM device. */
int drmtap_cursor_needs_helper(int fb2_ok, int err, int had_handle);


/* 1 if drmtap_deswizzle() decodes this layout, 0 if it answers -ENOTSUP. */
int drmtap_cpu_decodes(uint64_t modifier);

/* Bytes a CPU reader needs for a plane of this layout: Intel X/Y tiles are stored whole,
 * so a height that is not a tile multiple takes more than stride * height. Every other
 * layout answers stride * height. 64-bit, so a hostile pitch cannot wrap it. */
uint64_t drmtap_plane_bytes(uint64_t modifier, uint32_t stride, uint32_t height);

/* Bytes the GPU needs for the same plane. The kernel accepts a linear framebuffer whose
 * last row has no padding, and one without a modifier may be linear, so both end at the
 * last visible pixel. row_bytes is width * bytes per pixel. */
uint64_t drmtap_plane_gpu_bytes(uint64_t modifier, uint64_t row_bytes, uint32_t stride,
                                uint32_t height);

/* Intel i915/xe: driver match and the GTT read of a swizzled buffer (gpu_intel.c) */
int drmtap_gpu_intel_match(const char *driver);
int drmtap_intel_gtt_map_if_swizzled(drmtap_ctx *ctx, int drm_fd, uint32_t handle,
                                     size_t len, void **out, size_t *map_len);
/* 1 when the buffer behind handle is tiled with a bit-6 swizzle (GET_TILING), else 0.
 * Loads nothing; the GTT read and its checks are drmtap_intel_gtt_map(). */
int drmtap_intel_bo_swizzled(drmtap_ctx *ctx, int drm_fd, uint32_t handle);
int drmtap_intel_gtt_map(drmtap_ctx *ctx, int drm_fd, uint32_t handle,
                         size_t len, void **out, size_t *map_len);
/* Whether a mapped grab needs the GTT read: swizzled(arg) first, and only then
 * egl_available(arg), so a buffer that is not swizzled never loads libEGL. */
int drmtap_intel_gtt_wanted(int (*swizzled)(const void *), int (*egl_available)(const void *),
                            const void *arg);

/* AMD amdgpu/radeon: driver match (gpu_amd.c) */
int drmtap_gpu_amd_match(const char *driver);

/* Nvidia: driver match (gpu_nvidia.c) */
int drmtap_gpu_nvidia_match(const char *driver);

/* Ensure *buf holds at least `size` bytes: grow-once, never shrinks, capped
 * at DRMTAP_MAX_FB_BYTES. Contents are not preserved across a grow. Returns
 * 0, -EINVAL (zero size), -EFBIG (over the cap) or -ENOMEM. (drm_grab.c) */
int drmtap_ensure_buf(void **buf, size_t *cap, size_t size);

/* Resolve where this frame's converted pixels must be written: the caller's
 * buffer when drmtap_set_output_buffer() set one (checked against `size`, so a
 * geometry change that no longer fits fails the grab instead of writing short or
 * overflowing), otherwise the ctx-owned grow-once deswizzle buffer. Returns 0 and
 * sets *out, or -ENOSPC / whatever drmtap_ensure_buf returns. Every producer of
 * converted pixels must go through this and must NOT reference
 * ctx->deswizzle_buf directly, or the caller's buffer would be honoured on some
 * paths and silently ignored on others. (drm_grab.c) */
int drmtap_ensure_out(drmtap_ctx *ctx, size_t size, void **out);

/* Reject framebuffer DIMENSIONS that cannot be a real scanout, before anything
 * multiplies them. validate_fb_size() bounds stride*height, which does NOT bound
 * width: a wire or IPC peer that sends a huge width with a small stride passes it,
 * and every converted output is sized width*height*4 -- a product that can wrap
 * size_t and hand a large write a small destination. Returns 0, -EINVAL (a zero
 * dimension) or -EFBIG (a dimension over DRMTAP_MAX_DIM, or more than
 * DRMTAP_MAX_FB_BYTES worth of pixels). (drm_grab.c) */
int drmtap_validate_fb_dims(uint32_t width, uint32_t height);

/* GPU backend: EGL/GLES2 universal detiling (gpu_egl.c).
 * On success *out_data points at the resolved conversion destination: the caller's
 * output buffer when drmtap_set_output_buffer() set one, otherwise ctx->deswizzle_buf
 * (ctx-owned, grow-once, valid until the next convert or drmtap_close).
 * The caller must NOT free it. fb_id keys the import-once EGLImage cache (0 = no caching); for an
 * fb_id already cached with matching geometry dma_buf_fd may be -1. */
int drmtap_gpu_egl_available(drmtap_ctx *ctx);
/* Compose the layers of `set` (fds in set->fds) into one CRTC-sized XRGB8888
 * frame at the resolved conversion destination (see drmtap_gpu_egl_convert). */
int drmtap_gpu_egl_compose(drmtap_ctx *ctx, const drmtap_layer_set *set,
                           void **out_data, size_t *out_size);
int drmtap_gpu_egl_convert(drmtap_ctx *ctx,
                            int dma_buf_fd,
                            uint32_t width, uint32_t height,
                            uint32_t stride, uint32_t fourcc,
                            uint64_t modifier, uint32_t fb_id,
                            void **out_data, size_t *out_size);

/* Release the calling thread's lazily-built EGL detile context + GL resources.
 * Must be called on the capture thread (drmtap_close does this) — C thread-local
 * storage has no destructor, so without it every open/close on a fresh thread
 * leaks a whole EGL context + linear texture. No-op if this thread never detiled
 * or the library was built without EGL. Never terminates the shared display. */
void drmtap_gpu_egl_thread_cleanup(void);
/* 1 when this thread's EGL convert asked for DRMTAP_SKIP_UNCHANGED and got an ES 3
 * context, so a broken hash shader or pass shows as a test failure, not a skip.
 * Only meaningful after a convert on this thread. For tests. */
int drmtap_gpu_egl_skip_active(void);
/* Result of the last HDR two-pass FBO target probe on this thread:
 * 1 = renderable FP16/RGB10_A2 target supported, -1 = driver lacks one,
 * 0 = not probed yet. For tests (so a GPU without half-float FBOs skips while
 * a broken two-pass path still fails). */
int drmtap_gpu_egl_hdr_target_probed(void);
/* Tests only: on this thread, HDR compose takes the single pass fallback. */
void drmtap_gpu_egl_test_single_pass(int on);

/* Convert a 16-bit/channel scanout (XR48/AR48/XB48/AB48) to XRGB8888.
 * bgr selects channel order (0 = XR48/AR48, 1 = XB48/AB48). When eotf is
 * DRMTAP_EOTF_PQ or DRMTAP_EOTF_HLG the 16-bit values are decoded and tone-mapped
 * to SDR; otherwise they are reduced to 8-bit directly. (pixel_convert.c) */
int drmtap_convert_rgb16(const void *src, void *dst,
                         uint32_t width, uint32_t height,
                         uint32_t src_stride, uint32_t dst_stride,
                         int bgr, uint32_t eotf, uint32_t max_nits);

/* Internal variants of HDR10 / RGB16 tone-mapping that optionally apply a
 * DRMTAP_GAMMA_LUT_N RGB16 CRTC GAMMA_LUT before PQ decoding (NULL = none)
 * and normalize SDR white to sdr_white_nits (0 = default 203 nits). */
int drmtap_tonemap_hdr10_lut(const void *src, void *dst,
                             uint32_t width, uint32_t height,
                             uint32_t src_stride, uint32_t dst_stride,
                             uint32_t src_format, uint32_t max_nits,
                             const uint16_t *gamma_lut,
                             uint32_t sdr_white_nits);
/* drmtap_tonemap_hdr10_lut() for a given transfer: DRMTAP_EOTF_PQ, or
 * DRMTAP_EOTF_HLG (BT.2100 OOTF for a max_nits display, gamma_lut unused). */
int drmtap_tonemap_hdr_lut(const void *src, void *dst,
                           uint32_t width, uint32_t height,
                           uint32_t src_stride, uint32_t dst_stride,
                           uint32_t src_format, uint32_t max_nits,
                           const uint16_t *gamma_lut, uint32_t sdr_white_nits,
                           uint32_t eotf);
int drmtap_convert_rgb16_lut(const void *src, void *dst,
                             uint32_t width, uint32_t height,
                             uint32_t src_stride, uint32_t dst_stride,
                             int bgr, uint32_t eotf, uint32_t max_nits,
                             const uint16_t *gamma_lut,
                             uint32_t sdr_white_nits);

/* Reduce a half-float (FP16) scanout -- XRGB16161616F ('XR4H') and its BGR/alpha
 * siblings, 8 bytes/pixel -- to 8-bit XRGB8888. FP16 carries linear light, decoded
 * to linear then re-encoded through the sRGB OETF; HDR highlights (>1.0) clip.
 * `bgr` selects channel order. (pixel_convert.c) */
int drmtap_convert_rgb16f(const void *src, void *dst,
                          uint32_t width, uint32_t height,
                          uint32_t src_stride, uint32_t dst_stride, int bgr);

/* CPU composition of linear 8-bit RGB layers (pixel_convert.c), for a build or a
 * host without the EGL backend. drmtap_compose_cpu_supported() says whether one
 * layer can take it: XRGB8888/ARGB8888/XBGR8888/ABGR8888, one plane, a linear (or,
 * when `invalid_is_linear`, an unknown) modifier, no rotation or reflection.
 * drmtap_compose_cpu() draws layers[0..n) bottom to top into a black out_w x
 * out_h XRGB8888 image, sampling each with nearest-neighbour from its SRC rect;
 * bases[i] points at plane 0 of layer i and spans pitches[0] * fb_height bytes.
 * Pure, so it is unit-tested. Returns 0 or -EINVAL. */
int drmtap_compose_cpu_supported(const drmtap_layer *l, int invalid_is_linear);
int drmtap_compose_cpu(const drmtap_layer *layers, uint32_t n,
                       const uint8_t *const *bases,
                       uint32_t out_w, uint32_t out_h, uint8_t *out, uint32_t out_stride);

/* Which branch drmtap_scanout_width_of() took, so the caller can log the reason
 * once and a test can assert the branch and not just the number. */
typedef enum {
    DRMTAP_SCANOUT_AS_IS = 0,           /* fb reported unchanged */
    DRMTAP_SCANOUT_NARROWED,            /* padded fb narrowed to what is scanned out */
    DRMTAP_SCANOUT_OFFSET_UNSUPPORTED,  /* plane reads from an offset in a bigger fb */
    DRMTAP_SCANOUT_TILED_NOT_NARROWED,  /* padded, but tiled: width feeds tile math */
    DRMTAP_SCANOUT_SCALING_NOT_NARROWED,/* plane genuinely scales; fb is all visible */
    DRMTAP_SCANOUT_NO_PLANE_RECT,       /* plane rect unreadable: cannot tell, so do not */
} drmtap_scanout_why;


/* Decide the width a CRTC actually scans out of a framebuffer that may be wider
 * than its mode. Pure (no DRM fd) so it is testable without the padding hardware.
 * See the comment on the definition in drm_grab.c for the rules. */
uint32_t drmtap_scanout_width_of(uint32_t fb_width,
                                 const drmtap_plane_rect *rect,
                                 int layout_is_linear,
                                 drmtap_scanout_why *why);

/* The plane rect of a layer (16.16 SRC truncated to whole pixels, like the property
 * reader), so the width decision can be made for the plane a frame actually came
 * from and not only for the primary. Pure. */
static inline void drmtap_layer_plane_rect(const drmtap_layer *l, drmtap_plane_rect *rect) {
    rect->valid = 1;
    rect->src_x = l->src_x >> 16;
    rect->src_y = l->src_y >> 16;
    rect->src_w = l->src_w >> 16;
    rect->src_h = l->src_h >> 16;
    rect->crtc_w = l->crtc_w;
    rect->crtc_h = l->crtc_h;
}

/* Kernel spelling of a DRM connector type ("eDP", "HDMI-A", "LVDS", ...), the
 * prefix of drmtap_display.name. "Unknown" for a type this build does not know.
 * Pure, so the whole table is testable without the matching hardware. */
const char *drmtap_connector_type_name(uint32_t connector_type);

/* Refresh of a mode in hertz as the exact reduced fraction *num / *den, computed like the
 * kernel's drm_mode_vrefresh() but not rounded to whole hertz. -EINVAL for a mode with no
 * clock or totals. Pure, so it is unit-tested. */
struct _drmModeModeInfo; /* drmModeModeInfo, from xf86drmMode.h */
int drmtap_mode_refresh(const struct _drmModeModeInfo *mode, uint64_t *num, uint64_t *den);

#endif /* DRMTAP_INTERNAL_H */
