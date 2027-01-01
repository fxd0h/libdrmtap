/*
 * libdrmtap — DRM/KMS screen capture library for Linux
 * https://github.com/fxd0h/libdrmtap
 *
 * Copyright (c) 2026 Mariano Abad <weimaraner@gmail.com>
 * SPDX-License-Identifier: MIT
 */

/**
 * @file drmtap.h
 * @brief Public API for libdrmtap — types, functions, and constants
 */

#ifndef DRMTAP_H
#define DRMTAP_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ========================================================================= */
/* Version                                                                   */
/* ========================================================================= */

/* Version of the C library. Since 0.5.1 the C library, the meson project, the
 * libdrmtap-sys crate (the same C sources, packaged for Rust) and the libdrmtap
 * wrapper crate share this one version; tools/check-version.sh verifies every
 * site. */
#define DRMTAP_VERSION_MAJOR 0
#define DRMTAP_VERSION_MINOR 6
#define DRMTAP_VERSION_PATCH 6

/**
 * @brief Get the library version as a packed integer.
 * @return (major << 16) | (minor << 8) | patch
 */
int drmtap_version(void);
/**
 * ABI level of this header. The ABI level counts what a caller can rely on,
 * independently of the release version: adding functions or documented behaviour
 * bumps the library's CURRENT level; any incompatible change to a caller-visible
 * struct, function signature or documented contract bumps its OLDEST level (the
 * oldest level whose callers it still serves unchanged).
 *
 * Levels: 1 = the 0.5.x API (a library without drmtap_abi() is level 1).
 * 2 = 0.6.0: adds the packet API (drmtap_grab_packet(), drmtap_packet_release(),
 * drmtap_convert_packet()). Every level-1 struct and signature is unchanged, and the
 * level-1 calls changed BEHAVIOUR only inside what 0.5.x already documented (a
 * negative errno, a frame without a dma-buf fd), so oldest stays 1. The changes a
 * level-1 caller sees on a screen of several planes: drmtap_grab_desc() can return
 * -EAGAIN (an underlay, or a buffer that is not the fb it described) and then the
 * plane that covers the screen instead of the primary; drmtap_grab() returns
 * composed pixels with dma_buf_fd -1; a composed frame's fb_id is the primary
 * plane's and no longer tracks the content (not a content key). A caller that
 * handles errors and a -1 fd as 0.5.x documented keeps working.
 * 3 = 0.6.2: adds drmtap_set_sdr_white() and drmtap_tonemap_hdr10_white(). A
 * level-2 caller sees one change: a
 * packet from drmtap_grab_packet() on an HDR screen with a CRTC GAMMA_LUT carries
 * a trailer that a 0.6.0 or 0.6.1 converter rejects, so both ends of such a split
 * need 0.6.2. SDR packets are unchanged.
 */
#define DRMTAP_ABI_LEVEL 3
/**
 * @brief The range of ABI levels this library serves, oldest..current.
 *
 * A consumer built against level X (DRMTAP_ABI_LEVEL of its header) accepts the
 * library if and only if oldest <= X <= current, and turns features on by level
 * (level 2: the packet API, level 3: drmtap_set_sdr_white() and
 * drmtap_tonemap_hdr10_white()). A consumer that dlopen()s the library and
 * finds no `drmtap_abi` symbol has a level-1 library (0.5.x): current =
 * oldest = 1.
 * 0.6.0 and 0.6.1 answer current = 2, oldest = 1; 0.6.2 answers current = 3,
 * oldest = 1.
 *
 * The values are compile-time constants of the loaded library: the call keeps no
 * state, takes no lock, allocates nothing, reads no environment or configuration,
 * and is safe before any drmtap_open(), without a context, from any thread. Nothing
 * changes the level it reports.
 *
 * The level is a compatibility hint that the loaded library reports about itself.
 * It is NOT a trust or integrity check: any library can answer any level. A
 * consumer still loads libdrmtap from a trusted absolute path.
 *
 * @param current Set to the newest level served; may be NULL
 * @param oldest  Set to the oldest level served; may be NULL
 * Added in 0.6.0 (level 2).
 */
void drmtap_abi(uint32_t *current, uint32_t *oldest);

/* ========================================================================= */
/* Configuration                                                             */
/* ========================================================================= */

/**
 * @brief Configuration for opening a capture context.
 *
 * All fields are optional — pass NULL to drmtap_open() for all defaults.
 */
typedef struct {
    /** DRM device path (e.g., "/dev/dri/card0").
     *  NULL = auto-detect first device with active displays. */
    const char *device_path;

    /** CRTC id to capture (from drmtap_list_displays).
     *  0 = auto-select primary display. */
    uint32_t crtc_id;

    /** Path to the privileged helper binary, used only when the direct DRM
     *  export is denied (no CAP_SYS_ADMIN and not DRM master).
     *
     *  Checked first when set. NULL = search these, in this order, and take the
     *  first one that is executable:
     *    1. /usr/lib/rustdesk/drmtap-helper
     *    2. /usr/libexec/drmtap-helper
     *    3. /usr/local/libexec/drmtap-helper
     *    4. /usr/local/bin/drmtap-helper
     *    5. /usr/bin/drmtap-helper
     *    6. /usr/lib/drmtap/drmtap-helper
     *
     *  The match is tested with access(X_OK) and then exec'd as-is: nothing
     *  here checks its owner or its mode. So every directory on that list has
     *  to be one only root can write, or a caller that later runs privileged
     *  execs whatever was put there.
     *
     *  Setting this field does NOT opt out of that list: if the path given is
     *  not executable, the search runs anyway and the helper still comes from
     *  one of the six. The only way to not have the list is to build with
     *  -Dhelper=disabled, which compiles the fork/exec path out of the library
     *  entirely - no fork, exec or socketpair symbol is left in the .so - and
     *  is what a consumer that already holds CAP_SYS_ADMIN as root should do
     *  (since 0.5.10 a setuid, setgid or file-capability binary loads no GL, so
     *  it gets no EGL detile in-process).
     *
     *  Note for anyone who read an older header: it listed $DRMTAP_HELPER_PATH
     *  and <exe_dir>/drmtap-helper. Neither was ever implemented - the
     *  environment variable is not read anywhere in the library - and it
     *  omitted four of the paths that ARE searched. Setting that variable
     *  never did anything, and hardening only the two directories it named
     *  left four open. */
    const char *helper_path;

    /** Enable debug logging to stderr.
     *  Can also be enabled with DRMTAP_DEBUG=1 env var, except in a setuid,
     *  setgid or file-capability binary (read with secure_getenv()). */
    int debug;
} drmtap_config;

/* ========================================================================= */
/* Context                                                                   */
/* ========================================================================= */

/** Opaque handle to a capture session. */
typedef struct drmtap_ctx drmtap_ctx;

/**
 * @brief Open a capture context.
 *
 * @param config Configuration (NULL for all defaults: auto-detect GPU/display)
 * @return Context handle, or NULL on error (call drmtap_error(NULL) for message)
 */
drmtap_ctx *drmtap_open(const drmtap_config *config);

/**
 * @brief Close the context and free all resources.
 * @param ctx Context to close (safe to pass NULL)
 */
void drmtap_close(drmtap_ctx *ctx);

/* ========================================================================= */
/* Display Enumeration                                                       */
/* ========================================================================= */

/** Information about a connected display. */
typedef struct {
    uint32_t crtc_id;       /**< Use in drmtap_config.crtc_id */
    uint32_t connector_id;  /**< DRM connector id */
    char name[32];          /**< `<type>-<index>` in the kernel's own spelling,
                                 as under /sys/class/drm: "HDMI-A-1", "DP-2",
                                 "eDP-1", "LVDS-1", "DSI-1", "USB-1" */
    uint32_t x;             /**< X offset in virtual FB (from CRTC) */
    uint32_t y;             /**< Y offset in virtual FB (from CRTC) */
    uint32_t width;         /**< Current mode width in pixels */
    uint32_t height;        /**< Current mode height in pixels */
    uint32_t refresh_hz;    /**< Vertical refresh, the mode's whole-hertz
                                 vrefresh: on Linux 5.9 and later 59.94 reads
                                 60. drmtap_crtc_refresh() has the exact rate */
    int active;             /**< 1 = display is on, 0 = disabled */
} drmtap_display;

/**
 * @brief List connected displays.
 *
 * @param ctx       Capture context
 * @param out       Array to fill with display info
 * @param max_count Maximum entries to write
 * @return Number of displays found (may be > max_count), or negative errno
 */
int drmtap_list_displays(drmtap_ctx *ctx, drmtap_display *out, int max_count);

/**
 * @brief Check if display configuration changed since last call.
 *
 * Useful for detecting monitor hotplug events.
 *
 * @param ctx Capture context
 * @return 1 = changed, 0 = unchanged, negative errno on error
 */
