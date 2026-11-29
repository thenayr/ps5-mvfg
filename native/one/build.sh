#!/bin/bash
# Build the one payload (gta6fg.c + m2inj.c + m3b3c.c + an embedded module). Run from WSL.
#   default (VARIANT=120): gta6-fg.elf, 40->120 - the module the last m3b3 mvfg build left in m3b3/vk.bin
#     (G6_MULTIGEN=1 G6_INLINE=1 G6_MVFG=1 build-m3b3c.sh; motion-vector frame generation, LSFG by flag)
#   VARIANT=60: gta6-fg-60.elf, 30->60 with Lossless Scaling only - the exact module of the proven m3b3c.elf
#     9ee710a7 (HANDOFF item 38; vk.bin 8377191b, extracted to one/v60/vk.bin), run with the game at 30 (no 40 fps patch)
#   TESTER=1 (either variant): <name>-tester.elf for other consoles - no Lossless.dll inside (the player copies their own
#     Lossless Scaling 3.2.2.0 Lossless.dll to /data/gta6-lsfg; checked before anything else). All builds check the
#     game's code fingerprint (fingerprint.h) before the launch hook writes anything (HANDOFF item 57).
set -euo pipefail
SDK=${PS5_PAYLOAD_SDK:-$HOME/rps5/toolchain/ps5-payload-sdk}
LLVM_BIN=${LLVM_BIN:-$HOME/rps5/toolchain/LLVM-22.1.8-Linux-X64/bin}
export PATH=$LLVM_BIN:$PATH
export LLVM_CONFIG=$LLVM_BIN/llvm-config
export LD_LIBRARY_PATH=$HOME/rps5/shimlib:${LD_LIBRARY_PATH:-}
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
M3="$(cd "$HERE/../m3b3" && pwd)"
M2="$(cd "$HERE/../m3b2" && pwd)"
M2R="$(cd "$HERE/../m2r" && pwd)"
VARIANT=${VARIANT:-120}
TESTER=${TESTER:-0}
if [ "$VARIANT" = 60 ]; then
  sum=$(sha256sum "$HERE/v60/vk.bin" | cut -c1-8)
  [ "$sum" = 8377191b ] || { echo "v60/vk.bin is $sum, not the 30->60 module 8377191b"; exit 1; }
  (cd "$HERE/v60" && "$LLVM_BIN/ld.lld" -m elf_x86_64 -r -b binary -o vk_blob.o vk.bin)
  VKBIN="$HERE/v60/vk.bin"; VKO="$HERE/v60/vk_blob.o"; OUT=gta6-fg-60.elf; DEFS=-DONE_60=1
elif [ "$VARIANT" = 120 ]; then
  grep -aq 'mvfg: descriptor sets' "$M3/vk.bin" || { echo "m3b3/vk.bin is not an mvfg module: run the mvfg build first"; exit 1; }
  [ "$M3/vk_blob.o" -nt "$M3/vk.bin" ] || { echo "vk_blob.o is older than vk.bin: rebuild m3b3"; exit 1; }
  VKBIN="$M3/vk.bin"; VKO="$M3/vk_blob.o"; OUT=gta6-fg.elf; DEFS=-DONE_60=0
else
  echo "VARIANT must be 120 or 60"; exit 1
fi
DLLO=("$M3/lossless_blob.o")
if [ "$TESTER" = 1 ]; then
  OUT="${OUT%.elf}-tester.elf"; DEFS="$DEFS -DONE_TESTER=1 -DM3B3C_EMBED_DLL=0"; DLLO=()
  # no user name in a build for others: the module copy is scrubbed (scrub.py), the result is checked below
  T="$HERE/tester-obj-$VARIANT"; mkdir -p "$T"
  python3 "$HERE/scrub.py" "$VKBIN" "$T/vk.bin" "$(whoami)"
  (cd "$T" && "$LLVM_BIN/ld.lld" -m elf_x86_64 -r -b binary -o vk_blob.o vk.bin)
  VKBIN="$T/vk.bin"; VKO="$T/vk_blob.o"
fi
rm -f "$HERE/$OUT"
"$SDK/bin/prospero-clang" -Wall -Wextra -Werror -O2 $DEFS -I"$M2R" -I"$M3" -I"$M2" -o "$HERE/$OUT" \
  "$HERE/gta6fg.c" "$HERE/part_m2inj.c" "$HERE/part_m3b3c.c" "$VKO" "${DLLO[@]}" \
  2>&1 | grep -v 'no version information' || true
test -s "$HERE/$OUT" || { echo "BUILD FAILED: $OUT"; exit 1; }
if [ "$TESTER" = 1 ]; then python3 "$HERE/scrub.py" --check "$HERE/$OUT" "$(whoami)" || { rm -f "$HERE/$OUT"; exit 1; }; fi
echo "$OUT $(sha256sum "$HERE/$OUT" | cut -c1-8) ($(wc -c < "$HERE/$OUT" | tr -d ' ') bytes); module $(sha256sum "$VKBIN" | cut -c1-8)"
