# ReFrame Analysis — EGL/OpenGL GPU-Universal Detiling

> **Date**: 2026-03-14  
> **Source**: [AlynxZhou/reframe](https://github.com/AlynxZhou/reframe) — 36 releases, C++, LGPL-3.0  
> **Relevance**: Shows that a single EGL import + `glReadPixels` path handles tiled and compressed scanout formats across GPU vendors (the Intel/AMD/Nvidia modifiers we tested), instead of a per-GPU CPU deswizzler  
> **Status**: Shipped — this analysis became `src/gpu_egl.c`, the **primary** detile path in libdrmtap 0.4.4. The per-GPU CPU deswizzle backends were kept as a fallback.

---

## Architecture Overview

ReFrame is a DRM/KMS-based VNC server with a split-process design:

```
reframe-streamer (privileged, CAP_SYS_ADMIN)
    ├── Opens /dev/dri/cardN
    ├── drmModeGetFB2() → export DMA-BUF fds + modifier
    ├── uinput keyboard/mouse injection
    └── Sends DMA-BUF fds via UNIX socket (SCM_RIGHTS)

reframe-server (unprivileged)
    ├── Receives DMA-BUF fds
    ├── EGL import → GL_TEXTURE_EXTERNAL_OES → render to linear RGBA
    ├── glReadPixels() → linear pixel data
    ├── Damage detection (CPU or GPU)
    └── VNC encoding + server
```

This is very similar to our helper + library architecture.

---

## Key Finding: EGL Handles ALL GPU Tiling

ReFrame does **NOT** have per-GPU detiling code. Instead:

1. Streamer sends: DMA-BUF fd + fourcc + modifier + pitches + offsets
2. Server calls `eglCreateImage(EGL_LINUX_DMA_BUF_EXT)` with modifier
3. Binds as `GL_TEXTURE_EXTERNAL_OES` and renders to FBO
4. `glReadPixels()` gives linear RGBA — GPU driver handled the tiling

### Why GL_TEXTURE_EXTERNAL_OES?

From `rf-converter.c` line 901-904:
```c
// While GL_TEXTURE_2D does work for most cases, it won't work with
// NVIDIA and linear modifier (which is used by TTY), we have to use
// GL_TEXTURE_EXTERNAL_OES.
```

This is the critical detail: `GL_TEXTURE_EXTERNAL_OES` + `samplerExternalOES`
delegates format interpretation entirely to the driver.

---

## EGL Import Code (simplified from rf-converter.c)

```c
EGLAttrib attribs[] = {
    EGL_WIDTH,                 width,
    EGL_HEIGHT,                height,
    EGL_LINUX_DRM_FOURCC_EXT,  fourcc,
    EGL_DMA_BUF_PLANE0_FD_EXT,       fd,
    EGL_DMA_BUF_PLANE0_OFFSET_EXT,   offset,
    EGL_DMA_BUF_PLANE0_PITCH_EXT,    pitch,
    EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, (modifier & 0xFFFFFFFF),
    EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, (modifier >> 32),
    EGL_NONE
};

EGLImage image = eglCreateImage(display, EGL_NO_CONTEXT,
                                EGL_LINUX_DMA_BUF_EXT, NULL, attribs);

// Bind as external texture — driver handles tiling transparently
glBindTexture(GL_TEXTURE_EXTERNAL_OES, texture);
glEGLImageTargetTexture2DOES(GL_TEXTURE_EXTERNAL_OES, image);

// Render to FBO, then glReadPixels() → linear RGBA
```

---

## Comparison: EGL Path vs Per-GPU CPU Deswizzle

| | EGL path (ReFrame → shipped as `gpu_egl.c`) | CPU deswizzle (our fallback backends) |
|---|---|---|
| **Code** | ~2500 lines in `gpu_egl.c` (HDR, compose, hash), universal | ~100 lines per GPU × 4 GPUs |
| **GPU support** | Intel, AMD, Nvidia, RPi, any EGL | Each GPU manually coded |
| **CCS/DCC compressed** | ✅ Handled by driver | ❌ Cannot read without VAAPI |
| **Performance** | GPU-accelerated | CPU-bound |
| **Dependencies** | libEGL, libGLESv2 | None |
| **Headless/no-GPU** | ❌ Needs working EGL | ✅ Works with dumb mmap |
| **Role in libdrmtap** | Primary detile path; verified on Intel i915 (Meteor Lake-P here, Raptor Lake by a tester), Nvidia (incl. Tegra/Jetson), AMD amdgpu (RX560 here, RX Vega 64 by a tester), virtio-gpu | Fallback when EGL is unavailable; the AMD CPU-deswizzle path is not exercised on hardware (AMD was verified via the EGL path) |

---

## Strategy for libdrmtap

> **Update**: This is the path libdrmtap shipped. `gpu_egl.c` is now the **primary** detile route; the per-GPU CPU deswizzle backends remain as a fallback for environments without working EGL. Plain linear scanouts (virtio-gpu, simple VMs) skip detiling entirely and are mapped directly.

### Shipped approach: EGL-primary with CPU fallback

```text
drmtap_grab_mapped()
    ├── modifier == LINEAR → mapped directly, no detile (drm_grab.c)
    ├── DMA-BUF + EGL available → gpu_egl.c (universal, GPU-accelerated) ← primary
    ├── EGL unavailable, classic tiling → gpu_{intel,amd,nvidia}.c (CPU fallback)
    └── EGL unavailable, CCS/compressed → -ENOTSUP (the grab fails, no frame)
```

The CPU fallback only covers classic tiling. CCS-compressed modifiers cannot be
CPU-deswizzled (the dumb map still holds compressed bytes), so without the EGL
path they return `-ENOTSUP` and the grab fails, so the caller can fall back,
rather than receive corrupt pixels — EGL is effectively required for CCS.

### Dependencies for EGL path

```
# Build: pkg-config
egl >= 1.4
glesv2 >= 2.0

# Runtime: drivers
mesa-libEGL or nvidia-egl
mesa-libGLESv2 or nvidia-glesv2
```

### What gpu_egl.c needs

1. `eglQueryDevicesEXT()` — find EGL device for our DRM card
2. `eglGetPlatformDisplayEXT(EGL_PLATFORM_DEVICE_EXT)` — headless EGL display
3. `eglCreateImage(EGL_LINUX_DMA_BUF_EXT)` — import DMA-BUF with modifier
4. `glEGLImageTargetTexture2DOES(GL_TEXTURE_EXTERNAL_OES)` — bind as texture
5. Render fullscreen quad → FBO → `glReadPixels()` → linear XRGB8888

---

## Bonus Findings from ReFrame

- **uinput**: Full keyboard + mouse injection via `/dev/uinput` (lines 704-761)
- **Screen wakeup**: Moves mouse 1px to wake screen before capture (line 680-702)
- **Damage detection**: Only sends changed tiles (CPU or GPU comparison)
- **Rotation**: Supports screen rotation via MVP matrix in shader
- **Double-buffer**: Gets fb_id each frame to handle compositor double-buffering
- **drmDropMaster()**: Drops DRM master so compositor can start after ReFrame
