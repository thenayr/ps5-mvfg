#!/bin/bash
# Build pssroff.elf (the "PSSR off" patch as a resident payload). Needs only the public ps5-payload-sdk.
#   PS5_PAYLOAD_SDK=<installed sdk> bash native/patch/build.sh
set -euo pipefail
SDK=${PS5_PAYLOAD_SDK:-$HOME/rps5/toolchain/ps5-payload-sdk}
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
[ -x "$SDK/bin/prospero-clang" ] || { echo "no ps5-payload-sdk at $SDK (set PS5_PAYLOAD_SDK)"; exit 1; }
rm -f "$HERE/pssroff.elf"
"$SDK/bin/prospero-clang" -Wall -Wextra -Werror -O2 -o "$HERE/pssroff.elf" "$HERE/pssroff.c"
test -s "$HERE/pssroff.elf" || { echo "BUILD FAILED: pssroff.elf"; exit 1; }
echo "pssroff.elf $(sha256sum "$HERE/pssroff.elf" | cut -c1-8) ($(stat -c %s "$HERE/pssroff.elf") bytes)"