int drmtap_displays_changed(drmtap_ctx *ctx);

/* ========================================================================= */
/* Frame Capture                                                             */
/* ========================================================================= */

/** Captured frame metadata and pixel data. */
typedef struct {
    /** Pixel data. Always set on the mapped paths (drmtap_grab_mapped,
     *  drmtap_grab_mapped_fast). On the zero-copy path (drmtap_grab,
     *  drmtap_grab_desc) it is NOT guaranteed: it holds the raw, UNCONVERTED
     *  scanout mapping where one was possible and NULL where the scanout cannot
     *  be CPU-mapped (amdgpu GFX9+, discrete VRAM, nvidia). Do not read it after
     *  a zero-copy grab -- that it happens to work on one GPU and returns NULL on
     *  another is exactly how issue #36 was mistaken for a driver bug. */
    void *data;
    int dma_buf_fd;         /**< DMA-BUF fd (zero-copy), or -1 when the frame carries pixels */
    uint32_t width;         /**< Frame width in pixels */
    uint32_t height;        /**< Frame height in pixels */
    uint32_t stride;        /**< Bytes per row (may include padding) */
    uint32_t format;        /**< DRM fourcc (e.g., DRM_FORMAT_XRGB8888) */
    uint64_t modifier;      /**< Format modifier (e.g., DRM_FORMAT_MOD_LINEAR) */
    uint32_t fb_id;         /**< KMS framebuffer id — changes on compositor page flip */
    void *_priv;            /**< Internal — do not touch */
} drmtap_frame_info;

/**
 * @brief Capture a frame — zero-copy path.
 *
 * Returns a DMA-BUF file descriptor in frame->dma_buf_fd that can be
 * passed directly to VAAPI/V4L2 encoders without copying pixel data.
 *
 * One exception: through the privileged helper, a linear scanout on a GPU other
 * than virtio-gpu is not exported. The helper copies its pixels, and the frame
 * comes back with dma_buf_fd = -1 and frame->data pointing at those raw,
 * unconverted pixels, valid until the next grab on the same context or
 * drmtap_close().
 *
 * Otherwise THERE ARE NO USABLE CPU PIXELS HERE. This call does no conversion and no detiling.
 * `frame->data` is whatever the raw scanout mapping happened to give: still tiled where
 * the scanout is tiled, and NULL on a GPU whose scanout cannot be CPU-mapped at all
 * (amdgpu GFX9+, discrete VRAM, nvidia) -- and the call still returns 0 in both cases.
 * Reading `frame->data` after a successful `drmtap_grab` is
 * therefore not portable and renders black on those GPUs -- it was reported as a
 * capture bug (issue #36). For pixels in this process use `drmtap_grab_mapped()`;
 * to hand the buffer to another process use `drmtap_grab_desc()` plus
 * `drmtap_convert_dmabuf()` on the receiving side.
 *
 * Multi-plane scanout (0.6.0): when the CRTC blends several planes (a window the
 * compositor put on its own overlay or underlay plane, see drmtap_grab_packet())
 * there is no single buffer to hand out. This call then composes the planes like
 * drmtap_grab_mapped() does and returns PIXELS: dma_buf_fd = -1, frame->data the
 * CRTC-sized XRGB8888 frame, valid until the next grab or drmtap_close(). A
 * consumer that needs an fd to pass on uses drmtap_grab_packet() instead. ONE lit
 * plane is always returned as its buffer (an fd), also when it is stretched to the
 * CRTC or smaller than it: frame->width/height are then the buffer size, not the
 * CRTC mode (drmtap_grab_mapped() and drmtap_convert_packet() compose such a plane
 * to the CRTC size since 0.6.1). Composing loads libEGL and libGLESv2 into this
 * process; see "Which calls load" in the split section.
 *
 * @param ctx   Capture context
 * @param frame Output frame info (caller-allocated)
 * @return 0 on success, negative errno on error
 * @retval -EACCES No permission (helper not found or not configured)
 * @retval -ENODEV Display disconnected or CRTC inactive
 */
int drmtap_grab(drmtap_ctx *ctx, drmtap_frame_info *frame);

/**
 * @brief Capture a frame — mapped path.
 *
 * Returns linear 8-bit pixels in frame->data, 4 bytes each, laid out as
 * frame->format: XRGB8888 once converted (detiling, 10/16-bit and FP16
 * reduction, and since 0.6.5 the other 8-bit orders such as XBGR8888 or
 * BGRX8888), or ARGB8888 when the scanout already is. Handles GPU tiling →
 * linear conversion automatically. Since 0.6.5 a linear scanout in a format
 * with no CPU conversion (for example RGB565 or a YUV primary) is refused with
 * -ENOTSUP instead of being returned in its own layout; drmtap_grab() and
 * drmtap_grab_desc() still hand such a buffer over for a GPU import.
 *
 * frame->data stays valid until drmtap_frame_release() when
 * drmtap_frame_owns_data() returns 1. When it returns 0 the pixels are in
 * memory the context reuses: the next grab on the same context overwrites them.
 *
 * With DRMTAP_SKIP_UNCHANGED=1 an unchanged frame returns the same pointer with
 * the previous pixels, so treat frame->data as read-only (see README).
 *
 * Multi-plane scanout (0.6.0): when the CRTC blends several planes (see
 * drmtap_grab_packet()) the frame is composed the way the display shows it: the
 * CRTC size, every plane at its place, bottom to top, with its blend mode and
 * alpha, XRGB8888 in context-owned memory. Through drmtap-helper this needs a
 * 0.6.0 helper. Composition needs the EGL backend, except for linear 8-bit RGB
 * planes the CPU can compose. When it cannot compose (no EGL, an older helper,
 * more than four lit planes) the frame is ONE plane that covers the whole CRTC:
 * the primary plane when it does, else the topmost plane that does (the desktop
 * of an underlay, with a hole where the window is); if none of the four planes
 * it keeps (the primary and the first overlays in plane order) covers the CRTC
 * the call fails with a message instead of returning a window-sized frame.
 * Through a helper older than 0.6.0 an underlay gives -EAGAIN while it lasts.
 * The debug log says which fallback ran, once per context. One lit plane that is
 * stretched to the CRTC, or smaller than it, is composed to the CRTC size the same
 * way (0.6.1); when it cannot be composed the frame is that plane's buffer, at its
 * own size, and composing it is not tried again for 2 s while its shape stays the
 * same. A caller output buffer too small for the CRTC-sized frame is -ENOSPC, as
 * drmtap_set_output_buffer() says, not a fallback.
 * A tiled or compressed scanout, a framebuffer without a modifier and a composed
 * frame load libEGL and libGLESv2 into this process; one LINEAR plane that is the
 * screen does not (except through drmtap-helper on a virgl virtio-gpu). See
 * "Which calls load" in the split section.
 * A composed frame's fb_id is the PRIMARY plane's: it names no buffer holding
 * these pixels and does not change when only a window on another plane does, so
 * it is not a content key (compare pixels, or use DRMTAP_SKIP_UNCHANGED).
 *
 * @param ctx   Capture context
 * @param frame Output frame info (caller-allocated)
 * @return 0 on success, negative errno on error
 */
int drmtap_grab_mapped(drmtap_ctx *ctx, drmtap_frame_info *frame);

