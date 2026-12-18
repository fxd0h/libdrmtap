/*
 * libdrmtap-sys — Raw FFI bindings for libdrmtap
 * https://github.com/fxd0h/libdrmtap
 *
 * Copyright (c) 2026 Mariano Abad <weimaraner@gmail.com>
 * SPDX-License-Identifier: MIT
 *
 * Hand-written FFI bindings matching include/drmtap.h
 * These are intentionally minimal: use the libdrmtap crate for safe wrappers.
 */

#![allow(non_camel_case_types)]

use std::os::raw::{c_char, c_int, c_void};

/// Opaque capture context
pub enum drmtap_ctx {}

/// Configuration for opening a capture context
#[repr(C)]
pub struct drmtap_config {
    pub device_path: *const c_char,
    pub crtc_id: u32,
    pub helper_path: *const c_char,
    pub debug: c_int,
}

/// A capturable DRM device, as reported by `drmtap_list_devices`. Layout is
/// frozen: it is written into caller-owned storage, so a future addition must
/// come as a new accessor rather than a new field here.
#[repr(C)]
#[derive(Clone, Copy)]
pub struct drmtap_device {
    /// KMS card node, e.g. `/dev/dri/card1`
    pub path: [c_char; 64],
    /// Render node, or an empty string if the device has none
    pub render_node: [c_char; 64],
    /// Kernel driver, e.g. `i915`, `nvidia-drm`
    pub driver: [c_char; 32],
    /// CRTCs actively scanning out on this device
    pub display_count: u32,
}

/// Information about a connected display
#[repr(C)]
#[derive(Clone, Copy)]
pub struct drmtap_display {
    pub crtc_id: u32,
    pub connector_id: u32,
    pub name: [c_char; 32],
    pub x: u32,
    pub y: u32,
    pub width: u32,
    pub height: u32,
    pub refresh_hz: u32,
    pub active: c_int,
}

/// Captured frame data
#[repr(C)]
pub struct drmtap_frame_info {
    pub data: *mut c_void,
    pub dma_buf_fd: c_int,
    pub width: u32,
    pub height: u32,
    pub stride: u32,
    pub format: u32,
    pub modifier: u64,
    pub fb_id: u32,
    pub _priv: *mut c_void,
}

/// Cursor state
#[repr(C)]
pub struct drmtap_cursor_info {
    pub x: i32,
    pub y: i32,
    pub hot_x: i32,
    pub hot_y: i32,
    pub width: u32,
    pub height: u32,
    pub pixels: *mut u32,
    pub visible: c_int,
    pub _priv: *mut c_void,
}

/// Dirty rectangle from frame differencing
#[repr(C)]
pub struct drmtap_rect {
    pub x: u32,
    pub y: u32,
    pub w: u32,
    pub h: u32,
}

/// Scanout EOTF (from the connector HDR_OUTPUT_METADATA, CTA-861 numbering)
pub const DRMTAP_EOTF_SDR: u32 = 0;
pub const DRMTAP_EOTF_PQ: u32 = 2;
pub const DRMTAP_EOTF_HLG: u32 = 3;

/// Descriptor of an externally-supplied scanout DMA-BUF (split capture):
/// metadata from the privileged exporter shipped over IPC into
/// drmtap_convert_dmabuf() on the unprivileged side.
#[repr(C)]
pub struct drmtap_dmabuf_desc {
    pub dma_buf_fd: c_int,
    pub width: u32,
    pub height: u32,
    pub format: u32,
    pub modifier: u64,
    pub fb_id: u32,
    pub num_planes: u32,
    pub offsets: [u32; 4],
    pub pitches: [u32; 4],
    pub hdr_eotf: u32,
    pub hdr_max_nits: u32,
}

/// ABI level of the bundled C library (`DRMTAP_ABI_LEVEL` in drmtap.h): 1 = the
/// 0.5.x API, 2 = 0.6.0 (adds the packet API), 3 = 0.6.2 (adds
/// `drmtap_set_sdr_white` and `drmtap_tonemap_hdr10_white`). See `drmtap_abi()`.
pub const DRMTAP_ABI_LEVEL: u32 = 3;
/// Largest libdrmtap packet in bytes (multi-plane split capture, 0.6.0).
pub const DRMTAP_PACKET_MAX_BYTES: usize = 1024;
/// Most DMA-BUF fds a packet carries.
pub const DRMTAP_PACKET_MAX_FDS: usize = 16;

/// A packet as `drmtap_grab_packet()` fills it: opaque bytes plus the DMA-BUF
/// fds they refer to. Layout FROZEN, like `drmtap_dmabuf_desc`. Send
/// `bytes[..len]` and `fds[..nfds]` unchanged; `drmtap_packet_release()` closes
/// the fds.
#[repr(C)]
pub struct drmtap_packet {
    pub bytes: [u8; DRMTAP_PACKET_MAX_BYTES],
    pub len: u32,
    pub nfds: u32,
    pub fds: [c_int; DRMTAP_PACKET_MAX_FDS],
}

