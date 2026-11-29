# Building ps5-mvfg

This is research code for a jailbroken PS5. There is no one-command build: the payload links a PS5 Vulkan driver
(included here) and is compiled with a PS5 payload SDK and LLVM toolchain that you must supply yourself. This file
lists every piece, what is in the repo, and the build order.

## License

The PS5 Vulkan driver in `driver/` is **GPL-3.0-or-later**, `Copyright (C) 2026 Mihawk-99`. Because the payload
links it, the combined work is GPL-3.0 as well; the repo ships under **GPL-3.0-or-later** (see `LICENSE`). Keep the
per-file `Copyright` / `SPDX-License-Identifier` headers intact in anything you redistribute.

## What is in the repo

| Part | Where | Notes |
|---|---|---|
| The payload (launch hook, loader, module) | `native/` | the code this project is about |
| PS5 Vulkan driver — source | `driver/*.c`, `driver/*.h`, `driver/Makefile` | 27 files, GPL-3.0 (Mihawk-99). A Mesa-derived Vulkan driver |
| PS5 Vulkan driver — prebuilt archives | `driver/prebuilt/lib/*.a`, `.../mesa-util/*.o` | ~46 MB; what the module links. Build from `driver/` on firmware 13.00 |
| LSFG frame-gen backend | `third_party/lsfg-vk/` | GPL-3.0, **third-party** (lsfg-vk + Eden Emulator Project), not this project's code |
| VKLoader + VMA | `native/m3b3/vkloader/` | the Vulkan loader shim and AMD VMA (MIT) |
| ps5-native-tool source | `native/tool/` | the module's SCE link step |

The `mesa-util` objects (`u_thread.o`, `anon_file.o`, `os_file.o`) are compiled from **Mesa** (MIT); the driver is
derived from Mesa.

## What you must supply

None of these are ours to redistribute — get them from their own sources and point the build at them:

1. **A PS5 payload SDK + LLVM 22**, for the payload (`native/one/build.sh`). It expects
   `PS5_PAYLOAD_SDK=$HOME/rps5/toolchain/ps5-payload-sdk` and `LLVM_BIN=$HOME/rps5/toolchain/LLVM-22.1.8-Linux-X64/bin`
   (override both).
2. **The module toolchain**, for `native/m3b3/build-m3b3c.sh`: a prospero `clang++`/`ld.lld`/`llvm-objcopy` (the
   scripts default to the `-18` toolchain and `sdk285`; override `CC`, `LLD`, `OBJCOPY`, `PS5_PAYLOAD_SDK`).
3. **Vulkan headers** (Khronos) at `VULKAN_INC` (default `$HOME/build-328/3rdparty/vulkan/include`). VKLoader + VMA
   (AMD, MIT) are in the repo (`native/m3b3/vkloader/`), staged by `native/m3b3/setup.sh`.
4. **Lossless Scaling 3.2.2.0** — your own `Lossless.dll`, for the module's shaders. Put it at the repo root (the
   module build reads `$LOSSLESS_DLL`, default `<repo>/Lossless.dll`). It is a paid app; it is never committed.

The **LSFG backend sources** are now in the repo (`third_party/lsfg-vk/`, GPL-3.0, third-party); `setup.sh` uses
them automatically unless you override `LSFG_REF`.

## Build order

```bash
# 0. the SCE link tool (needs clang++ with C++20)
clang++ -O2 -std=c++20 native/tool/*.cpp -lz -o /tmp/g6mod/ps5-native-tool

# 1. the in-game module (links driver/prebuilt by default; set VK to use your own driver build)
G6_MULTIGEN=1 G6_INLINE=1 G6_MVFG=1 bash native/m3b3/build-m3b3c.sh

# 2. the one-file payload (VARIANT=120 or 60; add TESTER=1 and/or DIAG=1 as needed)
VARIANT=120 bash native/one/build.sh
```

The module build (`build-m3b3c.sh` → `setup.sh` → `build-lsfg.sh`) links the driver from `$VK`. By default `$VK` is
the owner's local `~/drv-203/ps5vk-133r57b-dbg` if present, otherwise this repo's `driver/prebuilt`. Set `VK` to
point at a driver you built yourself.

## Building on macOS (Apple silicon)

Tested with Homebrew `llvm`/`lld` 23, `vulkan-headers` 1.4 and the ps5-payload-sdk built for macOS. Point a directory
(here `/tmp/g6bin`) at symlinks for `ld.lld` (Homebrew `lld`) and `llvm-config`, `llvm-objcopy`, `llvm-readelf`,
`llvm-objdump`, `clang` (Homebrew `llvm`). `VULKAN_INC` must contain `vulkan/`, `vk_video/` and VMA's
`vk_mem_alloc.h`.

```bash
export PS5_PAYLOAD_SDK=$HOME/opt/ps5-payload-sdk LLVM_BIN=/tmp/g6bin LLVM_CONFIG=/tmp/g6bin/llvm-config \
  NAT=/path/to/PS5_Vulkan PS5_CLANG=/opt/homebrew/opt/llvm/bin/clang LLD=/opt/homebrew/bin/ld.lld \
  OBJCOPY=/opt/homebrew/opt/llvm/bin/llvm-objcopy VULKAN_INC=/path/to/vulkan-include \
  LOSSLESS_DLL=/path/to/Lossless.dll G6_MULTIGEN=1 G6_INLINE=1 G6_MVFG=1
bash native/m2r/build.sh            # the registration-hook blob (reghook_blob.h), after any m2r/reg_shared.h change
bash native/m3b3/build-m3b3c.sh && VARIANT=120 bash native/one/build.sh
```

`native/m3b3/ehframe.ld` and `native/m3b3/fp_ieee.c` are the two pieces ld.lld 23 needs that the Linux toolchain
supplied implicitly.

## Firmware 13.60 (native, no backport)

The payload makes, with the game stopped at launch and only after the fingerprint check, the changes 13.60 needs
(`native/one/checks.inc`); nothing has to be patched on disk:

- **PSSR off:** the PSSR availability stub returns 0 *and* the game's cached answer (`FP_PSSR_FLAG_VA`) is cleared.
  On 13.60 the game has already asked by the time any patch lands, so a patch-system XML alone leaves it on PSSR
  (upscaler mode 5) and the fallback upscaler the frame generation hooks is never called.
- **TileHeap shrink:** all 10 size immediates drop by `TILEHEAP_SHRINK` (6236 → 4700 MiB; the most seen in use was
  4.2 GiB). The game first-fits ~13.4 of its 13.65 GiB of direct memory, so this is where the frame generation's
  4 display buffers, module region and ~1.25 GiB pool (stacked at the top, `native/m2r/reghook.c`) come from. GTA
  allocates more after boot: leaving it 130 MiB or less stalls it at a black screen, hence `TOP_MARGIN` 256 MiB.
- **Second registration:** the game registers its display buffers twice; the hook appends ours to both.

Leave ps-patch-system's 40 FPS patch on and its code-cave patches off (they share the cave the payload uses).

## Rebuilding the driver

`driver/` is the full driver source. Compiling it into the archives needs its own tree (Mesa build system, the PS5
graphics compiler, SDK bits) which is large and not included; the prebuilt archives in `driver/prebuilt/` are there
so you can link the payload without that. If you want to rebuild the driver, start from `driver/Makefile` and the
Mesa-derived layout.

## Not included (and why)

- **The SDK / toolchain / Vulkan headers**: third-party or SDK material, not ours to ship.
- **`Lossless.dll`**: a paid app.
- **The full driver build tree** (~11 GB) and frame captures: too large and not needed to link the payload.
