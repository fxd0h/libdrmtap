# Security Model

## Overview

libdrmtap captures screen framebuffers by reading the Linux kernel's DRM/KMS
scanout. Reading the active scanout of a session you are not the DRM master of
requires `CAP_SYS_ADMIN`. This document describes, accurately, how the privilege
is isolated, what the helper actually does, and what it does **not** do.

A build configured with `-Dhelper=disabled` has none of this: no helper binary,
and a library compiled with no fork/exec path at all, so nothing below applies
to it. A caller without `CAP_SYS_ADMIN` gets `-EACCES` naming the capability
instead of a fallback. Everything else in this document describes the default
build.

This document is intended to match the code in `helper/drmtap-helper.c` and
`src/privilege_helper.c`. If you find a claim here that the code does not
support, that is a bug in this document — please report it.

---

## The two-process architecture

```
┌───────────────────────┐                    ┌────────────────────────┐
│  YOUR APPLICATION     │                    │   drmtap-helper        │
│  (unprivileged)       │◄── socketpair ────►│   (CAP_SYS_ADMIN)      │
│                       │                    │                        │
│  - Uses libdrmtap API │◄── DMA-BUF fd ─────│   - Opens /dev/dri/card │
│  - Processes frames   │                    │   - drmModeGetFB2       │
│  - Encodes / transports│                   │   - Exports DMA-BUF     │
└───────────────────────┘                    └────────────────────────┘
     unprivileged                            keeps CAP_SYS_ADMIN for its
     no network in the lib                   whole lifetime (see below)
```

The library (linked into your unprivileged application) `fork()`/`execl()`s the
helper, handing it one end of an anonymous `socketpair(2)` on fd 3
(`HELPER_SOCKET_FD`). The helper refuses to run if fd 3 is not a connected
socket, **and** checks the peer's credentials via `SO_PEERCRED`, refusing to
serve unless the peer uid matches its own — so it cannot be usefully invoked
standalone or hijacked by another user. All capture requests go over that
private inherited socket.

---

## Why CAP_SYS_ADMIN

The privileged operation is `drmModeGetFB2()` to obtain the active scanout
framebuffer's GEM handles on a card node where the helper is **not** the DRM
master. The kernel gates that handle disclosure on
`drm_is_current_master() || CAP_SYS_ADMIN`. There is no narrower capability for
this specific operation:

- `CAP_DAC_OVERRIDE` or the `video` group only get you a device fd, not the
  handle-disclosure path.
- A render node has no KMS/scanout access at all.

So `CAP_SYS_ADMIN` is what the kernel requires. We are upfront that it is broad
and overpowered for what the helper actually does with it. The mitigation is
**structural** (keep it out of the main process, confine the helper), not a
clever capability minimization. The helper never sets itself DRM master (it does
not call `drmSetMaster`), and right after opening the node it calls
`drmDropMaster` to release any master the kernel granted it implicitly.

> A narrower kernel capability for scanout read-back would let us drop
> `CAP_SYS_ADMIN` entirely. We would welcome such a change.

---

## What the helper actually does to confine itself

At startup, in this order (`main()` in `helper/drmtap-helper.c`):

1. **Refuses to run standalone** — validates that fd 3 is a connected socket and
   that the peer uid (via `SO_PEERCRED`) matches its own uid; exits otherwise.
2. **Restricts the device path** — the device comes solely from `argv[1]` (the
   path the library selected). The helper does not read `DRM_DEVICE` from the
   environment (0.4.14 hardening), and the library itself ignores `DRM_DEVICE`
   for root (since 0.4.11) and for a setuid, setgid or file-capability binary
   (since 0.5.10), but the helper opens the path the unprivileged library picked,
   which can come from `DRM_DEVICE`. That attacker-influenceable `argv[1]` is
   canonicalized with `realpath()`, and the helper **refuses any path that does
   not resolve under `/dev/dri/`** before opening it.
3. **`PR_SET_NO_NEW_PRIVS`** — set via `prctl`, before seccomp; hard-fails if it
   cannot be set.
4. **Opens the DRM device once, read-only** — `open(..., O_RDONLY | O_CLOEXEC)`.
   Only non-modesetting ioctls are issued on it (`GetFB2`, `PrimeHandleToFD`,
   `SetClientCap`, `GEM_CLOSE`, `MODE_MAP_DUMB`, and the virtio-gpu
   transfer/wait/getparam on a virtio guest), which all work on an `O_RDONLY` fd
   on the CAP_SYS_ADMIN path; the helper never becomes DRM master and never
   modifies KMS state. `DMA_BUF_IOCTL_SYNC` is issued too, but on the exported
   DMA-BUF fd rather than on the device. The seccomp filter below allows it by
   value, and the fd it targets is itself opened `O_RDONLY`. Opening happens **before**
   seccomp so the filter can forbid `open`/`openat` outright (the seccomp step
   below).
