# RustDesk Integration

DRM/KMS capture backend for [RustDesk](https://github.com/rustdesk/rustdesk),
built on the static [`libdrmtap-sys`](https://crates.io/crates/libdrmtap-sys)
crate.

> The upstream integration PR
> [rustdesk/rustdesk#15420](https://github.com/rustdesk/rustdesk/pull/15420)
> was **merged on 2026-08-06**, but what landed there `dlopen`s `libdrmtap.so.0`
> by soname rather than linking `libdrmtap-sys`. The files here stay the
> self-contained reference for the **crate-based** backend, which is the simpler
> route for a project that does not need the runtime-optional degradation.

## Status

**Tested and verified** on Ubuntu 24.04:
- RustDesk's `screenshot` example captured the desktop via DRM
- Full `cargo build` passes (zero errors)
- Verified here on virtio_gpu (QEMU/KVM), Intel Meteor Lake-P (i915, EGL
  detiling, multi-display 4K), AMD RX560 (Polaris/gfx8) and NVIDIA Jetson Orin
  Nano (nvidia-drm, aarch64, Wayland). Outside testers have confirmed AMD RX
  Vega 64 (gfx9) and Intel Raptor Lake, each on one host of their own.

## What It Does

Replaces PipeWire/portal-based capture with direct DRM/KMS framebuffer
capture. This means:

- **No user consent popup** (no "Select the screen to be shared")
- **Works everywhere**: login screen, headless, VMs, kiosks, Wayland
- **No PipeWire dependency**
- **Handles GPU tiling** automatically (Intel i915 and Nvidia verified here;
  AMD amdgpu verified here on RX560 and by an outside tester on RX Vega 64)

## Files

| File | Purpose |
|------|---------|
| `drm/mod.rs` | Module entry point with integration instructions |
| `drm/recorder.rs` | Capture backend (uses the `libdrmtap-sys` crate) |

## Quick Integration

1. Add the crate to `libs/scrap/Cargo.toml`:

   ```toml
   libdrmtap-sys = { version = "0.6", optional = true }
   ```

   It embeds and statically compiles the C sources **and** builds the
   `drmtap-helper` binary — no system `libdrmtap` install, no `meson install`,
   no `pkg-config` lookup of a shared library, no `rustc-link-search`.

2. Copy `drm/recorder.rs` to `libs/scrap/src/common/drm.rs` and wire it into the
   `Display`/`Capturer` enums and the `linux.rs` dispatcher (see `drm/mod.rs`).

The upstream PR above has the full, current backend.

## Requirements

- Linux with DRM/KMS (kernel 5.7+ for the tiled/modifier framebuffer path, which
  needs `GETFB2`; Ubuntu 20.04 has it backported to its 5.4; linear/VM framebuffers
  work on older kernels)
- `CAP_SYS_ADMIN` or the `drmtap-helper` setcap binary for GPU access (the helper
  is built automatically by `libdrmtap-sys`). A file capability on the consumer
  binary itself gets no GPU detile since 0.5.10
