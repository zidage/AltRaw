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

## Select storage for each budget

Use only the 3,920 `off` and `adaptive` rows for compatibility. Each budget and each
swap cap starts a new cold inspection. The editor and the simulation use the batch
selector with an empty queue.

1. Try `QueueReuse`. Keep compatible blocks for later use if the frame fits without
   transfers or other allocation changes.
2. With AI Denoise, keep the provider through inference and assembly. Under pressure,
   model its release after assembly and check the queue again. The `reduced_auto_session`
   column records this decision for automatic swap.
3. If pressure remains, rebuild the requirements for `Independent`. Return completed
   scratch at the owner's release points. Preserve banded transfers and work slots.
   Stop on missing requirements at any inspection.

The other 2,520 rows are queue controls. The `retained` rows keep the model for the
entire frame. The `released` rows always return it after assembly with tile size 1536.
Both use the original queue allocation policy.

The editor inspects the live edit with the document output, full sensor and current
heap readings. It reserves nothing and leaves caches intact. Its forecast includes
inference on the provider adapter. The queue uses committed edits and recipe overrides.
After preparation, it plans only the remaining work. It accounts for live leases,
compatible blocks and fresh heap readings after a release. The driver can report
a release late. A forecast cannot authorize or prevent a render.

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
- A refusal in `reduced_result` leaves the cap blank. A deficit applies only to the
  failed event. It does not specify a sufficient upgrade. A `SwapLimit` in `reduced_auto`
  can still have a verified cap in the same row.
  Increasing swap cannot help if the required device data or normal host data cannot fit.

Keep automatic swap when it already covers the suggested cap. Check available RAM and
the actual adapter budget on the target machine. Driver allocation sizes, provider
residency, other applications and changes during execution can differ from this model.

`reduced_allocation` and `peak_or_blocked_stage` refer to the trace for
`reduced_result`. On success, `swap_bytes_each_way` counts all downloads to swap.
Restores transfer the same number of bytes. This excludes final image readback.

## Results with automatic swap

The comparison matches all 6,440 rows to the [queue baseline](https://github.com/zidage/AltRaw/commit/0f0079acd17036608301a3983c34a604f16dd909)
by sensor, document, output, tile, session, VRAM and RAM. The original columns of
all 2,520 controls stayed equal. Each of the 3,920 production cases has equal weight.
The counts do not predict a user success rate.

| Budget | Previously feasible | Fits | UsesSwap | Now feasible | Gained | Lost |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Normal | 2,735 | 2,942 | 86 | 3,028 | 293 | 0 |
| Reduced | 2,450 | 2,641 | 138 | 2,779 | 329 | 0 |

With reduced budgets, 325 device refusals and four swap refusals became feasible.
Another 60 device refusals now reach a RAM limit and 12 reach a swap limit.
The corresponding changes to RAM and swap limits under normal budgets are 36 and 12.
A verified cap makes all 12 remaining reduced swap refusals feasible. The separate
cap replay gained 337 cases, lost none and lowered 102 previous caps. No cap increased
for a previously feasible case.

Among successful automatic placements, the largest host peak was 12,228 MiB and the
largest swap peak was 3,106 MiB in both policies and both budgets. The total bytes
transferred in each direction increased from 173,033,103,360 to 199,359,332,352
under normal limits and from 192,266,256,384 to 298,012,016,640 under reduced limits.
The totals include newly feasible exports. Under reduced limits 86 previous swap
cases now fit directly, while 126 previous device refusals now use swap.

## Examples with reduced budgets

At 11648 × 8736, Rec. 709 and 8 GiB VRAM with 32 GiB RAM, SerialSharp uses
`Independent` with and without AI Denoise. Its 5,823 MiB peak includes the scene
member, Post work and display (1,553 MiB each) and sharpen rows (1,165 MiB).
The queue baseline needed 8,186 MiB with LMMSE and 6,704 MiB after model release.
Both new placements need zero transfers. Their respective RAM peaks are 5,417
and 12,208 MiB. FilmSharp needs 5,840 MiB of VRAM. Parallel still lacks 1,518 MiB
at GradeMix because the inputs remain live.

At 8256 × 5504, Rec. 709 and 6 GiB VRAM with 8 GiB RAM, FilmMixer with AI off
exceeds the automatic 1,024 MiB cap. A 1,792 MiB cap works with a swap peak of
1,387 MiB. With AI at tile size 1536 the same machine lacks 398 MiB of RAM at
sensor upload. A larger swap cap cannot supply those bytes.

## Check actual queues

Run the Release `ExportStageBenchmark` with `--list` and `--out`. Each input line
contains a class, a tab and a RAW path. Use `--no-encode --no-split-render` for one
full render through readback. Choose `--serial-sharpen`, `--film-sharpen`,
`--parallel-pair` or `--film-mixer` to use the corresponding simulation graph with
the camera profile. Add `--ai-denoise-graph` and the model path for AI. Tile sizes
and camera crops can differ from the simulation.

Use `--repeat 3 --middle-limit-mib 3584` to reduce the backend limit on the second
pass and remove it on the third. Check every input against the CSV and the log.
A refused photo appears only in the log and the queue continues. Group counters
accumulate across photos. The final group reports waits and allocations. For each
recipe, the log also reports completed swap bytes in both directions. See
[the device measurements](https://github.com/zidage/AltRaw/pull/1762) separately.
