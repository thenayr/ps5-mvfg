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

# 2b. GTA VI M3d: the frame images + output image become CPU-mapped (the module's frame loop)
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
#      ps5vk_gta6_build_inline, HANDOFF item 42); it needs the 3-frame ring too.
G6_INLINE=${G6_INLINE:-0}
if [ "$G6_MULTIGEN" = 1 ] && { [ "$G6_RING3" = 1 ] || [ "$G6_INLINE" = 1 ]; }; then
  python3 "$M3/patch_lsfg_ring3.py"
fi
# 2b7. G6_MVVIEW=1 (with G6_INLINE=1): the motion-vector view (mvview.inc, HANDOFF item 45) - hooks the game's upscaler
#      apply for its texture descriptors and, on /data/gta6-mv-capture, saves its motion/depth/luma read through them.
#      Needs the driver with ps5vk_gta6_set_raw_view (patch_driver_gta6rawview.py).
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
# 2b9. G6_VR (default on with G6_MVFG=1, which needs the inline 40->120 loop): the PSVR2 output (vr.inc + its eye-pair
#      pass vrstereo.comp, VR-DESIGN.md), idle until /data/gta6-fg-vr exists
if [ "$G6_MVFG" = 1 ]; then G6_VR=${G6_VR:-1}; else G6_VR=0; fi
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
echo "#define G6_VR $G6_VR" >> /tmp/g6_build_config.h
cp "$M3/mvfg.inc" /tmp/mvfg.inc           # motion-vector frame generation (included only with G6_MVFG=1)
cp "$M3/mvfg_spv.h" /tmp/mvfg_spv.h       # its passes (gen_mvfg_spv_h.sh from mvfg.comp)
cp "$M3/vr.inc" /tmp/vr.inc               # the PSVR2 output (included only with G6_VR=1)
cp "$M3/vrstereo_spv.h" /tmp/vrstereo_spv.h # its eye-pair pass (gen_vrstereo_spv_h.sh from vrstereo.comp)
cp "$M3/mvview.inc" /tmp/mvview.inc       # the motion-vector view (included only with G6_MVVIEW=1)
cp "$M3/mvcalib.inc" /tmp/mvcalib.inc     # its phase-1 calibration capture (included by mvview.inc)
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
