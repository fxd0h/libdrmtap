# Contributing to libdrmtap

First off — **thank you** for considering contributing! Every contribution helps solve a real problem: reliable screen capture on Linux.

## How to Contribute

### 🐛 Reporting Bugs

If you find a bug, please open a GitHub issue with:

1. **GPU and driver** (`lspci -v | grep -A5 VGA` + `cat /sys/class/drm/card0/device/driver/module/name`)
2. **Linux kernel version** (`uname -r`)
3. **Desktop environment and compositor** (GNOME/KDE/Sway, Wayland/X11)
4. **Full debug output** from libdrmtap
5. **What you expected** vs **what happened**

### 🔧 Contributing Code

1. **Fork** the repository
2. **Create a branch** (`git checkout -b feature/my-feature`)
3. **Make your changes** — follow the code style (see below)
4. **Test** if possible (see Testing section) — at minimum run the unit suite and `cppcheck` locally
5. **Commit** with clear messages
6. **Open a Pull Request** with a description of what and why

Every PR is checked automatically by CI (see [Continuous Integration](#continuous-integration)). Running the sanitizer build and `cppcheck` locally first saves a round-trip.

### 📖 Contributing Documentation

Documentation contributions are extremely valuable! This includes:
- Fixing typos or unclear explanations
- Adding examples
- Documenting GPU-specific behaviors you've discovered
- Translating documentation

### 🧪 Testing on Real Hardware

We especially need people to test on real hardware and report results. If you have access to any of these, your testing is invaluable:

| Hardware | Priority |
|---|---|
| Intel iGPU (any generation) | 🔴 High |
| AMD discrete GPU | 🔴 High |
| Nvidia GPU (open or proprietary driver) | 🟡 Medium |
| Raspberry Pi 4/5 | 🟡 Medium |
| VM with virtio-gpu | 🟢 Low (easy to set up) |
| ARM SoCs (iMX8, Jetson, etc.) | 🟢 Low |

## Code Style

- **Language**: C11
- **Indent**: 4 spaces, no tabs
- **Naming**: `snake_case` for functions and variables, `UPPER_CASE` for macros
- **Public API**: prefixed with `drmtap_`
- **Comments**: English, explain *why* not *what*
- **Line length**: 100 characters soft limit
- **Headers**: include guards with `#ifndef DRMTAP_*_H`

## Project Structure

```
libdrmtap/
├── include/          # Public API headers
├── src/              # Implementation
├── helper/           # Privileged helper binary
├── tests/            # Test suite
├── docs/             # Documentation
│   └── research/     # Technical research
├── examples/         # Usage examples
├── meson.build       # Build system
├── LICENSE           # MIT
└── README.md
```

## Building

libdrmtap builds with **meson + C11**:

```bash
meson setup build -Degl=enabled
meson compile -C build
```

Use `-Degl=enabled` rather than the `auto` default. On `auto`, a host without
`libegl-dev`/`libgles2-mesa-dev` builds the EGL stub silently, and the first
tiled scanout then fails with an error that reads like a hardware problem.
`enabled` fails at configure time instead, which is the point.

Optional dependencies unlock optional features (meson auto-detects them):

- **EGL + GLES2** — the GPU-universal EGL/GLES2 detiling backend (`gpu_egl.c`), the primary path for tiled/compressed framebuffers. Without it, only the CPU deswizzle fallback and plain-linear framebuffers work; a screen of several planes is composed only when every plane is linear 8-bit RGB with no rotation, and YUV planes such as `P010` are not decoded.
- **libseccomp + libcap** — required by the privileged helper; the build hard-fails if they are missing when the helper is enabled.
- **libvncserver** — the optional VNC demo in `examples/`.

For an exploit-mitigation / sanitizer build (what CI runs), enable ASan + UBSan:

```bash
meson setup build-asan -Dbuildtype=debug -Db_sanitize=address,undefined
meson compile -C build-asan
```

## Testing

Tests are split into two meson suites:

- **`unit`** — no hardware needed (format math, deswizzle, helper protocol).
- **`integration`** — needs a real DRM device; **vkms** (virtual KMS) provides a synthetic scanout that works in CI and headless VMs.

### Unit tests (no hardware)
```bash
meson test -C build --suite unit
```

### Integration tests (vkms or real GPU)
```bash
# Synthetic scanout via vkms:
sudo modprobe vkms
# The integration suite pins its own device: meson.build sets
# DRM_DEVICE=/dev/dri/card1 in `integration_env`, and `meson test` cannot
# override a test's environment from the command line. vkms is usually card1,
# so this works as-is; to point it anywhere else, edit `integration_env`.
meson test -C build --suite integration

# To aim at a different card without editing meson.build, run the suite's
# binaries directly - they are `test_enumerate`, `test_planecap` and `test_capture`. Without
# DRM_DEVICE the library auto-detects the card driving the MOST active CRTCs,
# which can be the wrong one on a multi-GPU system:
DRM_DEVICE=/dev/dri/card0 ./build/test_capture

# test_capture can pass without grabbing a frame, so read its output: it prints
# SKIP when the card has no connected display, and PASS on -EACCES (no
# CAP_SYS_ADMIN and no working drmtap-helper) or on -ENODEV (no active plane, e.g.
# vkms with no compositor). As root, DRM_DEVICE is ignored and the library picks
# the card driving the most active CRTCs.
```

Running the suites under the sanitizer build (`build-asan` above) is the recommended pre-submit check.

## Continuous Integration

Every pull request, and every push to `main`, runs
[GitHub Actions](.github/workflows/ci.yml):

- **Build & Test** on Ubuntu **22.04** and **24.04** — debug build with ASan + UBSan, the `unit` suite, the `integration` suite against vkms when available, plus a clean release build.
- **Rust crate** — builds and tests the `libdrmtap-sys` and `libdrmtap` workspace and verifies both crates still `cargo package`.
- **Version & crate-source coherence** — `tools/check-version.sh`. If you touched `src/` or `helper/`, run `tools/sync-crate.sh` first, or this job fails on the crate's stale bundled `csrc/` copies.
- **Static analysis** — `cppcheck` over `src/` and `helper/`.
- **CodeQL** and **CodeRabbit** review run on every PR.

ASan/UBSan and `cppcheck` are the same checks you can run locally before pushing.

## AI-Assisted Development

This project is **openly built with AI coding agents** (Antigravity, Gemini, Claude) and proud of it. If you use AI to help with your contributions, that's great — just make sure:

1. You **understand** the code you're submitting
2. You've **tested** it (or clearly stated that you couldn't)
3. The code is **correct** and follows our style guidelines

We don't discriminate between human-written and AI-assisted code. What matters is quality.

If you point an agent at this repo, see [`AGENTS.md`](AGENTS.md) for working conventions and [`docs/AI_DEVELOPMENT.md`](docs/AI_DEVELOPMENT.md) for how the project is built with AI.

## Code of Conduct

Be respectful, constructive, and inclusive. We're all here to solve the same problem.

- No harassment, discrimination, or personal attacks
- Assume good intent
- Focus on the technical merits of contributions
- Welcome newcomers — everyone started somewhere

## License

By contributing to libdrmtap, you agree that your contributions will be licensed under the [MIT License](LICENSE).

---

Questions? Open an issue or start a discussion. We're happy to help you get started!