5. **Drops any implicitly-granted DRM master** — calls `drmDropMaster` right
   after opening, so a boot-time capture process (started before the compositor
   holds master) cannot block a compositor from (re)acquiring master on a VT
   switch. It is a no-op unless the kernel had made the helper master implicitly.
6. **Drops all capabilities except `CAP_SYS_ADMIN`** — via libcap
   (`cap_set_proc`). **Hard-fails** (refuses to serve) if it cannot.
7. **Installs a seccomp filter** — `seccomp_init(SCMP_ACT_KILL_PROCESS)` (a
   default-**KILL** allowlist), allowing only: `read, write, close, ioctl,
   sendto, sendmsg, recvfrom, mmap, munmap, brk, fstat, newfstatat, fcntl,
   exit_group, exit, rt_sigreturn, clock_gettime`. `ioctl` is further restricted
   by request **type** to DRM ioctls (a masked equality on the request's type
   byte, `'d'`) plus exactly `DMA_BUF_IOCTL_SYNC`, matched by value, which the
   cursor read needs for cache coherence and which is type `'b'` rather than
   `'d'`. Any other `ioctl`, such as `TIOCSTI` console injection, hits the
   default KILL. **`open`/`openat` are deliberately NOT on the
   allowlist** — the device fd was already opened in step 4 and the grab loop
   only ever reuses it, so a compromised helper cannot open arbitrary files even
   while it holds `CAP_SYS_ADMIN`. **Hard-fails** if it cannot install.
8. Serves grab/cursor requests on the persistent fd in a loop.

The helper binary is also built with exploit-mitigation flags
(`-fstack-protector-strong`, `_FORTIFY_SOURCE=2` on optimized builds, PIE, and
full RELRO via `-z relro -z now`). libcap and libseccomp are compiled in for the
packaged build; if either confinement step fails to take effect the helper
refuses to serve rather than run unconfined. Failures along this path emit
accurate, per-condition diagnostics to stderr (which hardening step failed and
why).

### Request protocol / attack surface

The wire protocol is tiny: five commands (`CMD_GRAB`, `CMD_GET_CURSOR`,
`CMD_GET_CURSOR2`, `CMD_GRAB_LAYERS`, `CMD_QUIT`) in a fixed 16-byte command frame (`helper_cmd_grab_t` in
`src/wire.h`). The frame carries a `magic` + protocol `version` + `type` +
`length` header, and the helper rejects any frame whose magic, version or length
do not match its own build, or whose type is not one of the five commands, and
stops serving — so a stale helper or library binary fails closed rather than
misparsing a frame while holding `CAP_SYS_ADMIN`. Every field of the frame
originates from the peer and is validated before use (the magic/version/length/
type gate above). The only attacker-controllable payload field is a
`u32 crtc_id`, used purely as an equality filter against a plane's CRTC id — a
bad value yields "no active framebuffer", not memory unsafety. The request path
carries no path or fd field. Fd passing (`SCM_RIGHTS`) is one-directional,
**helper → main only** (the DMA-BUF export); the unprivileged side cannot hand
the privileged side a path or fd to open.

Before any size computation, the helper validates the framebuffer geometry
(`pitch`/`height`) reported by the kernel: it rejects a zero pitch/height and
caps `pitch * height` at one 8K BGRA frame (~126 MB). This guards against an
integer-overflow of `size_t` and keeps the `u32 data_size` put on the wire from
disagreeing with the payload actually sent, so a malformed scanout cannot drive
an oversized allocation or a short write.

---

## The split-capture convert boundary

The helper above is one trust boundary. The split-capture API is a second,
independent one, for integrators that keep the GPU/EGL stack out of the
privileged process entirely:

- The **exporter** side (`drmtap_open` / `drmtap_grab_desc` or `drmtap_grab_packet`) runs privileged and
  does only the minimal DRM work: pick the active CRTC, get its scanout
  framebuffer, export it as a DMA-BUF fd, and fill a `drmtap_dmabuf_desc`
  (geometry, per-plane offsets/pitches, modifier, HDR state). No EGL, no GPU
  driver on this side. `drmtap_grab()` and `drmtap_grab_mapped()` are not exporter
  calls: in a privileged process that is not setuid, setgid or file-capability (a
  root service) they load libEGL, libGLESv2 and the GPU driver when the frame needs
  the GPU. README.md, "Which calls load the GPU stack", has the list.