/**
 * @brief Capture a frame — fast persistent-mmap path.
 *
 * Like drmtap_grab_mapped() but keeps the mmap/GEM handle/prime fd alive between
 * calls, so a repeat capture of the same framebuffer skips the GetFB2 / PRIME
 * export / mmap setup (about 1 ioctl instead of ~7 syscalls). It ALWAYS re-reads
 * the current scanout and returns it as a fresh frame (return 0): a compositor can
 * render into the same framebuffer without a page flip, so treating an unchanged
 * fb_id as "skip" would miss content updates. It therefore never returns 1.
 *
 * Identity is keyed on fb_id: this path assumes a stable fb_id denotes the same
 * scanout buffer between captures. If the environment destroys a framebuffer and
 * recycles its id onto a different buffer while it is being captured (uncommon in
 * steady-state compositing, but possible across a resolution change), re-open or
 * use drmtap_grab_mapped(), which re-exports every frame.
 *
 * If the scanout cannot be CPU-mapped (amdgpu GFX9+, discrete VRAM, nvidia) and
 * an EGL backend is available, the call transparently falls back to EGL-detiling
 * the exported fd instead of returning -ENOMEM. Such a frame is not cached — the
 * fd is re-exported each grab — and -ENOMEM is returned only when no EGL fallback
 * is possible. Checking for that fallback loads libEGL even for a LINEAR buffer,
 * which then fails with -EIO.
 *
 * This path has no bit-6 swizzle check: on i915 up to gen7 without EGL a swizzled
 * tiled scanout comes out wrong with no error. drmtap_grab_mapped() in a process
 * that captures directly (not through drmtap-helper) reads such a buffer through
 * the GTT (0.6.2).
 *
 * The returned frame->data pointer is valid until the NEXT call to this
 * function OR until drmtap_close(). Do NOT call drmtap_frame_release()
 * on frames from this function — cleanup is automatic.
 * With DRMTAP_SKIP_UNCHANGED=1 an unchanged frame returns the same pointer with
 * the previous pixels, so treat frame->data as read-only (see README).
 *
 * REQUIRES CAP_SYS_ADMIN IN THE CALLING PROCESS. Unlike `drmtap_grab_mapped()`, this
 * entry point has NO helper fallback: caching a persistent CPU mapping per framebuffer
 * is the whole point of it, and the helper hands over a fresh fd per grab, so there is
 * nothing stable to cache. Without the capability it returns -EACCES on every call, on
 * any GPU, and `drmtap_error()` names `drmtap_grab_mapped()` as the call to use instead.
 *
 * Multi-plane scanout (0.6.0): a frame of several planes is composed as in
 * drmtap_grab_mapped() and nothing is cached for it (the GPU import cache still
 * avoids re-importing the buffers). A single-plane frame takes the cached path as
 * before, unless its plane is stretched to the CRTC or smaller than it: that one is
 * composed to the CRTC size the same way (0.6.1). Finding out which costs one
 * property read per plane that can drive the CRTC (five on an Intel pipe), plus one
 * CRTC read when a single plane is lit (0.6.1), which replaced the per-frame
 * drmModeGetPlane.
 *
 * @param ctx   Capture context
 * @param frame Output frame info (caller-allocated, reused between calls)
 * @return 0 = frame captured, negative errno on error
 * @retval -EACCES The process lacks CAP_SYS_ADMIN (no helper fallback on this path)
 */
int drmtap_grab_mapped_fast(drmtap_ctx *ctx, drmtap_frame_info *frame);

/**
 * @brief Release a captured frame's resources.
 *
 * Must be called after drmtap_grab() or drmtap_grab_mapped().
 * Safe to call with NULL ctx or zeroed frame.
 *
 * @param ctx   Capture context
 * @param frame Frame to release
 */
void drmtap_frame_release(drmtap_ctx *ctx, drmtap_frame_info *frame);

/**
 * @brief Whether frame->data is memory the frame itself releases.
 *
 * Returns 1 when frame->data is the frame's own mapping, which stays valid until
 * drmtap_frame_release() on that frame whatever the context does in between. Returns 0
 * when it points into memory the frame does not own: the context's conversion buffer or
 * the privileged helper's receive buffer, which the next grab on the same context
 * overwrites and may reallocate, or a buffer set with drmtap_set_output_buffer(). A
 * caller that keeps a frame's pixels past the next grab copies them when this is 0.
 * Returns 0 for a NULL frame or a frame without data.
 *
 * @param frame Frame filled by a grab
 * @return 1 if the frame owns its pixel data, 0 otherwise
 */
int drmtap_frame_owns_data(const drmtap_frame_info *frame);

/* ========================================================================= */
/* Split capture: privileged export + unprivileged convert                   */
/* ========================================================================= */
/*
 * These entry points let a caller that already owns a privilege boundary
 * (e.g. a root service + an unprivileged worker) run the DRM export and the
 * GPU detile/convert in DIFFERENT processes, so the EGL/GLES and vendor GPU
 * driver stack never load into the privileged one.
 *
 *   privileged side:   drmtap_open() + drmtap_grab_desc() or drmtap_grab_packet()
 *                      -> dma_buf fds + metadata (minimal DRM ops only; libEGL and
 *                       libGLESv2 are dlopen'd lazily, and these two calls never
 *                       reach them, so the GPU stack never maps here)
 *   unprivileged side: drmtap_open_render() + drmtap_convert_dmabuf()
 *                      (imports the fd, EGL-detiles, converts to linear RGBA)
 *
 * The fd + metadata are carried between the two processes by the caller
 * (e.g. over a unix socket with SCM_RIGHTS) — libdrmtap does not impose a
 * wire format.
 *
 * Which calls load libEGL/libGLESv2 into the calling process:
 *   never:  drmtap_grab_desc(), drmtap_grab_packet(), and every call in a setuid,
 *           setgid or file-capability process;
 *   when the frame needs the GPU:  drmtap_grab() (a screen of several planes,
 *           composed), drmtap_grab_mapped() and drmtap_grab_mapped_fast() (a tiled
 *           or compressed scanout, a framebuffer without a modifier, several
 *           planes, or one plane scaled or smaller than the screen); one plane
 *           with a LINEAR modifier that is the screen does not (0.6.2 and 0.6.3
 *           did on i915, fixed in 0.6.4), except through drmtap-helper on a
 *           virtio-gpu with virgl and in drmtap_grab_mapped_fast() when the
 *           buffer cannot be CPU-mapped;
 *   always: drmtap_convert_dmabuf() and drmtap_convert_packet().
 * DRMTAP_NO_EGL=1 keeps every call from loading them.
 *
 * Since 0.6.0 the packet API further down (drmtap_grab_packet() +
 * drmtap_convert_packet()) is the split capture that also covers a scanout made of
 * several planes; drmtap_grab_desc() describes one buffer and documents what it
 * does when the screen is more than one.
 */

/* Electro-optical transfer function of a scanout, from the connector
 * HDR_OUTPUT_METADATA infoframe (kernel/CTA-861 numbering). PQ and (since
 * 0.6.2) HLG are tone-mapped to SDR; anything else gets the plain bit-depth
 * reduction. */
#define DRMTAP_EOTF_SDR  0  /**< traditional gamma SDR (or no HDR metadata) */
#define DRMTAP_EOTF_PQ   2  /**< SMPTE ST 2084 (HDR10) */
#define DRMTAP_EOTF_HLG  3  /**< Hybrid Log-Gamma (BT.2100) */

/**
 * @brief Descriptor of an externally-supplied scanout DMA-BUF.
 *
 * On the privileged exporter side use drmtap_grab_desc() to fill it in one
 * call; ship it (plus the dma_buf_fd) over IPC to the unprivileged converter.
 * num_planes/offsets/pitches carry the auxiliary planes of compressed layouts
 * (e.g. Intel CCS: main surface + CCS aux + clear-color) — these are NOT
 * present in drmtap_frame_info, so a split consumer must use drmtap_grab_desc
 * (not drmtap_grab alone) to capture a CCS or HDR scanout losslessly. All
 * planes live inside the one dma_buf_fd, as DRM GetFB2 reports them.
 */
typedef struct {
    int dma_buf_fd;         /**< Scanout DMA-BUF. May be -1 for an fb_id this
                                 context has already imported (see
                                 drmtap_convert_dmabuf). */
    uint32_t width;         /**< Frame width in pixels */
    uint32_t height;        /**< Frame height in pixels */
    uint32_t format;        /**< DRM fourcc of the scanout */
    uint64_t modifier;      /**< DRM format modifier (tiling/compression) */
    uint32_t fb_id;         /**< KMS framebuffer id — the import-once cache
                                 key. 0 disables caching for this frame. */
    uint32_t num_planes;    /**< Used entries in offsets/pitches (1..4);
                                 0 is treated as 1 */
    uint32_t offsets[4];    /**< Per-plane byte offsets into the DMA-BUF */
    uint32_t pitches[4];    /**< Per-plane strides in bytes; pitches[0] is the
                                 main surface stride */
    uint32_t hdr_eotf;      /**< DRMTAP_EOTF_*: PQ (and since 0.6.2 HLG)
                                 triggers the HDR->SDR tone-map */
    uint32_t hdr_max_nits;  /**< Mastering/content peak luminance (cd/m2),
                                 0 = unknown */
} drmtap_dmabuf_desc;

