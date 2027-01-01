![libdrmtap](https://raw.githubusercontent.com/fxd0h/libdrmtap/main/docs/banner.jpg)

# libdrmtap

Safe Rust wrapper for [libdrmtap](https://github.com/fxd0h/libdrmtap), DRM/KMS screen capture for Linux.

Capture the screen at the kernel level: login screens, Wayland, headless, with no user prompts.

`grab_mapped()` returns 8-bit frames, 4 bytes per pixel: BGRA (`XRGB8888`), or
`ARGB8888` when the scanout already is (`Frame::format()` says which). Since 0.6.5 the other
8-bit orders (`XBGR8888`, `BGRX8888` and their alpha forms) are reordered to `XRGB8888` too. A
linear scanout in a format with no CPU conversion (RGB565, a YUV primary) makes the grab fail
with an `ENOTSUP` error; `grab()` and `grab_desc()` still hand such a buffer over for a GPU
import. Tiled/compressed framebuffers are GPU-detiled,
and **HDR** scanouts (BT.2020, PQ or since 0.6.2 HLG) are tone-mapped to SDR when the
connector reports HDR; a `P010` video plane is decoded on the GPU and needs the EGL backend.
The CRTC `GAMMA_LUT` that KWin 6
programs in HDR is applied before the PQ decode, except when the CRTC also has a
`DEGAMMA_LUT` or `CTM` set: then it is skipped and the colours can be off. Windows on their own
planes are blended before the tone-map, like the display does (0.6.2), when the GL driver can
render to an FP16 or RGB10_A2 target; without one each plane is tone-mapped first and a half
transparent window over an HDR desktop comes out somewhat off. `grab()` converts nothing: its
frame is the scanout as it is, in the format `Frame::format()` names.

## Testing status

> **Verified here:** Intel Meteor Lake-P (`i915`, multi-display 4K, EGL
> detiling), AMD RX560 (Polaris/gfx8), NVIDIA Jetson Orin Nano (`nvidia-drm`,
> aarch64, Wayland), and `virtio_gpu` (QEMU/Parallels VMs). 0.6.2 was measured on all
> four before release (HLG and `P010` with synthetic buffers only). 0.6.4 on Meteor Lake: one
> `grab_mapped()` of a linear scanout maps no libEGL (10 mappings with 0.6.3). 0.6.5 in a
> KWin 6 VM on `bochs` (`BX24`) and `vkms` (`AB24`): the same pixels as the qemu screendump. 0.6.6 in a
> Debian 12 VM (Mesa 22.3.6, `virtio_gpu` without 3D): the CPU path where the EGL import crashed,
> also under RustDesk 1.5.5 at the login screen.
>
> **Confirmed by outside testers, on their hardware:** AMD RX Vega 64 (gfx9, X11)
> by GK-Gaming, and Intel Raptor Lake with a hybrid NVIDIA GPU (Ubuntu 26.04,
> GNOME Wayland) by huzhifeng. One host each, not a support matrix.
>
> All of it depends on the EGL detile backend, which `libdrmtap-sys` always
> compiles in. It needs the EGL and GLES2 headers at build time (`libegl-dev`
> and `libgles2-mesa-dev` on Debian/Ubuntu); `cargo build` fails without them
> rather than quietly producing a CPU-only library. Hit a problem on other
> hardware? Please [report results](https://github.com/fxd0h/libdrmtap/issues).

## Installation

```toml
[dependencies]
libdrmtap = "0.6"
```

This pulls in `libdrmtap-sys`, which embeds and statically compiles the C
sources (and the privilege helper), so no system `libdrmtap` install needed.

## Example

```rust
use libdrmtap::DrmTap;

fn main() -> Result<(), Box<dyn std::error::Error>> {
    let mut tap = DrmTap::open(None)?;

    println!("GPU: {}", tap.gpu_driver().unwrap_or("unknown".into()));

    // List displays
    for d in tap.list_displays()? {
        println!("{}: {}x{}@{}Hz", d.name, d.width, d.height, d.refresh_hz);
    }

    // Capture a frame with mapped pixel data
    let frame = tap.grab_mapped()?;
    println!("Captured: {}x{} stride={}", frame.width(), frame.height(), frame.stride());

    if let Some(pixels) = frame.data() {
        println!("First pixel (BGR): {:02x}{:02x}{:02x}",
                 pixels[0], pixels[1], pixels[2]);
    }

    Ok(())
}
```

## Features

- **`DrmTap::open()`**: auto-detect GPU and display
- **`grab()`**: usually a zero-copy DMA-BUF fd (for hardware encoders). Not always: on a
  screen of several planes (0.6.0) the planes are composed and the frame holds pixels with no
  fd, and through the helper a linear scanout on a GPU other than virtio-gpu comes back as
  copied pixels, raw and unconverted, with no fd
- The multi-plane split (`drmtap_grab_packet()` / `drmtap_convert_packet()`, 0.6.0) has no safe
  API in this crate yet; it is reachable only through the raw `libdrmtap-sys` FFI
- **`grab_desc()`** (since 0.5.7) returns the same zero-copy grab plus a `DmabufDesc`: the plane layout
  (`num_planes`/`offsets`/`pitches`) and HDR state that a `Frame` does not carry. Without them a
  compressed (Intel CCS) or HDR scanout cannot be imported at all, because you hold the fd and no
  way to know where the planes sit inside it. The descriptor deliberately carries **no file
  descriptor**: it is metadata only, so it is safe to serialize, and the fd travels out of band over
  `SCM_RIGHTS` as the C header prescribes. It cannot carry the CRTC `GAMMA_LUT` either, so a
  KWin 6 HDR scanout converted from it comes out oversaturated; the packet split carries the LUT
- **`Frame::dma_buf_borrowed_fd()`** (since 0.5.7): the fd as a `BorrowedFd` tied to the frame,
  `None` on the mapped paths where there is none. **`Frame::try_clone_fd()`** returns an `OwnedFd`
  for the case where it must outlive the frame; it dups, because the frame closes its own on drop.
  The older `dma_buf_fd() -> i32` is deprecated: an integer expresses neither the ownership nor the
  lifetime, and `-1` in it means "no DMA-BUF" rather than being a descriptor
- **`grab_mapped()`**: pixel data for software access. Since 0.5.11 the next grab cannot overwrite
  or free a frame's pixels: a conversion writes into a buffer the frame owns, pixels still in the
  context's memory are copied into one, and a dropped frame leaves its buffer to the next grab. A
  frame mapped straight from a linear XRGB8888 or ARGB8888 scanout is a view of that buffer, not a
  copy; a linear scanout in another format the CPU can convert is converted into a buffer the
  frame owns.
  `DRMTAP_SKIP_UNCHANGED=1` (0.5.13) has no effect here: each frame converts into its own buffer, and the
  skip only applies to the context buffer of the C API
- **`get_cursor()`**: cursor plane position (top-left of the image, in the CRTC's physical pixels) + ARGB image. On bare-metal drivers the hotspot reads `0`, and the `Cursor::hot_x` documentation gives the two ways to recover one. **`Cursor::hotspot_from_driver()`** (since 0.5.6) says whether that `0` is the driver's own answer: `Some(true)` means both `HOTSPOT_X` and `HOTSPOT_Y` were read, so `hot_x`/`hot_y` are the driver's coordinates even at `(0, 0)`; `Some(false)` means **at least one** was absent, so they carry no information and a hotspot has to be estimated; `None` means nothing recorded an answer for that sample, which is not the same as `Some(false)`
- **`list_displays()`**: enumerate connected monitors
- **`displays_changed()`**: hotplug detection
- **`plane_rotation()`** (since 0.5.8): the DRM `rotation` bitmask the primary plane scans out with, read now, for the plane the last grab read from. `Some(0x1)` is rotate-0, `Some(0x4)` rotate-180 and so on (a reflection adds `0x10`/`0x20`). `None` means the plane has no `rotation` property: it cannot have turned the scanout, so treat it as rotate-0. No plane bound, or a property set that could not be read, is an `Err`. A frame from a plane at rotate-0 (or `None`) arrives turned by the whole output transform and has to be turned back by it; a frame from a plane that rotated or reflected is already upright and is left alone. Measured: mutter on i915 turns 180 in hardware (`0x4`, the scanout is upright); KWin on amdgpu turns in software (`0x1`, the scanout is upside down).
- **`crtc_refresh()`** (since 0.5.9): the exact refresh of the captured CRTC, in hertz, as the reduced fraction `(num, den)` of its current mode. A 59.94 Hz 1080p mode reads `(148352, 2475)` and a 23.976 Hz one `(296704, 12375)`, where `Display::refresh_hz` rounds to 60 and 24. No connector probe: once the CRTC is known it is one mode read, so it can be called again to follow a mode change. `None` when the CRTC has no mode (disabled); an `Err` when it cannot be read. On a context opened with `crtc_id` 0 the first call picks the CRTC a grab would pick, and with no CRTC to pick that is an `Err` (ENOENT), not `None`. Measured on i915: `(60, 1)` at 1920x1080@60, `(6750000, 112463)` (60.0197 Hz) at 1280x1024, `(131375, 4382)` (29.9806 Hz) at 3840x2160@30.
- **`set_sdr_white()`** (since 0.6.2): the SDR white in nits that HDR -> SDR tone-mapping (PQ and HLG) maps to
  SDR 1.0, for compositors that dim SDR content in HDR (0 = the default 203 nits)
- Old Intel without EGL: on i915 up to gen7 a tiled scanout can carry a bit-6 address swizzle
  that the CPU detile does not undo. `grab_mapped()` in a process that captures directly reads
  such a buffer through the GTT (0.6.2); a grab through `drmtap-helper` does not, so there it
  needs EGL. Not measured on a machine that swizzles
- **`Error::io_error()`** (since 0.5.7): the error as an `io::Error` when it really is an errno.
  Not every negative return is one: `drmtap_drm_fd()` uses a bare `-1` as a sentinel, so that value
  answers `None` rather than being rendered as `EPERM`, an error nothing reported. The `code` field
  is unchanged

## Which calls load the GPU stack

libEGL and libGLESv2 are dlopened on first use. `grab_desc()` never loads them. `grab()` loads
them only to compose a screen of several planes. `grab_mapped()` loads them for a tiled or
compressed scanout, a framebuffer without a modifier, several planes or one plane that is not
the screen as it is, and not for one LINEAR plane that is the screen (0.6.2 and 0.6.3 did on i915,
fixed in 0.6.4), except through the helper on a virgl virtio-gpu. A setuid, setgid or
file-capability process never loads them, and `DRMTAP_NO_EGL=1` keeps every call from loading
them.

## Optional features

- **`drm-fourcc`**: adds `Frame::drm_format()` and `DmabufDesc::drm_format()`, returning
  `drm_fourcc::DrmFormat`. Off by default on purpose: a third-party type in a public signature ties
  this crate's semver to that crate's, permanently, and this wrapper sits under a capture library
  other people pin. `format()` stays a `u32` for everyone, and `Frame`'s `Debug` already prints the
  readable fourcc (`XR24`) with no dependency at all

## Requirements

- Rust 1.66 or newer (`std::os::fd`, which the frame's descriptor accessors are built on). Declared
  as `rust-version`, so an older toolchain says so instead of failing on a type
- Linux with DRM/KMS, kernel 5.7+: capture calls `GETFB2` for every framebuffer,
  linear ones included (Ubuntu 20.04 has it backported to its 5.4)
- A C compiler and the development packages `libdrmtap-sys` builds against. On
  Debian/Ubuntu: `libdrm-dev libegl-dev libgles2-mesa-dev libseccomp-dev
  libcap-dev`. libdrm, libseccomp and libcap are linked.
  libEGL and libGLESv2 are not: the library dlopens `libEGL.so.1` and
  `libGLESv2.so.2` on first use, so the build needs their headers and **the
  target needs those runtime libraries** (`libegl1` and `libgles2` on
  Debian/Ubuntu). Without them the EGL detile is unavailable and only the CPU
  paths remain, which do not cover every scanout. The same happens, since 0.6.6, where
  Mesa before 23.1 renders in software (no GL driver for the card): EGL is refused there
  because that Mesa crashes in the import. Since 0.5.10 the library
  never loads them in a setuid, setgid or file-capability process, so there the
  EGL detile is unavailable too: grab through the helper from an unprivileged
  process instead. The crate
  compiles its embedded C sources statically, so there is no system `libdrmtap`
  install required
- For unprivileged capture: `drmtap-helper`, which `libdrmtap-sys` always builds
  (the meson `-Dhelper=disabled` option that drops it has no crate equivalent). A
  file capability applies to every user who can `exec` the binary, so restrict who
  can run it FIRST (`root:<capture-group>`, mode `0750`) and apply
  `cap_sys_admin+ep` LAST. Procedure in
  [SECURITY.md](https://github.com/fxd0h/libdrmtap/blob/main/SECURITY.md)

## License

MIT
