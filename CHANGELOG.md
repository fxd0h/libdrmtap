# Changelog

Notable changes to libdrmtap. Loosely follows Keep a Changelog; the project uses
semantic versioning. The C library, the meson project, the `libdrmtap-sys` crate and
the `libdrmtap` wrapper crate all share ONE version. 0.5.0 declared that move and
did not complete it - the wrapper still shipped 0.3.4 pinned to a `-sys` range that
could not reach 0.5.0 - so the shared line only actually holds from 0.5.1.

## [Unreleased]

### Fixed: black pixels in the last tile row of a CPU-detiled Intel scanout

- Intel X and Y tiles are stored whole, so a scanout whose height is not a multiple of the
  tile height (8 rows for X, 32 for Y) is larger than `stride * height`. The CPU detile mapped
  and read only `stride * height` bytes and filled the rest with zeros: a 1920x1080 Y-tiled
  frame came back with a 480x24 black rectangle at the bottom right, reported as valid.
- `drmtap_grab_mapped()`, `drmtap_grab_mapped_fast()` and the CPU fallback of
  `drmtap_convert_dmabuf()` and `drmtap_convert_packet()` now map and read the whole last tile
  row. Frames detiled by EGL or the GTT were not affected.
- A source that does not hold the whole last tile row now fails instead of returning a frame
  with wrong pixels, also when EGL would import it. That includes the pixel payload of the
  helper, which is always `stride * height` bytes; for a tiled scanout the helper sends it
  only when it cannot export a dma-buf.

### Fixed: a tiled 16 bits per channel scanout on the CPU path

- The CPU detile copies 4-byte pixels, so an X or Y-tiled `XR48` or `XR4H` scanout (and the
  other orders) that EGL could not detile came back as a valid frame with the wrong pixels. It
  now fails with `-ENOTSUP`. Linear ones are converted on the CPU as before.
- A descriptor in an `XR4H` order whose stride is smaller than `width * 8` is now refused.

### Fixed: Intel Yf-tiled was decoded on the CPU as Y-tiled

- The two layouts differ inside the tile, so the CPU detile and `drmtap_deswizzle()` returned
  wrong pixels for Yf and reported success. They now answer `-ENOTSUP`, like for every other
  layout they cannot decode. EGL still detiles it where the driver can.

### Fixed: a small output buffer hid that the CPU cannot read a tiled scanout

- When EGL could not detile a layout that the CPU cannot decode (Tile4, CCS, Yf), a buffer from
  `drmtap_set_output_buffer()` smaller than `stride * height` gave `-ENOSPC`, and a bigger one
  then gave `-ENOTSUP`. It now gives `-ENOTSUP` the first time.
- In `drmtap_convert_dmabuf()` and `drmtap_convert_packet()`, the `-ENOSPC` for a buffer too
  small for the EGL detile now names the size EGL needs, `width * height * 4`, and not the
  larger one of the CPU path.

## [0.6.6] - 2027-01-01
A Mesa before 23.1 that renders in software no longer crashes the EGL import: the CPU path
is used. Only this fix on top of 0.6.5.

### Fixed: SIGSEGV in the EGL import with software rendering in Mesa before 23.1

- Without a hardware driver for the card (a virtio-gpu without 3D, for example) Mesa renders with
  `kms_swrast`. Before 23.1 it ran this driver on the render node, where the kernel refuses
  `DRM_IOCTL_MODE_MAP_DUMB`, and llvmpipe sampled a buffer that was never mapped.
  `drmtap_convert_dmabuf()` and `drmtap_convert_packet()` died in `kms_swrast_dri.so`.
- `egl_init()` now refuses llvmpipe and softpipe of these versions with `-ENOTSUP`, and
  `drmtap_gpu_egl_available()` answers 0 for the device afterwards, so the CPU path is used.
  A virgl guest on a host that renders in software keeps EGL.
- The refusal is also kept per context, so it holds for a fifth device path in one process,
  which the per-device display table (four entries) does not remember. Before, EGL stayed
  reported as available there, and layers without a modifier were not composed on the CPU.
- Measured on Debian 12 (Mesa 22.3.6, virtio-gpu, GNOME 43): RustDesk 1.5.5 crashed in every
  session at the greeter and on the desktop, and captures both with only this library swapped.

## [0.6.5] - 2026-12-18
The 8-bit orders other than `XRGB8888`/`ARGB8888` now come out of `drmtap_grab_mapped()` as
`XRGB8888`, like the 10-bit, 16-bit and FP16 scanouts already did.
### Changed: `drmtap_grab_mapped()` reorders `XBGR8888`, `BGRX8888` and `RGBX8888`
- KWin 6 scans out `XBGR8888`/`ABGR8888` on `vkms` and `BGRX8888` on `bochs` (the default VGA
  of qemu and Proxmox). Those frames are linear, so they took the CPU path and went out in
  their own order, and RustDesk, which reads `XRGB8888`, rejected them: no picture at the
  greeter, and a fallback to the portal in the session.
- `drmtap_grab_mapped()`, `drmtap_grab_mapped_fast()` and the CPU fallback of
  `drmtap_convert_dmabuf()` and `drmtap_convert_packet()` now reorder the six 8-bit orders
  (`XB24`/`AB24`, `BX24`/`BA24`, `RX24`/`RA24`) to `XRGB8888`, linear and CPU-detiled frames
  alike. This is a behaviour change: a caller that read `XBGR8888` from `frame->format` now
  gets `XRGB8888`, and a linear scanout in one of those orders from `drmtap_grab_mapped()` or
  `drmtap_grab_mapped_fast()` now comes back in a library buffer, not the mapping.
  `XRGB8888` and `ARGB8888` scanouts are returned as before (a linear one from the grab calls
  still without a copy).
- The same CPU paths now refuse a linear scanout in a format they cannot convert (RGB565, a
  YUV primary) with `-ENOTSUP`. Before, they returned it in its own layout although the
  header promised 4 byte pixels, so a caller reading `XRGB8888` read past the end of each row.
  `drmtap_grab()` and `drmtap_grab_desc()` still hand such a buffer over for a GPU import.
- `drmtap_convert_format()` takes the same six orders to `XRGB8888` or `ARGB8888` (an X
  source written as `ARGB8888` gets alpha `0xFF`) and works in place when both strides are
  equal.
- `drmtap_convert_format()` now refuses `src == dst` with different strides with `-EINVAL`,
  for every conversion (10-bit and same-format copy included), since rows would be
  overwritten before they are read. With the same source and destination format and
  `src == dst` it now returns 0 without copying (it used to run `memcpy` over itself).
- Measured in a Kubuntu 26.04 VM (Plasma 6.6.7): on `bochs` the grab gives the same pixels as
  the qemu screendump (mean difference 0.00, 48 before), and RustDesk 1.5.5 with only this
  library swapped captures the greeter and the session on `bochs` and `vkms` at 30 fps. On
  Meteor Lake (`XRGB8888`, dma-buf path) RustDesk captures as with 0.6.4, libEGL 0 in its root
  service.
### Fixed: a plane at a non-zero `offsets[0]` was read from the wrong place
- The helper path ignored the plane offset: V2 sent the pixels from the first byte of the
  buffer, and the CPU mapping of a V3 dma-buf started at 0. The direct path passed the
  offset to `mmap`, which takes only a page-aligned file offset, and some exporters (vkms,
  measured) ignore that offset and map the buffer from its start anyway. A framebuffer
  whose plane does not start at byte 0 (an ARM display engine, a buffer with a header)
  came out shifted, or with no frame at all.
- Every CPU mapping of a plane (`drmtap_grab_mapped()`, `drmtap_grab_mapped_fast()`, the
  CPU path of `drmtap_convert_dmabuf()`, virtio dumb buffers) now maps the buffer from its
  start and adds `offsets[0]`, and the helper sends the frame from the offset. The V3 path
  checks that the plane fits in the dma-buf before reading it. The EGL import already
  passed the offset.
- Measured with a test framebuffer whose plane starts at 32768 and at 33024 bytes (vkms
  and virtio-gpu, direct and through the helper, with and without EGL): every case reads
  the plane exactly, where 0.6.4 read the bytes before it or returned no frame. On the
  Orin (`offsets[0]` is 0 there) the capture is the same as before. New test:
  `test_plane_offset`.
- `drmtap_frame_owns_data()` compared the frame pointer with the start of the mapping, so a
  frame mapped at a non-zero offset answered 0 and the Rust wrapper copied it. It now checks
  that the pointer falls inside the mapping.
- A V3 frame whose dma-buf cannot be mapped for the CPU, on a linear scanout with no EGL,
  returned success with `data` set to NULL. It now fails with `-EIO`, as the direct path
  does. Measured with a plane that ends exactly at the end of its buffer, so offset +
  pitch * height is past it: such a frame fails on every path, it is not captured.
- `drmtap_convert_dmabuf()` and the CPU compose of a packet refuse an `offsets[0]` or a
  pitch that is not a multiple of 4 with `-EINVAL`: the converters read rows as 32-bit
  words.
### Removed: dead code, no API change
- `gpu_generic.c` and the per-vendor `*_process()` functions in `gpu_intel.c`, `gpu_amd.c`
  and `gpu_nvidia.c`: nothing called them, every frame goes through `drm_grab.c`. The
  vendor `*_match()` functions and the Intel GTT read stay. The exported symbols are the
  same 34.
- The `libva` dependency check in `meson.build`: no source used libva.
- Two fields of the per-frame state that were never set (`helper_drm_fd`, `is_heap_buf`),
  one that was never read, and the release branches only they could reach.
- `tools/sync-crate.sh` now removes a file left in the crate sources by a removed source,
  and fails when `build.rs` and its own list disagree. `tools/drmtap-report.sh` looks for
  the helper where the library does.
### Documentation
- The header, the READMEs, the crate docs and `docs/research` were checked against the code
  and corrected. `docs/research/05` now shows the real structs and the `DrmTap` Rust type,
  and the virgl path is no longer described as unfinished.
### Examples
- `vnc_server` no longer writes its password file as root to a fixed path in `/tmp`.
- `screenshot` and `vnc_server` refuse a pixel format other than `XRGB8888`/`ARGB8888`
  instead of reading past the end of the frame.
## [0.6.4] - 2026-12-13

One i915 plane with a LINEAR modifier that is the whole screen no longer loads the GPU userspace
into the process that captures it, as in 0.6.1.

### Fixed: `drmtap_grab_mapped()` loaded EGL for every i915 scanout (#86)

- Since 0.6.2 the bit-6 swizzle check in `drmtap_grab_mapped()` asked whether EGL was available
  before asking whether the buffer was swizzled, so every grab on i915 or xe dlopened libEGL and
  libGLESv2 and initialised the GPU driver, a linear scanout included. 0.6.1 never did that for
  a linear scanout, and RustDesk keeps EGL out of its root service. Reported by the RustDesk
  maintainers.
- The check now asks `GET_TILING` first, which loads nothing, and probes EGL only for a tiled
  buffer with a bit-6 swizzle. Measured on i915 with a linear scanout: libEGL mappings in the
  capturing process after one grab, 0 with 0.6.1, 10 with 0.6.3, 0 now; on that one plane
  `drmtap_grab_mapped_fast()`, `drmtap_grab()`, `drmtap_grab_desc()` and `drmtap_grab_packet()`
  were and stay at 0. A tiled scanout loads EGL as before, it needs it, and so do a screen of
  several planes, one plane that is scaled or smaller than the screen (both composed on the
  GPU) and a framebuffer without a modifier, as in 0.6.1.
- The flag that logs a missing `GET_TILING` once is atomic now; two contexts on two threads
  could race on it.

### Docs

- The header, the README and both crate READMEs say which calls load libEGL and libGLESv2.
  The header used to name `drmtap_grab()` as the privileged call that never maps the GPU stack;
  since 0.6.0 it does when it composes several planes, so the split section names
  `drmtap_grab_desc()` and `drmtap_grab_packet()` instead.

### Tests

- A unit test pins the order of the decision: no EGL probe unless the buffer is swizzled. It
  fails when the order is reversed, and it is the one that guards this in CI.
- An integration test checks, in a fresh process, that `drmtap_grab_desc()` and
  `drmtap_grab_packet()` map no libEGL, and that `drmtap_grab_mapped()` maps none on one LINEAR
  plane that is the whole screen. It catches the reversed order only on i915/xe with capture rights
  (checked on Sigma as root); in CI it runs without them and says SKIP.

## [0.6.3] - 2026-12-12

Documentation only. The crates.io pages of both crates now say what 0.6.2 already does.

### Docs

- Both crate READMEs say where 0.6.2 was measured (HLG and `P010` with synthetic buffers only).
- The `libdrmtap` README describes HDR as PQ or HLG instead of HDR10 with an aside, and both
  crate READMEs give the bit-6 swizzle limitation of old Intel without EGL: the GTT read covers
  a direct `grab_mapped()` and the convert CPU fallback, not a grab through `drmtap-helper`.
- The `libdrmtap-sys` README names `drmtap_tonemap_hdr10()` and `drmtap_tonemap_hdr10_white()`.

