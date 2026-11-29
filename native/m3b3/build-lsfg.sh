#!/bin/bash
# M3c: build the LSFG bring-up module (lsfg_test.cpp + Lossless Scaling frame-gen sources + VMA + the driver).
# ORBIS_VULKAN makes the LSFG sources use our VKLoader (function pointers) instead of static vk* prototypes.
set -euo pipefail
export PS5_PAYLOAD_SDK=${PS5_PAYLOAD_SDK:-$HOME/ps5sx2-build/deps/sdk285}
SDK=$PS5_PAYLOAD_SDK
NAT=${NAT:-$HOME/ps2wt/leave192/ps5/proto/native}
HERE_ORBIS=${HERE_ORBIS:-$HOME/ps2wt/leave192/ps5/coreorbis}
# EHFRAME_LD: PS5SX2's orbis-shims copy if HERE_ORBIS has it, else this directory's (same script)
if [ -z "${EHFRAME_LD:-}" ]; then
  if [ -f "$HERE_ORBIS/orbis-shims/ehframe.ld" ]; then EHFRAME_LD="$HERE_ORBIS/orbis-shims/ehframe.ld"
  else EHFRAME_LD="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/ehframe.ld"; fi
fi
CC="$NAT/tooling/prospero-clang18"
LLD=${LLD:-ld.lld-18}
OBJCOPY=${OBJCOPY:-llvm-objcopy-18}
TOOL=${TOOL:-/tmp/g6mod/ps5-native-tool}
# the driver archives: the owner's locally built drv-203 if present, else the repo's vendored copy (driver/prebuilt).
# Override VK to point at your own build. (BUILD.md)
VK_REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)/driver/prebuilt"
if [ -z "${VK:-}" ]; then
  if [ -d "$HOME/drv-203/ps5vk-133r57b-dbg/lib" ]; then VK="$HOME/drv-203/ps5vk-133r57b-dbg"; else VK="$VK_REPO"; fi
fi
VULKAN_INC=${VULKAN_INC:-$HOME/build-328/3rdparty/vulkan/include}
LSFG_DIR=/tmp/lsfg-src
HERE="/tmp"
MAP="/tmp/g6-module.map"
O=/tmp/g6mod/lsfg; rm -rf "$O"; mkdir -p "$O"

CFLAGS="-std=c++20 -O2 -march=znver2 -msse4.1 -mavx2 -mno-vzeroupper -fno-exceptions -fPIC -fvisibility=hidden \
  -ffunction-sections -fdata-sections -DORBIS_VULKAN -I$VULKAN_INC -I$LSFG_DIR -I$HERE/vkloader"

echo "=== compile LSFG sources ==="
for f in lossless_dll lsfg_alpha lsfg_backend lsfg_beta lsfg_chain lsfg_common lsfg_delta lsfg_gamma \
         lsfg_generate lsfg_mipmaps lsfg_shaders lsfg_translate lsfg_vk; do
  sh "$CC" $CFLAGS -c "$LSFG_DIR/$f.cpp" -o "$O/$f.o" 2>&1 | grep -v 'no version' || true
done

echo "=== compile VKLoader + VMA ==="
sh "$CC" $CFLAGS -c "$HERE/vkloader/VKLoader.cpp" -o "$O/VKLoader.o" 2>&1 | grep -v 'no version' || true
sh "$CC" $CFLAGS -c "$HERE/vkloader/vk_mem_alloc.cpp" -o "$O/vk_mem_alloc.o" 2>&1 | grep -v 'no version' || true

echo "=== compile the module ==="
sh "$CC" $CFLAGS -c "$HERE/lsfg_test.cpp" -o "$O/lsfg_test.o" 2>&1 | grep -v 'no version' || true

echo "=== compile the allocator override (large allocs -> direct memory) ==="
sh "$CC" $CFLAGS -c "$HERE/heap.cpp" -o "$O/heap.o" 2>&1 | grep -v 'no version' || true

echo "=== compile the process-global emutls replacement (per-thread pthread keys are broken in the title) ==="
sh "$CC" $CFLAGS -c "$HERE/emutls_simple.cpp" -o "$O/emutls_simple.o" 2>&1 | grep -v 'no version' || true

