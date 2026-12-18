# API Comparison and Proposed libdrmtap Architecture

> **Date**: 2026-03-14 (updated)  
> **Synthesis of**: 00_landscape through 08_reframe_egl_analysis

---

## Existing API Comparison

| Aspect | FFmpeg kmsgrab | kmsvnc | kms-screenshot | libdrmtap (proposed) |
|---|---|---|---|---|
| Type | Capture device | VNC server | CLI tool | **C Library** |
| Language | C | C | C | C |
| Public API | FFmpeg options | main() | main() | **C functions** |
| Embeddable | ❌ (needs FFmpeg) | ❌ (monolithic) | ❌ (monolithic) | **✅** |
| Permissions | Direct CAP_SYS_ADMIN | — | Direct root | **Automatic helper** |
| Intel/AMD | ✅ (via hwframes) | ✅ (VAAPI) | ✅ (AMDGPU SDMA) | **✅ (EGL + CPU fallback)** |
| Nvidia | ⚠️ (limited) | ⚠️ (x-tiled) | ❌ | **✅ (EGL + deswizzle)** |
| VM | ✅ | ✅ | ❌ | **✅** |
| Multi-monitor | ✅ (per CRTC) | ✅ (per CRTC) | ✅ | **✅** |
| Cursor capture | ❌ | ✅ | ❌ | **✅** |
| HDR | ❌ | ❌ | ✅ (tone-map) | **✅ (tone-map to SDR)** |
| Continuous capture | ✅ (frames/sec) | ✅ (VNC stream) | ❌ (1 shot) | **✅** |
| Output formats | DRM_PRIME fd | RGBA buffer | PPM file | **DMA-BUF fd + mmap** |
| Dependencies | libavutil,libdrm | libdrm,libva,libvncserver | libdrm,libamdgpu,vulkan | **libdrm, egl/glesv2(opt)** |

---

## Proposed Architecture for libdrmtap

### Layers

```
┌─────────────────────────────────────────────────────────┐
│                    APPLICATION                           │
│         (RustDesk, Sunshine, VNC client, etc.)           │
├─────────────────────────────────────────────────────────┤
│                         drmtap.h                         │
│                        Public API                        │
├─────────────────────────────────────────────────────────┤
│                                                          │
│  ┌──────────────┐  ┌──────────┐  ┌───────────────────┐  │
│  │ drm_enumerate│  │ drm_grab │  │ pixel_convert     │  │
│  │              │  │          │  │                   │  │
│  │ Planes/CRTCs │  │ GetFB2   │  │ Tiling→Linear     │  │
│  │ Connectors   │  │ Prime FD │  │ Format conversion │  │
│  │ Capabilities │  │ DMA-BUF  │  │ 10-bit→8-bit (#16)│  │
│  └──────────────┘  └──────────┘  └───────────────────┘  │
│                                                          │
│  ┌──────────────┐  ┌──────────────────────────────────┐  │
│  │ gpu_backend  │  │ privilege_helper                 │  │
│  │              │  │                                  │  │
│  │ EGL: All GPUs│  │ Auto-spawn drmtap-helper         │  │
│  │ Intel: CPU   │  │ SCM_RIGHTS fd passing            │  │
│  │ AMD:   CPU   │  │ cap_drop + seccomp               │  │
│  │ Nvidia: CPU  │  │ Transparent fallback              │  │
│  │ VM: Direct   │  │                                  │  │
│  └──────────────┘  └──────────────────────────────────┘  │
│                                                          │
├─────────────────────────────────────────────────────────┤
│              libdrm / kernel DRM/KMS                     │
└─────────────────────────────────────────────────────────┘
```

### Capture paths (as shipped)

The library runs in **two processes**. When it already holds the rights it
captures directly; otherwise it spawns a small privileged helper
(`drmtap-helper`) that carries `CAP_SYS_ADMIN` via file capabilities (`setcap`)
and talks to the library over a `socketpair`. DRM gates access to *other
clients'* framebuffers behind DRM master / `CAP_SYS_ADMIN`: the helper holds
that capability and uses it to look up and export the scanout (`GetFB2` +
`PrimeHandleToFD`), and the unprivileged library maps the exported buffer to
read the pixels.

Two helper protocol paths exist:

- **V3 (zero-copy)** — the helper exports the scanout as a DMA-BUF and
  passes the fd back via `SCM_RIGHTS`; no full-frame copy crosses the socket.
  It is used for tiled scanouts and for virtio-gpu.
