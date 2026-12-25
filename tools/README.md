# Release tooling

The libdrmtap version lives in several files that different build systems read
(the C header for `drmtap_version()`, `meson.build`, the crate `Cargo.toml`, and
the crate's bundled copy of the C header). Cargo requires a literal version in
`Cargo.toml`, so it cannot be reduced to a single physical constant — instead
one script stamps them all and CI fails the build if any drift.

**Canonical source of truth:** the `DRMTAP_VERSION_*` macros in
`include/drmtap.h`.

## Cutting a release

```sh
tools/set-version.sh X.Y.Z   # stamp all version sites at once
tools/sync-crate.sh          # if any C source changed: refresh the crate's csrc/
tools/check-version.sh       # verify everything agrees (CI runs this too)
git commit -am "release: X.Y.Z"
# publish sys first, then the wrapper (same version, every release):
(cd bindings/rust && cargo publish -p libdrmtap-sys)
(cd bindings/rust && cargo publish -p libdrmtap)
```

`major` in the version is also the `.so` soversion / ABI major — bump it only on
a breaking ABI change (see `DRMTAP_ABI_MAJOR` in the rustdesk loader).

## The scripts

| Script | What it does |
| --- | --- |
| `set-version.sh X.Y.Z` | Stamps the 6 code sites (C header, csrc header, meson, the `libdrmtap-sys` crate, the wrapper crate's own version, and the wrapper's dependency on `libdrmtap-sys`). Everything else is left to a human: prose in docs, and the version-bearing snippets under `contrib/` and `docs/research/`. `check-version.sh` reads all six back and requires them to match. |
| `sync-crate.sh [--check]` | Regenerates `bindings/rust/libdrmtap-sys/csrc/` from the library sources (with the one packaging include-path fixup). `--check` fails on drift instead of writing — used by CI. |
| `check-abi-symbols.sh <libdrmtap.so>` | Fails if the exported symbols differ from the global list of `libdrmtap.map`, or one is not declared in `include/drmtap.h`. Runs as the `abi_symbols` meson test. |
| `check-helper-paths.sh` | Fails if the helper search list documented in `include/drmtap.h` differs from the one `src/privilege_helper.c` searches. CI runs it. |
| `verify-no-helper-build.sh [src]` | Builds with and without `-Dhelper=disabled` and checks the disabled build has no fork/exec path. |
| `diagrams.py [outdir]` | Draws `docs/architecture.svg`, `docs/split-capture.svg` and `docs/performance.svg`. Edit the text and numbers there, then run it from the repo root with `docs` as outdir. |
| `drmtap-report.sh` | Collects what a capture bug report needs (build options, helper, capabilities, a debug capture) in one run. |
| `check-version.sh` | Fails if any version site disagrees with the canonical header, or if `csrc/` has drifted from the library. Also prints a non-fatal advisory listing every libdrmtap version string **across the whole repo** (`*.md`/`*.toml`/`*.rs` under `docs/`, `contrib/`, `AGENTS.md`, the crates and the READMEs — not just the top-level ones) that is not the canonical version, for manual review. Wired into CI as the `version-coherence` job. |

Docs and READMEs carry version numbers in prose (both "current" pointers and
historical statements), and so do integration snippets under `contrib/` and the
`docs/research/` corpus. Those are intentionally not
machine-stamped; the `check-version.sh` advisory scans the whole repo (scoped to
lines that mention libdrmtap, so unrelated dep versions are not flagged) and lists
them so a human can update the current ones and leave the historical ones alone.
The scan is repo-wide on purpose: a stale `libdrmtap-sys = "…"` pin in a `contrib/`
snippet or a "published on crates.io" line in `docs/research/` once shipped stale
because the advisory only looked at the top-level READMEs.
