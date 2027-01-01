![libdrmtap](https://raw.githubusercontent.com/fxd0h/libdrmtap/main/docs/banner.jpg)

# libdrmtap-sys

Raw FFI bindings for [libdrmtap](https://github.com/fxd0h/libdrmtap), a C library for capturing Linux screen framebuffers via DRM/KMS.

## What is libdrmtap?

libdrmtap captures screen contents at the kernel level using DRM/KMS APIs. Unlike PipeWire/portal-based capture, it works:

- **At the login screen** (GDM, SDDM, LightDM)
- **Without user interaction** (no "Select screen to share" prompt)
- **On Wayland** (bypasses the compositor security model)
- **Headless** (no display server needed)

## Testing status

> **Verified here:** Intel Meteor Lake-P (`i915`, multiple displays up to
> 3840x2160, EGL detiling of the tiled/compressed framebuffer), AMD RX560
> (Polaris/gfx8, tiled `XR30`), NVIDIA Jetson Orin Nano (`nvidia-drm`, aarch64,
> Wayland), and `virtio_gpu` (QEMU/Parallels VMs). 0.6.2 was measured on all four
> before release (HLG and `P010` with synthetic buffers only). 0.6.4 on Meteor Lake: one
> `drmtap_grab_mapped()` of a linear scanout maps no libEGL (10 mappings with 0.6.3). 0.6.5 in a
> KWin 6 VM on `bochs` (`BX24`) and `vkms` (`AB24`): the same pixels as the qemu screendump. 0.6.6 in a
> Debian 12 VM (Mesa 22.3.6, `virtio_gpu` without 3D): the CPU path where the EGL import crashed,
> also under RustDesk 1.5.5 at the login screen.
>
> **Confirmed by outside testers, on their hardware:** AMD RX Vega 64 (gfx9, X11)
> by GK-Gaming, and Intel Raptor Lake with a hybrid NVIDIA GPU (Ubuntu 26.04,
> GNOME Wayland) by huzhifeng. One host each, not a support matrix.
>
> All of it depends on the EGL detile backend, which this crate always compiles
> in (`build.rs` defines `HAVE_EGL`). It therefore needs the EGL and GLES2
> headers at build time (`libegl-dev` and `libgles2-mesa-dev` on Debian/Ubuntu),
> and `cargo build` fails outright without them rather than producing a
> CPU-only library. `-Degl=enabled` is the equivalent for a Meson build of the C
> library and does not apply here.
>
> If you test other configurations, please report results via
> [GitHub Issues](https://github.com/fxd0h/libdrmtap/issues).

## Requirements

- Linux with DRM/KMS support, kernel 5.7+: capture calls `GETFB2` for every
  framebuffer, linear ones included (Ubuntu 20.04 has it backported to its 5.4)
- A C compiler: the embedded C sources are compiled statically at build time.
  There is **no** system `libdrmtap` install, `meson install`, or `pkg-config`
  lookup of a shared library.
- `libdrm` development headers (located via `pkg-config`), plus the EGL and
  OpenGL ES 2 headers, plus libseccomp and libcap and their `-dev` headers; the
  crate links libdrm, libseccomp and libcap. libEGL and libGLESv2 are never
  linked: they are `dlopen`ed lazily as `libEGL.so.1` and `libGLESv2.so.2`, so
  the headers are a build requirement and those two shared libraries are a
  RUNTIME requirement on the target (`libegl1` and `libgles2` on Debian/Ubuntu).
  Without them the EGL detile is unavailable and only the CPU paths remain,
  which do not cover every scanout. The same happens, since 0.6.6, where
  Mesa before 23.1 renders in software (no GL driver for the card): EGL is refused there
  because that Mesa crashes in the import. Since 0.5.10 the library
  never loads them in a setuid, setgid or file-capability process, so there the
  EGL detile is unavailable too: grab through the helper from an unprivileged
  process instead.

The build also compiles the privileged `drmtap-helper` binary from the same
embedded sources, with exploit-mitigation hardening (stack-protector-strong,
FORTIFY, PIE, full RELRO). Its path is exported to downstream build scripts as
`DEP_DRMTAP_HELPER_BIN` so a consumer (e.g. RustDesk) can copy and `setcap` it.
The library captures directly when it already has DRM master / `CAP_SYS_ADMIN`;
otherwise it spawns the helper over a socketpair to read other clients'
framebuffers. The helper returns a tiled or virtio-gpu scanout as a zero-copy
DMA-BUF fd via `SCM_RIGHTS`, and copies the pixels of a linear one.

## Pixel output

This is what `drmtap_grab_mapped()` returns; `drmtap_grab()` converts nothing and hands
the scanout over as it is. Frames are 8-bit `XRGB8888` (BGRA in memory), or `ARGB8888`
when the scanout already is. A linear scanout in a format with no CPU conversion (RGB565, a
YUV primary) is refused with `-ENOTSUP` by `drmtap_grab_mapped()`, `drmtap_grab_mapped_fast()`
and the CPU fallback of `drmtap_convert_dmabuf()`; `drmtap_grab()` and `drmtap_grab_desc()`
still hand such a buffer over for a GPU import. Since 0.6.5 the other 8-bit orders (`XBGR8888`, `BGRX8888`
and their alpha forms) are reordered too. Tiled and compressed
framebuffers (Intel X/Y-tiled + CCS, AMD, Nvidia block-linear, virtio/virgl) are
GPU-detiled through an EGL/GLES2 backend, and **HDR10** scanouts (PQ / BT.2020,
`AR30`/`XR30`/`AB30`/`XB30` and 16-bit `XR48`/`AR48`/`XB48`/`AB48`) are tone-mapped to SDR when
the connector advertises HDR (`HDR_OUTPUT_METADATA`): the CRTC `GAMMA_LUT` when a
compositor such as KWin 6 programs the PQ curve there (skipped, with the colours
possibly off, when the CRTC also has a `DEGAMMA_LUT` or `CTM`; not carried by
`drmtap_grab_desc()`/`drmtap_convert_dmabuf()`, only by the packet API), PQ decode, BT.2020 → BT.709
gamut, a highlight-preserving curve, then sRGB. Plain SDR 10-bit gets a straight
bit-depth reduction. Since 0.6.2 HLG goes through the BT.2100 OOTF and the same
roll-off, and `P010` (overlay-video YUV) is decoded and tone-mapped on the GPU.
`drmtap_set_sdr_white()` sets the SDR white that maps to SDR 1.0 (default 203 nits;
call it on the context that converts, the descriptor and the packet do not carry it),
and windows on their own planes are blended before the tone-map when the GL driver can
render to an FP16 or RGB10_A2 target (0.6.2).
Without a context, `drmtap_tonemap_hdr10()` and `drmtap_tonemap_hdr10_white()` (0.6.2, with
the SDR white as an argument) tone-map a PQ buffer the caller already has.

Which calls load libEGL and libGLESv2 (dlopened on first use): never `drmtap_grab_desc()` or
`drmtap_grab_packet()`; `drmtap_grab()` only to compose several planes; `drmtap_grab_mapped()`
and `_fast()` for a tiled or compressed scanout, a framebuffer without a modifier, several
planes or one plane that is not the screen as it is, not for one LINEAR plane that is the
screen (0.6.2 and 0.6.3 did on i915, fixed in 0.6.4) except through the helper on a virgl
virtio-gpu and in `_fast()` when the buffer cannot be CPU-mapped; the convert calls always.
`DRMTAP_NO_EGL=1` keeps every call from loading them, and a setuid, setgid or file-capability
process never loads them. A privileged exporter that uses only `grab_desc` / `grab_packet`
never maps the GPU stack.

On i915 up to gen7 a tiled scanout can carry a bit-6 address swizzle that the CPU detile
does not undo. Since 0.6.2 `drmtap_grab_mapped()` in a process that captures directly, and
the CPU fallback of `drmtap_convert_dmabuf()` / `drmtap_convert_packet()`, read such a buffer
through the GTT; the fast path, a grab through `drmtap-helper` and `drmtap_deswizzle()` do
not and need EGL there. Not measured on a machine that swizzles.

## Usage

This is a `-sys` crate with raw FFI bindings. For a safe wrapper, use [`libdrmtap`](https://crates.io/crates/libdrmtap).

```rust
use libdrmtap_sys::*;
use std::ptr;

unsafe {
    let ctx = drmtap_open(ptr::null());
    if !ctx.is_null() {
        let driver = drmtap_gpu_driver(ctx);
        // ... capture frames ...
        drmtap_close(ctx);
    }
}
```

## License

MIT