/**
 * @brief Capture a frame AND emit a complete DMA-BUF descriptor for the split.
 *
 * The privileged-exporter counterpart to drmtap_convert_dmabuf(): does a
 * zero-copy grab and fills @p desc with everything the unprivileged converter
 * needs — the dma_buf_fd, geometry, format/modifier, fb_id, the full plane
 * layout (num_planes/offsets/pitches, incl. Intel CCS aux planes) and the
 * connector HDR state (eotf/max_nits). drmtap_grab() alone cannot produce
 * these last two — drmtap_frame_info has no plane array or HDR fields — so a
 * split consumer that must handle compressed (CCS) or HDR scanouts has to use
 * this entry point.
 *
 * @p frame is also populated (same as drmtap_grab) and OWNS the resources:
 * release it with drmtap_frame_release() once the fd has been sent. @p desc is
 * a metadata snapshot safe to serialize over IPC, with ONE caveat: desc.dma_buf_fd
 * is an integer valid only in THIS (exporter) process — it aliases @p frame's fd.
 * Transfer the fd itself out of band (SCM_RIGHTS); on the receiving side the
 * converter must OVERWRITE desc.dma_buf_fd with the fd number it received before
 * calling drmtap_convert_dmabuf(), and owns/closes that received fd. Fails with
 * -ENOTSUP if the capture path produced pixels but no transferable dma-buf.
 * No GPU library is loaded by this call.
 *
 * Multi-plane scanout (0.6.0). The descriptor carries ONE buffer. When the CRTC
 * blends several planes (see drmtap_grab_packet()) this call keeps today's
 * behaviour where it is still a usable picture, and refuses where it is not:
 *   - the PRIMARY plane covers the whole CRTC (other planes sit on top of it, an
 *     overlay window): it returns the primary plane as before. The overlay
 *     window is NOT in the frame;
 *   - the primary plane does not cover the CRTC (the desktop is on an overlay
 *     plane with a transparent hole and a window sits below it on the primary, an
 *     underlay): for the first 2 seconds of a continuous underlay it returns
 *     -EAGAIN and no frame. Keep showing the last frame; KWin 6.8 went back to
 *     one plane after 1.1 to 1.4 s when a window opened. After 2 seconds, so that
 *     a consumer that gives up after a few seconds of -EAGAIN keeps its stream,
 *     it returns the topmost lit plane that covers the whole CRTC (the desktop):
 *     same size as the screen, with the window under it showing as that plane's
 *     transparent hole, and keeps doing so until the underlay ends. When no lit
 *     plane covers the CRTC it keeps returning -EAGAIN. Through drmtap-helper,
 *     an underlay with more than four lit planes gives -EAGAIN while it lasts;
 *   - ONE lit plane stretched to the CRTC, or smaller than it: the descriptor is
 *     that buffer, at its own size (the packet and mapped paths compose it to the
 *     CRTC size since 0.6.1; one descriptor cannot scale or place).
 * Only the packet API (drmtap_grab_packet() + drmtap_convert_packet()) captures
 * those frames whole.
 *
 * @param ctx   Capture context (a real KMS context from drmtap_open)
 * @param desc  Output descriptor (value type; ship over IPC, fixing up the fd)
 * @param frame Output frame — owns the dma_buf_fd; release when done
 * @return 0 on success, negative errno on error
 * @retval -EAGAIN The CRTC is in a multi-plane state one buffer cannot describe
 *                 (an underlay, first 2 s, see above); no frame, try again
 */
int drmtap_grab_desc(drmtap_ctx *ctx, drmtap_dmabuf_desc *desc,
                     drmtap_frame_info *frame);

/**
 * @brief Open an UNPRIVILEGED, render-only context for drmtap_convert_dmabuf().
 *
 * Opens a DRM render node only. It does NOT open a KMS card, spawn the
 * privileged helper, or enumerate displays, and it needs no elevated
 * capability. Grab entry points return -ENOTSUP on this context.
 *
 * On a multi-GPU host the node matters: a scanout DMA-BUF exported by one GPU
 * can be impossible to import into another vendor's render node (incompatible
 * tiling modifiers), and the choice is made once, here. Pass the exporting
 * device's node explicitly whenever it is known — drmtap_render_node() on the
 * capture context names it. With NULL, auto-selection prefers the render node
 * of a card that is actively driving a display (read from sysfs, so it needs no
 * rights on the KMS cards) over a compute/offload GPU with no outputs, and only
 * falls back to "the first openable node" when nothing can be ranked.
 *
 * @param render_node Render node path (e.g. "/dev/dri/renderD128"),
 *                    or NULL to auto-select (see above).
 * @return Context handle, or NULL on error (call drmtap_error(NULL) for message)
 */
drmtap_ctx *drmtap_open_render(const char *render_node);

/**
 * @brief A capturable DRM device, as reported by drmtap_list_devices().
 *
 * Layout is FROZEN: like drmtap_dmabuf_desc it is written into caller-owned
 * storage, so a future addition must come as a new accessor, never as a new
 * field here (a bigger struct written by a newer .so would overrun a consumer
 * built against an older header).
 */
typedef struct {
    char path[64];          /**< KMS card node, e.g. "/dev/dri/card1" */
    char render_node[64];   /**< Render node, or "" if the device has none */
    char driver[32];        /**< Kernel driver, e.g. "i915", "nvidia-drm" */
    uint32_t display_count; /**< CRTCs actively scanning out on this device */
} drmtap_device;

/**
 * @brief Enumerate every DRM device with KMS resources.
 *
 * A drmtap context is bound to ONE device, so on a multi-GPU host a single
 * context can never advertise the displays of the other cards: drmtap_open()
 * settles on the first card with an active CRTC and drmtap_list_displays() then
 * only ever sees that one. This is the discovery step a multi-GPU consumer
 * needs — open one context per device (drmtap_open with the reported @c path)
 * and enumerate each, instead of silently capturing a single card.
 *
 * Devices with no active display are reported too, with display_count 0, so the
 * caller can still open one and see its connected-but-dark connectors; sorting
 * or filtering on display_count is left to the caller. Each card is opened
 * briefly to read its KMS resources, so this needs the same rights as
 * drmtap_open (it is meant for the privileged/exporter side); cards that cannot
 * be opened are skipped rather than failing the whole enumeration. Connector
 * state is NOT re-probed, so calling this does not disturb a live display.
 *
 * @param out       Caller array to fill
 * @param max_count Capacity of @p out
 * @return Number of devices written (0 or more), or negative errno on error
 */
int drmtap_list_devices(drmtap_device *out, int max_count);

/**
 * @brief Render node (/dev/dri/renderD*) of the device backing @p ctx.
 *
 * The deterministic answer to "which render node can import THIS context's
 * scanout": the privileged exporter calls it on its capture context and passes
 * the string to the unprivileged converter's drmtap_open_render(), so a
 * multi-GPU host converts on the GPU that exported the frame instead of
 * whichever node happened to be picked by auto-selection.
 *
 * Deliberately NOT part of drmtap_dmabuf_desc: that struct is written by
 * drmtap_grab_desc() into caller-owned storage, so growing it would corrupt a
 * consumer built against an older header but running against a newer .so (the
 * dlopen-by-soname deployment this library is designed for). Carrying the node
 * as its own accessor keeps the descriptor layout frozen; a consumer that
 * dlopens can simply treat an absent symbol as "old library, keep the previous
 * behaviour".
 *
 * @param ctx Context (typically a capture context from drmtap_open)
 * @return Node path owned by @p ctx and valid until drmtap_close(), or NULL if
 *         the device exposes no render node (e.g. a display-only KMS device)
 */
const char *drmtap_render_node(drmtap_ctx *ctx);