echo "=== compile app_crt + app_cpp_runtime (full C++ runtime init) ==="
sh "$CC" $CFLAGS -c "$NAT/tooling/native/app_crt.cpp" -o "$O/app_crt.o" 2>&1 | grep -v 'no version' || true
sh "$CC" $CFLAGS -c "$NAT/tooling/native/app_cpp_runtime.cpp" -o "$O/app_cpp_runtime.o" 2>&1 | grep -v 'no version' || true
# ps5_fp_ieee (weak) for SDKs without it: PS5_Vulkan's newer app_crt.cpp references it
sh "$CC" -O2 -fPIC -c "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/fp_ieee.c" -o "$O/fp_ieee.o" 2>&1 | grep -v 'no version' || true

echo "=== pie link ==="
# the driver's vkGetInstanceProcAddr (a function) collides with our VKLoader's function pointer of the same name;
# rename it in a copy of the archive, exactly as link-vk.sh does (the loader calls vk_icdGetInstanceProcAddr instead).
mkdir -p "$O/driver"
cp "$VK/lib/libps5vk.ps5.a" "$O/driver/libps5vk.ps5.a"
"$OBJCOPY" --redefine-sym vkGetInstanceProcAddr=ps5vk_driver_vkGetInstanceProcAddr "$O/driver/libps5vk.ps5.a"

# STUB_DIR: the import stubs (default the SDK's); EXTRA_LIBS: more inputs for the pie link (e.g. libps5platform.a
# when the tooling's app_crt calls ps5_fp_ieee). Both for building against an SDK without the AGC stubs.
STUB_DIR=${STUB_DIR:-$SDK/target/lib}
STUBS=$(find "$STUB_DIR" -maxdepth 1 -name '*.so' ! -name 'libScePosixForWebKit.so' ! -name 'libSceGLSlimVSH.so' | sort)
# shellcheck disable=SC2086
# LLD_EXTRA: newer lld (>= 19) keeps undefined weak symbols as dynamic imports; the module needs lld 18's behaviour
# (they resolve to 0): pass LLD_EXTRA='-z nodynamic-undefined-weak' there.
"$LLD" -m elf_x86_64 -pie ${LLD_EXTRA:-} -z max-page-size=0x4000 -mllvm -emulated-tls --hash-style=gnu \
  -T "$NAT/tooling/native/ps5-pie.ld" -T "$EHFRAME_LD" --eh-frame-hdr \
  --version-script "$MAP" -e module_start --no-dynamic-linker \
  -o "$O/llvm-pie.elf" \
  "$O/emutls_simple.o" "$O/lsfg_test.o" "$O/heap.o" "$O/VKLoader.o" "$O/vk_mem_alloc.o" "$O/app_crt.o" "$O/app_cpp_runtime.o" \
  "$O/fp_ieee.o" \
  "$O"/lossless_dll.o "$O"/lsfg_alpha.o "$O"/lsfg_backend.o "$O"/lsfg_beta.o "$O"/lsfg_chain.o \
  "$O"/lsfg_common.o "$O"/lsfg_delta.o "$O"/lsfg_gamma.o "$O"/lsfg_generate.o "$O"/lsfg_mipmaps.o \
  "$O"/lsfg_shaders.o "$O"/lsfg_translate.o "$O"/lsfg_vk.o \
  "$VK/lib/mesa-util/u_thread.o" "$VK/lib/mesa-util/anon_file.o" "$VK/lib/mesa-util/os_file.o" \
  --whole-archive \
  "$O/driver/libps5vk.ps5.a" "$VK/lib/libvk_runtime.ps5.a" \
  "$VK/lib/libpsbc_driver.ps5.a" "$VK/lib/libpsbc_support.ps5.a" \
  --no-whole-archive \
  --as-needed $STUBS -L "$SDK/target/lib" \
  "$SDK/target/lib/libc++.a" "$SDK/target/lib/libc++abi.a" \
  "$SDK/target/lib/libunwind.a" ${EXTRA_LIBS:-} "$SDK/target/lib/libc.a" -lpthread

echo "=== native link ==="
"$TOOL" link --in "$O/llvm-pie.elf" --out "$O/mod-native.elf" \
  --stub-dir "$STUB_DIR" --module-sdk 0x02000009 --companion-sdk 0x08050001 --file-name "lsfg_test.prx"

echo "=== built $O/mod-native.elf ==="
ls -la "$O/mod-native.elf"
