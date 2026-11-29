#!/bin/bash
# Build the one payload (gta6fg.c + m2inj.c + m3b3c.c + an embedded module). Run from WSL.
#   default (VARIANT=120): gta6-fg.elf, 40->120 - the module the last m3b3 mvfg build left in m3b3/vk.bin
#     (G6_MULTIGEN=1 G6_INLINE=1 G6_MVFG=1 build-m3b3c.sh; motion-vector frame generation, LSFG by flag)
#   VARIANT=60: gta6-fg-60.elf, 30->60 with Lossless Scaling only - the exact module of the proven m3b3c.elf
#     9ee710a7 (HANDOFF item 38; vk.bin 8377191b, extracted to one/v60/vk.bin), run with the game at 30 (no 40 fps patch)
#   TESTER=1 (either variant): <name>-tester.elf for other consoles - no Lossless.dll inside (the player copies their own
#     Lossless Scaling 3.2.2.0 Lossless.dll to /data/gta6-lsfg; checked before anything else). All builds check the
#     game's code fingerprint (fingerprint.h) before the launch hook writes anything (HANDOFF item 57).
#   DIAG=1 (item 58): <name>-diag.elf - a fingerprint mismatch is a logged warning (with the differing bytes) instead
#     of a stop, to get logs from a tester's different build. The per-write guards stay hard; it may still crash their game.
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# the SDK and LLVM: the owner's ~/rps5 if present, else <repo>/toolchain/ps5-payload-sdk (the ps5-payload-dev SDK
# release, unzipped there) and the host's LLVM (clang, ld.lld, llvm-config, llvm-nm on PATH). Override either.
REPO_TC="$HERE/../../toolchain"
if [ -z "${PS5_PAYLOAD_SDK:-}" ] && [ ! -d "$HOME/rps5/toolchain/ps5-payload-sdk" ] && [ -d "$REPO_TC/ps5-payload-sdk" ]; then
  PS5_PAYLOAD_SDK="$(cd "$REPO_TC/ps5-payload-sdk" && pwd)"
fi
if [ -z "${LLVM_BIN:-}" ] && [ ! -d "$HOME/rps5/toolchain/LLVM-22.1.8-Linux-X64/bin" ]; then
  LLVM_BIN="$(dirname "$(command -v ld.lld)")"
fi
SDK=${PS5_PAYLOAD_SDK:-$HOME/rps5/toolchain/ps5-payload-sdk}
LLVM_BIN=${LLVM_BIN:-$HOME/rps5/toolchain/LLVM-22.1.8-Linux-X64/bin}
export PATH=$LLVM_BIN:$PATH
export LLVM_CONFIG=$LLVM_BIN/llvm-config
export LD_LIBRARY_PATH=$HOME/rps5/shimlib:${LD_LIBRARY_PATH:-}
M3="$(cd "$HERE/../m3b3" && pwd)"
M2="$(cd "$HERE/../m3b2" && pwd)"
M2R="$(cd "$HERE/../m2r" && pwd)"
VARIANT=${VARIANT:-120}
TESTER=${TESTER:-0}
DIAG=${DIAG:-0}
# MODULE_FROM=<a built gta6-fg*.elf / m3b3c*.elf>: take the embedded module out of that payload (its
# _binary_vk_bin_start/_end symbols) instead of the last m3b3 build's - for building the loader without the module
# toolchain. It becomes m3b3/vk.bin (VARIANT=120) or one/v60/vk.bin (VARIANT=60).
if [ -n "${MODULE_FROM:-}" ]; then
  if [ "$VARIANT" = 60 ]; then MOD_DIR="$HERE/v60"; else MOD_DIR="$M3"; fi
  mkdir -p "$MOD_DIR"
  python3 - "$MODULE_FROM" "$MOD_DIR/vk.bin" "$LLVM_BIN/llvm-nm" <<'PY'
import hashlib, struct, subprocess, sys
elf, out, nm = sys.argv[1:4]
sym = {}
for l in subprocess.run([nm, elf], capture_output=True, text=True, check=True).stdout.splitlines():
    f = l.split()
    if len(f) == 3:
        sym[f[2]] = int(f[0], 16)
s, e = sym["_binary_vk_bin_start"], sym["_binary_vk_bin_end"]
b = open(elf, "rb").read()
phoff, = struct.unpack_from("<Q", b, 0x20)
phnum, = struct.unpack_from("<H", b, 0x38)
for i in range(phnum):
    t, _, off, va, _, fs, _, _ = struct.unpack_from("<IIQQQQQQ", b, phoff + i * 56)
    if t == 1 and va <= s and e <= va + fs:
        blob = b[off + s - va: off + e - va]
        open(out, "wb").write(blob)
        print("module from %s: %d bytes, sha256 %s" % (elf.rsplit("/", 1)[-1], len(blob), hashlib.sha256(blob).hexdigest()[:8]))
        break