- The **converter** side (`drmtap_open_render` / `drmtap_convert_dmabuf`) runs
  unprivileged (a render node only, no KMS master, no helper), imports the
  DMA-BUF, EGL-detiles it and converts to linear RGBA.
- The DMA-BUF fd is passed to the converter over the integrator's IPC
  (`SCM_RIGHTS`), together with the descriptor.

Because the descriptor and fd arrive over a process boundary,
**`drmtap_convert_dmabuf()` treats them as untrusted IPC input**, exactly like
the helper treats a command frame. The gates below run up front, before
**either** conversion path touches the fd — the EGL import runs first and would
otherwise hand the descriptor's width/height/stride/offset straight to
`eglCreateImage` with no size check, so they protect it as much as the CPU
`mmap` fallback:

- rejects `num_planes > 4`, a zero/short stride (`pitches[0] < width * bpp`), and
  a frame whose `stride * height` exceeds the same one-8K-frame cap
  (`validate_fb_size`, ~126 MB) used on the privileged side;
- requires the fd to be a **genuine DMA-BUF** — a non-dma-buf fd is rejected (an
  immutable dma-buf cannot be truncated mid-read, so it cannot be shrunk between
  the check and the import or `mmap`);
- bounds the read against the buffer size — `offsets[0] + pitches[0] * height`
  must fit the real fd size (via `lseek`, reliable across kernels unlike
  `fstat`, which reports 0 for a dma-buf before Linux 5.3) — and **fails closed**
  (returns `-EINVAL`) when the size cannot be determined;
- on i915 the CPU fallback imports the fd into a DRM file of its own and asks
  `GET_TILING`; a bit-6 swizzled tiled buffer is read through a GTT mapping only
  when `GET_CACHING` says uncached (a GTT fault on a snooped object is a `SIGBUS`),
  and a tiled buffer that cannot be imported is refused (0.6.2).

A descriptor that claims a frame larger than its fd actually backs therefore
returns `-EINVAL` instead of faulting the converter with `SIGBUS` (a
denial-of-service on a malformed IPC message, fixed in 0.4.12 and covered by the
`fuzz/fuzz_convert.c` libFuzzer target). The converter never trusts the
descriptor's geometry against the real buffer.

### The packet boundary (0.6.0)

A screen of several planes crosses the same boundary as a **packet**:
`drmtap_grab_packet()` on the exporter fills opaque bytes (at most 1024) plus up to
16 DMA-BUF fds, and `drmtap_convert_packet()` on the converter takes them back. The
library decodes the same format from the helper's `CMD_GRAB_LAYERS` reply. Both
treat the bytes and the fds as hostile, and check everything before any import or
`mmap`:

- the bytes: magic, version, exact header and record lengths, 1 to 4 layers, a
  declared fd count equal to the fds that arrived, every plane's fd index inside
  that count, every source rectangle inside its framebuffer (64-bit arithmetic),
  destination rectangles and sizes bounded, a non-zero stride for every used plane,
  enums, rotation and flags in range, layers in zpos order;
- the CRTC `GAMMA_LUT` trailer (0.6.2): accepted only with its flag set and a PQ
  header, at its exact length (384 bytes, 64 RGB16 entries per channel, no count
  field to trust), and each entry is a 16-bit index into a 65536-entry table, so
  no value reads outside it;
- the fds: each must be a genuine DMA-BUF (the `DMA_BUF_IOCTL_SYNC` probe), with its
  size read by `lseek`, and every plane that uses it must fit: plane 0
  `offset + stride * height` with `stride >= width * bpp`, a chroma plane of a known
  YUV layout its full rows with at least its narrowest row as stride, any other
  auxiliary plane one row;
- a fourcc from a packet is printed in messages as its characters only when they
  are printable, else as hex, so no control byte reaches a log.

`fuzz/fuzz_packet.c` is the libFuzzer target of this boundary. Not bounded: the
extent of a tiled layout past `offset + stride * rows` (tile heights are
format-specific); the GPU then samples inside the converter's own address space.

---

## Honest caveats (what it does NOT do)

Do not read the above as more locked down than it is:

