#!/bin/bash
# Check that the generated SPIR-V headers match the .comp sources in the tree. This is the same guard
# setup.sh applies before a build, without needing the PS5 SDK or a shader compiler, so CI can run it.
#   bash native/m3b3/check_spv_headers.sh
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
sha() { (sha256sum 2>/dev/null || shasum -a 256) | cut -c1-16; }
fail=0

check() { # <LABEL> <header> <generator> <source>...
    local label=$1 header=$2 gen=$3
    shift 3
    local want have
    want=$(for f in "$@"; do tr -d '\r' < "$HERE/$f"; done | sha)
    have=$(sed -n "s/^#define ${label}_SRC_HASH \"\([0-9a-f]*\)\".*/\1/p" "$HERE/$header")
    if [ "$have" != "$want" ]; then
        echo "FAIL: $header is stale (built from ${have:-unknown}, the tree has $want): run native/m3b3/$gen" >&2
        fail=1
    else
        echo "OK: $header ($want)"
    fi
}

check MVFG mvfg_spv.h gen_mvfg_spv_h.sh mvfg.comp
check MVVIEW mvview_spv.h gen_mvview_spv_h.sh mvview.comp mvcalib.comp
exit $fail