/**
 * @brief Convert an externally-supplied scanout frame to linear RGBA.
 *
 * On success frame->data points to context-owned pixels valid until the next
 * convert on this context or drmtap_close(). Do NOT free it and do NOT call
 * drmtap_frame_release() on it — there is nothing per-frame to release.
 * With DRMTAP_SKIP_UNCHANGED=1 an unchanged frame returns the same pointer with
 * the previous pixels, so treat frame->data as read-only (see README).
 * ALWAYS read the returned frame->format, ->stride and ->modifier to describe
 * the buffer:
 *   - the GPU (EGL) path normalizes every input to XRGB8888, stride width*4,
 *     modifier LINEAR;
 *   - the CPU fallback (used when no EGL backend is available, when EGL is
 *     refused because a Mesa before 23.1 renders in software (since 0.6.6),
 *     or when the EGL conversion fails) also
 *     returns LINEAR width*4 pixels, XRGB8888 or ARGB8888 (since 0.6.5 it
 *     reorders XBGR8888, BGRX8888 and the other 8-bit orders too).
 * A well-behaved caller reads frame->format/->stride rather than assuming a
 * fixed layout.
 *
 * Import-once: the DMA-BUF import (EGLImage) is cached keyed by desc->fb_id
 * plus the buffer's identity (its dma-buf inode), so a fb_id the compositor
 * recycles onto a NEW buffer re-imports instead of serving stale pixels. The
 * compositor cycles a small pool of framebuffers, so after the first few
 * frames every convert hits the cache and no per-frame import happens. For a
 * known fb_id desc->dma_buf_fd may be -1; whenever the fb_id is new — or was
 * recycled — a valid fd must be supplied. The cached import holds its own
 * reference on the buffer, so the caller may close its fd right after the
 * call. DRMTAP_NO_IMAGE_CACHE=1 forces a fresh import per frame (debug aid).
 *
 * Threading: call convert AND drmtap_close for a given context from the SAME
 * thread. The EGL state and its cached imports are thread-local; closing on a
 * different thread cannot release them and would strand the cached buffers.
 *
 * The descriptor and its fd cross an IPC boundary and are treated as untrusted.
 * Whenever desc->dma_buf_fd >= 0 the fd is validated UP FRONT, before EITHER
 * conversion path touches it: the geometry is validated, the fd MUST be a
 * genuine DMA-BUF (a non-dma-buf fd is rejected -- only an immutable dma-buf is
 * safe to mmap and read without a truncate-mid-read fault), and it must be
 * large enough to back the declared frame (offset + stride*height); anything
 * else returns -EINVAL rather than faulting. This gates the EGL import — which
 * would otherwise reach eglCreateImage unbounded — as well as the CPU fallback.
 *
 * When no GPU path is usable the conversion falls back to a CPU mmap +
 * deswizzle of the fd (same pipeline as the in-process grab), which repeats the
 * same size check. On i915 a tiled buffer with a bit-6 address swizzle (gen3 to
 * gen7, 0.6.2) is read through a GTT mapping instead; the call fails with a
 * message when the buffer cannot be imported to check, is not uncached, or
 * cannot be GTT-mapped.
 *
 * Note on HDR CRTC GAMMA_LUT: drmtap_dmabuf_desc is ABI-frozen and cannot carry
 * a CRTC GAMMA_LUT. Compositors that render Gamma 2.2 into the scanout plane
 * and apply the PQ OETF in the CRTC GAMMA_LUT (e.g. KWin 6 HDR) require the
 * packet path (drmtap_grab_packet() + drmtap_convert_packet()).
 *
 * @param ctx   Context from drmtap_open_render() (or any context with a
 *              usable EGL backend)
 * @param desc  Input frame descriptor (metadata from the exporter)
 * @param frame Output frame (data/format/stride/modifier filled on return)
 * @return 0 on success, negative errno on error
 */
int drmtap_convert_dmabuf(drmtap_ctx *ctx, const drmtap_dmabuf_desc *desc,
                          drmtap_frame_info *frame);

/* ========================================================================= */
/* Split capture of a multi-plane scanout: the libdrmtap packet (0.6.0)      */
/* ========================================================================= */
/*
 * What is on the panel is not always one framebuffer. A compositor can put a
 * window on its own KMS plane, above the desktop (an overlay) or below a desktop
 * that has a transparent hole for it (an underlay), and the display engine blends
 * the planes on the way out. KWin 6.8 does this on Intel when one output is
 * enabled (rustdesk/rustdesk#17187). drmtap_grab_desc() describes ONE buffer, so
 * it cannot carry such a frame.
 *
 * The packet carries every lit plane of the CRTC: an opaque, versioned byte string
 * plus an array of DMA-BUF fds. The exporter fills it with drmtap_grab_packet(),
 * the caller moves the bytes and the fds to the converter (one sendmsg with
 * SCM_RIGHTS on a SOCK_SEQPACKET socket is enough; on SOCK_STREAM, frame the
 * bytes yourself) without looking inside, and the converter turns them into
 * one CRTC-sized XRGB8888 frame with drmtap_convert_packet(). A later change to
 * what a frame is made of stays inside libdrmtap, on both ends.
 *
 *   exporter:  drmtap_grab_packet(ctx, &pkt);
 *              sendmsg(bytes = pkt.bytes[0..pkt.len), SCM_RIGHTS = pkt.fds[0..pkt.nfds));
 *              drmtap_packet_release(&pkt);
 *   converter: recvmsg(...);   (reject MSG_TRUNC / MSG_CTRUNC)
 *              drmtap_convert_packet(rctx, bytes, len, fds, nfds, &frame);
 *              close the received fds.
 *
 * Both ends must run 0.6.0 or later for SDR packets; HDR packets carrying a
 * CRTC GAMMA_LUT trailer (flag 0x0001) require 0.6.2 or later on both ends (an
 * older drmtap_convert_packet() rejects non-zero packet flags with -EINVAL).
 * examples/packet_capture.c is a complete two-process example.
 */

/** Largest packet in bytes (a version-1 packet of four layers is 548, or 932 with a CRTC GAMMA_LUT trailer). */
#define DRMTAP_PACKET_MAX_BYTES 1024
/** Most fds a packet carries: four layers of up to four buffer objects. */
#define DRMTAP_PACKET_MAX_FDS 16

/**
 * @brief A packet as drmtap_grab_packet() fills it.
 *
 * Layout is FROZEN, like drmtap_dmabuf_desc and drmtap_device: it is written into
 * caller-owned storage, so it never grows. What a frame contains can change
 * inside `bytes` (which is versioned), never in this struct.
 */
typedef struct {
    uint8_t  bytes[DRMTAP_PACKET_MAX_BYTES]; /**< Opaque. Send bytes[0..len) as they are */
    uint32_t len;                            /**< Used bytes */
    uint32_t nfds;                           /**< Used entries of fds[] */
    int      fds[DRMTAP_PACKET_MAX_FDS];     /**< DMA-BUF fds, owned by the packet */
} drmtap_packet;

/**
 * @brief Capture every lit plane of the CRTC into a packet (exporter side).
 *
 * Reads the lit non-cursor planes of the context's CRTC (framebuffer, source and
 * destination rectangles, zpos, alpha, blend mode, rotation, YCbCr encoding and
 * range), exports each framebuffer as a read-only DMA-BUF, and reads the planes
 * again: if the compositor flipped in between, it reads and exports them once
 * more and uses that second result, so a packet is one frame unless the
 * compositor flipped again during that second export. A single-plane scanout
 * makes a packet of one layer. When that layer is the screen as it is (it covers
 * the CRTC and is not scaled), an RGB layer of 32 or 64 bits per pixel converts
 * exactly like drmtap_grab_desc() + drmtap_convert_dmabuf(); a YUV, 16-bit or
 * 24-bit layer goes through the EGL composer (-ENOTSUP without EGL). A single
 * layer stretched to the CRTC, or smaller than it, is composed to the CRTC size
 * (0.6.1; before, the frame was the size of its buffer).
 *
 * More than four lit planes: the packet carries one plane that covers the CRTC
 * (the primary plane when it does, else the topmost covering plane), or the call
 * fails with -E2BIG when none of the four planes it keeps (the primary and the
 * first overlays in plane order) covers it (the debug log says so once per
 * context). Without CAP_SYS_ADMIN the planes come from drmtap-helper; a helper
 * older than 0.6.0 cannot export layers, and the packet then follows
 * drmtap_grab_desc() (covering plane, or -EAGAIN while an underlay lasts). The
 * same holds through a 0.6.0 helper when more than four planes are lit, so an
 * underlay with more than four lit planes gives -EAGAIN while it lasts.
 *
 * The packet owns its fds: call drmtap_packet_release() once they are sent (also
 * after a failed send). No GPU library is loaded by this call.
 *
 * @param ctx Capture context (from drmtap_open, not drmtap_open_render)
 * @param pkt Output, caller-owned
 * @return 0 on success, negative errno on error (pkt then owns no fd)
 * @retval -ENODEV No plane is scanning out on the CRTC
 * @retval -E2BIG More than four lit planes and none of the four kept covers the CRTC
 * @retval -ENOTSUP Render-only context
 */
int drmtap_grab_packet(drmtap_ctx *ctx, drmtap_packet *pkt);

/**
 * @brief Close the fds a packet owns and empty it. Safe on an empty or NULL packet.
 */
void drmtap_packet_release(drmtap_packet *pkt);

