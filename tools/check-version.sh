#!/usr/bin/env bash
# Fail if any version site disagrees with the canonical source
# (include/drmtap.h), or if the crate's bundled csrc/ sources have drifted from
# the library. This is the CI safety net so a stale version / stale source can
# never reach a release.
#
# Canonical version = the DRMTAP_VERSION_* macros in include/drmtap.h.
set -euo pipefail

root="$(cd "$(dirname "$0")/.." && pwd)"
h="$root/include/drmtap.h"
sem='[0-9]+\.[0-9]+\.[0-9]+'

hv() { grep -E "^#define DRMTAP_VERSION_$1 " "$2" | awk '{print $3}'; }
ver="$(hv MAJOR "$h").$(hv MINOR "$h").$(hv PATCH "$h")"
echo "canonical version (include/drmtap.h) = $ver"

fail=0
check() {  # $1 = description, $2 = actual, $3 = expected
    if [ "$2" != "$3" ]; then
        echo "  MISMATCH: $1 = '$2' (expected '$3')" >&2
        fail=1
    else
        echo "  ok: $1 = $2"
    fi
}

csh="$root/bindings/rust/libdrmtap-sys/csrc/drmtap.h"
# ABI level (0.6.0): the header's DRMTAP_ABI_LEVEL must be what drmtap_abi()
# returns as current (src/drmtap.c keeps its own constant on purpose), and the
# Rust -sys constant must say the same.
abi=$(grep -E '^#define DRMTAP_ABI_LEVEL ' "$h" | awk '{print $3}')
echo "canonical ABI level (include/drmtap.h) = $abi"
check "drmtap_abi() current (src/drmtap.c)" \
    "$(grep -E '^#define DRMTAP_ABI_CURRENT_LIB ' "$root/src/drmtap.c" | awk '{print $3}' | tr -d u)" "$abi"
check "csrc/drmtap.h DRMTAP_ABI_LEVEL" \
    "$(grep -E '^#define DRMTAP_ABI_LEVEL ' "$csh" | awk '{print $3}')" "$abi"
check "libdrmtap-sys DRMTAP_ABI_LEVEL" \
    "$(grep -oE '^pub const DRMTAP_ABI_LEVEL: u32 = [0-9]+;' "$root/bindings/rust/libdrmtap-sys/src/lib.rs" | grep -oE '[0-9]+;' | tr -d ';')" "$abi"
check "csrc/drmtap.h macros" \
    "$(hv MAJOR "$csh").$(hv MINOR "$csh").$(hv PATCH "$csh")" "$ver"

mver=$(grep -E "^[[:space:]]*version:[[:space:]]*'$sem'" "$root/meson.build" \
    | head -1 | grep -oE "$sem")
check "meson project version" "$mver" "$ver"

sver=$(grep -E "^version = \"$sem\"" "$root/bindings/rust/libdrmtap-sys/Cargo.toml" \
    | head -1 | grep -oE "$sem")
check "libdrmtap-sys crate version" "$sver" "$ver"

dver=$(grep -E "libdrmtap-sys = \{ version = \"$sem\"" \
    "$root/bindings/rust/libdrmtap/Cargo.toml" | grep -oE "$sem" | head -1)
check "wrapper's libdrmtap-sys dependency" "$dver" "$ver"

# The wrapper crate's OWN version, in lockstep with the library since 0.5.1. It used
# to be a separate 0.3.x track, and that is precisely how -sys 0.5.0 shipped while the
# published wrapper still depended on `^0.4.7` -- a range that cannot reach it -- so
# crates.io users of the wrapper kept the old library with no warning anywhere.
# The first version line is the crate own one (awk, not GNU sed 0,/re/: macOS has BSD sed).
wver=$(awk -F'"' '/^version = "[0-9]+\.[0-9]+\.[0-9]+"/ { print $2; exit }' \
    "$root/bindings/rust/libdrmtap/Cargo.toml")
check "wrapper crate own version" "$wver" "$ver"

# The crate's bundled C sources must match the library byte-for-byte
# (modulo the packaging include-path fixup that sync-crate.sh applies).
echo "checking csrc/ source drift..."
if ! "$root/tools/sync-crate.sh" --check; then
    fail=1
fi

# Advisory only (never fails the build): surface version-looking strings that are
# not the canonical version so a human can decide whether each is a stale
# current-pointer (bump it) or intentional history ("shipped in X.Y.Z" — leave
# it). Scans the WHOLE repo's docs + config (every *.md, *.toml, *.rs — the
# top-level READMEs, AGENTS.md, docs/, contrib/, and the crates), NOT
# just the top-level READMEs: contrib/ + docs/research/ carry
# current-pointer versions (integration snippets, "published on crates.io" status
# lines, scrap dependency pins) that a 4-file scan silently missed and let ship
# stale. Build artifacts are excluded. (Up to 0.4.15 the wrapper's own 0.3.x line was
# filtered out of this scan because it was a separate track; it is in lockstep now, so
# nothing is filtered and a stale wrapper version shows up as a real mismatch above.)
echo "advisory: libdrmtap version strings that are not $ver (review: stale current-pointer vs intentional history):"
# Scan with RELATIVE paths (cd "$root") so the repo dir name ("libdrmtap") is not
# in the path — otherwise the drmtap scope filter below would match every line.
# Keep only lines whose CONTENT mentions drmtap (a libdrmtap version reference),
# dropping unrelated deps (rustdesk 1.x, tokio, etc.); drop the canonical version
# and nothing else -- the wrapper is in lockstep now.
( cd "$root" && grep -rnE "$sem" . \
    --include='*.md' --include='*.toml' --include='*.rs' \
    --exclude-dir='.git' --exclude-dir='build' --exclude-dir='build-pkg' --exclude-dir='target' \
    2>/dev/null ) \
    | grep -iE 'drmtap' \
    | grep -vF "$ver" \
    | sed 's/^/    /' || echo "    (none)"

if [ $fail -ne 0 ]; then
    echo "version coherence FAILED" >&2
    exit 1
fi
echo "version coherence OK"