## [0.6.2] - 2026-12-12

HDR screens from KWin 6, and windows blended over them, now come out the way the display
shows them, HLG screens are tone-mapped too, and a consumer can pass the SDR white of the
compositor. ABI level 3.

### Fixed: HDR multi-plane compose blends before CRTC GAMMA_LUT / PQ tone-mapping (#78)

- Previously the EGL composer ran CRTC `GAMMA_LUT`, PQ decode, tone-mapping and sRGB on
  each plane before `GL_BLEND`. Because the PQ tone-map (and any CRTC `GAMMA_LUT`) is
  non-linear, blending after it diverged from hardware on semi-transparent planes even
  without a LUT (e.g. `Coverage` over black) as well as with a LUT over non-black.
- On PQ and HLG HDR frames, `drmtap_gpu_egl_compose()` now blends all planes in their pre-CRTC
  framebuffer encoding into a high-bit-depth intermediate FBO (`GL_RGBA16F` / `GL_RGB10_A2`
  on ES 3, falling back to `GL_RGBA` + `GL_HALF_FLOAT_OES` on ES 2 or when the sized
  formats are unavailable), then runs the `GAMMA_LUT` (PQ only), the PQ EOTF or HLG OOTF, tone-mapping and sRGB once
  into `linear_texture`. SDR composition stays single-pass, and drivers without a
  renderable high-bit-depth FBO (or after a shader/pass failure) fall back to the
  single-pass path and retry on resize or after a backoff window.
- Measured on i915 (Meteor Lake, Mesa 26.2.4) with an `AB30` PQ primary and an `ARGB8888`
  overlay at alpha 128: Pre-multiplied and Coverage, with and without a KWin style LUT, over
  black and over grey, all match a model of the display pipeline (181, 179, 247). Before, it gave
  128 for Coverage over black and 255 or 217 over grey. SDR frames and screens of one plane
  are unchanged.

### Added: `drmtap_set_sdr_white()` for HDR -> SDR tone-mapping

- `drmtap_set_sdr_white(ctx, nits)`, Rust `DrmTap::set_sdr_white()`: the SDR white that
  HDR -> SDR tone-mapping (PQ and HLG) maps to SDR 1.0. `0` is the default 203 nits (BT.2408), otherwise
  `10..10000`; anything else is `-EINVAL` and leaves the value as it was. It holds until changed.
- KWin 6 and other compositors dim SDR content inside an HDR scanout with the brightness
  slider, so with a fixed 203 a dimmed desktop came out grey. A consumer that talks to the
  compositor reads `reference_lum` (Wayland `wp_image_description_info_v1.luminances`, through
  `wp_color_management_output_v1`) and passes it here. libdrmtap does not talk to the
  compositor itself.
- Used by every HDR path (PQ and HLG) that has a context, CPU and EGL. In split capture set it on the
  context that converts: the descriptor and the packet do not carry it. The context-free
  `drmtap_tonemap_hdr10()` stays at 203.
- ABI level 3 (`DRMTAP_ABI_LEVEL`, `drmtap_abi()` current = 3, oldest stays 1).

### Fixed: garbage from a bit-6 swizzled Intel scanout read on the CPU

- On i915 up to gen7 the memory controller can swap address bit 6 of a tiled buffer,
  depending on how the memory channels are populated. The CPU detile does not undo it, so
  without EGL the frame was garbage with no error. On gen3/gen4 with unequal channels
  ("L-shaped" memory) the kernel even reports the swizzle as none, because it differs page
  by page. Reported on an 82Q35 in dual and flex channel (rustdesk/rustdesk discussion 17374).
- `drmtap_grab_mapped()` without EGL in a process that captures directly (not through
  `drmtap-helper`), and the CPU fallback of `drmtap_convert_dmabuf()` /
  `drmtap_convert_packet()`, now ask `GET_TILING` and read such a buffer through a GTT
  mapping, where the fence detiles and unswizzles in hardware. When that mapping cannot be
  used (or the buffer is not uncached) the call fails with an error instead of returning
  garbage.
- Not measured on a swizzling machine: none is available here. The GTT read of an imported
  X-tiled buffer was checked on gen12 (where the swizzle is none). `drmtap_grab_mapped_fast()`,
  a grab through `drmtap-helper` and `drmtap_deswizzle()` have no such read: on a swizzling
  machine they still need EGL.

### Fixed: HDR -> SDR tone-mapping with a non-identity CRTC GAMMA_LUT

- Compositors such as KWin 6 HDR render Gamma 2.2 into a 10-bit `AB30` scanout plane and
  program the PQ OETF into the CRTC `GAMMA_LUT`. Previously libdrmtap fed pre-LUT plane
  pixels straight into `pq_eotf()`, producing heavily oversaturated output.
- On PQ HDR scanouts, libdrmtap now reads the CRTC `GAMMA_LUT` (caching CRTC color-pipeline
  property IDs per CRTC, skipping `GAMMA_LUT` with a log-once message when `DEGAMMA_LUT` or
  `CTM` is set, and ignoring identity LUTs), resamples it to 64 RGB16 entries, and applies it
  before PQ EOTF on both GPU (EGL single-plane and multi-plane compose) and CPU (`AR30`/`AB30`/
  `RGB16`) paths.
- Helper-assisted grabs (`CMD_GRAB` and `CMD_GRAB_LAYERS`) read the CRTC `GAMMA_LUT` locally
  from the DRM fd of the library (unprivileged KMS read), so no helper wire change is needed
  and 0.6.0/0.6.1 helpers also get the fix.
- `drmtap_grab_mapped_fast()` now refreshes connector HDR metadata and CRTC `GAMMA_LUT` on
  every frame so live HDR/SDR switches take effect without reopening the context. The read
  keeps the connector that drives the CRTC and its property ids, so it is one
  `OBJ_GETPROPERTIES` a frame: on an SDR desktop the fast path does 27 ioctls a frame (0.6.1:
  25) and a packet grab 16 (0.6.1: 64). Measured on i915 and amdgpu; a live HDR to SDR switch
  shows on the next frame.

### Changed: HDR packet compatibility

- `drmtap_grab_packet()` appends a 384-byte RGB16 `GAMMA_LUT` trailer (`DRMTAP_PKT_FLAG_GAMMA_LUT`,
  flag `0x0001`, max four-layer packet 932 bytes) when a PQ HDR CRTC has a non-identity
  `GAMMA_LUT`. SDR packets remain unchanged (flags `0`, compatible back to 0.6.0), while HDR
  packets carrying the LUT trailer require 0.6.2 or later on both exporter and converter
  (a 0.6.0/0.6.1 `drmtap_convert_packet()` rejects non-zero packet flags with `-EINVAL`).

### Added: HLG, and P010 planes on HDR screens

- An HLG scanout (`DRMTAP_EOTF_HLG`) was reduced to 8 bits like SDR. It now goes through the
  BT.2100 inverse OETF and OOTF for a display of the peak the metadata gives (1000 nits when
  unknown), then the same gamut, roll-off and sRGB as PQ, on the CPU (10 and 16 bit) and on
  the GPU. Grey code 0.75 at 1000 nits, the BT.2408 reference white, gives 244 on both, the
  value the BT.2100 formulas give. The CRTC `GAMMA_LUT` stays a PQ thing.
- A `P010` plane (and the other YUV formats) is decoded on the GPU and tone-mapped like an RGB
  one: mid grey gives 126 on SDR and 175 on PQ at 418 nits, the same as an RGB grey. It needs
  the EGL backend. Both checked with synthetic buffers only.
- `drmtap_tonemap_hdr10_white()`: `drmtap_tonemap_hdr10()` with the SDR white as an argument,
  for callers without a context (ABI level 3).

### Tests and tools

- The single pass HDR compose fallback has a test that it takes the SDR white.
- `tests/lsan.supp` matches only `egl_display_for_ctx`, where the EGL display is set up, instead
  of `drmtap_gpu_egl_available`, which also hid a leak in our own code below it. Checked with
  planted leaks: one there and an EGLImage that is never destroyed are both reported now.
- `tools/check-version.sh` works on macOS (it used a GNU-only sed form).

### Docs

- SECURITY.md lists the checks on the `GAMMA_LUT` packet trailer. `fuzz/fuzz_packet.c` also
  starts from a packet that carries the trailer (coverage 452 -> 467 in two minutes on i915,
  no findings in 9.2 million runs). Two gotchas in `docs/research/06`: the PQ curve in the CRTC
  `GAMMA_LUT`, and a plane blend mode that outlives the master that set it.