else:
    sys.exit("the module blob is not in a file-backed segment of " + elf)
PY
  (cd "$MOD_DIR" && "$LLVM_BIN/ld.lld" -m elf_x86_64 -r -b binary -o vk_blob.o vk.bin)
fi
if [ "$VARIANT" = 60 ]; then
  sum=$(sha256sum "$HERE/v60/vk.bin" | cut -c1-8)
  # (a module taken from a tester payload is the scrubbed copy, so its hash is not the pinned one)
  [ "$sum" = 8377191b ] || [ -n "${MODULE_FROM:-}" ] || { echo "v60/vk.bin is $sum, not the 30->60 module 8377191b"; exit 1; }
  (cd "$HERE/v60" && "$LLVM_BIN/ld.lld" -m elf_x86_64 -r -b binary -o vk_blob.o vk.bin)
  VKBIN="$HERE/v60/vk.bin"; VKO="$HERE/v60/vk_blob.o"; OUT=gta6-fg-60.elf; DEFS=-DONE_60=1
elif [ "$VARIANT" = 120 ]; then
  grep -aq 'mvfg: descriptor sets' "$M3/vk.bin" || { echo "m3b3/vk.bin is not an mvfg module: run the mvfg build first"; exit 1; }
  [ "$M3/vk_blob.o" -nt "$M3/vk.bin" ] || { echo "vk_blob.o is older than vk.bin: rebuild m3b3"; exit 1; }
  VKBIN="$M3/vk.bin"; VKO="$M3/vk_blob.o"; OUT=gta6-fg.elf; DEFS=-DONE_60=0
else
  echo "VARIANT must be 120 or 60"; exit 1
fi
# the launch hook blob must be built from the current reghook.c + reg_shared.h (run native/m2r/build.sh after editing)
want=$(python3 -I -c 'import hashlib,sys; print(hashlib.sha256(b"".join(open(p,"rb").read().replace(b"\r",b"") for p in sys.argv[1:])).hexdigest()[:16])' \
  "$M2R/reghook.c" "$M2R/reg_shared.h")
grep -q "REGHOOK_SRC_HASH \"$want\"" "$M2R/reghook_blob.h" || {
  echo "m2r/reghook_blob.h is stale (not built from the current reghook.c + reg_shared.h): run native/m2r/build.sh first"; exit 1; }
DLLO=("$M3/lossless_blob.o")
if [ "$TESTER" = 1 ]; then
  OUT="${OUT%.elf}-tester.elf"; DEFS="$DEFS -DONE_TESTER=1 -DM3B3C_EMBED_DLL=0"; DLLO=()
  # no user name in a build for others: the module copy is scrubbed (scrub.py), the result is checked below
  T="$HERE/tester-obj-$VARIANT"; mkdir -p "$T"
  python3 "$HERE/scrub.py" "$VKBIN" "$T/vk.bin" "$(whoami)"
  (cd "$T" && "$LLVM_BIN/ld.lld" -m elf_x86_64 -r -b binary -o vk_blob.o vk.bin)
  VKBIN="$T/vk.bin"; VKO="$T/vk_blob.o"
fi
if [ "$DIAG" = 1 ]; then
  OUT="${OUT%.elf}-diag.elf"; DEFS="$DEFS -DONE_DIAG=1"  # fingerprint mismatch -> warning + byte diff; write guards stay hard
fi
# CONTROL=1: a diagnostic - the launch hook and the world wait only: no display buffers of ours (NBUF=0), no late
# allocation, no module. Tells whether the game survives the hook itself and what it allocates.
if [ "${CONTROL:-0}" = 1 ]; then OUT="${OUT%.elf}-control.elf"; DEFS="$DEFS -DONE_CONTROL=1 -DNBUF=0 -DNO_LATE_ALLOC=1"; fi
rm -f "$HERE/$OUT"
"$SDK/bin/prospero-clang" -Wall -Wextra -Werror -O2 $DEFS -I"$M2R" -I"$M3" -I"$M2" -o "$HERE/$OUT" \
  "$HERE/gta6fg.c" "$HERE/part_m2inj.c" "$HERE/part_m3b3c.c" "$VKO" "${DLLO[@]}" \
  2>&1 | grep -v 'no version information' || true
test -s "$HERE/$OUT" || { echo "BUILD FAILED: $OUT"; exit 1; }
if [ "$TESTER" = 1 ]; then python3 "$HERE/scrub.py" --check "$HERE/$OUT" "$(whoami)" || { rm -f "$HERE/$OUT"; exit 1; }; fi
echo "$OUT $(sha256sum "$HERE/$OUT" | cut -c1-8) ($(wc -c < "$HERE/$OUT" | tr -d ' ') bytes); module $(sha256sum "$VKBIN" | cut -c1-8)"
