# source this: the local toolchain for the module build (toolchain/setup.sh prepares it; see BUILD.md).
# PS5SX2 must point at a checkout of the PS5SX2 repository: its ps5/proto/native/tooling (compiler wrapper, app_crt,
# ps5-pie.ld), ps5/coreorbis/orbis-shims/ehframe.ld and 3rdparty/vulkan/include are used as they are.
TC="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd)"
: "${PS5SX2:?set PS5SX2 to a checkout of the PS5SX2 repository}"
export PS5_PAYLOAD_SDK="$TC/sdk285"          # the module's SDK (v0.42 + the AGC link stubs)
export PS5_CLANG="$(command -v clang)"
export LLD="$(command -v ld.lld)" OBJCOPY="$(command -v llvm-objcopy)"
export LLVM_BIN="$(dirname "$(command -v ld.lld)")"
export TOOL="$TC/bin/ps5-native-tool"
export NAT="$PS5SX2/ps5/proto/native" HERE_ORBIS="$PS5SX2/ps5/coreorbis"
export VULKAN_INC="$PS5SX2/3rdparty/vulkan/include"
export VK="$TC/../driver/prebuilt"
# lld newer than 18 keeps undefined weak symbols as imports; the module needs them resolved to 0 (build-lsfg.sh)
export LLD_EXTRA='-z nodynamic-undefined-weak'