- **CAP_SYS_ADMIN is held for the helper's entire lifetime.** Every frame
  re-issues `drmModeGetFB2`, so the capability cannot be dropped after init. The
  helper reduces to exactly one capability and keeps it for the whole session.
  It is **not** dropped after initialization.
- **The helper is dynamically linked** (it links `libdrm`, `libcap` and
  `libseccomp` - no EGL or GLES: the GPU stack stays on the unprivileged side).
  It is not statically linked. On a setcap binary
  the dynamic loader ignores `LD_PRELOAD`/`LD_LIBRARY_PATH` for the secure-exec
  case, but this is the loader's `AT_SECURE` behavior, not something the helper
  itself enforces.
- **The seccomp filter narrows only `ioctl`.** It is restricted to the DRM type
  byte (`'d'`, masked equality) plus the single value `DMA_BUF_IOCTL_SYNC`, so a
  non-DRM `ioctl` such as `TIOCSTI` console injection is killed —
  but the fd argument itself is not filtered, and the other allowed syscalls have
  no per-argument narrowing at all. It otherwise blocks whole syscall classes
  (including `open`/`openat` entirely).
- **Within the DRM type, every command is allowed, including the ones that
  change display state** (`SETCRTC`, `SETPLANE`, atomic commit, cursor, property
  writes, `SET_MASTER`, leases). The helper never issues them, but the filter does
  not forbid them. This is deliberate: DRM drivers add their own read ioctls
  (virtio-gpu transfers, dumb-buffer maps, and so on), and an allow-list of
  individual commands would kill the helper on a driver or libdrm version we did not
  test. We chose to keep capture working everywhere over a tighter filter. What
  limits the impact: those commands need DRM master, and while a compositor is
  active it holds master, so the kernel rejects them even from a compromised
  helper. There are windows with no master: a switch to a text console, a
  compositor restart, or a host with no compositor on that GPU. In those windows a
  helper compromised through a memory bug could take master (it holds
  CAP_SYS_ADMIN) and reach a modeset. A possible future hardening is a short
  deny-list of the core state-changing commands (stable numbers, driver
  independent) that keeps `DROP_MASTER`, which the helper uses; it is not implemented (0.6.2).
- **A world-executable setcap helper on a multi-user host is a real
  consideration.** Anyone who can execute the binary gets a process holding
  `CAP_SYS_ADMIN` (confined by seccomp, and the `SO_PEERCRED` check stops them
  driving *your* session's socket, but it is still a privileged process they can
  spawn). The recommended packaging is therefore to install it owned
  `root:<group>` mode `0750`, so only members of that group can execute it.
  libdrmtap installs the binary `0750 root:root`, so a bare `meson install` is
  never world-executable; choosing the capture group, and granting the
  capability, is the integrator's (e.g. RustDesk's) step.
- The helper does **not** sanitize its environment (`clearenv`), set
  `PR_SET_DUMPABLE`, detect/refuse containers, log to syslog, set rlimits, or
  emit desktop notifications. (Earlier versions of this document claimed some of
  these; they were not in the code and have been removed.)

---

## Threat model

### Protected against

