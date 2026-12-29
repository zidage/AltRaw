<!-- Copyright 2026 Yurun Zi -->
<!-- SPDX-License-Identifier: Apache-2.0 -->

# Simulate memory for a full-resolution export

The C++ CI job publishes `export-memory.csv` in the `export-memory` artifact.
Each row describes one simulated export from a cold start. Use the results to compare
edits and memory limits. They do not certify a GPU or predict the time for an export.

## Run the test

Use a configured test build with the Film Print resources. For example, on macOS run

```sh
cmake --build build/macos-debug --target ExportMemoryTest --parallel 1
mkdir -p build/tmp/export_memory
ALTRAW_EXPORT_MEMORY_CSV="$PWD/build/tmp/export_memory/export-memory.csv" \
  ctest --test-dir build/macos-debug -j 1 --no-tests=error --output-on-failure -R '^ExportMemoryTest[.]'
```

The CSV path is optional. The tests use the graph compiler, the memory manager and the
placement planner. Each successful placement must replay all reads, returns and restores
within both budgets. No test starts a device, loads a model or allocates a full image.

## Inputs

- Use a full-area RGGB Bayer sensor. Basic uses the default edit with LMMSE and ALDRT.
  Mixer adds two nested Mixers, exposure, a radial mask and sharpening. FilmMixer also
  selects Film Print (5207 and 2383) and output sharpening.
- Compare Rec. 709 with gamma 2.2, Display P3 with the sRGB transfer function and
  Rec. 2020 with PQ at 1000 nits. Film Print accepts only Rec. 709 SDR.
  Each export requests a full-size host image. ExportService resizes after rendering.
  The estimate ends at readback. It excludes file decoding, resizing and encoding allocations.
- A nonzero tile selects the DirectML model in place of LMMSE. The test fixes the tile
  size to compare the same session across devices. The planner must fit the full provider
  allocation during inference. The released case changes only its lifetime after assembly.
  It models the potential benefit of releasing the session. It does not change the application.
- Simulate separate device and mapped heaps. Align images to 64 KiB, buffers to 256 bytes
  and mask rows to four bytes for transfer. Only movable scene buffers and R8 masks can
  move to host memory. A separate test checks that unified memory gains no capacity from swap.

## Read a row

Assume the driver offers 7/8 of installed VRAM and half of physical RAM is available.
The memory manager applies its standard 512 MiB reserve to each budget once.
`normal_auto` uses automatic swap, currently the smaller of 4 GiB and 1/8 of physical RAM.
For `reduced_auto`, remove another 5% of installed VRAM (at least 256 MiB) and 512 MiB of
available RAM. These are sensitivity assumptions. The [previous measurements](../roadmap/altraw/edit/render_memory_plan.md#rm9-completion-record-2026-12-25)
cover only a few devices and small exports. They cannot establish a worst-case error.

When the planner needs swap, the test sets the cap to zero to ask for a transfer
schedule with a low peak. A larger cap can favor fewer transfers at a higher peak.
The test checks the proposed size with the same reduced budgets. If that fails on
RAM, it also checks a cap of half the physical RAM. The manager still limits all
allocations to available RAM. Values in MiB round up.

- `Fits` needs no swap for this case. A zero in the suggested column does not advise
  disabling automatic swap for other images.
- `UsesSwap` gives one feasible peak. Add 25% and round up to 256 MiB for the suggested
  cap. `reduced_result` and the peak columns describe the replay with this cap.
  The cap permits growth without reserving that amount of RAM. Host peak already
  includes concurrent swap.
- `DeviceLimit`, `HostLimit` and `SwapLimit` leave the setting blank. Inspect the failed
  stage. A deficit applies to that event only. It does not specify a sufficient upgrade.
  Increasing swap cannot help if the required device data or normal host data cannot fit.

Keep automatic swap when it already covers the suggested cap. Check available RAM and
the actual adapter budget on the target machine. Driver allocation sizes, provider
residency, other applications and changes during execution can differ from this model.

## Examples with reduced budgets

These rows use FilmMixer and Rec. 709. Each number is a verified cap in MiB with
the extra margin. A dash means that the planner reported a device limit. The
released column keeps the 1536 tile for inference and releases the session after it.

| Sensor | VRAM / RAM (GiB) | AI off | 1536 retained | 1024 retained | 1536 released |
| --- | ---: | ---: | ---: | ---: | ---: |
| 6000 × 4000 | 4 / 16 | — | — | — | 1024 |
| 6000 × 4000 | 6 / 16 | 0 | — | 0 | 0 |
| 8256 × 5504 | 8 / 16 | 1792 | — | 1792 | 1024 |
| 9504 × 6336 | 10 / 24 | 2304 | — | 2304 | 1280 |
| 9504 × 6336 | 12 / 32 | 0 | 2304 | 0 | 0 |
| 11648 × 8736 | 16 / 32 | — | — | 4096 | 4096 |

At 8256 × 5504 with 8 GiB VRAM and 8 GiB RAM, automatic swap allows 1024 MiB.
With AI off, 1792 MiB works. With AI on, normal host allocations exceed the reduced
RAM budget even after model release. A higher swap cap cannot remove that limit.