- README: the CRTC `GAMMA_LUT` handling, the HDR packet compatibility and the blend limitation
  ([#78](https://github.com/fxd0h/libdrmtap/issues/78)), and an Acknowledgements section for the
  people who reported, tested, reviewed and sent pull requests. The crate READMEs say the same
  about the LUT; the `-sys` one also lists `AB30`/`XB30`, which it had left out.
- The ABI level comment, the crate docs and both READMEs cover `drmtap_set_sdr_white()` and
  the blend before the tone-map; the Acknowledgements name #82 and #83.
- An audit of every document against the code: HLG and P010 where the docs said they were
  not handled, the two new functions in the API lists, the bit-6 swizzle gap of the fast path,
  the helper path and `drmtap_deswizzle()` (README Known Limitations), the test tree in
  AGENTS.md, and the `libdrmtap-sys` pin in `contrib/integrations` (0.5 -> 0.6).
- `libdrmtap-sys` binds `drmtap_tonemap_hdr10()` and `drmtap_tonemap_hdr10_white()`.
- `examples/packet_capture.c` takes the SDR white as a second argument and sets it on the
  converter.

## [0.6.1] - 2026-11-28

A screen of ONE plane that is not the screen as it is came out the size of its buffer.

### Fixed: one plane stretched to the screen, or smaller than it

- With one lit non-cursor plane, `drmtap_convert_packet()`, `drmtap_grab_mapped()` and
  `drmtap_grab_mapped_fast()` returned the buffer of that plane at its own size,
  whatever its place on the screen. A 40x40 buffer stretched to a 1920x1080 CRTC gave a 40x40
  frame (rustdesk/rustdesk#17187 shows the same jump, `2560x1600 -> 40x40`, and the consumer
  rebuilt its stream). Measured on i915 with a plane lit that way: 40x40 from all three paths,
  and from 0.5.12 too.
- Such a plane is now composed to the CRTC size like a frame of several planes: black around
  it, scaled from its source rectangle into its destination rectangle, rotated as its plane is.
  The rotation answer for that frame is `ROTATE_0`, on the exporter (after
  `drmtap_grab_packet()`) and on the converter. Measured: 1920x1080 from the packet and mapped paths, with and without
  EGL (the CPU composes a linear RGB plane).
- A plane that IS the screen (its destination rectangle is exactly the CRTC and it is not
  scaled) takes exactly the path it took before, also when the hardware rotates it: measured on
  amdgpu at rotate 0, 90, 180 and 270, frames identical to 0.6.0. A plane larger than the CRTC
  (hanging off an edge) is not the screen and is composed to the CRTC size; 0.6.0 returned the
  whole buffer.
- When the plane cannot be composed, the frame is its buffer at its own size, as before, and
  the debug log says so once. The one exception is a caller buffer too small for the
  CRTC-sized frame: that is -ENOSPC, as for several planes. When the reason is the plane itself (no
  composer for its layout, an import the driver refused) composing is not tried again for 2 s
  while its shape stays the same, so the buffer is not exported twice per frame (measured: 101
  exports for 100 frames instead of 200).

### Unchanged: the zero-copy calls

- `drmtap_grab()` and `drmtap_grab_desc()` hand out one buffer (an fd) and cannot scale or
  place it: for such a plane they still return that buffer at its own size, so a zero-copy
  consumer sees no change. A consumer that needs the screen size uses `drmtap_grab_mapped()`
  or the packet API.

## [0.6.0] - 2026-11-25

Capture of a screen made of several KMS planes. Until now libdrmtap read the primary plane
only, and a compositor that puts a window on its own plane broke that: KWin 6.8 does it on
Intel when one output is enabled (rustdesk/rustdesk#17187). With the desktop on an overlay
plane and a window below it (an underlay) the capture was the window alone, 936x702 instead
of 1920x1080; with a window on an overlay plane the window was missing.

New API, all of it additive. The ABI of existing calls is unchanged; `drmtap_grab_desc()`
gains one documented return value (below).

### Added: frames are composed from every lit plane

- `drmtap_grab()`, `drmtap_grab_mapped()` and `drmtap_grab_mapped_fast()` read every
  non-cursor plane lit on the CRTC (source and destination rectangles, zpos, alpha, pixel
  blend mode, rotation, YCbCr encoding and range). Several planes are composed on the GPU
  the way the display does: a black CRTC-sized frame, each plane at its place bottom to top,
  with its blend mode and alpha. `drmtap_grab()` then returns pixels (`dma_buf_fd = -1`),
  since there is no single buffer to hand out. A frame of one plane takes exactly the path
  it took before.
- Before composing, the planes are read again after their buffers are exported; if the
  compositor flipped in between, or a framebuffer was removed before it could be exported,
  it is done once more, so a frame never mixes two.
- The GPU import cache never releases a texture an earlier plane of the same frame is
  using. Without that, with three windows on planes and more than 12 buffers in rotation,
  about one composed frame in ten came out mostly black.
- Without EGL, linear 8-bit RGB planes are composed on the CPU. Anything else falls back to
  one plane alone (the primary if it covers the screen, else the topmost plane that does;
  with none, no frame) and the debug log says so once.

### Added: the packet, split capture for a frame of several planes

`drmtap_grab_packet()` on the exporter fills a `drmtap_packet` (opaque versioned bytes plus
up to 16 DMA-BUF fds, a frozen struct); the caller moves bytes and fds to the converter
without looking inside, and `drmtap_convert_packet()` composes them there.
`drmtap_packet_release()` closes the fds of the exporter. The converter treats the packet as
hostile: every length, count, index, rectangle and enum is checked, and every fd must be a
DMA-BUF large enough for the planes that use it (a chroma plane of a known YUV layout by
its whole extent, against its own fd), before anything is imported or mapped. A
one-plane packet converts exactly like `drmtap_grab_desc()` + `drmtap_convert_dmabuf()`.
`examples/packet_capture.c` runs both sides in two processes over `SOCK_SEQPACKET`.

### Added: an ABI level, separate from the version
- `drmtap_abi(&current, &oldest)` and `DRMTAP_ABI_LEVEL` in `drmtap.h`. Adding functions or
  behaviour bumps current; an incompatible change to a caller-visible struct, signature or
  contract bumps oldest. A consumer built against level X accepts the library when
  `oldest <= X <= current` and turns features on by level, instead of matching the minor
  version. A library without the `drmtap_abi` symbol is level 1 (0.5.x). 0.6.0 is
  current 2 (the packet API), oldest 1. Every 0.5 struct and signature is unchanged; the
  0.5 calls changed behaviour only inside what 0.5 documented, which is why oldest stays 1:
  `drmtap_grab_desc()` can return -EAGAIN and then the covering plane (underlay, below),
  `drmtap_grab()` returns composed pixels with no fd on a frame of several planes, and a
  `fb_id` of a composed frame is not a content key.
- The values are constants of the loaded library (no state, no environment). They are a
  compatibility hint, not a trust check: load the library from a trusted path.
- `libdrmtap_sys::DRMTAP_ABI_LEVEL`, `libdrmtap_sys::drmtap_abi` and `libdrmtap::abi()`.
- `tools/check-version.sh` fails when the header level, the constant inside the library, the
  crate copy or the Rust constant disagree; the `abi` unit test checks the exported call
  through the shared library, and `abi_symbols` checks that the `.so` exports exactly the
  `libdrmtap.map` list, each declared in the header.

### Changed: `drmtap_grab_desc()` on a multi-plane frame

It still describes one buffer. When the primary plane covers the CRTC it returns it as
before (a window on an overlay is not in that frame). When it does not, the underlay case,
it returns `-EAGAIN` and no frame for the first 2 seconds of a continuous underlay, instead
of a frame of the wrong size: keep the last frame. KWin 6.8 kept its underlays for 1.1 to
1.4 s here. After 2 seconds, so that a consumer that gives up after a few seconds of
`-EAGAIN` (rustdesk does at about 5) keeps its stream, it returns the topmost lit plane that
covers the whole CRTC, the desktop: screen-sized, with the window below it showing through the
transparent hole of that plane, until the underlay ends. With no such plane, `-EAGAIN` goes on.
The packet API captures those frames whole. `drmtap_convert_dmabuf()` is unchanged.

### Fixed before release (review of 3061a28)
- Every one-plane fallback (`drmtap_convert_packet()`, `drmtap_grab()`, `drmtap_grab_mapped()`,
  `drmtap_grab_mapped_fast()`, `drmtap_grab_packet()` with more than four lit planes) takes the
  `grab_desc` rule: the primary when it covers the screen, else the topmost plane that covers
  it, else no frame. It used to take the primary, which in an underlay is the window alone.
- `drmtap_plane_rotation()` on the converting context answers the rotation of the plane after any
  one-layer convert (it answered `-ENOTSUP` after a one-layer packet), and
  `drmtap_convert_dmabuf()` clears the composed/packet answer. A one-layer packet whose planes
  are in separate fds converts as its buffer (size, unrotated), not at the CRTC size rotated.
- The plane cache holds non-cursor planes only, and a device with more than it holds takes the
  legacy single-plane lookup instead of reading 0 lit planes (`-ENODEV`).
- `drmtap_grab_desc()` returns an error when the CRTC mode cannot be read, instead of an
  `-EAGAIN` that never ended.
- Packets: a fourcc in a message is printed as hex unless printable; a used plane needs a
  non-zero stride, and a chroma plane of a known YUV layout at least its narrowest row.
- Helper: a `CMD_GRAB_LAYERS` that finds the next request already queued is answered with no
  fds, and after a failure the helper refuses for 2 s on its own; its failure log prints the
  error of the failing step, not a stale `errno`.
- `fuzz/build.sh` builds into `build-fuzz/` by default, not `/tmp`; `packet_capture` retries a
  `-EAGAIN`.

### Fixed before release (review of aaffcb3)
- A one-layer packet of NV12 (or another YUV or 16-bit format) with all its planes in one fd,
  the usual layout, failed in `drmtap_convert_packet()` with `-EINVAL`. It now converts through the EGL
  composer (`-ENOTSUP` without EGL).
- `drmtap_grab_mapped_fast()` could keep failing with `-EIO` after it switched from a plane
  that is not CPU-mappable to one that is.
- A signal during a receive from the helper (`EINTR`) or during a dma-buf sync no longer fails
  the call.
### Fixed: `drmtap_grab_desc()` through the helper after a long underlay
- After 2 s of underlay `drmtap_grab_desc()` returns the covering plane. Through the
  unprivileged helper it took the layout of that plane but the CMD_GRAB buffer of the helper, which
  is the primary plane (the window), and every convert failed with "descriptor exceeds
  dma-buf size". The covering plane now comes from CMD_GRAB_LAYERS with its own buffer and
  layout; if the helper cannot give it, the answer stays -EAGAIN. A descriptor never pairs
  the layout of one framebuffer with the buffer of another: when the helper read another
  fb, only a flip of the same chain (size, format, modifier) is taken, and `grab_desc`
  refuses any other pair with -EAGAIN.

### Fixed: every error return leaves a message
- A negative return of any public call now always sets `drmtap_error()`: some returned
  with no message, or with the message of an earlier call (a NULL argument almost
  everywhere, a render-only context in `drmtap_list_displays()`,
  `drmtap_displays_changed()` and `drmtap_plane_rotation()`, `drmtap_drm_fd(NULL)`, and
  `drmtap_grab_mapped_fast()` on virtio-gpu without 3D, -ENOSYS from TRANSFER_FROM_HOST).
  The paths that had no message of their own get "<function>: <strerror>". A call without
  a context reports through `drmtap_error(NULL)`, per thread. `test_errors` checks 33
  error returns through the shared library.

### Changed: what a composed frame reports

- `drmtap_plane_rotation()` answers `DRM_MODE_ROTATE_0` after a composed frame (in process,
  through `drmtap_convert_packet()`, and on the exporter after a packet of several layers):
  every plane was drawn with its own rotation, so the frame is already in screen
  orientation and the consumer turns it by the output transform. When
  `drmtap_convert_packet()` cannot compose a packet and converts one plane alone (the same
  choice), it answers the rotation of that plane instead (that buffer is not turned), so a consumer asks
  the converting context after each convert, not the exporter.
- The `fb_id` of a composed frame is that of the primary plane. It does not change when only a window
  on another plane does, so it is not a content key.

### Helper

`drmtap-helper` answers a new command, `CMD_GRAB_LAYERS`, with the packet and its fds, so an
unprivileged caller gets composed frames too. It also sets `DRM_CLIENT_CAP_ATOMIC` on its fd,
which is what makes the plane rectangles visible, and right after it
`DRM_CLIENT_CAP_CURSOR_PLANE_HOTSPOT` as the library does since 0.5.4, or a virtualized GPU
would hide its cursor plane from the helper. When the helper cannot export the layers the
library does not ask again for 2 seconds, and the helper logs one line for the first
failure and one per 256 after it. The protocol version stays 1: a helper
older than 0.6.0 does not know the command, and the library then captures the primary plane
through `CMD_GRAB` as before (tried on a fresh helper once before concluding that).

### Measured on the NUC (Intel Meteor Lake, i915, KWin 6.8.2, 1920x1080)

- Overlay (`weston-simple-egl -o`, 250x250 window on plane 5A): composed frame against a KWin
  screenshot, 0.00% of the pixels outside the window differ; inside it 7 to 9% differ by
  more than 16, the animation moving between the two captures. The primary plane alone
  differs in 100% of the window.
- Underlay (Discover opening, 936x702 window on the primary, desktop on 5A): composed frame
  against a KWin screenshot, 0.00% differ outside the window and 1.5% inside (the window was
  still drawing). `drmtap_grab_desc()` returned `-EAGAIN` during it.
- Cost: a single-plane grab is unchanged within noise (about 3 ms for a 1080p capture and
  convert, both versions); the grab side alone went from 35 to 28 us (p50), because the plane
  property ids are now looked up once instead of by name on every frame. A second plane adds
  about 0.1 ms of GPU work at 1080p.

### Tests

`tests/test_layers.c`: plane ordering, rectangle and rotation math, the packet codec against
40 malformed packets and 300000 random mutations, the CPU composer, and (with `/dev/udmabuf`
and a render node) the GPU composer against the CPU one on real DMA-BUFs: they agree within 1.
`fuzz/fuzz_packet.c` fuzzes `drmtap_convert_packet()`.

## [0.5.14] - 2026-11-08

Faster cursor reads on GPUs with their own video memory, and the helper builds with clang
again. No API or ABI change.

### Changed: cursor readback

On x86 with SSE4.1, `drmtap_get_cursor()` now copies the cursor image with streaming loads
(`MOVNTDQA`) when the mapping and its rows are aligned to 16 bytes, the same technique as the
kernel `drm_memcpy_from_wc()`. Ordinary loads from a write-combining mapping of video memory
are slow. Other CPUs and unaligned geometry keep the plain copy. The privileged helper uses
the same copy, so a caller without `CAP_SYS_ADMIN` gets it too. The pixels are still read on
every call inside the same DMA-BUF sync, so a cursor updated in place is still seen.
Contributed by Jens von Bulow (#72).

- AMD RX560 (amdgpu), 128x128 cursor: 3.30 to 1.88 ms of CPU per call, same pixels. On an AMD
  Navi23 with a 256x256 cursor Jens measured 4.54 to 1.25 ms.
- Intel Meteor Lake (i915), 64x64 cursor in system memory: no change.
- aarch64 (Jetson Orin): the streaming copy is not compiled in.

### Fixed

- The helper did not build with clang 21: `-Wmissing-field-initializers` on the seccomp rule
  for `DMA_BUF_IOCTL_SYNC` (#73). The filter it installs is the same.

## [0.5.13] - 2026-11-05

An opt-in way to skip the GPU readback of a frame that did not change. Off by default; no API
or ABI change, and nothing changes in the privileged helper.

### Added: `DRMTAP_SKIP_UNCHANGED`

With `DRMTAP_SKIP_UNCHANGED=1` the EGL convert of `drmtap_grab_mapped()`,
`drmtap_grab_mapped_fast()` and `drmtap_convert_dmabuf()` renders the frame on the GPU as
before, then runs a second shader that hashes that 8 bit result in 32x32 blocks and reads back
only the hashes. When no block changed since the last full convert, it skips the big readback
and returns the previous output buffer: same pointer, same pixels. On Intel Meteor Lake a still
3840x2160 frame went from about 4.8 ms to 1.3 ms of CPU, and a 1920x1080 one from 2.2 ms to 1.0
ms.

- Only for frames of 1920x1080 or more. On a 1024x600 Jetson Orin the hash cost more than the
  readback it saves (0.9 to 1.5 ms of CPU per frame).
- Not used for a buffer set with `drmtap_set_output_buffer()`, or when OpenGL ES 3 is missing.
  Those take the normal path.
- The hash is taken from the converted image, the same one the readback returns, so it cannot
  describe a different frame than the pixels it guards (a compositor that draws into the
  scanout while it is read, as X11 front buffer rendering does). It covers every bit of every
  output texel and its position. This also covers HDR (PQ) frames, which are hashed after the
  tone map, and 10 bit or 16 bit formats: a source change that does not change the 8 bit
  output is skipped, which is correct because the output is the same.
- Any write to the output buffer by another path (the CPU convert, the helper copy) invalidates
  the hash, so the next frame is a full convert.
- While it is on, treat `frame->data` as read-only: an unchanged frame hands back the buffer as
  it is.
- The Rust wrapper does not use it: its `grab_mapped()` converts every frame into a buffer the
  frame owns, and a buffer set by the caller is never skipped.

### Changed

- With the variable set, the EGL context is created as OpenGL ES 3 instead of ES 2. Without it
  the code path is the one of 0.5.12.

## [0.5.12] - 2026-10-07

Documentation only, no code change. The READMEs of both crates and of the repo, the public
header and the docs of the Rust wrapper said things the code does not do.

### Fixed: the tiled path needs Linux 5.7, not 4.20

The tiled and compressed path reads the framebuffer with `GETFB2`, which mainline added in
5.7 (455e00f1412f). Ubuntu 20.04 runs it as a backport in its 5.4 (LP: #1863874, since
5.4.0-16.19), which is why 20.04 works.

### Fixed: the layout of the pixels of a frame

`drmtap_grab_mapped()` returns `XRGB8888` once it converts a frame, but a linear 8-bit
scanout keeps its own order (an `XBGR8888` scanout is R, G, B in memory) and
`frame->format` names it. `drmtap_grab()` converts nothing. The docs said every frame was
BGRA.

### Fixed: the helper does not always hand over a DMA-BUF

Through the privileged helper a linear scanout on a GPU other than virtio-gpu is copied, not
exported, so `drmtap_grab()` returns its pixels with `dma_buf_fd` set to -1. The header, the
README of `libdrmtap-sys` and the docs of `grab()` and `data()` in the wrapper said it always
returned a DMA-BUF and no pixels.

### Added: how long `frame->data` lives

The doc of `drmtap_grab_mapped()` says that `frame->data` stays valid until the release when
`drmtap_frame_owns_data()` returns 1, and that the next grab on the context overwrites it when
it returns 0. The FP16 note of the README describes only the linear case, the one
`reduce_linear_to_xrgb8888` covers.

## [0.5.11] - 2026-10-05

### Fixed: the pixels of a mapped frame could change under it at the next grab

A converted frame (a tiled or compressed scanout, or a 10/16-bit format reduced to 8 bits)
had its pixels in the conversion buffer of the context, and a frame from the pixel path of
the privileged helper had them in the receive buffer of the context. `Frame::data()` handed
that memory out with nothing tying it to the next grab, so the next grab overwrote it, and a
larger frame freed and reallocated it under the slice (measured on i915: two live frames
returned the same pointer, and a frame grabbed before a switch to a bigger mode was read from
freed memory, under asan). The wrapper now points the conversion at a buffer the frame owns,
through `drmtap_set_output_buffer()`, and copies pixels the context still owns into one. A
dropped frame leaves its buffer to the next grab, so a consumer that drops one frame per grab
does not allocate. A frame mapped straight from the scanout is still a view of it, not a copy.

Measured on i915 (Meteor Lake, a compressed scanout through the EGL detile, as root):
`grab_mapped` costs what it did in 0.5.10 within 0.1 ms, 4.6-4.8 ms at 1920x1080 and
12.0-12.2 ms at 3840x2160, whether each frame is dropped before the next grab or held past
it. The reused buffer keeps it flat where the allocator would not: with glibc forced to map
every allocation fresh (`MALLOC_MMAP_THRESHOLD_=131072`), a new buffer per grab measured
7.6 ms at 1080p and 29.4 ms at 4K, the reused one 4.7 and 12.1. The process keeps one frame
more resident (8 MB at 1080p, 33 MB at 4K), and one more for each frame it holds.

New in the C API: `drmtap_frame_owns_data()` tells a caller whether `frame->data` is memory
the frame releases, or memory the next grab on the context may overwrite.

### Fixed: `drmtap_deswizzle()` wrote past `dst` on a stride narrower than its rows

It copies 4 bytes per pixel and never checked that a row fits `dst_stride`: on a 2-byte
geometry (60 pixels on a 120-byte stride, `dst` sized `dst_stride * height`) the linear,
X-tiled and Y-tiled paths all wrote past the end of `dst` (heap-buffer-overflow under asan).
A layout it decodes now fails with `-EINVAL` before writing anything; one it cannot decode
still answers `-ENOTSUP`.

### Fixed: the Rust wrapper freed the context while a `Frame` still needed it (#63)

`Frame` and `Cursor` kept a raw copy of the context pointer and no lifetime, so safe code
could drop the `DrmTap` first: `drmtap_close` freed the context, and the release of the frame
then read `drm_fd` from the freed memory to close its GEM handle (a heap-use-after-free under asan,
measured on i915). The context now lives behind a shared handle that `DrmTap`, `Frame` and
`Cursor` hold, and `drmtap_close` runs when the last of them is dropped. No signature changes:
`DrmTap` is still `Send` and not `Sync`, and `Frame` and `Cursor` are still neither. The device
stays open while a frame or cursor from it is alive, so a cached `Cursor` keeps it open, and
dropping the last of them runs the close (on the privilege-helper path that stops the helper,
about 100 ms).

## [0.5.10] - 2026-10-01

### Security: a setuid, setgid or file-capability binary ignores the environment and loads no GL

When the library picks the card itself (no `device_path` in the config), it read
`DRM_DEVICE` whenever the process was not root. A program that holds `CAP_SYS_ADMIN`
through file capabilities, is setuid to a user other than root, or is setgid, runs
with an environment the invoking user sets, so that user could choose which node it
opens. The library now reads `DRM_DEVICE` and its own `DRMTAP_*` variables with
`secure_getenv()`, which returns nothing in a setuid (root or not), setgid or
file-capability binary. Root was already covered for `DRM_DEVICE` (0.4.11). A program
can still turn on logging with `drmtap_config.debug`.

In such a binary the library also no longer loads the GL libraries for the EGL detile:
they are third-party code that reads its own environment variables. Grabs there take
the paths of a build without EGL: a CPU deswizzle where one exists, a fail-closed error
where none does (measured on i915: -ENOTSUP, with an error that names the cause), and a
framebuffer that states no modifier is read as linear. 0.5.9 detiled in that process.
A consumer that needs the detile runs unprivileged and grabs through the helper, which
loads no GL. A process that runs as root without a setuid bit is unchanged.

The README said `DRM_DEVICE` is ignored for "root / `CAP_SYS_ADMIN`" callers; it now
names the cases the code covers. SECURITY.md said the variable cannot redirect which
device the helper opens; in the helper model it can, because the helper opens the path
the unprivileged library picked, and the helper still refuses anything outside
`/dev/dri/`.

## [0.5.9] - 2026-10-01

### Added: `drmtap_crtc_refresh()`, the exact refresh of the captured CRTC

`drmtap_display.refresh_hz` is the whole-hertz `vrefresh` of the mode, so on Linux 5.9
and later the cinema and broadcast rates lose their fraction: 59.94 reads 60, 23.976
reads 24, and timings that are not a whole number (1280x1024 at 60.02, a 3840x2160
mode at 29.98) read as if they were. A consumer that paces capture to the panel needs
the real rate.
`drmtap_crtc_refresh(ctx, &num, &den)` returns it as the reduced fraction `num/den`
hertz, computed from the current mode of the CRTC the way the kernel computes vrefresh
(pixel clock over the horizontal and vertical totals, with interlace, doublescan and
vscan) but not rounded. It is the rate the mode is programmed to: the kernel keeps the
pixel clock in kHz, so a 1080p "59.94" mode at 148352 kHz reads `148352/2475`
(59.94020 Hz), a few parts per million away from the nominal `60000/1001`.

No connector is probed: once the CRTC is known it is one `DRM_IOCTL_MODE_GETCRTC`, so
it can be called again to follow a mode change. On a context opened with `crtc_id` 0
the first call also picks the CRTC a grab would pick, and keeps that choice: the grab
and this call now share one helper for the auto-selection. `-ENODATA` when the CRTC
has no mode (disabled); a CRTC that is only blanked keeps its mode and answers.
`DrmTap::crtc_refresh()` in the safe wrapper returns `Result<Option<(u64, u64)>>`,
`None` for a CRTC with no mode.

Measured on i915: `60/1` for 1920x1080@60, `6750000/112463` (60.0197 Hz) for
1280x1024 and `131375/4382` (29.9806 Hz) for 3840x2160@30, matching the mode timings
in debugfs; `-ENODATA` on a disabled pipe; the auto-selected CRTC on a `crtc_id` 0
context. The mode-to-fraction step is pure and unit-tested on CEA-861 timings (60,
59.94, 50, 29.97, 23.976, 119.88, 1080i, doublescan, vscan) and on the widest values
the mode fields allow.

### Fixed: the wrapper compared errno by its x86 number

`DrmTap::plane_rotation()` (0.5.8) recognised "no rotation property" as `-95`, which is
`ENOTSUP` on x86 and ARM but not on SPARC, MIPS or PA-RISC, so there a plane without
the property came back as an `Err` instead of `Ok(None)`. The wrapper now depends on
`libc` and compares `ENOTSUP` and `ENODATA` by name.

## [0.5.8] - 2026-09-25

### Added: `drmtap_plane_rotation()`, the rotation property of the plane

A captured frame is upright only when the compositor rotated the output in hardware:
then the framebuffer holds the logical desktop and the plane turns it on scanout
(i915 + mutter at 180, measured: the plane reports `rotate-180` and the dump is
upright). When the plane cannot rotate (virtio-gpu, vmwgfx: no `rotation` property) the
compositor draws the framebuffer already turned, so the capture comes out upside down
at 180 and sideways at 90/270 (measured on virtio-gpu with a test pattern). `wl_output`
cannot tell the two apart and neither can the frame. This call answers it from the
kernel: the DRM rotation bitmask, or `-ENOTSUP` when the property does not exist,
which a consumer treats as rotate-0. A frame from a plane that rotated or reflected is left
alone; one from a plane at rotate-0 is turned by the whole output transform. The two are not
subtracted: the compositor programs the plane from the CRTC transform, which also folds in
the panel orientation that `wl_output` does not carry.
`DrmTap::plane_rotation()` in the safe wrapper returns `Option<u32>`.

It answers for the plane the last grab produced a frame from (do_grab and the fast path
record it on their success paths only, and a `drmtap_grab_desc` that refuses a pixel-only
frame restores the previous one), so the rotation always belongs to the frame it is called
next to. The property id is looked up by name once per plane; a failed property read is
not remembered as "absent", the next call looks again. The capture integration test reads
it after a grab and expects exactly one ROTATE bit or `-ENOTSUP`.

Measured before shipping: i915 with mutter reports `rotate-0` at 0 and `rotate-180` with
one output at 180, the other output untouched; amdgpu with KWin at 180 stays `rotate-0`
(KWin rotates in software, the scanout is upside down); appletbdrm (the Touch Bar) has no
property and answers `-ENOTSUP`.

## [0.5.7] - 2026-09-20

Mostly the Rust wrapper. No C code changed: the ABI and the helper wire protocol are
the same as 0.5.6, and the only behavioural difference in the library is the version
macros, so `drmtap_version()` now packs 0.5.7. One public header comment is corrected,
and it was wrong in a way worth reading if you have ever hardened an install. The version moves
because the four artifacts share one line. The two wrapper reports behind it come from
`anonymix007`, who is the first person outside the project to build on the split path.

### Added: `grab_desc()` in the safe wrapper (#60)

The wrapper exposed `grab()` and `grab_mapped()` and nothing else, and `grab()` alone
cannot describe a scanout. `drmtap_frame_info` carries seven fields; `drmtap_dmabuf_desc`
additionally carries `num_planes`, `offsets[4]`, `pitches[4]` and the two HDR fields. So
from safe Rust a multi-plane (Intel CCS) or HDR scanout could not be imported at all:
you held the fd and no way to know where the planes sit inside it.

    pub fn grab_desc(&mut self) -> Result<(Frame, DmabufDesc)>

`DmabufDesc` deliberately carries NO file descriptor, which is a departure from the C
struct and the point of the type. The header is explicit that `desc.dma_buf_fd` "is an
integer valid only in THIS (exporter) process - it aliases @p frame's fd", and the
`Frame` owns it. Handing that integer out inside a plain struct would let it outlive
the frame, and the failure is worse than a dangling number: once closed, the kernel can
hand the same integer to an unrelated `open()`, so a later convert would read some other
file. Metadata only is also what makes the descriptor safe to serialize, which is the
documented flow - the fd travels out of band over `SCM_RIGHTS`.

### Added: the frame's DMA-BUF as a real file descriptor type (#61)

    pub fn dma_buf_borrowed_fd(&self) -> Option<BorrowedFd<'_>>
    pub fn try_clone_fd(&self) -> io::Result<OwnedFd>

The borrow is tied to `&self` because that IS the contract: the frame's `Drop` calls
`drmtap_frame_release`, which closes the fd, so using it afterwards must not compile.
`None` is the mapped paths, where the C field holds `-1` and a borrowed `-1` would be a
lie. `try_clone_fd` dups rather than handing over the frame's own descriptor, which
would be a double close; the caveat a type cannot express is documented instead - the
dup keeps the buffer mapping alive but not the claim on the scanout, so once the frame
is released the compositor may recycle that buffer.

`dma_buf_fd() -> i32` is deprecated rather than changed. Changing its signature in a
patch release would break every caller silently, since Cargo treats 0.5.6 to 0.5.7 as
compatible. The typed accessor is the one to use; the raw form goes in 0.6.

### Added: `Frame: Debug`, printing the format as a fourcc

`XR24`, not `875713112`. Written by hand rather than derived, for that one field, and
it falls back to hex for a code that is not four printable bytes so it can never print
something that looks like a fourcc and is not one.

### Added: `Error::io_error()`

An `io::Error` accessor. The public C API returns clean errnos (`-EINVAL` 36 times,
`-ENOTSUP` 19, `-EIO` 18, `-ENODEV` 10, plus `-ENOMEM`, `-EFBIG`, `-EACCES`, `-ENOSPC`,
`-EPROTO`) and those convert exactly.

`-1` is the one value that does not, and it is ambiguous rather than merely a sentinel.
`drmtap_drm_fd()` returns a bare `-1`, as does this wrapper when `drmtap_open` hands
back null - and `-1` is also `-EPERM`, which the capture path can produce for real,
because it passes `-errno` through from `drmModeGetFB2`, `drmPrimeHandleToFD` and the
virtio transfer ioctls, and an unprivileged caller is exactly who hits those. Nothing
in the integer separates the two cases, so the accessor refuses to guess and answers
`None`. Little is lost: `Error::message` carries the C library's own text, which names
the call and the strerror string.

The `Error::code` field is untouched. It is `pub`, so changing its type is a breaking
release; this accessor is the additive half of that request.

### Added: optional `drm-fourcc` feature

`Frame::drm_format()` and `DmabufDesc::drm_format()` return `drm_fourcc::DrmFormat`,
behind a cargo feature that is off by default. A third-party type in a public signature
ties this crate's semver to that crate's, permanently, and the wrapper sits under a
capture library other people pin. `format()` stays a `u32` for everyone, and the new
`Debug` gives the readable fourcc with no dependency at all.

### Changed: the Rust floor is declared

`rust-version = "1.66"`, which is what `std::os::fd` costs. It was already the real
floor from the moment those accessors were written; declaring it means a downstream on
an older toolchain gets that sentence instead of a type error. Verified by building the
crate, its tests and the optional feature on 1.66.0, not only by reading stabilization
dates.

### Fixed: the header's helper search list was wrong from the first commit

`drmtap_config.helper_path` documented where the library looks for `drmtap-helper`
when the direct export is denied. It advertised `$DRMTAP_HELPER_PATH`, an environment
variable no code has ever read - `git log -S` finds exactly one commit touching that
name, the initial skeleton, and it only ever touched the header - and
`<exe_dir>/drmtap-helper`, which is not searched either. It then omitted four of the
six paths that ARE searched: `/usr/lib/rustdesk`, `/usr/local/bin`, `/usr/bin` and
`/usr/lib/drmtap`.

That list is not decoration. `find_helper()` takes the first path that passes
`access(X_OK)` and execs it as-is, with no check of its owner or its mode, so someone
hardening a deployment from the header would have locked down the two directories it
named and left four open, while believing an environment variable was a control it is
not. The header now names the six, in the order they are tried, says what the match
does, and says plainly that setting `helper_path` does NOT opt out of the search: a
configured path that is not executable falls through to the list anyway. Only
`-Dhelper=disabled` removes it, and that is a build option, not a runtime one.

Nothing compared the two lists, which is why it survived eleven releases.
`tools/check-helper-paths.sh` now does, and CI runs it beside the version check.

### Docs

The wrapper README, which is what crates.io serves as the crate's front page, gains the
new entry points, the feature and the toolchain floor. It is the file that shipped stale
in 0.5.1 and again in 0.5.5, so it is audited first now rather than last.

## [0.5.6] - 2026-09-19

### Added: whether a cursor hotspot came from the driver, or is just zero

`drmtap_cursor_info.hot_x`/`hot_y` read `(0, 0)` in two situations that mean opposite
things: the plane exposes no `HOTSPOT_X`/`HOTSPOT_Y` (every bare-metal driver), or it
exposes them and the driver's answer is the image's top-left corner. `cursor.c` knew
which one it was - `get_property_value()` returns found/not-found - and threw the
answer away, so a consumer had only the coordinates to go on, and `hot_x != 0 ||
hot_y != 0` is the test it then reaches for. That test is wrong in both directions: it
overrides a real `(0, 0)` measurement with a guess from the bitmap, and on any driver
without the properties it would trust a hotspot nobody published.

New entry point, so the public struct does not grow and an already-built consumer is
unaffected:

    int drmtap_cursor_hotspot_valid(const drmtap_cursor_info *cursor, int *valid);

`0` with `*valid` set, `-EINVAL` on a null argument, and `-ENOTSUP` when the sample
carries no such answer - which is what a cursor read through a `drmtap-helper` older
than this release produces. `-ENOTSUP` is deliberately not foldable into `*valid`:
"nobody said" is not "it was a guess". Both Rust layers carry it too, as
`Cursor::hotspot_from_driver() -> Option<bool>`.

Measured, in all three states: i915 direct capture answers `Some(false)` (no such
properties - confirmed against `modetest`), virtio-gpu answers valid with a hotspot of
`(6, 0)`, which is the interesting one because `HOTSPOT_Y` is a **zero that was really
published** and is reported present, and a July helper binary still installed on the
development box answers `None`.

A hotspot counts as measured only when BOTH properties were read (`wire_hot_measured()`,
shared by the library and the helper so the two cannot disagree): a plane exposing one
of the pair would otherwise contribute one real coordinate beside an invented zero -
wrong on a single axis, and silent about it.

### Fixed: the helper collapsed the same two cases

`get_prop_val()` in `drmtap-helper.c` returned `0` for an absent property just as it
does for a property whose value is `0`, so an unprivileged consumer reading the cursor
through the helper had the identical ambiguity. It now reports found separately, and the
answer travels in the reply.

### The protocol did NOT get a version bump, and that was a real decision

The first attempt added the field to the cursor reply and bumped
`HELPER_PROTO_VERSION`. That reply carries no header, so a library expecting the longer
struct from a helper that sends the shorter one would read the first pixels as metadata;
the version gate does prevent that, but it gates EVERY command, so an older helper then
also refuses `CMD_GRAB` and a host with a stale `drmtap-helper` in any of the six search
paths loses all of its unprivileged capture in exchange for one bit of cursor metadata.
That is not hypothetical: this box had a July helper in `/usr/local/bin` and the capture
integration test went red.

So the extension is a new command instead, `CMD_GET_CURSOR2`, whose reply embeds the
frozen one (`helper_cursor_wire2_t` contains `helper_cursor_wire_t` at offset 0, pinned
by a test). A helper that does not know the type rejects it at the existing gate and
closes the channel; the client replaces it, retries the extended command once (see below),
and only then falls back to `CMD_GET_CURSOR`, keeping capture and losing only the
provenance.

Both cursor reply layouts now live in `wire.h` and are used by both ends. They used to
be declared twice - `drmtap_internal.h` and the helper's own `struct cursor_metadata` -
with a comment asking that the two be kept identical by hand, which is a drift waiting
for the first added field.

### Fixed before merging: one failed reply is not evidence that a helper is old

`recv_all()` cannot separate an unknown command type from a helper that died, so latching
on the FIRST failed extended reply treated a compatible helper that crashed before
answering exactly like a pre-0.5.6 binary. The latch survives a respawn and a context
outlives a session, so one transient death would have cost the hotspot provenance for
days. The first version of this release guarded only the case where the command had
ALREADY succeeded once, which does nothing for a crash during the initial probe. The
channel is now replaced and `CMD_GET_CURSOR2` retried once; only a second failure on a
freshly spawned helper latches. Cost in the genuinely-old case is one extra respawn, once
per context.

Raised independently by a review bot and by rustdesk's maintainer, who proposed exactly
this shape. Staged rather than reasoned about, since the difference is invisible to the
unit tests: a wrapper helper that consumes the command frame and then exits, once, before
exec'ing a real `CMD_GET_CURSOR2`-capable helper - dying BEFORE the frame lands is caught
by the pre-existing send-failure respawn instead, which is not the case under test. With
the retry: two spawns, the retry line in the log, an extended reply, and
`drmtap_cursor_hotspot_valid()` answering 0. With the retry mutated away: latched on the
first failure, a legacy reply, `-ENOTSUP`. Same helper, same cursor, only the guard
changed.

## [0.5.5] - 2026-09-07

### Added: build without the privileged helper at all

`-Dhelper=disabled` already skipped building and installing `drmtap-helper`, but
`src/privilege_helper.c` was compiled into the library unconditionally, so the `.so`
still carried the spawn: `fork`, `execl`, `socketpair`, `waitpid` and the six absolute
search paths, in a build that could never use any of them. The option now selects
`src/privilege_helper_stub.c` instead, and `nm -D` on such a build reports none of those
symbols and none of the paths.

The point is not the binary, which the option already handled, but the trust: a consumer
whose device access is arranged some other way - udev rules, membership of `video` or
`render`, seat management - no longer carries a `CAP_SYS_ADMIN` binary it never wanted to
reason about. Raised by @bjaraujo in #52, tracked as #53.

With the option off, a caller that lacks `CAP_SYS_ADMIN` gets `-EACCES` naming the
capability rather than a silent fallback, and the grab path drops its advice to install a
helper, which would point at something that build cannot spawn. `-EACCES` and not
`-ENOSYS` because the caller hit a permission it does not have, which is what the rest of
the library returns for that and what `tests/test_capture.c` branches on.

`-Dhelper=auto` without libseccomp or libcap is deliberately NOT the same thing. It means
only that this host cannot produce a confined helper, so the client side stays in and a
helper installed from elsewhere still works.

`tools/verify-no-helper-build.sh` builds both ways and compares, with the default build as
a positive control: it fails if the default `.so` ever stops referencing the spawn symbols,
that is, if the check stops discriminating.

### Docs: the cursor plane position was documented as unavailable, and it is not

The README's cursor limitation said that on bare metal a compositor moves the cursor
with the legacy `drmModeMoveCursor` ioctl, "which never updates the atomic
`CRTC_X`/`CRTC_Y` plane position either", and sent readers to root-only debugfs for the
exact position. Measured on 2026-08-18/19 and it is wrong: the plane position tracks the
pointer on amdgpu under KWin and on i915 under Mutter (a 100 logical px pointer move
moved `CRTC_X` by 266 physical px on that scaled output, monotonically over three
samples). It is also what `drmtap_get_cursor` has always returned, so the claim
contradicted the library's own feature table.

What is genuinely missing on bare metal is only the hotspot, and the live plane position
makes it recoverable: a consumer that injects the pointer can measure
`hotspot = injected_position - plane_position` once both settle, which is exact, instead
of estimating from the bitmap, which costs about half a glyph on a wide centre-hotspot
shape (measured: guess `(4,16)` vs real `(26,23)` on a horizontal resize arrow). Both
routes are now documented, along with which coordinate space `x`/`y` is in - the plane's
top-left, in the CRTC's physical pixels - in the README, the public header, the Rust
wrapper and the research notes.

### Removed: the `patches/rustdesk/` bundle

It targeted RustDesk v1.4.6 and the static-crate design with a privileged helper. The
upstream integration merged on 2026-08-06 `dlopen`s the library and has no helper at
all, and `contrib/integrations/rustdesk/` is the maintained reference. The bundle also
shipped a `postinst` that installed the helper world-executable and then applied
`cap_sys_admin+ep` to it, which is exactly what README.md and SECURITY.md tell
integrators never to do.

### Other doc corrections

- `cursor.c` said it read the position from `SRC_X`/`SRC_Y`; it reads `CRTC_X`/`CRTC_Y`.
- `docs/research/05` documented `-ENOENT` when no cursor plane is bound; the shipped
  contract returns 0 with `visible = 0`, deliberately.
- `drm_grab.c` described the atomic cap as requested lazily; `drmtap_open` sets it for
  every context.
- The shared version line is described as holding from 0.5.1, which is when it actually
  did, rather than 0.5.0, which announced it and shipped the wrapper still on 0.3.4.
- `AGENTS.md`: the canonical version lives in `include/drmtap.h`, not `meson.build`; the
  test inventory was six files short; `screenshot.c` writes PPM, not PNG.

## [0.5.4] - 2026-08-08

### No cursor at all on virtio-gpu, vmwgfx, qxl and vboxvideo

The context asks for `DRM_CLIENT_CAP_ATOMIC`, which it needs to read a connector's
`CRTC_ID` property. Since kernel 6.6 a para-virtualized driver responds to that cap by
**hiding its cursor plane** from the client, unless the client also sets
`DRM_CLIENT_CAP_CURSOR_PLANE_HOTSPOT` to declare that it honors the cursor hotspot
properties. So `drmtap_get_cursor` found no cursor plane, reported the cursor hidden on
every call, and a consumer that trusts that answer showed no cursor anywhere -- at a
greeter and in a session alike. Measured on virtio-gpu: `drmModeGetPlaneResources`
returns two planes without the atomic cap, one with it, and two again with this one.

Cursor reads already honor `HOTSPOT_X` / `HOTSPOT_Y`, which is exactly what the new cap
asserts, so nothing else had to change. The cap returns `EOPNOTSUPP` on non-virtualized
drivers, where it is a no-op: measured on i915, twenty-four planes with and without it.

The privileged helper never had the bug -- it does not ask for the atomic cap -- so this
only ever affected an in-process privileged caller, which is how RustDesk's root service
runs.

## [0.5.3] - 2026-08-07

Fixes from the audit of the C sources that RustDesk `dlopen`s into its root
service, and the diagnostics that would have turned issue #45 into a one-line answer
instead of a day.

No ABI change: no signature, struct or symbol moved. `drmtap_deswizzle` does change
its **contract**, and deliberately -- it now returns `-ENOTSUP` for layouts it used to
copy out linearly and report as converted. A caller that ignored its return value was
already getting garbage on those; one that checks it will start seeing failures where
it saw false successes.

### A tiled scanout was handed back relabelled linear, reported as success

`drmtap_deswizzle` decoded Intel modifiers `0x01`-`0x03`, answered `-ENOTSUP` for
`0x05`-`0x08`, and sent **everything else** to a linear memcpy that returned 0. So an
unrecognised layout was copied out row by row and reported as a successfully
converted frame. That covered `Y_TILED_CCS` (`0x04`, missed because the CCS list
started at `0x05`), the **entire Tile4 family** (`0x09` `4_TILED` plus the DG2 / MTL /
LNL / BMG CCS variants `0x0a`-`0x11`) which is what current Intel actually scans out,
and every AMD-vendor modifier.

Measured on a Meteor Lake scanout, modifier `0x10000000000000f`, same machine and a
static screen: the CPU path returned a full screen of tile noise and the EGL path
returned the desktop, differing in 3922556 of 3932177 bytes, while cpu-vs-cpu and
egl-vs-egl were byte-identical. Both reported success.

This is the half #38 (0.5.0-era, "fail closed on undecodable scanouts") did not
reach. That release made sure a `-ENOTSUP` from the deswizzler was propagated rather
than suppressed; what it never checked is whether the deswizzler *produced* one. For
these modifiers it did not.

Any layout that cannot be decoded now returns `-ENOTSUP`, so a consumer fails over
(RustDesk demotes to PipeWire) instead of showing garbage.
`DRM_FORMAT_MOD_INVALID` keeps its linear treatment, because it means the framebuffer
stated no modifier rather than that it is known to be tiled. `gpu_intel.c` loses the
same fail-open tail, the false claim that Gen12 CCS is decompressed transparently on
a CPU read, and three constant names that were off by one against `drm_fourcc.h`.

Not reachable from a RustDesk build, which asserts the built `.so` really carries the
EGL backend and refuses a stub. Reachable for anyone building the library by hand.

### The Nvidia backend tested a vendor byte that does not exist

`gpu_nvidia.c` matched `modifier >> 56 == 0x10`. `DRM_FORMAT_MOD_VENDOR_NVIDIA` is
`0x03` (`drm_fourcc.h:470`); `0x10` is the low byte of the block-linear encoding, not
a vendor. So the branch never matched a real Nvidia modifier in any release, and every
Nvidia-vendor scanout fell through to the linear copy described above and was reported
as a converted frame.

A unit test covered this and asserted the roundtrip **succeeded** for `0x10`, so the
test certified the wrong constant instead of catching it. It now feeds a real
`16BX2_BLOCK` modifier and asserts `-ENOTSUP`. The dead `deswizzle_nvidia_x_tiled`
is gone rather than left to be trusted later.

With the byte corrected, real Nvidia modifiers finally reach that branch -- and it
answered by allocating `stride * height`, calling a decoder that cannot decode them,
and throwing the buffer away; under memory pressure it reported `-ENOMEM` instead of
the truth. It says so and returns `-ENOTSUP` directly.

### GEM handles from `drmModeGetFB2` were leaked, on four counts

`drmModeGetFB2` mints a handle the caller has to close. Three early returns between
that call and the close did not: a rejected framebuffer geometry, and two failure
paths below it. One handle leaked per grab attempt on each. The handle is now held in
one place from the moment it is minted until ownership moves, so every error return
closes it without needing to know how far the function got.

And it mints one for **every plane** it reports, not just the first, while only
`handles[0]` is ever used here: the dma-buf export and the EGL import both go through
the single fd derived from it. On a scanout whose planes live in separate BOs -- CCS
is where `num_planes >= 2` comes from -- the others were leaked, one per grab, on the
slow path and the fast path alike. They are closed as soon as they arrive now,
deduplicated first, because planes that share a BO come back as the SAME handle and a
second close would free one the caller still owns.

### Connector names covered nine of the twenty-one kernel types (#46)

`LVDS`, `DSI`, `USB`, `Composite`, `SVIDEO`, `Component`, `DIN`, `TV`, `DPI`,
`Writeback` and `SPI` all came back as `Unknown`: the built-in panel of any pre-eDP
laptop, the built-in panel of an ARM board, and both DisplayLink and the T2 MacBook
Touch Bar. The label being wrong is the visible half; the real cost is that
`connector_type_id` counts per type, so collapsing eleven types onto one prefix
collapsed their id spaces too, and an LVDS panel next to a DSI panel enumerated as
two displays both called `Unknown-1`. The table is now the kernel's own, the one
`/sys/class/drm/card*-<name>` is built from, extracted as a pure function with a unit
test rather than a switch reachable only on hardware that has the connector.

### `DMA_BUF_IOCTL_SYNC` was unbalanced in three places (#43)

On the direct-mmap grab path: two STARTs and one END per frame, or one START and no
END when the mmap failed and EGL took over. The first START had nothing to
invalidate and is gone.

On the **fast path** it was worse, and that one is not #43's fix repeated: three
STARTs and no END at all, and because its `prime_fd` lives in a cached slot, one slot
accumulated an unmatched START for every frame of its lifetime. The START there is
load-bearing -- it is the only cache invalidation before the first read of a freshly
populated slot -- so what was missing was the END, which now happens at the top of
the next grab and in `drmtap_fast_cleanup`. And a third time in slot eviction, which
closed the fd and cleared the slot while a window was still open. strace over six
grabs: 6 SYNC ioctls, all START, before; 12 paired after.

### Auxiliary planes reached `eglCreateImage` unvalidated (#44)

Plane 0 was checked thoroughly against the real fd size; planes 1 and 2 got none of
it. They are now bounded as well -- offset plus one row must lie inside the buffer,
which is as strong a bound as is computable without the per-format plane height,
since a CCS plane's height is a fraction of the image height and the obvious stronger
bound would reject legitimate compressed scanouts. An offset or pitch above
`INT32_MAX` is rejected rather than narrowed into a negative `EGLint`.

### Diagnostics

All twenty EGL diagnostics in `gpu_egl.c` passed `NULL` as the context, and that
function returns immediately on a NULL context, so the whole set was dead code:
`eglInitialize failed`, `eglChooseConfig failed`, `eglCreateContext failed`, shader
compilation, `eglCreateImage failed`, the retry outcome, the GL error across convert.
A capture that printed no EGL line at all now prints nine.

Four fail-closed returns said their reason only to the debug log, so a caller with debug
logging off got `-ENOTSUP` and an empty `drmtap_error()`: the Intel and Nvidia
undecodable-modifier paths, the generic backend, and the missing-EGL-procs check. They
set the context error now, like the equivalent returns in `drm_grab.c` already did.

A line at open time states whether the EGL backend is compiled in, next to the driver
line so it lands in every bug report, and says so loudly when it is not. The
fail-closed errors name which cause applies and, on a build without the backend,
which packages to install; they no longer call every rejected modifier "compressed",
which was not true for all of them. The `egl` feature still defaults to `auto`, so
the README and CONTRIBUTING quick starts now pass `-Degl=enabled`, which fails at
configure time instead of silently producing the CPU-only stub. That stub is what
issue #45 turned out to be.

### Documentation

The tested-hardware claim was duplicated across eleven files and had drifted apart:
three still presented an outside tester's RX Vega 64 as if it were ours, one said AMD
was untested eight lines above another saying it was verified, and none carried the
Raptor Lake confirmation from #45. Every claim now says whose machine it is --
verified here on Intel Meteor Lake-P, AMD RX560, Jetson Orin Nano and virtio_gpu;
confirmed by outside testers, one host each, on AMD RX Vega 64 (GK-Gaming) and Intel
Raptor Lake (huzhifeng).

The two crate READMEs had told people to build with `-Degl=enabled`, which is a Meson
option that does nothing for a crate: `build.rs` always defines `HAVE_EGL`, so what a
crate user needs is the EGL and GLES2 headers at build time. And the wrapper README
still advertised `libdrmtap = "0.3"`, a range that cannot resolve to this library at
all -- the exact failure 0.5.2 was released to correct, surviving in a line that
release did not touch.

## [0.5.2] - 2026-07-30

Documentation only; no code changed. Published so the crates.io pages carry the
right text: the `libdrmtap` crate ships its README, and 0.5.1 went out with that
README still saying it pulls in `libdrmtap-sys` 0.4.14.

The version references in prose are now written so they stop rotting. Copy-pasteable
dependency snippets use a `"0.5"` caret range, which stays valid across every patch;
sentences that did not need a number no longer carry one (the crates.io badge is
dynamic and reports it); dated status tables say `0.5.x`; and AGENTS.md points at
`include/drmtap.h` as the canonical number instead of keeping a copy that goes stale
on every release. `tools/check-version.sh` still verifies the six code sites exactly
-- only the prose stopped duplicating them.

Also drops the CodeRabbit reviews badge: its shields.io endpoint answers "provider or
repo not found" for every repository, including CodeRabbit's own, so it rendered an
error to every visitor.

## [0.5.1] - 2026-07-30

A packaging release: no C code changed from 0.5.0. It exists so the two published
crates carry the SAME number as the library, which 0.5.0 could not.

0.5.0 shipped `libdrmtap-sys` while the `libdrmtap` wrapper was still on its own
0.3.x track, and a published wrapper depending on `^0.4.7` cannot resolve to a 0.5.x
`-sys` at all -- so a crates.io user of the wrapper would have kept a library with
neither the scanout-width fix nor the dimension bounds, silently. The wrapper is on
the shared version line now (0.3.4 -> 0.5.1), `tools/set-version.sh` stamps all six
sites, and `tools/check-version.sh` VERIFIES the wrapper version instead of
filtering it out of its scan -- that filter is what let this hide, since the one
number that could be wrong was the one excluded from the check.

Both crates are published at 0.5.1 together, so `libdrmtap 0.5.1` and
`libdrmtap-sys 0.5.1` are the pair to use. `libdrmtap-sys` 0.5.0 remains on
crates.io and is functionally identical; nothing needs to move off it except a
wrapper user, who could never reach it in the first place.

No effect on rustdesk, which dlopens `libdrmtap.so.0` and deliberately depends on
neither crate.

## [0.5.0] - 2026-07-30

A MINOR bump, not a patch, for one reason: the scanout-width fix below changes the
SEMANTICS of an existing call. Any consumer reading drmtap_frame_info.width can now
get a different number for the same hardware. Nothing was removed and the soname is
unchanged (still libdrmtap.so.0), so a dlopen-by-soname consumer keeps loading it --
which is exactly why the version has to say so: a consumer built against 0.4.x
semantics would otherwise pick up different widths with no signal at all. The new
entry point is additive and would not on its own have justified more than a patch.

### Added

- drmtap_set_output_buffer(ctx, dst, len): have conversions write into a
  caller-owned buffer instead of a library-owned one, so a consumer that must end
  up with the pixels in specific memory (a memfd it already shares downstream, a
  pre-registered upload buffer) stops paying a full-frame memcpy per frame -- at
  2560x1440 that was 14.7 MB a frame for nothing (issue #36). Nothing required the
  copy: the EGL detile ends in a glReadPixels and the CPU converters take a
  destination pointer, and both write wherever they are pointed.
  Applies to every path that materializes pixels -- EGL detile, CPU deswizzle,
  10/16-bit and HDR reductions, padded-linear repack -- so a caller does not have
  to know which one ran, and on an unprivileged drmtap_open_render() context too,
  so the converting half of the split can write straight into the consumer's
  buffer. It does NOT apply where there is nothing to materialize: a linear 8-bit
  scanout is reported where the pixels already are -- the mapped scanout on the
  direct path, the library receive buffer on the privileged-helper pixel path -- so
  no conversion destination is chosen. A frame that would not fit is REFUSED with
  -ENOSPC, leaving the buffer untouched and naming the required size through
  drmtap_error(), rather than writing short.

### Security

- Framebuffer DIMENSIONS are now bounded at every entry point, not just
  `stride * height`. validate_fb_size() never constrained width, yet every converted
  output is sized `width * height * 4` -- a product that can wrap size_t and hand a
  large write a small destination. Reachable with a width from the helper wire or
  an IPC-supplied descriptor. Each dimension is now bounded before anything
  multiplies it (so the product cannot wrap even where size_t is 32-bit) and the
  pixel count is bounded after. The frame cap also applies to a caller-supplied
  output buffer, so owning a large mapping cannot unlock a frame larger than this
  library handles. Verified under ASan and UBSan against a real tiled scanout,
  with guard bytes either side of the destination.
- The privileged-helper wire is now bounded on stride-covers-width, which the two
  existing checks did not imply. validate_fb_size bounds `stride * height` and
  validate_fb_dims bounds the dimensions, but a wire frame claiming
  `width * bpp > stride` still reached the per-pixel CPU converters, which read
  `y * stride + width * bpp` per row with no size argument, so the last rows ran off
  the end of the receive buffer (a heap over-read). drmtap_convert_dmabuf already
  applied this check to its IPC descriptor; the two trust boundaries are bounded
  alike now.

### Fixed

- A grab reported the width of the framebuffer OBJECT instead of the width the
  CRTC actually scans out, so a display whose scanout fb is padded wider than its
  mode could not be captured at all by a consumer that had enumerated the mode.
  Measured on an Apple T2 MacBook: the Touch Bar card (appletbdrm) drives a
  60x2170 mode from a 64x2170 framebuffer with a 256-byte pitch, and those four
  columns are alignment padding that is never scanned out. Every frame came back
  64 wide against a display advertised as 60, which rustdesk read as "this
  display never matched its advertised geometry"; it rejected the frames,
  demoted the display to PipeWire, and the client sat on "waiting for image".
  Reported geometry is now narrowed to what the primary plane actually reads, and
  the mode is only the cheap gate that says "worth looking closer". The plane rect
  is what decides, because a framebuffer wider than the mode looks IDENTICAL to
  pitch padding whether it is padding or a plane that genuinely downscales, and
  getting that wrong returns part of the image as if it were the whole screen. On
  the measured machine the plane reports SRC 60x2170 onto a 60x2170 CRTC rect, so
  the four columns are provably not scanned out. A pitch test cannot substitute:
  `fb_width * bpp == pitches[0]` holds for a 3840-wide downscaled framebuffer exactly
  as it does for the padded 64-wide one.
  It only ever SHRINKS, and only the width, and every refusal is a case where the
  framebuffer width is the right answer: a scaling plane (the whole fb is
  displayed, just smaller), a plane reading from a non-zero origin (several heads
  out of one framebuffer, which would need an offset crop that the frozen
  drmtap_dmabuf_desc has nowhere to carry), a TILED layout (the CPU deswizzle
  derives its tile grid from the width and uses it to address the SOURCE, so a
  narrowed width there mis-addresses every tile row after the first and silently
  mangles the image), and an unreadable plane rect -- which is NOT the same as "no
  scaling" and is not treated as one.
  Reading the plane rect needs DRM_CLIENT_CAP_ATOMIC, since the SRC and CRTC
  properties are hidden from a non-atomic client (measured: the same plane reports
  SRC_W with the cap and nothing without it). The cap is requested LAZILY, only
  once a framebuffer has turned out to be wider than its mode, so the common path
  never touches it; it is per-fd, needs no privilege and no DRM master, no atomic
  commit is ever issued, and no other client is affected.
  Buffer-size arithmetic is unchanged -- the mapping is still of the whole padded
  fb, only the reported width narrows and the caller reads rows at the unchanged
  stride. No ABI change: the decision is an internal function, the exported symbol
  set is untouched.

- drmtap_grab_mapped_fast() said nothing useful when it could not read the
  scanout (issue #36, a Radeon Vega 64 on amdgpu where the tiled VRAM scanout
  refuses a CPU mmap). Three separate silences: the no-mapping-and-no-EGL exit
  returned -ENOMEM without ever calling drmtap_set_error, so drmtap_error() was
  empty and the only symptom was a wall of cache-miss lines; the per-frame miss
  line said "cold start" on a device where every frame is a miss BY DESIGN,
  because the EGL fd fallback has no CPU mapping to cache; and the fallback
  itself was never announced. Now the reason is logged once with the errno, the
  per-frame line distinguishes an uncachable scanout from a genuine cold start,
  and the no-EGL exit names the cause and the remedy. The failing mmap is no
  longer retried per frame either: whether a scanout BO is CPU-mappable is a
  property of the driver and the placement, so a context learns it once.
  The capture itself has worked since 0.4.14, which added the mmap-to-EGL
  fallback; on 0.4.13 that path returned -ENOMEM on every frame, which is why
  the reporter saw black.

### Changed

- The `libdrmtap` wrapper crate joins the single version line instead of keeping its
  own 0.3.x track, going 0.3.4 -> 0.5.0. The separate track was not free: a MINOR
  bump of `libdrmtap-sys` leaves a published wrapper pinned to `^0.4.7`, a range that
  cannot reach 0.5.0, so every crates.io user of the wrapper would have silently kept
  a library without the scanout-width fix or the dimension bounds in it, with nothing
  anywhere reporting a problem. Lockstep costs a wrapper republish on a minor bump
  only -- its dependency is a caret range, so a PATCH of `libdrmtap-sys` is still
  picked up with no republish. tools/set-version.sh stamps all six sites now and
  tools/check-version.sh verifies the wrapper version instead of filtering it out.
- New meson option `egl` (feature, default `auto`, so the historical behaviour is
  unchanged). `enabled` hard-fails when the egl/glesv2 pkg-config files or
  headers are missing, instead of quietly building the CPU-only stub. CI now
  passes `-Degl=enabled` on every C build and installs libegl-dev plus
  libgles2-mesa-dev, because it had neither: every C job was building and testing
  the stub, so the GPU detiling backend that real deployments run had no
  automated coverage at all, and nothing would have reported it. The release job
  additionally asserts the built .so carries the dlopen target name and an EGL
  entry point, since the backend is reached by lazy dlopen and therefore leaves
  no DT_NEEDED entry for the obvious ELF check to find.

## [0.4.15] - 2026-07-24

### Added

- drmtap_list_devices(): enumerate every DRM device with KMS resources, with its
  card node, render node, driver and active-display count. A context is bound to
  ONE device, so drmtap_list_displays() could only ever advertise the displays of
  the card drmtap_open() settled on, and the monitors of every other GPU were
  invisible. This is the discovery step a multi-GPU consumer needs to open one
  context per device. Connector state is not re-probed, so enumerating does not
  disturb a live display. The drmtap_device layout is frozen for the same reason
  drmtap_dmabuf_desc is.
- drmtap_render_node(): the render node of the DRM device a context is bound to.
  On a split deployment the privileged exporter calls it on its capture context
  and hands the path to the unprivileged converter, so drmtap_open_render()
  binds to the GPU that exported the frame rather than to whichever node
  auto-selection happened to reach. Deliberately a separate accessor and not a
  new field in drmtap_dmabuf_desc: that struct is written by drmtap_grab_desc()
  into caller-owned storage, so growing it would corrupt a consumer built
  against an older header but running against a newer .so, which is exactly the
  dlopen-by-soname deployment this library targets. The descriptor layout stays
  frozen, and a consumer that dlopens can treat an absent symbol as an older
  library.

### Fixed

- Device auto-detection now picks the GPU driving the MOST displays instead of
  the first card with any active CRTC, which was really just "lowest minor
  wins". Loading vkms next to a real GPU demonstrates the old behaviour: vkms
  registers as card0 with a single 1024x768 virtual output, so auto-detect
  captured that and not the three real monitors on card1. It stays a heuristic
  for the single-context case; a caller that wants every display enumerates with
  drmtap_list_devices().
- drmtap_open_render(NULL) no longer takes the first openable render node, which
  was the wrong device on a multi-GPU host: the scanout is exported by the card
  that drives the display, and importing it into another vendor render node can
  fail permanently on an incompatible tiling modifier. Auto-selection now
  prefers the render node of a card with a connected and enabled connector, then
  a card with a connected connector, and only then falls back to the historical
  first-openable scan. The ranking is read from sysfs so it needs no rights on
  the KMS cards, which the unprivileged converter may not have. Verified on a
  Jetson Orin, where card1 is tegra with no connectors and card2 is nvidia-drm
  driving the connected DP-1: selection moved from renderD128 to renderD129, the
  node that actually exports the scanout.
- The EGL display is now resolved and cached per DRM device instead of once per
  process. A single process-wide display is bound to whichever GPU converted
  first, so on a multi-GPU host it kept serving imports of scanouts exported by
  the other card, which can fail permanently. A capture thread that moves to a
  different device now tears down and rebuilds its GL context rather than
  sampling another GPU display, and EGL availability is cached per device too, so
  a compute GPU without EGL next to one with it is answered correctly.
- A CCS-compressed (or otherwise undecodable) scanout reaching the CPU deswizzle
  path no longer returns the raw compressed bytes relabelled linear as a valid
  frame. Two defects combined: gpu_auto_process suppressed the deswizzle -ENOTSUP,
  set the modifier to linear and returned success; and do_grab (the body of both
  drmtap_grab and drmtap_grab_mapped) discarded gpu_auto_process return value at its
  direct-mmap, helper-V2 and helper-V3 call sites. Either alone forwarded a corrupt
  frame instead of failing over. gpu_auto_process now returns -ENOTSUP, and do_grab
  propagates a non-zero process result (releasing the frame first) at all three
  sites, so the caller ends the stream and falls back. The symmetric case is closed
  too: a real (non-linear, non-INVALID) tiling modifier on a driver with no CPU
  deswizzle and no working EGL now also returns -ENOTSUP instead of the raw tiled
  bytes relabelled linear. do_grab error exits are uniform (every path leaves the
  frame owning nothing), so a defensive double-release is a harmless no-op.
- The cursor DMA-BUF read is now bracketed with the DMA_BUF_IOCTL_SYNC START/END
  pair the main frame path already uses, in both the direct path and the privileged
  helper. DMA-BUF CPU access is not guaranteed coherent, so a non-coherent exporter
  (ARM / Tegra / Jetson) could return stale or partially updated cursor pixels, which
  a content-hash consumer then suppressed and the remote cursor froze.
- The EGL XRGB8888 import-retry is now restricted to a single-plane 8-bit RGB source
  (XRGB8888 / ARGB8888). Reinterpreting anything else as XRGB8888 returned corruption
  as success: a BGR order swapped red and blue, and a multi-plane / CCS-compressed
  buffer dropped its auxiliary planes so the shader sampled compressed data. Such an
  import now fails so the caller falls back, instead of retrying into a wrong layout.
  The final no-modifier retry is now also gated to a LINEAR source: dropping a real
  tiling modifier made EGL sample tiled bytes as linear and return corruption as
  success. (Extends the 0.4.14 high-bit-depth and plane-0-offset retry fixes.)

## [0.4.14] - 2026-07-22

### Fixed

- Drop DRM master after opening the card node when the caller holds CAP_SYS_ADMIN,
  in both the library and the privileged helper. libdrmtap only reads scanout and
  never modesets, but if a process holding CAP_SYS_ADMIN opened the node while no
  client held master (e.g. an unattended service started at boot before the
  compositor) the kernel granted it implicitly, which then blocked a compositor from
  reacquiring master on a VT switch and left the display black or frozen. Master is
  now dropped defensively there. The gate is the capability, checked with the capget
  syscall, not the uid: a caller without CAP_SYS_ADMIN (including a uid-0 process
  that dropped it) relies on the implicit master for drmModeGetFB2 to return
  framebuffer handles and must keep it.
- Honor the DRM_MODE_FB_MODIFIERS flag before trusting the framebuffer modifier, on
  every grab path (the primary grab, the fast-capture cache and the privileged
  helper). drmModeGetFB2 leaves the modifier field undefined when the flag is clear,
  so a driver that tiles the scanout without advertising a modifier was imported as
  if linear and produced corruption (the recurring 10-bit XR30 class). When the flag
  is clear the modifier is now reported as DRM_FORMAT_MOD_INVALID: with a DMA-BUF and
  EGL the import omits the modifier attribute and lets the driver infer the real
  layout; when EGL cannot run (no DMA-BUF fd, or EGL unavailable) an unknown layout is
  treated as linear and reduced from the raw mapping, which keeps 10-bit and 16-bit
  scanouts correct instead of diverting them into the CPU deswizzle.
- The EGL import no longer falls back to reinterpreting a high-bit-depth scanout as
  XRGB8888. When the native fourcc import failed, the retry forced XRGB8888 while
  keeping the source stride, which sampled a 10-bit (XR30 family) or 16-bit (XR48
  family) buffer at the wrong bit depth and returned it as a valid frame. A
  high-bit-depth import that fails now fails cleanly so the caller reduces the real
  bit depth from the raw mapping on the CPU; the XRGB8888 retry stays for genuine
  8-bit sources whose exact fourcc a driver does not recognize.
- The privileged helper leaked a GEM handle on every grab and every cursor poll:
  drmModeGetFB2 mints a fresh handle the caller owns, and no path closed it, so the
  long-running root helper pinned one buffer object per frame until exhaustion. Both
  helper paths and the direct cursor path in the library now close the handle on every
  return. (The main grab path in the library already closed its handles.)
- The EGL convert path no longer returns a stale or uninitialized frame as success
  after GPU context loss. A failed eglMakeCurrent is now fatal, and a GL error across
  the render and readback (notably a context reset) fails the convert instead of
  handing back whatever was in the readback buffer.
- HDR displays are now tone-mapped on Wayland direct capture. Both HDR-metadata reads
  (the library and the helper) mapped a CRTC to its connector through the legacy
  encoder link, which reads 0 under atomic KMS, so a compositor-managed HDR connector
  never matched and never tone-mapped. They now match on the atomic CRTC_ID property.
- Half-float FP16 scanouts (XRGB16161616F and siblings) are reduced correctly on the
  CPU fallback instead of being misread as 8-bit and returned as a corrupt frame. The
  new converter decodes each half as linear light and re-encodes through the sRGB
  OETF (HDR highlights clip).
- Monitor hotplug and modeset are now detected. drmtap_displays_changed compared the
  connector and CRTC object counts, which are fixed by the GPU hardware, so a monitor
  plugged or unplugged on an existing connector never registered. It now hashes the
  connection state and bound CRTC of each connector.
- The XRGB8888 EGL import retries honor the plane-0 offset from the framebuffer
  instead of hardcoding 0, so a scanout whose pixels start at a non-zero BO offset is
  not imported shifted.
- drmtap_convert_format rejects a source or destination stride narrower than
  width times four, matching drmtap_convert_rgb16, closing an out-of-bounds row
  access on a malformed geometry.
- 10-bit BGR scanouts (XBGR2101010 / ABGR2101010, the XB30 family) are now reduced
  and tone-mapped on the CPU fallback. Both the SDR reduction and the HDR tone-map
  handled only the RGB 10-bit order (XR30 / AR30), so a 10-bit BGR scanout fell
  through unreduced and was returned as a corrupt frame. The channel order is now
  selected from the fourcc.
- The fast-capture path falls back to EGL when a scanout cannot be CPU-mapped. A
  tiled scanout on some drivers (amdgpu GFX9+, discrete VRAM, nvidia) refuses an mmap
  of the exported DMA-BUF; grab_mapped_fast returned -ENOMEM there instead of
  EGL-detiling the fd the way the primary grab does. It now takes that fallback (no
  CPU mapping is cached for such a frame; the fd is re-exported each grab). Validated
  on Intel via a DRMTAP_FORCE_MMAP_FAIL test hook that drops the CPU mapping so the
  fallback runs on any EGL-capable GPU.
- The grab_mapped_fast doc no longer claims it returns 1 on an unchanged framebuffer.
  It always re-reads the current scanout and returns a fresh frame, because a
  compositor can render into the same framebuffer without a page flip, so an
  fb_id-unchanged skip would miss content updates. The identity assumption (a stable
  fb_id denotes the same buffer between captures) is now documented.

### Security

- drmtap_convert_dmabuf now validates the untrusted fd (genuine dma-buf plus the
  offset-and-size bound added in 0.4.12) BEFORE the EGL import, not only in the CPU
  fallback. The EGL path runs first and is the one the intended unprivileged converter
  takes, so a hostile descriptor claiming a frame larger than the dma-buf backs
  previously reached eglCreateImage unbounded; it is now rejected up front.
- The helper seccomp filter restricts ioctl to the DRM ioctl type instead of allowing
  every ioctl. The helper issues nothing but DRM ioctls on its one DRM fd, so a
  memory-corrupted helper can no longer reach an unrelated ioctl (terminal control,
  console injection). Matching the type byte stays robust across drivers without
  risking a KILL on a DRM command not individually listed.
- The privileged helper no longer honors DRM_DEVICE from the environment. It takes the
  device solely from the library-selected, vetted argv path (the library already
  ignores DRM_DEVICE when privileged, since 0.4.11).

### Performance

- The HDR-metadata read no longer forces a hardware connector probe on every captured
  frame. Both the library and the helper now use drmModeGetConnectorCurrent, which
  reads cached kernel state instead of re-probing the connector each frame.
- The 16-bit HDR (PQ) reduction uses a precomputed 65536-entry lookup table instead of
  calling pow twice per channel per pixel (tens of millions of pow calls per 4K frame).
- The privileged helper caches which planes are PRIMARY instead of re-reading each
  plane's static type property (an object-properties fetch plus a per-property lookup)
  on every captured frame.

## [0.4.13] - 2026-07-20

### Hardening

- The privileged helper command frame now carries a magic and a protocol
  version. The helper validates the magic, version, length and command type of
  every frame at one gate before dispatch, and closes the connection on a
  mismatch instead of replying, so a helper and a library built from different
  releases fail closed rather than misreading each other while the helper holds
  CAP_SYS_ADMIN. The command frame moved to one shared header (wire.h) instead of
  being duplicated on each side.

### Changed

- SECURITY.md now documents the split-capture convert trust boundary (the
  converter treats the exporter-supplied descriptor and fd as untrusted IPC
  input) and the new command-frame header.

## [0.4.12] - 2026-07-20

### Security

- `drmtap_convert_dmabuf()` hardened at the untrusted convert boundary. A
  coverage-guided fuzzer found that a descriptor claiming a frame larger than
  the fd actually backs made the CPU fallback mmap and read past the fd,
  faulting the unprivileged converter with SIGBUS (a denial of service on a
  malformed IPC message). The fix requires the fd to be a genuine DMA-BUF (a
  non-dma-buf fd is rejected; only an immutable dma-buf is safe to mmap and read
  without a truncate-mid-read race) and bounds the read against the buffer size
  read with lseek (reliable across kernels, unlike fstat which reports 0 for a
  dma-buf before Linux 5.3). An oversized or non-dma-buf descriptor now returns
  -EINVAL instead of faulting.

### Added

- `fuzz/fuzz_convert.c` (+ build.sh, README): a libFuzzer target for the
  convert boundary, driving hostile descriptors over real udmabuf-backed
  dma-bufs. It survives tens of millions of runs clean after the fix.
- `DRMTAP_NO_EGL=1` forces the CPU deswizzle/convert path (for debugging and for
  the convert tests/fuzzer, which target the CPU-side untrusted handling).

## [0.4.11] - 2026-07-20

### Hardening

- `libdrmtap.so` now exports only the public API. A linker version script
  (`libdrmtap.map`, anonymous node so the public symbols stay unversioned) keeps
  every internal cross-module symbol local: `drmtap_set_error`,
  `drmtap_gpu_*_process`, `drmtap_helper_*`, `drmtap_ensure_buf`,
  `drmtap_convert_rgb16` and friends are no longer dlsym-able from the shared
  object the privileged service loads.
- The shared object gets the same exploit mitigations as the privileged helper:
  full RELRO (`-z relro -z now`), `_FORTIFY_SOURCE=2`, and an explicit
  stack-protector.
- `DRM_DEVICE` is honored only for an unprivileged process. A root capture
  service now ignores it and uses the explicit config path or KMS
  auto-detection, so an environment variable cannot redirect which device the
  privileged process opens.

### Changed

- Built as both a shared object (version-scripted, installed, the one loaded via
  dlopen) and a static archive (full symbol set). The white-box unit tests link
  the static archive; examples link the public shared library.

## [0.4.10] - 2026-07-20

### Added

- `drmtap_grab_desc()`: the exporter-side counterpart to
  `drmtap_convert_dmabuf()`. Does a zero-copy grab and fills a complete
  `drmtap_dmabuf_desc`, including the CCS auxiliary planes
  (num_planes/offsets/pitches) and the connector HDR state (eotf/max_nits) that
  `drmtap_grab()` and `drmtap_frame_info` do not carry. Needed to ship a
  compressed (Intel CCS) or HDR scanout across a process boundary without loss.
- `examples/split_capture.c`: end-to-end split-capture reference. Exporter and
  converter run in separate processes, the DMA-BUF fd is passed over SCM_RIGHTS.
  Verified on a real Intel i915 CCS scanout.

### Fixed

- `drmtap_grab_desc()` returns `-ENOTSUP` when the capture path yielded pixels
  but no transferable DMA-BUF (helper V2 fallback), instead of returning a
  descriptor the receiving process cannot convert.

## [0.4.9] - 2026-07-20

### Added

- Split-capture API for a privileged-export, unprivileged-convert boundary:
  `drmtap_open_render()` (render-node-only context, no KMS master or helper) and
  `drmtap_convert_dmabuf()` (detile and convert an exporter-supplied DMA-BUF to
  linear RGBA), plus the `drmtap_dmabuf_desc` descriptor.

### Changed

- libEGL and libGLESv2 are loaded lazily with dlopen on first conversion instead
  of being linked, so a process that only grabs never maps the GPU userspace
  stack. They no longer appear in the `.so` DT_NEEDED or the pkg-config
  `Requires.private`.
- The imported EGLImage is cached per KMS `fb_id` plus DMA-BUF inode identity
  (import once); steady-state conversion does no per-frame allocation.

### Fixed

- Fast-grab cache-hit paths restage the plane layout, so a CCS import never runs
  with stale plane metadata.
- `drmtap_convert_dmabuf()` validates the untrusted descriptor and rejects a
  stride narrower than `width * bytes-per-pixel`, closing an out-of-bounds
  read/write on the convert boundary.

## [0.4.8] - 2026-07-15

### Fixed

- The per-thread EGL detile context leaked on `drmtap_close()`, causing OOM under
  a reconnect flap. It is now freed on close and at thread exit.
- Wrong-CRTC selection: a `crtc_id == 0` / unbound connector was offered and
  auto-selected the primary. Added an atomic CRTC_ID fallback and inactive-output
  filtering.
- Added a rapid-rebuild demotion guard.

## [0.4.7] - 2026-07-13

### Fixed

- amdgpu EGL detile fix, privileged-helper hardening, and a batch of full-audit
  fixes.

[0.6.6]: https://github.com/fxd0h/libdrmtap/releases/tag/v0.6.6
[0.6.5]: https://github.com/fxd0h/libdrmtap/releases/tag/v0.6.5
[0.6.4]: https://github.com/fxd0h/libdrmtap/releases/tag/v0.6.4
[0.6.3]: https://github.com/fxd0h/libdrmtap/releases/tag/v0.6.3
[0.6.2]: https://github.com/fxd0h/libdrmtap/releases/tag/v0.6.2
[0.6.1]: https://github.com/fxd0h/libdrmtap/releases/tag/v0.6.1
[0.6.0]: https://github.com/fxd0h/libdrmtap/releases/tag/v0.6.0
[0.5.14]: https://github.com/fxd0h/libdrmtap/releases/tag/v0.5.14
[0.5.13]: https://github.com/fxd0h/libdrmtap/releases/tag/v0.5.13
[0.5.12]: https://github.com/fxd0h/libdrmtap/releases/tag/v0.5.12
[0.5.11]: https://github.com/fxd0h/libdrmtap/releases/tag/v0.5.11
[0.5.10]: https://github.com/fxd0h/libdrmtap/releases/tag/v0.5.10
[0.5.9]: https://github.com/fxd0h/libdrmtap/releases/tag/v0.5.9
[0.5.8]: https://github.com/fxd0h/libdrmtap/releases/tag/v0.5.8
[0.5.7]: https://github.com/fxd0h/libdrmtap/releases/tag/v0.5.7
[0.5.6]: https://github.com/fxd0h/libdrmtap/releases/tag/v0.5.6
[0.5.5]: https://github.com/fxd0h/libdrmtap/releases/tag/v0.5.5
[0.5.4]: https://github.com/fxd0h/libdrmtap/releases/tag/v0.5.4
[0.5.3]: https://github.com/fxd0h/libdrmtap/releases/tag/v0.5.3
[0.5.2]: https://github.com/fxd0h/libdrmtap/releases/tag/v0.5.2
[0.5.1]: https://github.com/fxd0h/libdrmtap/releases/tag/v0.5.1
[0.5.0]: https://github.com/fxd0h/libdrmtap/releases/tag/v0.5.0
[0.4.15]: https://github.com/fxd0h/libdrmtap/releases/tag/v0.4.15
[0.4.14]: https://github.com/fxd0h/libdrmtap/releases/tag/v0.4.14
[0.4.13]: https://github.com/fxd0h/libdrmtap/releases/tag/v0.4.13
[0.4.12]: https://github.com/fxd0h/libdrmtap/releases/tag/v0.4.12
[0.4.11]: https://github.com/fxd0h/libdrmtap/releases/tag/v0.4.11
[0.4.10]: https://github.com/fxd0h/libdrmtap/releases/tag/v0.4.10
[0.4.9]: https://github.com/fxd0h/libdrmtap/releases/tag/v0.4.9
[0.4.8]: https://github.com/fxd0h/libdrmtap/releases/tag/v0.4.8
[0.4.7]: https://github.com/fxd0h/libdrmtap/releases/tag/v0.4.7
