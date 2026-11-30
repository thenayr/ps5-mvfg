#!/bin/bash
# Build the two code blobs for M3b-2a into C headers (threadblob_blob.h, markerblob_blob.h).
# These are plain position-independent code blobs (no relocations, no RIP-relative). Run from WSL.
#   bash build-blobs.sh
set -euo pipefail
LLVM_BIN=${LLVM_BIN:-$HOME/rps5/toolchain/LLVM-22.1.8-Linux-X64/bin}
export PATH=$LLVM_BIN:$PATH
export LD_LIBRARY_PATH=$HOME/rps5/shimlib:${LD_LIBRARY_PATH:-}
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
B=/tmp/gta6-m3b2; rm -rf "$B"; mkdir -p "$B"

blob() { # <src.c> <ld> <array-name> <placeholder-hex-le-or-none> <out.h>
  local src=$1 ld=$2 name=$3 ph=$4 out=$5
  "$LLVM_BIN/clang" --target=x86_64-unknown-none-elf -O2 -fPIC -ffreestanding -fno-builtin -fno-stack-protector \
    -fno-jump-tables -mno-red-zone -mgeneral-regs-only -fno-asynchronous-unwind-tables -fno-unwind-tables \
    -I"$HERE" -c "$HERE/$src" -o "$B/$name.o"
  "$LLVM_BIN/ld.lld" -T "$HERE/$ld" --no-pie -o "$B/$name.elf" "$B/$name.o" 2>&1 | grep -v 'no version information\|cannot find entry' || true
  "$LLVM_BIN/llvm-objcopy" -O binary --only-section=.text "$B/$name.elf" "$B/$name.bin"
  if "$LLVM_BIN/llvm-readelf" -r "$B/$name.o" 2>/dev/null | grep -E 'R_X86'; then echo "FAIL: $name has relocations"; exit 1; fi
  if "$LLVM_BIN/llvm-objdump" -d "$B/$name.elf" | grep -q '(%rip)'; then echo "FAIL: $name RIP-relative"; exit 1; fi
  python3 - "$B/$name.bin" "$HERE/$out" "$name" "$ph" <<'EOF'
import sys
data = open(sys.argv[1], 'rb').read(); out = sys.argv[2]; name = sys.argv[3]; ph = sys.argv[4]
if ph != "none":
    need = int(ph, 16).to_bytes(8, 'little')
    assert data.count(need) == 1, f"{name}: placeholder occurs {data.count(need)} times"
with open(out, 'w') as f:
    f.write("/* generated */\n#pragma once\n")
    f.write(f"static const unsigned int {name}_len = {len(data)};\nstatic const unsigned char {name}[] = {{\n")
    for i in range(0, len(data), 16):
        f.write("  " + ", ".join(f"0x{x:02x}" for x in data[i:i+16]) + ",\n")
    f.write("};\n")
print(f"{name}: {len(data)} bytes -> {out}")
EOF
}

blob threadblob.c threadblob.ld threadblob_blob 0x5a5a4132425a5a5a threadblob_blob.h
# the two parts go to two places (m2r/reg_shared.h): the SetFlip hook must end by TB_SF_MAX, the thread part start at
# TB_THREAD_OFF, and m3b3c writes only those two pieces (the gap between them is another mod's code)
python3 - "$B/threadblob_blob.elf" "$B/threadblob_blob.bin" "$HERE/../m2r/reg_shared.h" "$LLVM_BIN/llvm-nm" <<'EOF'
import os, re, subprocess, sys
elf, binf, hdr, nm = sys.argv[1:5]
h = open(hdr).read()
v = {k: int(re.search(r"#define %s (0x[0-9A-Fa-f]+)u" % k, h).group(1), 16)
     for k in ("LAYOUT_CODE_A", "LAYOUT_CODE_A_END", "LAYOUT_CODE_B", "ONE_VA_STUB", "REG_BLOB_MAX")}
tb = v["LAYOUT_CODE_A"] + v["REG_BLOB_MAX"]
sf_max, thread_off = v["LAYOUT_CODE_A_END"] - tb, v["LAYOUT_CODE_B"] - tb
lines = subprocess.run([nm, "-S", "--defined-only", elf], capture_output=True, text=True).stdout.splitlines()
sym = {p[3]: (int(p[0], 16), int(p[1], 16)) for p in (l.split() for l in lines) if len(p) == 4}
assert sym["a_thread"][0] == thread_off, f"a_thread at {sym['a_thread'][0]:#x}, want {thread_off:#x}"
sf_end = sum(sym["a_sf"])
assert sym["a_sf"][0] == 0 and sf_end <= sf_max, f"a_sf ends at {sf_end:#x}, over {sf_max:#x}"
end = os.path.getsize(binf)
assert tb + end <= v["ONE_VA_STUB"], f"thread part ends at {tb + end:#x}, past the world-wait stub {v['ONE_VA_STUB']:#x}"
print(f"threadblob: SetFlip hook ends {sf_end:#x} (max {sf_max:#x}), thread part {thread_off:#x}..{end:#x}")
EOF
blob markerblob.c markerblob.ld markerblob_blob none markerblob_blob.h
echo "blobs built: threadblob_blob.h, markerblob_blob.h"