| Threat | Protection |
|---|---|
| Unprivileged app reads the screen | Kernel blocks `drmModeGetFB2` without DRM master / CAP_SYS_ADMIN |
| Helper exec'd standalone or by a different user | Refuses unless fd 3 is a connected socket whose `SO_PEERCRED` peer uid matches its own |
| Unprivileged side points the helper at an arbitrary device | Device path must canonicalize under `/dev/dri/`, and the node is opened `O_RDONLY` |
| Unprivileged side makes the helper open an arbitrary path/fd | The request protocol carries no path/fd; fd passing is helper -> main only; `open`/`openat` are not on the seccomp allowlist after init |
| Compromised helper issues a non-DRM ioctl (e.g. `TIOCSTI` console injection) | seccomp allows `ioctl` for the DRM request type (masked equality on the type byte) plus exactly `DMA_BUF_IOCTL_SYNC` by value; any other ioctl hits `SCMP_ACT_KILL_PROCESS` |
| Malformed scanout geometry drives an oversized allocation / overflow | Geometry guard rejects zero/absurd `pitch`/`height`, capping at one 8K BGRA frame |
| Long-running helper exhausts kernel GEM handles / pins buffer objects | The helper closes the GEM handle `drmModeGetFB2` mints on every grab and cursor path (`helper_gem_close`), so handle/BO use cannot grow unboundedly |
| Malformed convert descriptor faults the unprivileged converter (SIGBUS DoS) | `drmtap_convert_dmabuf` validates geometry, requires a genuine DMA-BUF, and bounds the read against the buffer size (`lseek`), failing closed on unknown size |
| Malformed packet (0.6.0) faults the converter | `drmtap_convert_packet` and the `CMD_GRAB_LAYERS` reply decoder check every field and every fd before use (see "The packet boundary"); fuzzed by `fuzz/fuzz_packet.c` |
| A peer floods `CMD_GRAB_LAYERS` to keep many scanout buffers in flight | A request that finds the next one already queued gets a reply with no fds, and after a failure the helper refuses that CRTC for 2 s (eight CRTCs tracked at a time) without reading planes (the backoff is per CRTC, so another output keeps getting frames). A peer that sends one request at a time and never reads is bounded only by the socket buffer |
| Stale helper/library binary misparses the command stream | The command frame carries a magic + protocol version; the helper rejects a mismatched frame and stops serving |
| Helper gains new privileges via exec | `PR_SET_NO_NEW_PRIVS` |
| Helper runs unconfined if hardening fails | Hard-fails: refuses to serve if cap-drop or seccomp cannot be established |
| Third party intercepts frames or connects to the helper | Anonymous inherited socketpair, not discoverable, no listening socket |
| Replacing the helper binary | setcap xattrs are cleared by the kernel on file modification; re-applying needs root |
| A setuid, setgid or file-capability consumer steered through the environment of whoever runs it | Since 0.5.10 the library reads `DRM_DEVICE` and its `DRMTAP_*` variables with `secure_getenv()` and loads no GL libraries in such a process, so it gets no EGL detile there |

### NOT protected against

| Threat | Why |
|---|---|
| Root reads the screen | Root can do anything; by design on Linux |
| Admin installs a malicious helper | If the admin/root is compromised, the system already is |
| Physical access | Physical access is full access |
| Insecure transport by the app | Transport security is the application's responsibility |
| A bug in the helper while it holds CAP_SYS_ADMIN | The helper is small and seccomp-confined, but a memory-safety bug while holding CAP_SYS_ADMIN is the residual risk; the cap is not dropped after init |
| Whoever receives an exported scanout fd draws on that screen | The DMA-BUF is exported `O_RDONLY`. That blocks CPU writes (`mmap` with `PROT_WRITE` fails) but NOT GPU writes: importing the fd with EGL and rendering into it changes the buffer. Measured on i915 with Mesa 26 on a private buffer: `eglCreateImage` on the `O_RDONLY` fd, an FBO on it, `glClear`, and the pixels changed (a write to a live scanout was not tried, to leave the session alone; the import is the same one the converter makes every frame). So every member of the group allowed to run the helper (`CMD_GRAB`, `CMD_GRAB_LAYERS`), and the converter process of a split, can draw on the screen whose buffer it holds, a greeter or lock screen included, until the compositor flips that buffer. 0.5 exported the primary plane; 0.6 also exports the overlay planes. Restrict the helper's group to users trusted with the integrity of every session on the card, not only with reading it |

### Relationship to Wayland

This library deliberately reads below the Wayland compositor's per-application
isolation. That is intentional for use cases where administrator control
supersedes per-app isolation (servers with no logged-in user, headless
management, kiosks, login-screen capture, CI). For interactive desktops where
user consent matters, the portal/PipeWire path is the right tool — this is not a
replacement for it. Integrators on multi-user desktops should pair capture with
a user-visible indicator.

---

## Installation, audit, removal

```bash
# Restrict who can execute the helper FIRST, so it is never world-executable
# while it already carries the capability (path varies by integration):
sudo chown root:rustdesk-capture /usr/lib/rustdesk/drmtap-helper
sudo chmod 0750 /usr/lib/rustdesk/drmtap-helper

# ...then an administrator consciously grants the capability to the binary:
sudo setcap cap_sys_admin+ep /usr/lib/rustdesk/drmtap-helper

# Audit: find capability-bearing binaries
sudo getcap -r / 2>/dev/null | grep drmtap
getcap /usr/lib/rustdesk/drmtap-helper
ps aux | grep drmtap-helper

# Remove the capability, or the binary
sudo setcap -r /usr/lib/rustdesk/drmtap-helper
sudo rm /usr/lib/rustdesk/drmtap-helper
```

An unprivileged user cannot grant the capability; only root/an admin can.

---

## Reporting security issues

Please do not open a public issue for a vulnerability. Use GitHub's private
vulnerability reporting (Security -> Report a vulnerability) with a description,
reproduction, and impact.
