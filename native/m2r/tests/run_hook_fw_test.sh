#!/bin/bash
# Host test of the firmware profiles + the reghook against the original (git HEAD) reghook. Needs gcc or clang.
#   bash native/m2r/tests/run_hook_fw_test.sh [git-ref-of-the-original]   (default: the repo's first commit)
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
M2R="$(cd "$HERE/.." && pwd)"
REPO="$(git -C "$M2R" rev-parse --show-toplevel)"
REF=${1:-$(git -C "$REPO" rev-list --max-parents=0 HEAD | tail -1)}
CC=${CC:-cc}
B=$(mktemp -d); trap 'rm -rf "$B"' EXIT
# sp() reads the movabs immediate the payload patches; on the host point it at the test's g_shared instead
seam() {
  python3 -I -c '
import sys
s = open(sys.argv[1]).read()
old = "__asm__ volatile(\"movabsq $0x5a5a4d52425a5a5a, %0\" : \"=r\"(p)); /* REG_PLACEHOLDER */"
assert s.count(old) == 1, "sp() placeholder line not found in " + sys.argv[1]
s = s.replace(old, "extern struct reg_shared *g_shared; p = (uint64_t)(uintptr_t)g_shared;")
open(sys.argv[2], "w").write(s)' "$1" "$2"
}
git -C "$REPO" show "$REF:native/m2r/reghook.c" > "$B/reghook_orig.c"
seam "$B/reghook_orig.c" "$B/old.c"
seam "$M2R/reghook.c" "$B/new.c"
F="-O2 -fPIC -ffreestanding -fno-builtin -fno-stack-protector -mno-red-zone -mgeneral-regs-only -Wall -Wextra -Werror"
# the original's constants that reg_shared.h no longer has (the 13.60 placement replaced them)
$CC $F -I"$M2R" -DGAME_BIG_REQ='INT64_C(0x185c00000)' -DGAME_TOP_BLOCK='INT64_C(0x34c200000)' \
  -Dreg_entry=old_reg_entry -Dhook2=old_hook2 -c "$B/old.c" -o "$B/old.o"
$CC $F -I"$M2R" -Dreg_entry=new_reg_entry -Dhook2=new_hook2 -c "$B/new.c" -o "$B/new.o"
$CC -O1 -Wall -Wextra -Werror -I"$M2R" -o "$B/t" "$HERE/hook_fw_test.c" "$B/old.o" "$B/new.o"
echo "original reghook.c: $REF"
"$B/t"
