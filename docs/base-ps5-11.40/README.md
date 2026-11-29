# Base PS5 on firmware 11.40 — MVFG test results

Tested on a base PS5 running firmware 11.40 with game build PPSA38500 01.002.001. The game rendered at 2560 × 1440, and the frame-generation session detected a 59.96 Hz display mode.

In one 156.2-second run, the module reported 29.2 real frames per second, 28.9 generated frames per second and 4,514 successful generated frames. That confirms the generation loop ran on this setup. The rates come from module telemetry, and display output was not independently measured. The in-game FPS readout remained unchanged during the test.

## Image quality

Visible artifacts persisted with VRR disabled and disappeared when generated frames were hidden. This points to the generated-frame path and leaves the specific cause open. A five-frame capture contained two generated/real pairs. The initial decoded comparison reported that pair 5354 matched, while roughly 15% of pixels in pair 5352 differed by more than 60 levels. The sample is small and the differences alone do not identify the artifact.

## Validation status

An earlier session initialized successfully but recorded no game frames entering the generation loop. The later run establishes that generation can engage on this configuration. Repeatability across launches, display-side cadence and image quality still need validation before calling this configuration ready.

### Captured frames

![Sequence 5352, real frame on the left and generated frame on the right](frame-5352.png)

I saw the artifact disappear when I hid generated frames. This pair shows both outputs from the same sequence.
