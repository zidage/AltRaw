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
  Serial adds eight exposure Grades in sequence. SerialSharp also applies output sharpening.
  Parallel combines two exposure branches. Mixer uses two nested Mixers, exposure, a radial
  mask and sharpening on one branch. FilmMixer also selects Film Print and output sharpening.
  Film and FilmSharp isolate Film Print without Mixers, with output sharpening only in
  FilmSharp. All Film Print cases use 5207 and 2383.
- Compare Rec. 709 with gamma 2.2, Display P3 with the sRGB transfer function and
  Rec. 2020 with PQ at 1000 nits. Film Print accepts only Rec. 709 SDR.
  Each export requests a full-size host image. ExportService resizes after rendering.
  The estimate ends at readback. It excludes file decoding, resizing and encoding allocations.
- A nonzero tile selects the DirectML model in place of LMMSE. The test fixes the tile
  size to compare the same session across devices. The planner must fit the full provider
  allocation during inference. Only the session lifetime after assembly changes.
- Simulate separate device and mapped heaps. Align images to 64 KiB, buffers to 256 bytes
  and mask rows to four bytes for transfer. Only movable scene buffers and R8 masks can
  move to host memory. A separate test checks that unified memory gains no capacity from swap.

## Compare session lifetimes

Filter `session` to `adaptive` for AI Denoise or `off` for other exports. Compare rows with
the same sensor, document, output, tile, VRAM and RAM. The other rows are controls.

- `retained` includes the model in the budget for the entire render. This reproduces
  the previous placement decision for a first export with no idle Vulkan blocks.
  The old path could release the model after reservation, too late to change that decision.
- `released` always returns the model after assembly. This control uses 1536 tiles.
- `adaptive` uses the same release decision as the renderer. Keep the session if the
  frame fits without returning idle blocks or moving pixels. Under pressure, return
  the session and idle blocks, inspect the heaps again and plan once more before
  reserving the frame. Missing allocation requirements still stop the render.
  `reduced_auto_session` records the decision for automatic swap under reduced budgets.

The simulation replays the whole export to include the inference peak. The renderer
only replans the work after inference. It uses the new heap readings, so a delay in
driver accounting can leave less room than the simulation predicts.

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

## Results with automatic swap

For the 1,400 AI Denoise cases, the following counts include both `Fits` and `UsesSwap`.
Each configuration has equal weight. The counts do not estimate a user success rate.

| Budget | Retained | Adaptive |
| --- | ---: | ---: |
| Normal | 715 | 892 |
| Reduced | 608 | 756 |

With reduced budgets, 553 cases kept the model. Of the 148 additional feasible cases,
127 needed no swap and 21 used swap. Seven other cases no longer needed swap.
All previously feasible cases remained feasible. Of the remaining 644 cases, 203
exceeded the device budget and 441 exceeded the host budget.

The tutorial uses the 3,920 `off` and `adaptive` rows from the 6,440-row CSV. Keep the
two controls out of the compatibility table. The reported peak and stage belong to
`reduced_result`, which can differ from either automatic swap result.

## Examples with reduced budgets

These rows use FilmMixer and Rec. 709. Each number is a verified cap in MiB with
the extra margin. A dash means that the planner reported a device limit. The
adaptive column keeps the 1536 tile for inference. The last column shows whether
the renderer would keep its session under automatic swap.

| Sensor | VRAM / RAM (GiB) | AI off | 1536 retained | 1024 retained | 1536 adaptive | Session |
| --- | ---: | ---: | ---: | ---: | ---: | --- |
| 6000 × 4000 | 4 / 16 | — | — | — | 1024 | released |
| 6000 × 4000 | 6 / 16 | 0 | — | 0 | 0 | released |
| 8256 × 5504 | 8 / 16 | 1792 | — | 1792 | 1024 | released |
| 8256 × 5504 | 16 / 32 | 0 | 0 | 0 | 0 | retained |
| 9504 × 6336 | 10 / 24 | 2304 | — | 2304 | 1280 | released |
| 9504 × 6336 | 12 / 32 | 0 | 2304 | 0 | 0 | released |
| 11648 × 8736 | 8 / 32 | — | — | — | — | released |
| 11648 × 8736 | 16 / 32 | — | — | 4096 | 4096 | released |

At 8256 × 5504 with 8 GiB VRAM and 8 GiB RAM, automatic swap allows 1024 MiB.
With AI off, 1792 MiB works. With AI on, normal host allocations exceed the reduced
RAM budget even after model release. A higher swap cap cannot remove that limit.