- **V2 (pixel copy)** — the helper dumb-maps the framebuffer and copies the pixels
  over the socket. It is used for a linear scanout on any GPU other than
  virtio-gpu, and when the DMA-BUF export fails.

Tiled/compressed framebuffers (Intel X/Y-tiled + CCS, AMD, Nvidia block-linear,
vendor modifiers) are converted to linear by the **EGL/GLES2 detiling backend**
(`gpu_egl.c`): import the DMA-BUF as an `EGLImage`, draw it, `glReadPixels` to
linear XRGB8888. EGL is the **primary** detile path; a CPU deswizzle exists as a
fallback for some formats. Plain linear framebuffers (virtio-gpu, simple VMs)
are mapped directly with no detile.

**Multi-plane scanout (0.6.0).** The screen is not always one framebuffer: a
compositor can scan a window out of its own plane, over the desktop or under a
desktop with a transparent hole (KWin 6.8 on Intel, rustdesk/rustdesk#17187).
A frame is therefore a list of layers, every lit non-cursor plane of the CRTC
with its rectangles, zpos, alpha, blend mode and rotation (`src/layers.h`, read
by `src/layers_kms.h` with the property ids looked up once per device). One
layer takes the single-buffer path above unchanged. Several are composed by
`drmtap_gpu_egl_compose()`: a CRTC-sized target cleared to black, every layer
drawn bottom to top with the kernel's blend formula, then the same hash and
readback as the single-buffer convert (or on the CPU without EGL, linear RGB
layers only; when neither can, one covering plane stands in, or there is no
frame). Since 0.6.2 an HDR frame is blended first, in the planes framebuffer
encoding, into an FP16 or RGB10_A2 target, and the CRTC GAMMA_LUT, the PQ or HLG
decode and the tone-map run once on the result; without such a target each plane
is tone-mapped before the blend. Across a process boundary a layer list
travels as a libdrmtap packet: versioned bytes plus the fds
(`drmtap_grab_packet()` / `drmtap_convert_packet()`), and the helper answers
`CMD_GRAB_LAYERS` with the same packet. `drmtap_grab_desc()` keeps describing
one buffer: in an underlay it returns `-EAGAIN` for 2 s, then the plane that
covers the CRTC (the window shows as its hole), or `-EAGAIN` again if none
does.

### Proposed API (headers)

```c
// === drmtap.h — Public API ===

#include <stdint.h>

// Opaque handle
typedef struct drmtap_ctx drmtap_ctx;

// Display information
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

// Capture configuration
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

// Captured frame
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

// === Functions ===

// Lifecycle
drmtap_ctx *drmtap_open(const drmtap_config *config);
void drmtap_close(drmtap_ctx *ctx);

// Enumeration
int drmtap_list_displays(drmtap_ctx *ctx, drmtap_display *out, int max_count);

// Capture — zero-copy: returns DMA-BUF fd
int drmtap_grab(drmtap_ctx *ctx, drmtap_frame_info *frame);

// Capture — with mmap: returns linear 8-bit pixels laid out as frame->format
// (XRGB8888, or ARGB8888 when the scanout already is)
int drmtap_grab_mapped(drmtap_ctx *ctx, drmtap_frame_info *frame);

// Capture — fast persistent-mmap path: keeps the mapping/fd alive between
// calls. It always re-reads the scanout and returns 0; it never returns 1.
// Do NOT call drmtap_frame_release() on frames from this function.
int drmtap_grab_mapped_fast(drmtap_ctx *ctx, drmtap_frame_info *frame);

// Release
void drmtap_frame_release(drmtap_ctx *ctx, drmtap_frame_info *frame);

// Info & debug
const char *drmtap_error(drmtap_ctx *ctx);
const char *drmtap_gpu_driver(drmtap_ctx *ctx);
int drmtap_version(void);

// --- Cursor Capture (v1) ---
// Cursor is returned SEPARATELY from the framebuffer.
// Remote desktop clients render cursor on the client side for lower latency.

typedef struct {
    int32_t x, y;           // top-left of the cursor image on its CRTC (plane
                            // CRTC_X/CRTC_Y, physical px), not the click point
    int32_t hot_x, hot_y;   // hotspot within the image; 0 on bare metal, where the
                            // HOTSPOT_X/Y plane properties do not exist
    uint32_t width, height;
    uint32_t *pixels;       // ARGB8888, pre-multiplied alpha (NULL if hidden)
    int visible;            // 0 = cursor hidden
} drmtap_cursor_info;

// Get current cursor state (position + image)
// Returns 0 on success, negative errno on error. No cursor plane bound is NOT an
// error: it returns 0 with visible = 0, so a consumer stops painting a stale cursor.
int drmtap_get_cursor(drmtap_ctx *ctx, drmtap_cursor_info *cursor);
void drmtap_cursor_release(drmtap_ctx *ctx, drmtap_cursor_info *cursor);

/* 0.5.8: the DRM "rotation" bitmask the primary plane scans out with, for the plane
 * the last grab read from. -ENOTSUP when the plane has no such property, which a
 * consumer treats as rotate-0: the compositor drew the scanout already turned, so the
 * frame is turned back by the whole output transform. A plane that rotated or reflected
 * already turned it on scanout: that frame is left alone. */
int drmtap_plane_rotation(drmtap_ctx *ctx, uint32_t *rotation);

/* 0.5.9: the exact refresh of the captured CRTC in hertz, as the reduced fraction
 * *num / *den of its current mode, so 59.94 and 23.976 keep their value where
 * drmtap_display.refresh_hz rounds to 60 and 24. No connector probe: once the CRTC
 * is known it is one GETCRTC. -ENODATA when the CRTC has no mode (disabled). */
int drmtap_crtc_refresh(drmtap_ctx *ctx, uint64_t *num, uint64_t *den);

// --- Display Hotplug Detection (v1) ---
// Call after drmtap_grab*() returns -ENODEV or periodically to detect changes.
// Returns 1 if display configuration changed since last call, 0 if unchanged.
int drmtap_displays_changed(drmtap_ctx *ctx);

// --- Split capture: privileged export + unprivileged convert (0.4.9) ---
// Run the DRM export and the GPU detile/convert in DIFFERENT processes, so the
// EGL/GLES + vendor GPU stack never loads into the privileged one. The exporter
// (drmtap_open) grabs a dma-buf fd + descriptor; the fd is passed out of band
// (e.g. SCM_RIGHTS) to an unprivileged converter (drmtap_open_render) that
// EGL-detiles it to linear XRGB8888. drmtap_grab_desc emits the full plane layout +
// HDR state that drmtap_frame_info cannot carry (CCS aux planes, eotf), so a
// split consumer must use it, not drmtap_grab alone.
int drmtap_grab_desc(drmtap_ctx *ctx, drmtap_dmabuf_desc *desc,
                     drmtap_frame_info *frame);
drmtap_ctx *drmtap_open_render(const char *render_node); // NULL = auto-select
int drmtap_convert_dmabuf(drmtap_ctx *ctx, const drmtap_dmabuf_desc *desc,
                          drmtap_frame_info *frame);

// --- Multi-GPU (0.4.15) ---
// A context is bound to ONE device. On a multi-GPU host, enumerate every card
// and open one context per device; and bind the converter to the render node of
// the GPU that EXPORTED the scanout (cross-vendor import can fail permanently on
// an incompatible tiling modifier). drmtap_render_node names the exporter's node
// for the converter; it is a separate accessor, NOT a drmtap_dmabuf_desc field,
// so the descriptor layout the caller writes stays frozen across .so versions.
int drmtap_list_devices(drmtap_device *out, int max_count);
const char *drmtap_render_node(drmtap_ctx *ctx); // NULL if the device has none

// --- HDR (implemented as in-capture tone-mapping to SDR, #16) ---
// HDR is handled automatically rather than exposed as a passthrough API: the
// helper reads the connector HDR_OUTPUT_METADATA (EOTF + peak) and, when the
// scanout is PQ (since 0.6.2 also HLG, through the BT.2100 OOTF), the conversion does PQ decode -> BT.2020->709 -> tone-map ->
// sRGB to 8-bit (AR30/XR30/AB30/XB30 + 16-bit, CPU and EGL paths). Since 0.6.2
// a non-identity CRTC GAMMA_LUT (KWin 6 HDR puts the PQ curve there) is read
// from the library's own fd and applied before the PQ decode; it is skipped when
// DEGAMMA_LUT or CTM is set, and an HDR packet carries it in a trailer. The
// descriptor split (drmtap_grab_desc + drmtap_convert_dmabuf) cannot carry it:
// a consumer that needs the LUT across processes uses the packet API. The public
// primitives are drmtap_tonemap_hdr10() and drmtap_tonemap_hdr10_white() (0.6.2);
// drmtap_set_sdr_white() (0.6.2) sets the SDR white of a context. The metadata struct/getter below was the
// proposed *passthrough* shape (preserve HDR for a downstream HDR encoder); it
// is NOT shipped — target consumers (RustDesk, VNC) are 8-bit SDR, so we
// tone-map instead of preserving. Kept here as a possible future direction.

typedef struct {
    uint32_t colorspace;        // DRM_MODE_COLORIMETRY_*
    uint32_t transfer_function; // PQ, HLG, linear, sRGB
    uint16_t max_cll;           // max content light level (cd/m²)
    uint16_t max_fall;          // max frame-average light level
    // Mastering display info
    struct {
        uint16_t r_x, r_y;     // red primary (x, y in 0.00002 units)
        uint16_t g_x, g_y;
        uint16_t b_x, b_y;
        uint16_t w_x, w_y;     // white point
        uint32_t min_lum;      // min luminance (0.0001 cd/m²)
        uint32_t max_lum;      // max luminance (cd/m²)
    } mastering;
    int valid;                  // 0 = no HDR metadata available
} drmtap_hdr_info;

// Get HDR metadata for the current display (PROPOSED passthrough API — NOT
// shipped; libdrmtap tone-maps HDR to SDR instead of exposing the metadata)
// Returns 0 on success, -ENODATA if SDR, negative errno on error
int drmtap_get_hdr_info(drmtap_ctx *ctx, drmtap_hdr_info *hdr);
```

### Typical Usage Flow

```c
// Minimal example: capture one frame as RGBA
#include <drmtap.h>

int main() {
    drmtap_config cfg = {0};  // defaults
    drmtap_ctx *ctx = drmtap_open(&cfg);
    if (!ctx) { fprintf(stderr, "init failed\n"); return 1; }
    
    printf("GPU: %s\n", drmtap_gpu_driver(ctx));
    
    // List displays
    drmtap_display displays[8];
    int n = drmtap_list_displays(ctx, displays, 8);
    for (int i = 0; i < n; i++)
        printf("  %s: %dx%d@%dHz\n", displays[i].name,
               displays[i].width, displays[i].height,
               displays[i].refresh_hz);
    
    // Capture
    drmtap_frame_info frame;
    if (drmtap_grab_mapped(ctx, &frame) == 0) {
        // frame.data holds linear XRGB8888 (read frame.format)
        // frame.width, frame.height, frame.stride available
        save_as_png(frame.data, frame.width, frame.height, frame.stride);
        drmtap_frame_release(ctx, &frame);
    }
    
    drmtap_close(ctx);
}
```

### Zero-Copy Flow (for RustDesk, Sunshine)

```c
// Zero-copy capture: only get DMA-BUF fd
// Ideal for passing to VAAPI encoder or Vulkan directly
drmtap_frame_info frame;
if (drmtap_grab(ctx, &frame) == 0) {
    // frame.dma_buf_fd is a DMA-BUF file descriptor
    // Pass directly to video encoder:
    vaapi_encode_from_dmabuf(frame.dma_buf_fd, frame.width, frame.height);
    drmtap_frame_release(ctx, &frame);
}
```

### Continuous Capture (for Remote Desktop / Streaming)

Continuous capture requires no special API — call `drmtap_grab_mapped()` or `drmtap_grab()` in a loop. This is how all existing DRM capture tools work (kmsvnc, gpu-screen-recorder, FFmpeg kmsgrab).

```c
// Continuous capture at ~60fps
volatile int running = 1;

void capture_loop(drmtap_ctx *ctx) {
    drmtap_frame_info frame;
    
    while (running) {
        int ret = drmtap_grab_mapped(ctx, &frame);
        if (ret < 0) {
            fprintf(stderr, "Capture failed: %s\n", drmtap_error(ctx));
            usleep(100000);  // retry after 100ms on error
            continue;
        }
        
        // Process the frame (encode, send, etc.)
        encode_and_send(frame.data, frame.width, frame.height, frame.stride);
        
        drmtap_frame_release(ctx, &frame);
        
        usleep(16666);  // ~60fps cap (or use vblank sync)
    }
}
```

**Key design decision**: We do NOT provide callback-based or epoll-based APIs. A simple polling loop is:
- Easier to understand and debug
- Trivial to wrap in any threading model (pthreads, tokio, glib main loop)
- How kmsvnc, gpu-screen-recorder, and FFmpeg all work internally
- Sufficient for 30-120fps capture rates

### Why There's No Vblank Sync API (Yet)

DRM vblank events (`drmCrtcQueueSequence`, `DRM_EVENT_VBLANK`) are available for syncing to the display refresh. However:
- They require DRM Master or `CAP_SYS_ADMIN` — the helper would need to relay events
- Most integrators (RustDesk, Sunshine) have their own frame pacing
- Adding complexity without clear benefit for v1

This may be added in v2 as an optional `drmtap_wait_vblank(ctx)` that blocks until the next refresh.

---

## Damage Tracking and Frame Differencing

### Who is Responsible for What?

```
┌─────────────────────────────────────────────┐
│  libdrmtap (our responsibility)             │
│                                              │
│  ✅ Deliver the complete framebuffer         │
│  ✅ Convert tiled → linear (if needed)       │
│  ✅ Provide fb_id per frame (page flips)     │
│  ✅ Handle permissions transparently         │
│  ✅ Detect changed regions (dirty rects)     │
│                                              │
│  ❌ NOT: encode/compress                     │
│  ❌ NOT: network transport                   │
└─────────────────────────────────────────────┘
                    │
                    │ complete framebuffer (always)
                    ▼
┌─────────────────────────────────────────────┐
│  Integrating Application (their job)         │
│                                              │
│  VNC server:  memcmp regions → send dirty    │
│  RustDesk:    frame diff → encode changes    │
│  Sunshine:    VAAPI encoder handles it       │
│  OBS:        codec inter-frame prediction    │
└─────────────────────────────────────────────┘
```

### Why We Don't Provide Damage Tracking

**`FB_DAMAGE_CLIPS` is for writers, not readers.**

The kernel's `FB_DAMAGE_CLIPS` plane property allows the **compositor** (the writer) to tell the kernel "I only changed these rectangles." This is an optimization for virtual display drivers (VMs, remote framebuffers) to avoid redrawing the entire display.

As a **reader** calling `drmModeGetFB2()`, we always get the current framebuffer — complete, with no damage information. There is no kernel API that tells a reader "these regions changed since your last read."

### How Existing Projects Handle This

| Project | Damage detection method | Where |
|---|---|---|
| **kmsvnc** | `memcmp()` tiles between frames | Client-side (the VNC server) |
| **RustDesk** | Frame diff in encoder pipeline | Client-side |
| **Sunshine** | H.264/H.265 inter-frame prediction | Codec handles it |
| **gpu-screen-recorder** | H.264/H.265 encoder | Codec handles it |
| **FFmpeg kmsgrab** | Codec handles it | Encoder |

**Conclusion**: Every project that needs damage tracking does it at the application layer, not the capture layer. This is the correct separation of concerns.

### Frame Differencing API (Implemented)

For applications that want basic frame differencing without implementing their own, libdrmtap provides a utility function:

```c
// Compare two frames and output changed rectangles
typedef struct {
    uint32_t x, y, w, h;
} drmtap_rect;

int drmtap_diff_frames(const void *frame_a, const void *frame_b,
                       uint32_t width, uint32_t height, uint32_t stride,
                       drmtap_rect *rects_out, int max_rects,
                       int tile_size);  // comparison granularity (e.g., 64x64)
// Returns: number of dirty rectangles found, or negative errno on error
```

This is a pure CPU utility — it compares memory blocks at tile granularity. Useful for VNC/RDP servers that need dirty-rectangle encoding.

---

## Project File Map

```
libdrmtap/
├── include/
│   └── drmtap.h                 # Public API
├── src/
│   ├── drmtap.c                 # Main context management
│   ├── drm_enumerate.c          # Plane/CRTC enumeration
│   ├── drm_grab.c               # Framebuffer capture
│   ├── pixel_convert.c          # Deswizzle + format conversion
│   ├── gpu_egl.c                # EGL/GLES2 universal detiling (all GPUs)
│   ├── gpu_intel.c              # Intel CPU deswizzle fallback
│   ├── gpu_amd.c                # AMD CPU deswizzle fallback
│   ├── gpu_nvidia.c             # Nvidia CPU deswizzle fallback
│   ├── gpu_generic.c            # Generic/VM backend (linear)
│   ├── cursor.c                 # Hardware cursor capture
│   ├── cursor_copy.h            # Cursor readback shared with the helper
│   ├── layers.h                 # Plane list and the packet between processes
│   ├── layers_kms.h             # Reads the lit planes of a CRTC (lib + helper)
│   ├── wire.h                   # Helper socket protocol (SCM_RIGHTS)
│   ├── drmtap_internal.h        # Internal context struct, not installed
│   ├── privilege_helper.c       # Helper spawn + communication
│   └── privilege_helper_stub.c  # Stand-in for -Dhelper=disabled (no fork/exec)
├── helper/
│   └── drmtap-helper.c          # Privileged binary (~1250 lines)
├── tests/                       # test_*.c unit and integration tests (18 files)
├── examples/                    # screenshot, stream, split, packet, VNC server
├── fuzz/                        # libFuzzer harnesses (convert, packet)
├── tools/                       # Version, ABI and helper-path checks, report script
├── contrib/integrations/        # Integration reference (RustDesk)
├── bindings/rust/
│   ├── libdrmtap-sys/           # Raw FFI bindings (crates.io)
│   └── libdrmtap/               # Safe Rust wrapper (crates.io)
├── docs/
│   └── research/                # 9 technical research documents
├── meson.build
└── README.md
```

---

## Language Bindings Strategy

### Why We Write in C, Not Rust

libdrmtap is a C library because:
1. **DRM/KMS is inherently C** — `libdrm`, kernel ioctls, `mmap`, `seccomp`, `capset` are all C APIs
2. **Maximum reach** — C is callable from Rust, C++, Python, Go, Zig, Swift, Java (JNI), Node (NAPI)
3. **If we wrote in Rust**, only Rust projects could use us. Sunshine (C++), OBS (C), FFmpeg (C), FreeRDP (C) would be excluded
4. **Rust's `drm-rs` bindings are incomplete** — no `GetFB2`, no modifier support, no `SCM_RIGHTS`
5. **The privilege helper uses Linux-specific syscalls** — `seccomp_rule_add`, `cap_set_proc`, `prctl` — all C

### Rust Bindings (Published)

Three layers, published on crates.io:

```
┌─────────────────────────────────────────────────┐
│  Layer 3: libdrmtap  (safe Rust wrapper)        │
│  • DrmTap::open(), Frame, Display structs       │
│  • Drop trait auto-releases frames              │
│  • Result<T, Error> for fallible calls          │
│  ✅ Published: crates.io/crates/libdrmtap       │
├─────────────────────────────────────────────────┤
│  Layer 2: libdrmtap-sys  (hand-written FFI)     │
│  • Matches drmtap.h declarations                │
│  • build.rs compiles C sources + helper         │
│  • statically, no system libdrmtap needed       │
│  ✅ Published: crates.io/crates/libdrmtap-sys   │
├─────────────────────────────────────────────────┤
│  Layer 1: libdrmtap  (C sources, vendored)      │
│  • -sys embeds + compiles them; no .so needed   │
│  • Same C used by meson install (.so/.a/.pc)    │
└─────────────────────────────────────────────────┘
```

> ⚠️ **Testing status**: Both crates are published at one shared version
> (libdrmtap-sys and libdrmtap, 0.6.x) and verified to build/test in CI on Ubuntu 22.04/24.04.
> Capture is verified here on Intel i915 (Meteor Lake-P, multi-display 4K),
> Nvidia/Tegra (Jetson Orin Nano, aarch64), virtio-gpu and AMD amdgpu (RX560,
> Polaris/gfx8). Outside testers have confirmed AMD RX Vega 64 (gfx9) and Intel
> Raptor Lake, one host each.

### Rust API Design

```rust
// libdrmtap-rs — safe Rust wrapper
use libdrmtap::{DrmTap, Config, Frame, Display, Error};

fn main() -> Result<(), Error> {
    // Auto-detect GPU and primary display (or pass Some(Config { .. }))
    let mut ctx = DrmTap::open(None)?;
    println!("GPU: {:?}", ctx.gpu_driver()); // Option<String>

    // Enumerate displays
    for display in ctx.list_displays()? {
        println!("  {}: {}x{}@{}Hz",
            display.name, display.width, display.height, display.refresh_hz);
    }

    // Single frame capture
    let frame = ctx.grab_mapped()?;
    if let Some(px) = frame.data() { // Option<&[u8]>, laid out as frame.format()
        save_png(px, frame.width(), frame.height(), frame.stride());
    }
    // frame auto-released on drop

    // Continuous capture
    while running.load(Ordering::Relaxed) {
        let frame = ctx.grab_mapped()?;
        if let Some(px) = frame.data() {
            encoder.send(px, frame.width(), frame.height());
        }
        // frame auto-released on drop
        std::thread::sleep(Duration::from_micros(16666)); // ~60fps
    }

    Ok(())
}
```

### Why This Pattern Works for RustDesk

RustDesk already depends on 20+ C libraries via FFI:
- `libvpx` (VP8/VP9 codec)
- `libyuv` (pixel format conversion)
- `libsciter` / `libscreencapture` (UI)
- `libopus` (audio codec)
- `libdrm` (DRM access — but they don't use it for capture)

Adding `libdrmtap-sys` is standard practice for them. They `cargo add libdrmtap` and it works.

### Other Language Bindings (Future)

| Language | Binding mechanism | Priority | Target project |
|---|---|---|---|
| **Rust** | `-sys` crate + safe wrapper | ✅ Shipped | RustDesk |
| **C++** | Direct `#include <drmtap.h>` (C compatible) | ✅ Already works | Sunshine, OBS |
| **Python** | ctypes or cffi | 🟡 Medium | Testing, scripts, CI |
| **Go** | cgo | 🟢 Low | Custom tools |

### Release Status

| Area | What shipped | Status |
|---|---|---|
| Core | `libdrmtap` C library 0.6.x (`.so`/`.a` + `drmtap.h` + `pkg-config`) | ✅ Done |
| Rust | `libdrmtap-sys` 0.6.x (FFI; embeds + statically compiles C sources & helper) | ✅ Published on crates.io |
| Rust | `libdrmtap` 0.6.x (safe wrapper) | ✅ Published on crates.io |
| GPU | EGL/GLES2 GPU-universal detiling backend | ✅ Implemented |
| HW | Intel i915/xe + Nvidia/Tegra + virtio-gpu + AMD amdgpu validation | ✅ Verified (AMD: RX560 here, RX Vega 64 by a tester) |
| RustDesk | DRM capture backend PR (rustdesk/rustdesk#15420) | ✅ Merged 2026-08-06 (dlopens libdrmtap.so.0) |
| HDR | PQ and HLG / BT.2020 → SDR tone-map | ✅ Done (#16; HLG and P010 in 0.6.2) |

---

## Thread Safety and Concurrency

### Kernel-Level Concurrency (Between Processes)

The Linux DRM/KMS subsystem handles concurrent access internally:

- **Reference counting** on framebuffer objects — a FB is not freed while anyone holds a reference
- **Per-CRTC locks** — operations on different CRTCs don't block each other
- **Global mutex** only for full modeset operations (resolution changes)
- **Atomic modesetting** — all state changes are applied atomically

Multiple processes can call `drmModeGetFB2()` on the same device concurrently. The kernel serializes access internally. **No user-space locking is needed between processes.**

```
Process A (RustDesk)  ──► drmModeGetFB2() ──┐
                                             ├──► kernel DRM (per-CRTC locks) ──► framebuffer
Process B (NoMachine)  ──► drmModeGetFB2() ──┘
                                                     └── reference counting
```

### Library-Level Thread Safety (Within One Process)

The `drmtap_ctx` struct holds mutable internal state (cached plane IDs, error messages, reused scratch buffers, DMA-BUF references). This state is **not** internally synchronized.

**Contract (as shipped)**: one `drmtap_ctx` per thread. A single context is single-threaded — do not call the capture APIs on the same `drmtap_ctx` from two threads at once; give each thread its own context (they are cheap), or serialize access with your own lock:

```c
// Each capture thread owns its context:
drmtap_ctx *ctx = drmtap_open(&cfg);   // per-thread
// ... grab loop on this thread only ...

// Or, to share ONE context, lock externally:
pthread_mutex_lock(&my_lock);
drmtap_grab_mapped(shared_ctx, &frame);
pthread_mutex_unlock(&my_lock);
```

**Usage patterns:**

| Scenario | Locking | Performance | Recommendation |
|---|---|---|---|
| 1 process, 1 ctx, 1 thread | None needed | Best | Simple use case |
| 1 process, 1 ctx, N threads | **External** (caller-provided) — the ctx is not internally synchronized | Good (serialized captures) | Only if you must share a ctx |
| 1 process, N ctx (one per thread) | None | **Best** (zero contention) | **Recommended** |
| N processes, N ctx | None (kernel handles) | Best | Independent processes |

**Recommendation for users**: For maximum throughput (e.g., multi-monitor capture), create one `drmtap_ctx` per thread. Each context opens its own DRM fd and has independent state — zero lock contention.

### DMA-BUF Frame Ownership

Frames returned by `drmtap_grab()` contain DMA-BUF file descriptors that must be released via `drmtap_frame_release()`. Each frame owns its resources through `frame->_priv`; `drmtap_frame_release()` frees them, and nothing tracks a frame that is never released.

```c
// ✅ CORRECT: release before next grab
drmtap_grab_mapped(ctx, &frame);
process(frame.data);
drmtap_frame_release(ctx, &frame);  // mandatory

// ❌ WRONG: leaking frames
while (1) {
    drmtap_grab_mapped(ctx, &frame);  // fd leak every iteration!
    process(frame.data);
    // forgot drmtap_frame_release()
}
```

---

## Coexistence with Other Software

### Confirmed: Multiple DRM Readers Work Simultaneously

DRM/KMS allows **multiple concurrent readers**. `drmModeGetFB2()` is a read-only query — it does not modify the framebuffer or claim DRM Master. All capture tools are passive observers.

| Combination | Works? | Notes |
|---|---|---|
| libdrmtap + NoMachine | ✅ | Both read, neither is DRM Master |
| libdrmtap + RustDesk (PipeWire) | ✅ | Different mechanisms, no interference |
| libdrmtap + OBS (PipeWire) | ✅ | Different mechanisms |
| libdrmtap + kmsvnc | ✅ | Same DRM mechanism, kernel serializes |
| libdrmtap + Sunshine (KMS) | ✅ | Both read DRM, kernel manages |
| libdrmtap × 2 instances | ✅ | Multiple readers always allowed |

### Why There's No Conflict

```
Compositor (KDE/GNOME) ──► DRM Master ──► WRITES framebuffer
         │
         ├── NoMachine ──► drmModeGetFB2() ──► READS (passive)
         ├── libdrmtap ──► drmModeGetFB2() ──► READS (passive)
         ├── Sunshine  ──► drmModeGetFB2() ──► READS (passive)
         └── kmsvnc    ──► drmModeGetFB2() ──► READS (passive)
```

- The compositor is the **only writer** (DRM Master)
- All capture tools are **readers**: they never become DRM master, and libdrmtap exports and maps the scanout read-only
- The kernel allows unlimited concurrent readers
- `mmap()` of DMA-BUF uses `PROT_READ` (read-only mapping)

### The Only Restriction: DRM Master

Only **one process** can be DRM Master at a time (normally the compositor). libdrmtap never calls `drmSetMaster()` — it has no need to. We only read.

If someone stops the compositor and starts another one, libdrmtap will detect the new framebuffer on the next `drmModeGetPlane()` call (because we refresh `fb_id` every frame).

---

## Risks and Mitigations

| Risk | Impact | Mitigation |
|---|---|---|
| Nvidia changes its tiling | Broken capture on Nvidia | Dynamic modifier detection, updatable table |
| Intel CCS can't be disabled | Unreadable buffer | Detect CCS and report clear error to user |
| New kernel breaks API | Build fails | CI with multiple kernel versions, #ifdef guards |
| EGL/GLES2 not available | No GPU detile for tiled buffers | Fallback to dumb buffer + CPU deswizzle |
| RPi 5 restricts GetFB2 | Doesn't work on ARM | Investigate VC6 driver, low priority |
| NixOS/Flatpak paths | Helper not found | Configurable helper path search |
| DMA-BUF fd leak | Memory leak | Reference counting, mandatory frame_release |

---

## Key Findings Summary

### What we learned from each project:

1. **kmsvnc** → How to detect GPU and choose correct pipeline. Manual deswizzle for Nvidia/Intel x-tiled. Driver dispatch structure (`drm_vendors()`).

2. **kms-screenshot** → How to use AMDGPU SDMA as VAAPI alternative. Vulkan compute shader for deswizzle. Complete HDR tone mapping pipeline.

3. **FFmpeg kmsgrab** → How to do robust frame-by-frame capture. GetFB2→GetFB fallback. Multi-plane dedup. Zero-copy output as DRM_PRIME.

4. **gpu-screen-recorder** → Helper binary pattern for permissions. Unix socket + SCM_RIGHTS for passing DMA-BUF fds. No root needed for main app.

5. **RustDesk** → Market validation. 4 years of PipeWire problems. Single dev maintaining Wayland. They need exactly what we're building.

6. **VKMS** → Can test without real hardware in CI. Supports common formats. Limitation: linear only (no tiling).

7. **ReFrame** → GPU-universal detiling via EGL/OpenGL ES. Imports DMA-BUF as `EGLImage` with modifier metadata, GPU handles tiling transparently via `GL_TEXTURE_EXTERNAL_OES`. One code path for ALL GPUs. See [`08_reframe_egl_analysis.md`](08_reframe_egl_analysis.md).
