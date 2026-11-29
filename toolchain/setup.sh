#!/bin/bash
# Fetch and prepare the local toolchain under toolchain/ (everything it downloads or builds is git-ignored):
#   ps5-payload-sdk/   ps5-payload-dev SDK v0.50 - the loader payload (native/one/build.sh)
#   sdk285/            ps5-payload-dev SDK v0.42 + link stubs for libSceAgc / libSceAgcDriver - the module
#   bin/ps5-native-tool  the module's SCE link step (native/tool)
# Needs: curl, unzip, clang/clang++ (the x86_64-sie-ps5 target), ld.lld. Safe to run again.
set -euo pipefail
TC="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REL=https://github.com/ps5-payload-dev/sdk/releases/download
fetch() { # <version> <dir>
  [ -d "$TC/$2" ] && return 0
  mkdir -p "$TC/dl" "$TC/tmp-$2"
  curl -fsSL -o "$TC/dl/sdk-$1.zip" "$REL/$1/ps5-payload-sdk.zip"
  unzip -q "$TC/dl/sdk-$1.zip" -d "$TC/tmp-$2"
  mv "$TC/tmp-$2/ps5-payload-sdk" "$TC/$2"
  rmdir "$TC/tmp-$2"
}
fetch v0.50 ps5-payload-sdk
fetch v0.42 sdk285
# link stubs: the SDK has none for the two AGC libraries. They carry only the export names and the SONAME the SCE
# link step reads (toolchain/stubs/*.txt: what the driver archives and the module import); never deployed.
for lib in libSceAgc libSceAgcDriver; do
  src="$(mktemp --suffix=.c)"
  sed 's/.*/void &(void){}/' "$TC/stubs/$lib.txt" > "$src"
  clang -shared -nostdlib -fPIC -Wl,-soname,$lib.sprx -Wl,--hash-style=both -o "$TC/sdk285/target/lib/$lib.so" "$src"
  rm -f "$src"
done
mkdir -p "$TC/bin"
clang++ -O2 -std=c++20 "$TC"/../native/tool/*.cpp -lz -o "$TC/bin/ps5-native-tool"
echo "toolchain ready: $TC (source toolchain/env.sh, or run toolchain/build-all.sh)"
