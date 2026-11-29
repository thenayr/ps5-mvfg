#!/bin/bash
# Build fwprobe.elf, the read-only firmware probe (fwprobe.c). Needs only the public ps5-payload-sdk
# (github.com/ps5-payload-dev/sdk) - not the private module sources the frame generation itself needs.
#   PS5_PAYLOAD_SDK=<installed sdk> bash native/m2r/build-fwprobe.sh
set -euo pipefail
SDK=${PS5_PAYLOAD_SDK:-$HOME/rps5/toolchain/ps5-payload-sdk}
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
[ -x "$SDK/bin/prospero-clang" ] || { echo "no ps5-payload-sdk at $SDK (set PS5_PAYLOAD_SDK)"; exit 1; }
rm -f "$HERE/fwprobe.elf"
"$SDK/bin/prospero-clang" -Wall -Wextra -Werror -O2 -I"$HERE" -I"$HERE/../one" -o "$HERE/fwprobe.elf" "$HERE/fwprobe.c"
test -s "$HERE/fwprobe.elf" || { echo "BUILD FAILED: fwprobe.elf"; exit 1; }
echo "fwprobe.elf $(sha256sum "$HERE/fwprobe.elf" | cut -c1-8) ($(stat -c %s "$HERE/fwprobe.elf") bytes)"