/**
 * @brief Convert a packet into one frame (converter side).
 *
 * The result is the CRTC as the panel shows it: every layer drawn bottom to top
 * over a black background, each scaled from its source rectangle into its
 * destination rectangle, rotated or reflected as its plane is, and blended with
 * the plane's pixel blend mode and alpha. frame->width/height are the CRTC mode,
 * and the pixels are XRGB8888 at stride width*4 (read frame->format and
 * ->stride anyway, as with drmtap_convert_dmabuf()). A one-layer RGB packet of 32
 * or 64 bits per pixel whose layer is the screen as it is (it covers the CRTC and is
 * not scaled) converts as drmtap_convert_dmabuf() does with the descriptor of that
 * buffer: the buffer at its own size, unrotated. A one-layer YUV, 16-bit or 24-bit
 * packet of such a layer, or a layer whose planes are in separate buffers, gives the
 * same picture through the GPU, and needs EGL. Any other one-layer packet (a plane
 * stretched to the CRTC, or smaller than it) is composed to the CRTC size like a
 * packet of several layers (0.6.1; before, the frame was the size of its buffer).
 * frame->data is context-owned, valid until the next convert or drmtap_close();
 * do not call drmtap_frame_release() on it. drmtap_set_output_buffer() and
 * DRMTAP_SKIP_UNCHANGED apply as they do to drmtap_convert_dmabuf().
 * frame->fb_id of a composed frame is the primary plane's and does not track the
 * content (a window on another plane can change while it stays the same): do not
 * use it as a content key. After a composed convert, drmtap_plane_rotation() on
 * this context answers ROTATE_0. After a convert of ONE layer as its buffer (a
 * one-layer packet whose layer is the screen, or the one-layer fallback below) it answers the rotation of that plane as the
 * exporter read it, since that buffer is not turned. The exporter's own answer after
 * drmtap_grab_packet() assumes the packet will be composed, so a consumer that
 * turns frames by the rotation asks the converting context, after each convert.
 *
 * The bytes and the fds cross a privilege boundary and are treated as hostile.
 * The packet is checked field by field before anything is used (magic, version,
 * lengths, layer count, that the declared fd count equals @p nfds, that every
 * plane indexes one of them, that every rectangle lies inside its framebuffer,
 * every enum is in range), and every fd must be a genuine DMA-BUF large enough for
 * the planes that use it. Anything else is -EINVAL, before any import or mmap.
 *
 * The fds stay the caller's: this call never closes them. The GPU import keeps
 * its own reference, so they can be closed right after.
 *
 * Composition needs the EGL backend. Without it (a -Degl=disabled build, no
 * libEGL, a setuid or file-capability process) the CPU composes layers that are
 * linear XRGB8888, ARGB8888, XBGR8888 or ABGR8888 with no rotation; a packet with
 * any other layer converts the one plane that covers the CRTC (the primary plane
 * when it does, else the topmost covering plane), or fails with a message when none covers it; a one-layer packet
 * that cannot be composed converts its layer as its buffer, at its own size; the
 * debug log says which, once per context. A one-layer YUV, 16-bit or 24-bit packet has no such fallback:
 * it fails with -ENOTSUP without EGL.
 *
 * @param ctx   Context from drmtap_open_render() (or any context with EGL)
 * @param bytes Packet bytes as received
 * @param len   Their length
 * @param fds   The fds received with them, in order
 * @param nfds  How many
 * @param frame Output frame
 * @return 0 on success, negative errno on error
 * @retval -EINVAL Malformed packet, or an fd that is not a large enough DMA-BUF
 * @retval -EPROTO Not a libdrmtap packet
 * @retval -EPROTONOSUPPORT A packet version this library does not read (update it)
 * @retval -ENOTSUP No EGL, and a layer the CPU cannot convert with no covering plane to fall back to
 */
int drmtap_convert_packet(drmtap_ctx *ctx, const void *bytes, size_t len,
                          const int *fds, size_t nfds, drmtap_frame_info *frame);

/* ========================================================================= */
/* Cursor Capture                                                            */
/* ========================================================================= */

/** Cursor state: position, image, and visibility. */
typedef struct {
    /**
     * Top-left corner of the cursor IMAGE, not the click point: the plane's
     * `CRTC_X`/`CRTC_Y`, in this CRTC's physical scanout pixels and relative to
     * this CRTC's origin — not to a multi-monitor desktop origin, and not in the
     * compositor's logical (scaled) coordinates. The pointer itself is at
     * `(x + hot_x, y + hot_y)` where the hotspot is known. Tracks the pointer on
     * bare metal too; reads 0 while `visible` is 0, see `drmtap_get_cursor`.
     */
    int32_t x, y;
    /**
     * Hotspot within the cursor image, and `0` unless the driver exposes it:
     * `HOTSPOT_X`/`HOTSPOT_Y` are plane properties only para-virtualized drivers
     * (`virtio-gpu`, `vmwgfx`, `qxl`, `vboxvideo`) create, so on bare metal
     * (i915, amdgpu, nvidia) these are always `0`. Whether a `(0, 0)` here is a
     * real hotspot or the absence of the properties is NOT visible in these two
     * fields — ask `drmtap_cursor_hotspot_valid()`, which is the only way to tell
     * them apart. See the cursor entry in the README's Known Limitations for the
     * two ways to recover an absent hotspot, one of which is exact.
     */
    int32_t hot_x, hot_y;
    uint32_t width, height; /**< Cursor image dimensions */
    uint32_t *pixels;       /**< ARGB8888 premultiplied alpha (NULL if hidden) */
    int visible;            /**< 1 = visible, 0 = hidden */
    void *_priv;            /**< Internal — do not touch */
} drmtap_cursor_info;

/**
 * @brief Get current cursor state (position + image).
 *
 * Cursor is returned separately from the framebuffer so remote desktop
 * clients can render it on the client side for lower latency.
 *
 * A cursor with no plane bound to the CRTC is reported as `visible = 0` and success,
 * not as an error: both a hidden hardware cursor and an idle pointer that the compositor
 * has stopped scanning out clear that binding, so an error there would make a consumer
 * keep painting a stale cursor. The whole struct is cleared on entry, so a hidden
 * result carries no position: `pixels` is NULL and every numeric field reads 0.
 * Only `visible` is meaningful there - 0,0 is not where the cursor is.
 *
 * @param ctx    Capture context
 * @param cursor Output cursor info (caller-allocated)
 * @return 0 on success (hidden included), negative errno on error
 */
int drmtap_get_cursor(drmtap_ctx *ctx, drmtap_cursor_info *cursor);

/**
 * @brief Whether this cursor's hotspot was read from the driver, or is just zero.
 *
 * `hot_x`/`hot_y` cannot answer this on their own: a plane that does not expose
 * `HOTSPOT_X`/`HOTSPOT_Y` leaves them at `(0, 0)`, which is also a perfectly
 * legal hotspot for a driver that does expose them. A consumer that guesses the
 * hotspot from the cursor bitmap when it reads `(0, 0)` therefore overrides a
 * real measurement on any driver that reports a top-left hotspot; one that
 * trusts `(0, 0)` instead puts the pointer at the image corner everywhere else.
 * This tells the two apart, for the cursor sample in hand rather than by
 * re-reading the properties (which could race with a shape change).
 *
 * BOTH properties must have been read for the hotspot to count as measured: a
 * plane exposing only one of them is not a source of a hotspot, and a half-read
 * pair would be a coordinate mixed with a zero.
 *
 * @param cursor A cursor filled by `drmtap_get_cursor()` and not yet released.
 * @param valid  Set to 1 if the hotspot came from the properties, else 0.
 * @return 0 on success; `-EINVAL` if either pointer is NULL; `-ENOTSUP` if this
 *         sample carries no provenance at all, which is what a cursor filled by
 *         a build older than this entry point looks like. `-ENOTSUP` means "no
 *         answer", never "not measured" — do not fold it into `*valid`.
 */
int drmtap_cursor_hotspot_valid(const drmtap_cursor_info *cursor, int *valid);

/**
 * @brief Release cursor resources.
 * @param ctx    Capture context
 * @param cursor Cursor to release
 */
void drmtap_cursor_release(drmtap_ctx *ctx, drmtap_cursor_info *cursor);

/* ========================================================================= */
/* Info & Debug                                                              */
/* ========================================================================= */

/**
 * @brief Get last error message (human-readable).
 *
 * Every negative return of a call that takes this context leaves a message here,
 * written during that call (0.6.0; before, some returns left none or an older one).
 * With ctx NULL: the calling thread's message from the last failure of a call that
 * has no context (drmtap_open(), drmtap_open_render(), drmtap_list_devices(), the
 * pixel helpers, drmtap_cursor_hotspot_valid()) or that was passed a NULL ctx.
 *
 * @param ctx Capture context (may be NULL)
 * @return Error string (do not free), or NULL if no error
 */
const char *drmtap_error(drmtap_ctx *ctx);

/**
 * @brief Get GPU driver name.
 *
 * @param ctx Capture context
 * @return Driver name (e.g., "i915", "amdgpu", "nvidia", "virtio_gpu"),
 *         or NULL if not yet detected
 */
const char *drmtap_gpu_driver(drmtap_ctx *ctx);

