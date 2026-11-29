# ps5-mvfg

Frame generation injected into a PS5 game on a jailbroken PS5 Pro: 40 -> 120 fps with its own motion-vector frame
generation (the game's motion vectors and depth, like FSR 3 / DLSS frame generation), and 30 -> 60 with Lossless
Scaling's frame generation. Research code.

**License: GPL-3.0-or-later** (see `LICENSE`). The payload links the GPL-3.0 PS5 Vulkan driver in `driver/`
(`Copyright (C) 2026 Mihawk-99`), so the whole work is GPL-3.0. **Building: see `BUILD.md`.**

- `MVFG-DESIGN.md` - the motion-vector frame generation design; `BUILD.md` - how to build it.
- `native/one/` - the one-file payload (`build.sh`: `VARIANT=120|60`, `TESTER=1`).
- `native/m3b3/` - the in-game module (frame generation, `mvfg.comp`) and its loader `m3b3c.c`.
- `native/m2r/` - the launch-time injector; `native/m3b2/` - the loader's shared structs and in-game blobs.
- `native/tool/` - ps5-native-tool (the module link step); `native/tools/` - PC-side tools.
- `driver/` - the PS5 Vulkan driver source (GPL-3.0, Mihawk-99); `driver/prebuilt/` - its prebuilt archives (what the module links).
- `third_party/lsfg-vk/` - the Lossless Scaling frame-gen backend (GPL-3.0, third-party: lsfg-vk + Eden Emulator Project).
- `tester-package/` - the readme and scripts for testers (the payloads themselves are built, not stored).

## What is tied to the game

Built and tested against one title so far (PPSA38500). Moving to another game means finding these again:

- **The hooks' addresses** - the display-buffer registration hook and its code cave (`native/m2r/m2inj.c`), the
  flip hook (`native/m3b3/m3b3c.c`), the upscaler call the motion vectors and depth are read from
  (`native/m3b3/mvview.inc`), the world-wait stub and the code fingerprint (`native/one/gta6fg.c`,
  `native/one/fingerprint.h` from `native/tools/eboot_fingerprint.py`), and the title ID.
- **The motion-vector frame generation's calibration** (`native/m3b3/mvfg.comp`): the motion-vector convention and
  scale, the depth model (reversed-Z, near/far), and the HUD boxes (the minimap panel and compass marker: their
  places and the pixel tests that tell when they are on screen).
- **Where motion vectors exist at all:** a game without an upscaler that takes them needs another source (or the
  Lossless Scaling path, which needs only the flip hook).

Not tied to the game: the Vulkan driver (`driver/`), the Lossless Scaling port, the frame pacing and the presentation loop.

## What is tied to the firmware

Only the launch hook's memory recipe, one row per firmware in `native/m2r/fw_profiles.h`, picked at startup from
`kernel_get_fw_version()`. A firmware without a row is refused before anything is written.

| Firmware | Status |
|---|---|
| 13.00 | tested (the original values) |
| 11.60 | runs (one PS5 Pro, 40 → 120), with "PSSR off" on backports that keep PSSR; flicker and FPS drops not solved yet, so `tested = 0` |

**11.60 backports that keep PSSR** (the game check fails and the game uses PSSR's upscaler instead of the fallback
the frame generation reads): apply the **"PSSR off"** patch first. Either the PS Patch System entry in
`patches/PPSA38500.xml`, or `native/patch/pssroff.elf` (build: `bash native/patch/build.sh`): send it once before
starting the game. It stays running and patches every launch, like the VI-Patch payload. Both write `31 c0 c3` at
`eboot+0x8f67550`, which is what the 13.00 backport writes.

To add one:

1. Build the read-only probe (needs only the public ps5-payload-sdk): `bash native/m2r/build-fwprobe.sh`.
2. On the console, no PC needed: close the game, run `fwprobe.elf` from your payload manager (or
   `python tester-package/tools/send_payload.py <ip> fwprobe.elf`), launch the game when the notification says so,
   and wait for the `fwprobe: done` notification (~2 min). It writes nothing into the game. It reports the firmware,
   the game check, the allocator slot at the hook's arm moment, and where the memory functions are, in
   `/data/gta6-fwprobe-<date>-<time>.txt` (one per run; `/data/gta6-fwprobe.txt` = the latest).
3. Run it a second time: it ends with a row for `fw_profiles.h`, and sets the allocator fallback only if both runs
   saw the same address (otherwise `0`, always safe).
4. If the game check fails (a different backport), the probe saves the checked bytes to
   `/data/gta6-fwprobe-regions.txt`. `native/tools/fp_solve.c` finds the patch that makes them match `FP_HASH`, and a
   match proves everything else is identical (that is how "PSSR off" was found). Apply it, then probe again for
   PASS and the fallback upscaler.
5. Paste the row (`tested = 0`), run a session, then set `tested = 1`.

Check the table and the hook with the host test (gcc or clang, no console needed):

```
bash native/m2r/tests/run_hook_fw_test.sh
```

It runs the original `reghook.c` (from the repo's first commit) and the current one against a simulated game and
requires the 13.00 behaviour to stay byte-identical.

Not included: Lossless.dll (a paid app - each user needs their own copy), builds, frame captures, working notes.