extern "C" {
    // Version
    pub fn drmtap_version() -> c_int;
    /// The ABI levels the library serves, oldest..current (0.6.0: 1..2, 0.6.2: 1..3).
    /// Either pointer may be null.
    pub fn drmtap_abi(current: *mut u32, oldest: *mut u32);

    // Context lifecycle
    pub fn drmtap_open(config: *const drmtap_config) -> *mut drmtap_ctx;
    pub fn drmtap_close(ctx: *mut drmtap_ctx);

    // Split capture (privileged export + unprivileged convert)
    pub fn drmtap_open_render(render_node: *const c_char) -> *mut drmtap_ctx;
    /// Enumerate every DRM device with KMS resources. A context is bound to one
    /// device, so this is how a multi-GPU consumer finds the other cards instead
    /// of only ever advertising the displays of the first one.
    pub fn drmtap_list_devices(out: *mut drmtap_device, max_count: c_int) -> c_int;
    /// Render node of the device backing `ctx`, for handing to
    /// `drmtap_open_render` on the converting side of a split so it binds to the
    /// GPU that exported the frame. Owned by `ctx`; NULL if it has none.
    pub fn drmtap_render_node(ctx: *mut drmtap_ctx) -> *const c_char;
    pub fn drmtap_grab_desc(
        ctx: *mut drmtap_ctx,
        desc: *mut drmtap_dmabuf_desc,
        frame: *mut drmtap_frame_info,
    ) -> c_int;
    pub fn drmtap_convert_dmabuf(
        ctx: *mut drmtap_ctx,
        desc: *const drmtap_dmabuf_desc,
        frame: *mut drmtap_frame_info,
    ) -> c_int;
    // Split capture of a multi-plane scanout (0.6.0)
    pub fn drmtap_grab_packet(ctx: *mut drmtap_ctx, pkt: *mut drmtap_packet) -> c_int;
    pub fn drmtap_packet_release(pkt: *mut drmtap_packet);
    pub fn drmtap_convert_packet(
        ctx: *mut drmtap_ctx,
        bytes: *const c_void,
        len: usize,
        fds: *const c_int,
        nfds: usize,
        frame: *mut drmtap_frame_info,
    ) -> c_int;

    // Display enumeration
    pub fn drmtap_list_displays(
        ctx: *mut drmtap_ctx,
        displays: *mut drmtap_display,
        max_count: c_int,
    ) -> c_int;
    pub fn drmtap_displays_changed(ctx: *mut drmtap_ctx) -> c_int;

    // Frame capture
    pub fn drmtap_grab(ctx: *mut drmtap_ctx, frame: *mut drmtap_frame_info) -> c_int;
    pub fn drmtap_grab_mapped(ctx: *mut drmtap_ctx, frame: *mut drmtap_frame_info) -> c_int;
    pub fn drmtap_frame_release(ctx: *mut drmtap_ctx, frame: *mut drmtap_frame_info);
    /// 1 when `frame.data` is the frame's own mapping, valid until `drmtap_frame_release`;
    /// 0 when it is context-owned or caller-owned memory that the next grab may overwrite.
    pub fn drmtap_frame_owns_data(frame: *const drmtap_frame_info) -> c_int;

    /// Point the conversion paths at a caller-owned buffer instead of a
    /// library-owned one, so a consumer that must end up with the pixels in its own
    /// memory does not copy the frame.
    ///
    /// `dst` must stay valid for as long as it is set AND for as long as any frame
    /// pointing into it is held; libdrmtap never frees or reallocates it. Pass a
    /// null `dst` (with any `len`) to go back to the library buffer. A frame needing
    /// more than `len` bytes is refused with `-ENOSPC` and `dst` is left untouched,
    /// so a short frame can never be mistaken for a complete one. Size `dst` from a
    /// real frame's `stride * height`, not `width * height * 4`: the CPU deswizzle
    /// keeps the source stride, which on a padded scanout is wider than the visible
    /// width.
    pub fn drmtap_set_output_buffer(
        ctx: *mut drmtap_ctx,
        dst: *mut c_void,
        len: usize,
    ) -> c_int;
    /// Set the SDR diffuse white luminance (in nits) for HDR -> SDR tone-mapping (PQ and HLG)
    /// (`0` = default 203 nits, or `10..=10000`). Persists across frames; in split
    /// capture, call on the converter context (`drmtap_convert_dmabuf` /
    /// `drmtap_convert_packet`). Added in 0.6.2 (ABI level 3).
    pub fn drmtap_set_sdr_white(ctx: *mut drmtap_ctx, nits: u32) -> c_int;

    // Cursor
    pub fn drmtap_get_cursor(ctx: *mut drmtap_ctx, cursor: *mut drmtap_cursor_info) -> c_int;
    /// Whether the cursor's hotspot came from the driver's HOTSPOT_X/HOTSPOT_Y
    /// plane properties rather than from their absence. `0` on success with
    /// `valid` set, `-EINVAL` on a null argument, `-ENOTSUP` when the sample
    /// carries no such answer (a cursor read through an older privileged
    /// helper). Added in 0.5.6.
    pub fn drmtap_cursor_hotspot_valid(
        cursor: *const drmtap_cursor_info,
        valid: *mut c_int,
    ) -> c_int;
    pub fn drmtap_cursor_release(ctx: *mut drmtap_ctx, cursor: *mut drmtap_cursor_info);

    // Info
    pub fn drmtap_error(ctx: *const drmtap_ctx) -> *const c_char;
    pub fn drmtap_gpu_driver(ctx: *mut drmtap_ctx) -> *const c_char;
    /// The DRM `rotation` bitmask the primary plane scans out with (`0x1` = 0,
    /// `0x2` = 90, `0x4` = 180, `0x8` = 270, plus `0x10`/`0x20` for a reflection).
    /// `0` on success, `-ENOTSUP` when the plane has no such property, `-ENOENT`
    /// when no primary plane is bound, `-EINVAL` on a null argument. Added in 0.5.8.
    pub fn drmtap_plane_rotation(ctx: *mut drmtap_ctx, rotation: *mut u32) -> c_int;
    /// The exact refresh of the captured CRTC in hertz, as the reduced fraction
    /// `*num / *den` of its current mode (59.94 Hz reads `148352/2475` where
    /// `refresh_hz` reads 60). `0` on success, `-ENODATA` when the CRTC has no mode,
    /// `-ENOENT` when there is no CRTC with a mode to pick, `-ENOTSUP` for a render-only
    /// context, `-EINVAL` on a null argument. Added in 0.5.9.
    pub fn drmtap_crtc_refresh(ctx: *mut drmtap_ctx, num: *mut u64, den: *mut u64) -> c_int;

    // Pixel conversion
    pub fn drmtap_deswizzle(
        src: *const c_void,
        dst: *mut c_void,
        width: u32,
        height: u32,
        src_stride: u32,
        dst_stride: u32,
        modifier: u64,
        src_size: usize,
    ) -> c_int;
    pub fn drmtap_convert_format(
        src: *const c_void,
        dst: *mut c_void,
        width: u32,
        height: u32,
        src_stride: u32,
        dst_stride: u32,
        src_format: u32,
        dst_format: u32,
    ) -> c_int;

    /// Tone-map an HDR10 (PQ, BT.2020) 10-bit framebuffer to SDR XRGB8888.
    pub fn drmtap_tonemap_hdr10(
        src: *const c_void,
        dst: *mut c_void,
        width: u32,
        height: u32,
        src_stride: u32,
        dst_stride: u32,
        src_format: u32,
        max_nits: u32,
    ) -> c_int;
    /// `drmtap_tonemap_hdr10` with the SDR white as an argument (`0` = default 203 nits,
    /// or `10..=10000`). Added in 0.6.2 (ABI level 3).
    pub fn drmtap_tonemap_hdr10_white(
        src: *const c_void,
        dst: *mut c_void,
        width: u32,
        height: u32,
        src_stride: u32,
        dst_stride: u32,
        src_format: u32,
        max_nits: u32,
        sdr_white_nits: u32,
    ) -> c_int;
    // Frame differencing
    pub fn drmtap_diff_frames(
        frame_a: *const c_void,
        frame_b: *const c_void,
        width: u32,
        height: u32,
        stride: u32,
        rects_out: *mut drmtap_rect,
        max_rects: c_int,
        tile_size: c_int,
    ) -> c_int;
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_version() {
        // The C library version (DRMTAP_VERSION_* in csrc/drmtap.h) is kept
        // equal to this crate's version. Derive the expected packed value from
        // CARGO_PKG_VERSION so the two can never silently drift apart.
        let major: i32 = env!("CARGO_PKG_VERSION_MAJOR").parse().unwrap();
        let minor: i32 = env!("CARGO_PKG_VERSION_MINOR").parse().unwrap();
        let patch: i32 = env!("CARGO_PKG_VERSION_PATCH").parse().unwrap();
        let expected = (major << 16) | (minor << 8) | patch;
        let v = unsafe { drmtap_version() };
        assert_eq!(v, expected);
    }

    #[test]
    fn test_abi_level() {
        let (mut cur, mut old) = (0u32, 0u32);
        unsafe { drmtap_abi(&mut cur, &mut old) };
        assert_eq!(cur, DRMTAP_ABI_LEVEL);
        assert!(old >= 1 && old <= cur);
    }
    #[test]
    fn test_config_size() {
        // Verify struct sizes are reasonable
        assert!(std::mem::size_of::<drmtap_config>() > 0);
        assert!(std::mem::size_of::<drmtap_display>() > 0);
        assert!(std::mem::size_of::<drmtap_frame_info>() > 0);
        assert!(std::mem::size_of::<drmtap_cursor_info>() > 0);
        // drmtap_packet is frozen: 1024 bytes + len + nfds + 16 fds.
        assert_eq!(std::mem::size_of::<drmtap_packet>(), 1024 + 4 + 4 + 16 * 4);
    }
}