/**
 * @brief The `rotation` the primary plane of this context's CRTC is scanning out with.
 *
 * Whether a captured frame is already in the orientation the user sees depends on WHO
 * rotated the output. When the driver's plane can rotate and the compositor uses it
 * (i915 + mutter at 180, measured), the framebuffer holds the upright logical desktop and
 * the hardware turns it on the way to the panel: a consumer must not turn that frame.
 * When the plane cannot (virtio-gpu, vmwgfx: no `rotation` property at all) the
 * compositor draws the framebuffer already turned, so the capture comes out sideways or
 * upside down and the consumer has to turn it back by the output transform. `wl_output`
 * cannot tell the two apart; this property can. A consumer leaves the frame alone when the
 * plane rotated or reflected it (anything but DRM_MODE_ROTATE_0), and turns it by the whole
 * output transform when the plane is at DRM_MODE_ROTATE_0 or has no such property. The two
 * are not subtracted: a compositor programs the plane from the CRTC transform, which also
 * folds in the panel orientation of the connector, and `wl_output` does not carry that
 * (read from the mutter source, not measured).
 *
 * Answers for the plane the last grab read its framebuffer from (before any grab: the
 * plane a grab would use), so the rotation belongs to the same plane as the frame. Read
 * at the time of the call, not from a cached frame: call it right after the grab. Costs
 * one OBJ_GETPROPERTIES per call once the property id is known.
 *
 * Composed frames (0.6.0). When the last frame was composed from several planes
 * (drmtap_grab(), drmtap_grab_mapped(), drmtap_grab_mapped_fast() on a multi-plane
 * CRTC, drmtap_convert_packet() of a packet with several layers, and
 * drmtap_grab_packet() on the exporter when its packet has several layers) the
 * answer is DRM_MODE_ROTATE_0 and 0: every plane was drawn with its own rotation,
 * so the frame is already the CRTC raster, like a framebuffer the compositor
 * rotated in software, and the consumer turns it by the output transform. This
 * also answers on a drmtap_open_render() context after such a convert (it answers
 * -ENOTSUP there otherwise). When drmtap_convert_packet() converted ONE layer (a
 * one-layer packet, or a packet it could not compose), the answer is that plane's
 * rotation as carried in the packet (the buffer is unrotated), on any context.
 * drmtap_convert_dmabuf() clears both answers: after it, a drmtap_open_render()
 * context answers -ENOTSUP again.
 *
 * @param ctx      Capture context from drmtap_open()
 * @param rotation Set to the DRM rotation bitmask: DRM_MODE_ROTATE_0 (0x1),
 *                 DRM_MODE_ROTATE_90 (0x2), DRM_MODE_ROTATE_180 (0x4),
 *                 DRM_MODE_ROTATE_270 (0x8), optionally with DRM_MODE_REFLECT_X (0x10)
 *                 or DRM_MODE_REFLECT_Y (0x20). Exactly one ROTATE bit is set.
 * @return 0 on success; -ENOTSUP when the plane has no `rotation` property (the
 *         compositor can only have rotated in software, so treat it as ROTATE_0);
 *         -ENOENT when no primary plane is bound to the CRTC (nothing scanning out);
 *         -EINVAL on a null argument; another -errno when the properties cannot be read
 *         (a failed read is not cached as "absent": the next call looks again).
 *         Added in 0.5.8.
 */
int drmtap_plane_rotation(drmtap_ctx *ctx, uint32_t *rotation);

/**
 * @brief Exact refresh rate of the CRTC this context captures, as a fraction.
 *
 * The refresh in hertz is *num / *den, reduced. It is computed from the CRTC's
 * current mode the way the kernel computes vrefresh (pixel clock over the
 * horizontal and vertical totals, with interlace, doublescan and vscan) but is
 * not rounded to whole hertz, so cinema and broadcast rates keep their value:
 * a 1080p mode programmed at 148352 kHz reads 148352/2475 (59.94020 Hz) and one
 * at 74176 kHz with a 2750 total 296704/12375 (23.97608 Hz), where
 * drmtap_display.refresh_hz reads 60 and 24. This is the rate the mode is
 * programmed to; the kernel stores the pixel clock in kHz, so it can differ from
 * the nominal 60000/1001 or 24000/1001 by a few parts per million.
 *
 * No connector is probed: once the CRTC is known it is one
 * DRM_IOCTL_MODE_GETCRTC, so it is cheap to call again to follow a mode change.
 * On a context opened with crtc_id 0 the first call (unless a grab ran first)
 * also picks the CRTC a grab would pick, and keeps that choice. With variable
 * refresh (VRR) it is the mode's nominal rate, the fastest the panel goes. A
 * CRTC that is only blanked (DPMS off) keeps its mode and still answers.
 *
 * @param ctx Capture context (not a drmtap_open_render() context)
 * @param num Set to the numerator (hertz) on success
 * @param den Set to the denominator on success, never 0
 * @return 0 on success; -EINVAL for a NULL argument; -ENOTSUP for a render-only
 *         context; -ENOENT when there is no CRTC with a mode to pick (or the
 *         device resources cannot be read); -ENODATA when the CRTC has no mode
 *         (disabled) or its mode has no timings; another negative errno if the
 *         CRTC cannot be read. Added in 0.5.9.
 */
int drmtap_crtc_refresh(drmtap_ctx *ctx, uint64_t *num, uint64_t *den);

/**
 * @brief Get the underlying DRM file descriptor.
 *
 * Useful for advanced operations like drmWaitVBlank() to synchronize
 * frame capture with display refresh. The fd is owned by the context —
 * do NOT close it.
 *
 * @param ctx Capture context
 * @return DRM fd (>= 0), or -1 if context is NULL
 */
int drmtap_drm_fd(drmtap_ctx *ctx);

/**
 * @brief Have conversions write into YOUR buffer instead of a library-owned one.
 *
 * By default a converted frame lands in a context-owned buffer and
 * drmtap_frame_info.data points at it, so a caller that must end up with the
 * pixels somewhere specific (a memfd it already shares with a consumer, a
 * pre-registered upload buffer) pays a full-frame memcpy per frame. Nothing
 * requires that: the EGL detile ends in a glReadPixels and the CPU converters
 * take a destination pointer, and both write wherever they are pointed. Point
 * them at your memory and the copy disappears.
 *
 * Applies to every path that MATERIALIZES pixels, so a caller does not have to
 * know which one ran: the EGL detile, the CPU deswizzle, the 10/16-bit and HDR
 * reductions, the 8-bit reorder, and the padded-linear repack. It applies on an
 * unprivileged drmtap_open_render() context too, so the converting half of the split
 * (drmtap_convert_dmabuf) can write straight into the consumer's buffer.
 *
 * It does NOT apply when there is nothing to materialize. A linear XRGB8888 or
 * ARGB8888 scanout needs no conversion, so the frame is reported where the pixels
 * already are and no conversion destination is chosen at all (since 0.6.5 a linear
 * scanout in another 8-bit order, such as XBGR8888 or BGRX8888, is reordered into
 * the conversion destination like the 10/16-bit reductions): that is the mapped
 * scanout on the direct path (already zero-copy, nothing to redirect), and the
 * library receive buffer on the privileged-helper pixel path (where a caller that must own the memory still
 * has to copy). Compare drmtap_frame_info.data against @p dst if your code needs to
 * know which happened.
 *
 * SIZE. A grab that would need more than @p len bytes FAILS with -ENOSPC and
 * leaves your buffer untouched, rather than writing a short frame you could not
 * tell from a good one; drmtap_error() then names the exact number of bytes the
 * frame needed. Size it from the frame you actually get -- stride * height of a
 * first grab -- not from width * height * 4: the CPU deswizzle keeps the source
 * stride, and a scanout whose pitch is padded wider than the visible width needs
 * that padded size. On a geometry change, re-mmap and call this again.
 *
 * @p dst must not OVERLAP the frame source. The CPU converters read the scanout and
 * write the destination with different strides, so pointing this at a mapping of the
 * very dma-buf being captured would have them read bytes they have already written.
 * Nothing detects it; before this call no such aliasing was possible.
 *
 * LIFETIME. You own @p dst. libdrmtap never frees, reallocates or retains it past
 * a frame, and drmtap_close() does not touch it, so it must stay valid and
 * unmapped-from-under-us for as long as it is set and for as long as you hold a
 * frame that points into it. Call with @p dst NULL to go back to the
 * library-owned buffer (@p len is then ignored).
 *
 * @param ctx Capture or render context
 * @param dst Destination for converted pixels, or NULL to clear
 * @param len Bytes available at @p dst (must be > 0 when dst is non-NULL)
 * @return 0 on success, -EINVAL on a NULL ctx or a zero len with a non-NULL dst
 */
int drmtap_set_output_buffer(drmtap_ctx *ctx, void *dst, size_t len);

