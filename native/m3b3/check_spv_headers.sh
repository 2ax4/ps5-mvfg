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
check FSR3 fsr3_spv.h fsr3/gen_fsr3_spv_h.sh \
    fsr3/of_luma.comp fsr3/of_downsample.comp fsr3/of_scd.comp fsr3/of_scd_finalize.comp \
    fsr3/of_search.comp fsr3/of_filter.comp fsr3/of_scale.comp fsr3/of_warp.comp \
    fsr3/fi_of_clear.comp fsr3/fi_of_scatter.comp fsr3/fi_of_resolve.comp \
    fsr3/fi_mv_prep.comp fsr3/fi_mv_scatter_keys.comp fsr3/fi_mv_scatter_write.comp \
    fsr3/fi_mv_down4.comp fsr3/fi_resolve.comp
check POST post_spv.h gen_post_spv_h.sh post_rcas.comp
exit $fail
