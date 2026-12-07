#!/bin/bash
# setup.sh - stage the M3c build inputs under /tmp (the WSL filesystem was cleared).
#   /tmp/lsfg-src   -> the LSFG sources (copied from build-328, then marker-patched)
#   /tmp/vkloader    -> VKLoader + VMA
#   /tmp/lsfg_test.cpp, /tmp/heap.cpp, /tmp/g6-module.map
# Run from WSL before build-lsfg.sh (or let build-m3b3c.sh do it).
set -euo pipefail

NATIVE="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
M3="$NATIVE/m3b3"
M2="$NATIVE/m3b2"
# the LSFG backend sources: the owner's local checkout if present, else the repo's vendored copy
# (third_party/lsfg-vk, GPL-3.0, lsfg-vk + Eden Emulator Project). Override LSFG_REF to point elsewhere.
LSFG_LOCAL="$HOME/build-328/ps5/coreorbis/orbis-shims/lsfg"
LSFG_REF=${LSFG_REF:-$([ -d "$LSFG_LOCAL" ] && echo "$LSFG_LOCAL" || echo "$NATIVE/../third_party/lsfg-vk")}

mkdir -p /tmp/lsfg-src
# 1. LSFG sources (headers + cpp) -> /tmp/lsfg-src
cp "$LSFG_REF"/*.h "$LSFG_REF"/*.cpp /tmp/lsfg-src/

# 2. inject the step markers into the four files the patch scripts own
python3 "$M3/patch_backend.py"
python3 "$M3/patch_chain.py"
python3 "$M3/patch_common.py"
python3 "$M3/patch_mipmaps.py"

# 2b. the game M3d: the frame images + output image become CPU-mapped (the module's frame loop)
python3 "$M3/patch_lsfg_host.py"
# 2b2. the output image tiled (the display layout), so the copy-out is a plain memcpy;
#      G6_OUTPUT_LINEAR=1 keeps it linear (the module then tiles it through its present image)
if [ "${G6_OUTPUT_LINEAR:-0}" != 1 ]; then
  python3 "$M3/patch_lsfg_output_tiled.py"
fi
# 2b3. zero-copy (G6_ZEROCOPY=1 only, NOT validated: its one in-game send crashed the console on
#      2026-11-28): frame + output images can live in our display buffers (the module binds them).
#      Default (0): item 15's display-paced copying build, the one that ran 15 minutes clean.
G6_ZEROCOPY=${G6_ZEROCOPY:-0}
if [ "$G6_ZEROCOPY" = 1 ]; then
  python3 "$M3/patch_lsfg_zerocopy.py"
fi
# 2b4. 40->120 (G6_MULTIGEN=1): a second output image + Record(cmd, gens); the loop picks 1 or 2 generated
#      frames per real frame from the display's measured refresh (loop_label_multi.inc)
G6_MULTIGEN=${G6_MULTIGEN:-0}
if [ "$G6_MULTIGEN" = 1 ] && [ "$G6_ZEROCOPY" = 1 ]; then
  echo "setup.sh: G6_MULTIGEN and G6_ZEROCOPY are separate loops; pick one" >&2
  exit 1
fi
if [ "$G6_MULTIGEN" = 1 ]; then
  python3 "$M3/patch_lsfg_multigen.py"
fi
# 2b5. G6_RING3=1 (with G6_MULTIGEN=1): three LSFG input frames + the three-thread loop (loop_label_multi_3thread.inc).
#      NOT the default: with ps5vk's single in-flight submission it was worse (87% real-only, HANDOFF item 41) - it
#      only pays once two chains can be in flight (or the chain runs inside the game's own DCB).
G6_RING3=${G6_RING3:-0}
# 2b6. G6_INLINE=1 (with G6_MULTIGEN=1): the chain runs INSIDE THE GAME'S DCB (loop_label_inline.inc, the driver's
#      ps5vk_ps5_build_inline, HANDOFF item 42); it needs the 3-frame ring too.
G6_INLINE=${G6_INLINE:-0}
if [ "$G6_MULTIGEN" = 1 ] && { [ "$G6_RING3" = 1 ] || [ "$G6_INLINE" = 1 ]; }; then
  python3 "$M3/patch_lsfg_ring3.py"
fi
# 2b7. G6_MVVIEW=1 (with G6_INLINE=1): the motion-vector view (mvview.inc, HANDOFF item 45) - hooks the game's upscaler
#      apply for its texture descriptors and, on /data/ps5-fg/switches/mv-capture, saves its motion/depth/luma read through them.
#      Needs the driver with ps5vk_ps5_set_raw_view (patch_driver_ps5rawview.py).
G6_MVVIEW=${G6_MVVIEW:-0}
# 2b8. G6_MVFG=1: motion-vector frame generation (mvfg.inc, mvfg.comp -> mvfg_spv.h, HANDOFF item 51); it uses
#      mvview's upscaler hook and raw views, so it turns G6_MVVIEW on; the backend gets Advance/FrameView/OutputView.
G6_MVFG=${G6_MVFG:-0}
if [ "$G6_MVFG" = 1 ]; then
  G6_MVVIEW=1
fi
if [ "$G6_MVVIEW" = 1 ] && { [ "$G6_MULTIGEN" != 1 ] || [ "$G6_INLINE" != 1 ]; }; then
  echo "setup.sh: G6_MVVIEW / G6_MVFG need G6_MULTIGEN=1 G6_INLINE=1" >&2
  exit 1
fi
if [ "$G6_MVFG" = 1 ]; then
  python3 "$M3/patch_lsfg_mvfg.py"
fi
# 2c. A/B (G6_FRAMES_DEVICE_LOCAL=1): the frame images go back to device-local, as PS5SX2 has them
if [ "${G6_FRAMES_DEVICE_LOCAL:-0}" = 1 ]; then
  python3 "$M3/patch_lsfg_frames_devlocal.py"
fi
# 2d. G6_LSFG_QUALITY=1: LSFG 3.1's quality shader set (four channels through alpha..delta, less ghosting, more GPU)
#     in place of the performance set; lsfg_quality/ holds the replaced passes. Must run after every other LSFG patch.
G6_LSFG_QUALITY=${G6_LSFG_QUALITY:-0}
if [ "$G6_LSFG_QUALITY" = 1 ]; then
  python3 "$M3/patch_lsfg_quality.py"
fi

# 3. VKLoader + VMA
rm -rf /tmp/vkloader
cp -r "$M3/vkloader" /tmp/vkloader

# 4. the module bring-up + allocator override + emutls replacement + version script
cp "$M3/lsfg_test.cpp" /tmp/lsfg_test.cpp
cp "$M3/heap.cpp" /tmp/heap.cpp
cp "$M3/emutls_simple.cpp" /tmp/emutls_simple.cpp
cp "$M3/dispatch_spv.h" /tmp/dispatch_spv.h
cp "$M3/dispatch_img_spv.h" /tmp/dispatch_img_spv.h   # probes/c0-images (gen_img_spv_h.py)
cp "$M3/golden_c0.h" /tmp/golden_c0.h                 # the golden c0 stage (gen_golden_h.py)
cp "$M3/replica_spv.h" /tmp/replica_spv.h             # the mipmaps mini-replica (replica/gen_replica_spv_h.py)
echo "#define G6_ZEROCOPY $G6_ZEROCOPY" > /tmp/g6_build_config.h
# G6_BRINGUP_ONLY=1: module loads + brings up LSFG (76 pipelines) + marker, then returns WITHOUT arming
# the frame loop - the 13.00 foundation test (run under m2inj-add0, which keeps the picture).
echo "#define G6_BRINGUP_ONLY ${G6_BRINGUP_ONLY:-0}" >> /tmp/g6_build_config.h
echo "#define G6_MULTIGEN $G6_MULTIGEN" >> /tmp/g6_build_config.h
echo "#define G6_LSFG_QUALITY $G6_LSFG_QUALITY" >> /tmp/g6_build_config.h
echo "#define G6_MVVIEW $G6_MVVIEW" >> /tmp/g6_build_config.h
echo "#define G6_MVFG $G6_MVFG" >> /tmp/g6_build_config.h
G6_FSR3=${G6_FSR3:-$G6_MVFG}
if [ "$G6_FSR3" = 1 ] && [ "$G6_MVFG" != 1 ]; then
  echo "setup.sh: G6_FSR3 needs G6_MVFG=1" >&2
  exit 1
fi
echo "#define G6_FSR3 $G6_FSR3" >> /tmp/g6_build_config.h
# G6_PROF=1 (dev builds only, off by default): /data/ps5-fg/switches/prof-<name> leaves parts of the block out, to measure them
echo "#define G6_PROF ${G6_PROF:-0}" >> /tmp/g6_build_config.h
cp "$M3/mvfg.inc" /tmp/mvfg.inc           # motion-vector frame generation (included only with G6_MVFG=1)
if [ "$G6_FSR3" = 1 ]; then
  fsr3_want=$(python3 -c 'import hashlib,sys; h=hashlib.sha256(); [h.update(open(p,"rb").read().replace(b"\r",b"")) for p in sys.argv[1:]]; print(h.hexdigest()[:16])' \
    "$M3/fsr3/of_luma.comp" "$M3/fsr3/of_downsample.comp" "$M3/fsr3/of_scd.comp" "$M3/fsr3/of_scd_finalize.comp" \
    "$M3/fsr3/of_search.comp" "$M3/fsr3/of_filter.comp" "$M3/fsr3/of_scale.comp" "$M3/fsr3/of_warp.comp" \
    "$M3/fsr3/fi_of_clear.comp" "$M3/fsr3/fi_of_scatter.comp" "$M3/fsr3/fi_of_resolve.comp" \
    "$M3/fsr3/fi_mv_prep.comp" "$M3/fsr3/fi_mv_scatter_keys.comp" "$M3/fsr3/fi_mv_scatter_write.comp" \
    "$M3/fsr3/fi_mv_down4.comp" "$M3/fsr3/fi_resolve.comp")
  fsr3_have=$(sed -n 's/^#define FSR3_SRC_HASH "\([0-9a-f]*\)".*/\1/p' "$M3/fsr3_spv.h")
  if [ "$fsr3_have" != "$fsr3_want" ]; then
    echo "FAIL: fsr3_spv.h is stale (built from ${fsr3_have:-unknown}, the tree has $fsr3_want): run native/m3b3/fsr3/gen_fsr3_spv_h.sh" >&2
    exit 1
  fi
  cp "$M3/fsr3.inc" /tmp/fsr3.inc
  cp "$M3/fsr3_spv.h" /tmp/fsr3_spv.h
