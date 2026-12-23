#!/usr/bin/env bash
# Regenerate the libdrmtap-sys crate's bundled C sources (the csrc/ directory)
# from the canonical library sources.
#
# The crate cannot reference ../src at publish time (a crates.io package must be
# self-contained), so csrc/ holds copies. Keeping them a MANUAL copy once let
# the crate ship a stale, unhardened helper under a bumped version number — this
# script makes that drift impossible: csrc/ is a deterministic function of the
# library.
#
#   tools/sync-crate.sh          copy library sources into csrc/
#   tools/sync-crate.sh --check  verify csrc/ already matches (CI); nonzero on drift
set -euo pipefail

root="$(cd "$(dirname "$0")/.." && pwd)"
csrc="$root/bindings/rust/libdrmtap-sys/csrc"
check=0; [ "${1:-}" = "--check" ] && check=1

# canonical library source  ->  csrc/ destination filename
# (must stay in step with the file list build.rs compiles)
pairs="
src/drmtap.c:drmtap.c
src/drm_enumerate.c:drm_enumerate.c
src/drm_grab.c:drm_grab.c
src/drm_kms.c:drm_kms.c
src/drm_layers.c:drm_layers.c
src/drm_grab_parts.h:drm_grab_parts.h
src/privilege_helper.c:privilege_helper.c
src/pixel_convert.c:pixel_convert.c
src/cursor.c:cursor.c
src/cursor_copy.h:cursor_copy.h
src/gpu_egl.c:gpu_egl.c
src/gpu_intel.c:gpu_intel.c
src/gpu_amd.c:gpu_amd.c
src/gpu_nvidia.c:gpu_nvidia.c
helper/drmtap-helper.c:drmtap-helper.c
include/drmtap.h:drmtap.h
src/drmtap_internal.h:drmtap_internal.h
src/wire.h:wire.h
src/layers.h:layers.h
src/layers_kms.h:layers_kms.h
"

tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT
rc=0

for pair in $pairs; do
    srcrel="${pair%%:*}"
    dst="${pair##*:}"
    [ -f "$root/$srcrel" ] || { echo "error: missing source $srcrel" >&2; exit 1; }
    # Internal headers included by the helper are siblings in csrc/.
    sed 's@^#include "\.\./src/@#include "@' "$root/$srcrel" > "$tmp/$dst"

    if [ "$check" = 1 ]; then
        if ! diff -q "$csrc/$dst" "$tmp/$dst" >/dev/null 2>&1; then
            echo "DRIFT: csrc/$dst differs from $srcrel" >&2
            rc=1
        fi
    else
        cp "$tmp/$dst" "$csrc/$dst"
    fi
done
# A file left in csrc/ that is no longer in the list (a source that was removed)
# still ships in the crate: delete it, or report it in --check.
dsts=" $(for pair in $pairs; do printf '%s ' "${pair##*:}"; done)"
for f in "$csrc"/*; do
    name="$(basename "$f")"
    case "$dsts" in
    *" $name "*) ;;
    *)
        if [ "$check" = 1 ]; then
            echo "STALE: csrc/$name is not in this list" >&2
            rc=1
        else
            rm -f "$f"
            echo "removed stale csrc/$name"
        fi
        ;;
    esac
done
# build.rs compiles its own list of csrc/*.c: every .c it names must be copied
# here, and every .c copied here must be compiled (or be the helper).
buildrs="$root/bindings/rust/libdrmtap-sys/build.rs"
for name in $(sed -n 's/.*csrc\.join("\([^"]*\.c\)").*/\1/p' "$buildrs"); do
    case "$dsts" in
    *" $name "*) ;;
    *) echo "BUILD.RS: compiles csrc/$name, which this script does not copy" >&2; rc=1 ;;
    esac
done
for pair in $pairs; do
    name="${pair##*:}"
    case "$name" in
    *.c) grep -q "csrc.join(\"$name\")" "$buildrs" || {
            echo "BUILD.RS: csrc/$name is copied but build.rs never compiles it" >&2; rc=1; } ;;
    esac
done
if [ "$check" = 1 ]; then
    [ $rc -eq 0 ] && echo "csrc/ is in sync with the library"
    exit $rc
fi
[ $rc -eq 0 ] || exit $rc
echo "csrc/ regenerated from the library"