/**
 * @brief Set the SDR diffuse white luminance (in nits) for HDR -> SDR tone-mapping (PQ and HLG).
 *
 * By default libdrmtap normalizes PQ and HLG scanouts against BT.2408 reference
 * white (203 nits). Compositors such as KWin 6 scale SDR desktop content inside
 * an HDR scanout according to the user's brightness slider (exposed to the
 * consumer as reference_lum in Wayland wp_image_description_info_v1.luminances,
 * reached through wp_color_management_output_v1), so SDR white in the scanout
 * can sit well below 203 nits. Setting the actual reference white here keeps
 * captured SDR content at normal brightness while preserving HDR highlight
 * roll-off.
 *
 * Works on both capture (drmtap_open()) and render-only (drmtap_open_render())
 * contexts and persists across frames until changed again. In split capture
 * (drmtap_grab_desc() / drmtap_grab_packet()), call this on the context that
 * converts (drmtap_convert_dmabuf() / drmtap_convert_packet()): neither
 * drmtap_dmabuf_desc nor the packet carries it, so a call on the exporter
 * context has no effect. Pass 0 to reset to the default (203 nits). Ignored on
 * SDR scanouts.
 *
 * @param ctx  Capture or render context
 * @param nits Reference white in cd/m^2 (0 = default 203, or 10..10000)
 * @return 0 on success, -EINVAL on a NULL ctx or an out-of-range value
 * Added in 0.6.2 (level 3).
 */
int drmtap_set_sdr_white(drmtap_ctx *ctx, uint32_t nits);

/* ========================================================================= */
/* Pixel Conversion                                                          */
/* ========================================================================= */

/**
 * @brief Deswizzle tiled framebuffer data to linear.
 *
 * Converts Intel X/Y-tiled pixel data to a linear row-by-row layout, and
 * copies linear data (modifier 0, or DRM_FORMAT_MOD_INVALID meaning the
 * framebuffer stated no modifier) row by row.
 *
 * EVERY OTHER LAYOUT FAILS CLOSED with -ENOTSUP, including all the compressed
 * Intel variants, the Tile4 family, and every AMD and Nvidia modifier: those
 * need the GPU detile path. Returning them copied out linearly would hand back
 * a tiled buffer relabelled linear, reported as a valid frame.
 *
 * It does not undo the bit-6 address swizzle of i915 up to gen7: it only sees
 * bytes, so bytes read through a CPU mapping of such a buffer come out wrong with
 * no error.
 *
 * @param src        Source (tiled) pixel data
 * @param dst        Destination (linear) buffer, allocated by the caller. Row y
 *                   gets width * 4 bytes at y * dst_stride and the rest of the
 *                   row is left as it was, so dst can be a rectangle inside a
 *                   wider image
 * @param width      Frame width in pixels
 * @param height     Frame height in pixels
 * @param src_stride Source stride (bytes per row in tiled data)
 * @param dst_stride Destination stride (bytes per row). Pixels are 4 bytes: a
 *                   layout this decodes fails with -EINVAL, before writing
 *                   anything, on a stride narrower than width * 4
 * @param modifier   DRM format modifier (e.g., I915_FORMAT_MOD_X_TILED)
 * @param src_size   Bytes readable at src; reads are bounded by it. Tiles are
 *                   stored whole, so a tiled source takes src_stride rounded up
 *                   to the tile width (512 bytes for X, 128 for Y) times
 *                   height rounded up to the tile height (8 rows, 32 rows): with
 *                   less, the pixels past src_size come out as zero and the call
 *                   still returns 0
 * @return 0 on success, negative errno on error
 */
int drmtap_deswizzle(const void *src, void *dst,
                     uint32_t width, uint32_t height,
                     uint32_t src_stride, uint32_t dst_stride,
                     uint64_t modifier, size_t src_size);

/**
 * @brief Convert between pixel formats.
 *
 * Supported conversions:
 *   - XR30/AR30/XB30/AB30 (10-bit, RGB or BGR order) → XRGB8888/ARGB8888
 *   - XBGR8888/ABGR8888, BGRX8888/BGRA8888, RGBX8888/RGBA8888 → ARGB8888/XRGB8888
 *     (an X source written as ARGB8888 gets alpha 0xFF)
 * src == dst is allowed when src_stride == dst_stride.
 *   - Same format → copy
 *
 * @param src        Source pixel data
 * @param dst        Destination buffer
 * @param width      Frame width in pixels
 * @param height     Frame height in pixels
 * @param src_stride Source stride (bytes per row)
 * @param dst_stride Destination stride (bytes per row)
 * @param src_format Source DRM fourcc (e.g., DRM_FORMAT_XRGB2101010)
 * @param dst_format Destination DRM fourcc (e.g., DRM_FORMAT_XRGB8888)
 * @return 0 on success, -ENOTSUP if conversion not supported, -EINVAL on
 *         NULL/zero-size arguments, a src/dst stride narrower than width*4,
 *         or src == dst with different strides
 */
int drmtap_convert_format(const void *src, void *dst,
                          uint32_t width, uint32_t height,
                          uint32_t src_stride, uint32_t dst_stride,
                          uint32_t src_format, uint32_t dst_format);

/**
 * @brief Tone-map an HDR10 (PQ, BT.2020) framebuffer to SDR 8-bit XRGB8888.
 *
 * Unlike drmtap_convert_format()'s naive bit-shift (which is only correct for
 * SDR 10-bit), this applies the real HDR10 transfer: PQ (SMPTE ST 2084) EOTF
 * to linear light, BT.2020 -> BT.709 gamut mapping, a highlight-preserving
 * tone-map down to the SDR range, and the sRGB OETF back to 8-bit. Use it only
 * when the scanout is actually HDR (decided from the connector Colorspace /
 * HDR_OUTPUT_METADATA, not from the pixel format alone — XR30/AR30 is also used
 * for plain SDR 10-bit).
 *
 * Supported src_format: XR30/AR30 and XB30/AB30 (X/ARGB2101010 and
 * X/ABGR2101010). Others return -ENOTSUP.
 *
 * @param src        Source pixel data
 * @param dst        Destination buffer (XRGB8888)
 * @param width      Frame width in pixels
 * @param height     Frame height in pixels
 * @param src_stride Source stride (bytes per row)
 * @param dst_stride Destination stride (bytes per row)
 * @param src_format Source DRM fourcc (DRM_FORMAT_XRGB2101010 / ARGB2101010 /
 *                   XBGR2101010 / ABGR2101010)
 * @param max_nits   Content/mastering peak luminance for the highlight roll-off
 *                   (0 = a sensible default). Brighter peaks spread highlights
 *                   over more of the top range instead of clipping to white.
 *                   SDR white is the default 203 nits here; this call takes no
 *                   context, so drmtap_set_sdr_white() does not reach it. Use
 *                   drmtap_tonemap_hdr10_white() to pass another value.
 * @return 0 on success, -ENOTSUP for an unsupported format, -EINVAL on bad args
 */
int drmtap_tonemap_hdr10(const void *src, void *dst,
                         uint32_t width, uint32_t height,
                         uint32_t src_stride, uint32_t dst_stride,
                         uint32_t src_format, uint32_t max_nits);
/**
 * @brief drmtap_tonemap_hdr10() with an explicit SDR white.
 *
 * Same as drmtap_tonemap_hdr10(), but the luminance that maps to SDR 1.0 is
 * @p sdr_white_nits instead of the default 203 nits (see drmtap_set_sdr_white()).
 *
 * @param sdr_white_nits 0 = default 203, or 10..10000
 * @return 0 on success, -ENOTSUP for an unsupported format, -EINVAL on bad args
 *         or an out-of-range sdr_white_nits
 * Added in 0.6.2 (level 3).
 */
int drmtap_tonemap_hdr10_white(const void *src, void *dst,
                               uint32_t width, uint32_t height,
                               uint32_t src_stride, uint32_t dst_stride,
                               uint32_t src_format, uint32_t max_nits,
                               uint32_t sdr_white_nits);

/* ========================================================================= */
/* Frame Differencing (optional utility)                                     */
/* ========================================================================= */

/** Rectangle describing a dirty region. */
typedef struct {
    uint32_t x, y, w, h;
} drmtap_rect;

/**
 * @brief Compare two frames and output changed rectangles.
 *
 * Pure CPU utility — scans memory blocks at tile_size granularity.
 * Useful for VNC/RDP servers that need dirty-rectangle encoding.
 *
 * @param frame_a   First frame (RGBA pixels)
 * @param frame_b   Second frame (same dimensions and format)
 * @param width     Frame width in pixels
 * @param height    Frame height in pixels
 * @param stride    Bytes per row
 * @param rects_out Output array for dirty rectangles
 * @param max_rects Maximum entries to write
 * @param tile_size Comparison granularity in pixels (e.g., 64)
 * @return Number of dirty rects (may be > max_rects), or negative errno
 */
int drmtap_diff_frames(const void *frame_a, const void *frame_b,
                       uint32_t width, uint32_t height, uint32_t stride,
                       drmtap_rect *rects_out, int max_rects,
                       int tile_size);

#ifdef __cplusplus
}
#endif

#endif /* DRMTAP_H */