fi
cp "$M3/menu.inc" /tmp/menu.inc           # the in-game menu (included by the inline loop)
cp "$M3/menu_draw.h" /tmp/menu_draw.h     # its look + compositing (no console code; menu_preview.py runs it on a PC)
cp "$M3/menu_font.h" /tmp/menu_font.h     # its text (gen_menu_font.py from DejaVu Sans)
cp "$M3/menu_themes.h" /tmp/menu_themes.h # its other styles (Triangle / Square in the menu)
cp "$M3/fmradio.inc" /tmp/fmradio.inc     # the FM radio mod's overlay and pad (included by menu.inc)
# mvfg_spv.h must be compiled from the mvfg.comp in the tree (2b0249f changed the shader without regenerating it, so
# its builds kept running the older resolve): refuse a stale header instead of building with it
mvfg_want=$(tr -d '\r' < "$M3/mvfg.comp" | (sha256sum 2>/dev/null || shasum -a 256) | cut -c1-16)
mvfg_have=$(sed -n 's/^#define MVFG_SRC_HASH "\([0-9a-f]*\)".*/\1/p' "$M3/mvfg_spv.h")
if [ "$mvfg_have" != "$mvfg_want" ]; then
  echo "FAIL: mvfg_spv.h is stale (built from mvfg.comp ${mvfg_have:-unknown}, the tree has $mvfg_want): run native/m3b3/gen_mvfg_spv_h.sh" >&2
  exit 1
fi
# the same guard for mvview_spv.h (both of its sources, in this order, no separator), so editing mvview.comp
# or mvcalib.comp without regenerating cannot silently ship the old shader
mvview_want=$({ tr -d '\r' < "$M3/mvview.comp"; tr -d '\r' < "$M3/mvcalib.comp"; } | (sha256sum 2>/dev/null || shasum -a 256) | cut -c1-16)
mvview_have=$(sed -n 's/^#define MVVIEW_SRC_HASH "\([0-9a-f]*\)".*/\1/p' "$M3/mvview_spv.h")
if [ "$mvview_have" != "$mvview_want" ]; then
  echo "FAIL: mvview_spv.h is stale (built from mvview.comp + mvcalib.comp ${mvview_have:-unknown}, the tree has $mvview_want): run native/m3b3/gen_mvview_spv_h.sh" >&2
  exit 1
fi
cp "$M3/lsfg_hdr.inc" /tmp/lsfg_hdr.inc   # LSFG with 10-bit display buffers (opt-in, included with mvfg.inc)
if [ "$G6_MVFG" = 1 ]; then
  post_want=$(tr -d '\r' < "$M3/post_rcas.comp" | (sha256sum 2>/dev/null || shasum -a 256) | cut -c1-16)
  post_have=$(sed -n 's/^#define POST_SRC_HASH "\([0-9a-f]*\)".*/\1/p' "$M3/post_spv.h")
  if [ "$post_have" != "$post_want" ]; then
    echo "FAIL: post_spv.h is stale (built from post_rcas.comp ${post_have:-unknown}, the tree has $post_want): run native/m3b3/gen_post_spv_h.sh" >&2
    exit 1
  fi
  cp "$M3/post_rcas.inc" /tmp/post_rcas.inc
  cp "$M3/post_spv.h" /tmp/post_spv.h
fi
cp "$M3/padhook.inc" /tmp/padhook.inc     # remote camera control for unattended testing (final-1160)
cp "$M3/antilag.inc" /tmp/antilag.inc     # Anti-Lag 2 / Reflex-style pre-input pacer (/data/ps5-fg/switches/antilag)
cp "$M3/mvfg_spv.h" /tmp/mvfg_spv.h       # its passes (gen_mvfg_spv_h.sh from mvfg.comp)
copyin_want=$(tr -d '\r' < "$M3/copyin.comp" | (sha256sum 2>/dev/null || shasum -a 256) | cut -c1-16)
copyin_have=$(sed -n 's/^#define COPYIN_SRC_HASH "\([0-9a-f]*\)".*/\1/p' "$M3/copyin_spv.h")
if [ "$copyin_have" != "$copyin_want" ]; then
  echo "FAIL: copyin_spv.h is stale (built from copyin.comp ${copyin_have:-unknown}, the tree has $copyin_want): run native/m3b3/gen_copyin_spv_h.sh" >&2
  exit 1
fi
cp "$M3/copyin.inc" /tmp/copyin.inc       # the frame copy-in on the GPU (included by the inline loop)
cp "$M3/copyin_spv.h" /tmp/copyin_spv.h   # its shader (gen_copyin_spv_h.sh from copyin.comp)
cp "$M3/early.inc" /tmp/early.inc         # the early timing: each block right after its own frame (inline loop)
cp "$M3/timeline.inc" /tmp/timeline.inc   # one line a minute in ps5-fg-timeline.txt (inline loop)
cp "$M3/hitch.inc" /tmp/hitch.inc         # the hitch recorder: ps5-fg-hitches.txt while the flip-time sampler runs (inline loop)
cp "$M3/mvview.inc" /tmp/mvview.inc       # the motion-vector view (included only with G6_MVVIEW=1)
cp "$M3/upscale_live.inc" /tmp/upscale_live.inc # the live render resolution (included by mvview.inc)
cp "$M3/lod_bias.inc" /tmp/lod_bias.inc # the texture LOD bias (included by mvview.inc)
cp "$M3/dcbprobe.inc" /tmp/dcbprobe.inc   # one-shot frame command-buffer dump (/data/ps5-fg/switches/dcbdump; inline loop)
cp "$M3/thunt.inc" /tmp/thunt.inc         # probe 12: the game's memory searched for descriptor words (dcbprobe.inc)
cp "$M3/mvcalib.inc" /tmp/mvcalib.inc     # its phase-1 calibration capture (included by mvview.inc)
cp "$M3/uimocap.inc" /tmp/uimocap.inc     # the UI-motion capture (included by mvcalib.inc)
cp "$M3/mvview_spv.h" /tmp/mvview_spv.h   # its shader (gen_mvview_spv_h.sh from mvview.comp)
rm -f /tmp/do_frame_zc.inc
if [ "$G6_ZEROCOPY" = 1 ]; then
  cp "$M3/loop_label.inc" /tmp/loop_label.inc         # the label + present-thread frame loop, zero-copy
  cp "$M3/do_frame_zc.inc" /tmp/do_frame_zc.inc       # its frame step (zero-copy + the copying fallback)
elif [ "$G6_MULTIGEN" = 1 ] && [ "$G6_INLINE" = 1 ]; then
  cp "$M3/loop_label_inline.inc" /tmp/loop_label.inc   # the chain inline in the game's DCB (item 42)
elif [ "$G6_MULTIGEN" = 1 ] && [ "$G6_RING3" = 1 ]; then
  cp "$M3/loop_label_multi_3thread.inc" /tmp/loop_label.inc   # experimental: worker + submit + present threads
elif [ "$G6_MULTIGEN" = 1 ]; then
  cp "$M3/loop_label_multi.inc" /tmp/loop_label.inc   # 40->120: 1 or 2 generated per real, pipelined
else
  cp "$M3/loop_label_paced.inc" /tmp/loop_label.inc   # item 15: the display-paced copying loop
fi
cp "$M3/module.map" /tmp/g6-module.map

# 5. the shared struct, so lsfg_test.cpp can read the allocator function pointers
cp "$M2/alloc_shared.h" /tmp/lsfg-src/alloc_shared.h
# 5b. the m2r reghook's struct (our registered buffers, the game's buffers): the real header, never a copy
cp "$NATIVE/m2r/reg_shared.h" /tmp/reg_shared.h

echo "setup.sh: staged LSFG src + vkloader + module files under /tmp (G6_ZEROCOPY=$G6_ZEROCOPY)"
