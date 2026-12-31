<!-- SPDX-License-Identifier: Apache-2.0 -->

# Portrait masks and Skin Retouch in Color Grade

Planned on 2026-12-31 for [Feature #1584](https://github.com/zidage/AltRaw/issues/1584).
This standalone plan uses AltRaw revision `6cf9d0cc6`. SR1 through SR7 are complete. See SR7 for platform coverage and selection errors.

## Product decisions

Let a photographer select skin once and use that selection with any Color Grade adjustment.
Let the photographer reduce uneven skin color and shading while keeping pores and facial shape.
Adapt [OpenSkinRetouch](https://github.com/alfred8huang/OpenSkinRetouch/tree/2dcebc41cc372f5a36db6771536753bc9ed47db0)
for the existing AI Mask and Detail controls.

1. Add Skin, Face Skin, Body Skin, Hair and Clothes to AI Mask. Share one MediaPipe inference.
2. Use the existing image-guided upsampling, Feather and Expand. Omit the six upstream mask passes.
3. Add Skin Retouch before Clarity and Sharpen in each Color Grade. Keep DRT/Post unchanged.
4. Keep mask selection independent of retouching. A Brush selection alone must work without the model.
5. Adapt the upstream two-scale color filter and retouch equations. Keep one Vulkan implementation in Slang.

For example, select Face Skin. Subtract a Brush stroke over the lips. Confirm the mask.
Reduce uneven shading with Smoothing. Adjust Exposure in the same grade.
Both adjustments must respect the same exclusion. Another grade can change Hair with Exposure alone.

The model has no separate classes for eyes, lips or eyebrows. Keep manual corrections available.
This work excludes face reshaping, single-spot healing and face identification.
It adds no second mask editor, private mask texture format or filter controls for mask refinement.

## Current implementation

The following links describe the source at the audit revision. Check them again before implementation.

| Owner | Existing behavior and limit |
| --- | --- |
| [Model set](../../../../rust/puerh_mind/src/service/segmentation/model_set.rs) and [installer](../../../../altraw/src/include/app/ai_model_package_install.hpp) | Both accept model set v1 only. The package has no MediaPipe role. |
| [ImageEntry](../../../../rust/puerh_mind/src/service/segmentation/image_entry.rs) | Each image owns its pixels and cached results. Subject already uses the pixels without the SAM encoder. |
| [Segmentation service](../../../../altraw/src/app/ai_mask_segmentation_service.cpp) and [SidecarMemory](../../../../altraw/src/include/app/sidecar_memory.hpp) | The service assumes every task except Sky needs Subject. Memory accounting has five model slots. |
| [AI Mask recipe](../../../../altraw/src/edit/mask/ai_mask_recipe.cpp) and [output store](../../../../altraw/src/app/ai_mask_model_output_store.cpp) | Four named tasks exist. Only People permits person toggles. Sky keeps fractional coverage with unit gain. |
| [Coverage composition](../../../../altraw/src/app/ai_mask_coverage_composition.cpp) | Joint bilateral upsampling uses the analysis image to refine a probability grid. Feather is a separate Gaussian blur. |
| [Grade order](../../../../altraw/src/edit/graph/adjustment_ownership.cpp) and [Sharpen](../../../../altraw/src/edit/runtime/vulkan/shader/sharpen.slang) | Clarity precedes Sharpen. Negative Sharpen with Detail at zero can attenuate the middle band. Both operators change luminance only. |
| [GradeExecutor](../../../../altraw/src/include/edit/runtime/grade_executor.hpp) and [NeighborExecutor](../../../../altraw/src/include/edit/runtime/neighbor_executor.hpp) | The grade owns the final blend. A detail pass can share source and destination storage. |
| [Scene memory](../../../../altraw/src/edit/runtime/compiler/scene_memory.cpp) | The forecast distinguishes Sharpen and Clarity. A generic horizontal blur allocation cannot describe the two color scales. |

Extend the [AI Mask plan](ai_segmentation_mask_master_plan.md) and the
[Detail plan](node_detail_and_inspection_plan.md). Use the existing
[mask operations](mask_algebra_and_range_exclusion_plan.md) without changing their order or meanings.
The current source supports these paths. Portrait quality and cost still need measurement.

## Selection and data flow

The [Google model](https://huggingface.co/litert-community/MediaPipe-ImageSegmenter-Selfie-Multiclass)
takes a 256 by 256 RGB image. Its six classes are background, hair, body skin, face skin, clothes and other.
Use the [upstream conversion script](https://github.com/alfred8huang/OpenSkinRetouch/blob/2dcebc41cc372f5a36db6771536753bc9ed47db0/scripts/convert_mediapipe_skin_seg.py)
as a reference. Record the exact source digest and tensor metadata before conversion.

Let `p[i]` denote a class probability. Let `k = clamp(1 - 0.85 * p[1], 0, 1)`.
Compute each task on the native grid. Add the two skin probabilities before quantization.

| Task | Recipe key | Alpha per cell |
| --- | --- | --- |
| Skin | `skin` | `clamp((p[2] + p[3]) * k, 0, 1)` |
| Face Skin | `face_skin` | `p[3] * k` |
| Body Skin | `body_skin` | `p[2] * k` |
| Hair | `hair` | `p[1]` |
| Clothes | `clothes` | `p[4]` |

Use full-image normalized bounds. Resize each axis to 256 with the same pixel centers on both platforms.
Map the grid back along those axes. Verify portrait and landscape orientation with an asymmetric image.
Use the input normalization from the pinned model metadata. Record channel layout and output semantics per artifact.
Apply stable softmax once to logits. Read probability outputs directly. Reject unexpected dimensions and nonfinite results.
For the initial presence rule, require one cell with task probability at least 0.5.
Keep the complete continuous grid for a found task. Check false selections on empty scenes in SR7.

```text
EditorAiMaskTool.addTask -> worker -> AiMaskEditSession -> AiMaskModelOutputStore
  -> AiMaskSegmentationService -> SegmentationClient -> Rust task -> ImageEntry
  -> one selected alpha grid -> ConvertModelOutputToCoverage -> session preview
  -> Confirm -> existing recipe and R8 asset -> grade mask stack
```

The Rust image entry owns the six probabilities until eviction or model unload.
Keep the existing per-result lock. Publish only a complete result. Leave the slot empty after an error.
The C++ session keeps requested task grids for editing. Send only one grid per reply.
Retain the current worker queue and UI publication rules. Close discards unconfirmed edits.
Confirm commits through the current mask operation. Reopen, render and export use the stored coverage.
No slider change or render can start inference. Do not store class tensors in a project.

## Color Grade processing

Use the same scene input, render scale and work storage as the other Detail operators.
The [shared color functions](../../../../altraw/src/edit/runtime/vulkan/shader/oklab.slangh)
decode ACEScc to linear AP1 and convert linear AP1 to and from Oklab.
Keep 32-bit floats. Preserve alpha, legal negative intermediates and HDR values above one.

1. Adapt the upstream [horizontal](https://github.com/alfred8huang/OpenSkinRetouch/blob/2dcebc41cc372f5a36db6771536753bc9ed47db0/shaders/glsl/skin_filter_h.comp)
   and [vertical](https://github.com/alfred8huang/OpenSkinRetouch/blob/2dcebc41cc372f5a36db6771536753bc9ed47db0/shaders/glsl/skin_filter_v.comp) passes.
   Calculate both scales together. Accumulate linear AP1 colors. Derive both passes' Oklab weights from the original image.
   Retain the upstream spatial weights, chroma factor 1.96, fractional taps and normalized sums.
2. Set `r = max(1.5, radius * NeighborhoodRenderScale(geometry))`. Set the larger radius to `2.15 * r`.
   Include `ceil(2.15 * r) + 2` pixels per side in the region support.
   Clamp taps only at the image boundary. Use full-image coordinates for crops and strips.
3. Adapt the [retouch pass](https://github.com/alfred8huang/OpenSkinRetouch/blob/2dcebc41cc372f5a36db6771536753bc9ed47db0/shaders/glsl/skin_retouch.comp).
   Let `I` be the original linear RGB value. Let `B` and `M` be the small and large filtered values.
   The fine detail is `I - B`. The middle band is `B - M`. The broad shading is `M`.
4. Use the upstream adaptive color weight with the local Oklch value of `M` as the reference.
   Use the same rule for face, body and manual selections. The upstream strict body rule returns zero without a face reference.
   A local reference works without a face detector or a private second mask channel.
   Use encoded sRGB only for the upstream YCbCr test. Never clamp the scene image for that test.
5. Let `a` equal normalized Smoothing times the color weight. Let `t` equal normalized Texture.
   For Neutral Gray, use `M + (B - M) * (1 - 0.82 * a) + (I - B) * (0.62 + 0.38 * t)`.
   For Frequency Separation, use `B + (I - B) * t`. Blend from `I` to the selected result by `a`.
   Keep both upstream strength factors in Neutral Gray.
6. Apply hue, chroma, shadow, rosiness and brightness in upstream order. Weight each adjustment independently.
   Use the shortest hue distance. Use local hue and chroma from `M` for uniformity.
   Retain the upstream shadow reference of 0.68 without a face anchor. Protect achromatic pixels from undefined hue.
7. Encode the result to ACEScc. Skip the color round trip for unchanged pixels.
   Leave the grade mask and Mix to the existing final blend. Apply each once, including the separate blend for observations.

A Gaussian pair can separate frequencies but cannot reproduce the upstream color weights.
Keep these three passes together. Avoid a second generic blur system.
The last pass may write in place only after all neighbor reads of the original have finished.

## Controls and editing

Use the current AI Mask task buttons and the Grade Detail section.
The user confirmed this layout and the five icons before the SR6 UI changes.
The panel groups general tasks and portrait tasks separately.

```text
AI Mask                            Color Grade / Detail
  General                            Skin Retouch
    Subject Background Sky People      Preset
  Portrait                             Smoothing
    All Skin Face Skin Body Skin       Preserve Texture
    Hair Clothes                       > Smoothing Details
  [existing prompt tools]                  Mode, Radius
  Feather                              > Skin Tone and Light
  Expand                                   Hue Uniformity, Saturation Uniformity
  Confirm                                  Shadow Softening, Rosiness, Brightness
                                     Clarity
                                     Sharpen
```

Keep the original four actions in their current order. Wrap actions as the panel narrows.
Use compact icons with translated tooltips and accessible names. Use the shared sliders in a single scroll column.
Follow [DESIGN.md](../../../../altraw/src/ui/alcedo_main/DESIGN.md) and `appTheme`.
Retain the focus order, keyboard activation, numeric entry and reset behavior of adjacent controls.
Disable tasks while the worker runs. Keep the existing progress, error and retry displays.
A missing class keeps the previous selection. A missing package offers the existing model update action.

| Proposed field | Range | Default |
| --- | --- | --- |
| Mode | Neutral Gray or Frequency Separation | Neutral Gray |
| Smoothing | 0 to 100 | 0 |
| Texture | 0 to 100 | 72 |
| Radius | 1.5 to 64 source pixels | 8 |
| Hue Uniformity, Saturation Uniformity, Shadow Softening, Rosiness | 0 to 100 each | 0 |
| Brightness | -100 to 100 | 0 |

Soft uses Frequency Separation. The other presets use Neutral Gray.
All presets leave Rosiness and Brightness at zero.
None restores all nine defaults. Custom indicates that the values match no preset.
The choice applies once to the selected grade. New photos start with no effect.

| Preset | Smoothing | Preserve Texture | Radius (px) | Hue | Saturation | Shadow |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Natural | 35 | 90 | 8 | 8 | 6 | 4 |
| Soft | 85 | 35 | 12 | 12 | 10 | 8 |
| Even Skin Tone | 0 | 72 | 12 | 32 | 25 | 8 |

Texture controls detail retention only when smoothing runs. Radius also affects the local color reference.
A grade without a mask uses full coverage. A hidden grade, zero Mix or zero effect strengths schedules no retouch work.
Changing Mode, Radius or Texture alone must preserve this identity.
Keep the existing history, reset, version, copy and paste rules. A grade change restores controls without submitting edits.
## Implementation phases

Read [AGENTS.md](../../../../AGENTS.md) and all applicable skills again before implementation.
Use one feature issue and one implementation branch and PR across phases. Commit each phase separately.
Use #1765 for the implementation. Keep #1584 open until all phases are complete.

Estimates count changed lines in source, tests, resources, build files and documentation.
Exclude generated output and temporary evidence. Recheck the totals before each phase.
Split work within the plan if a phase risks 2,000 lines. Observe the repository PR limit.

| Phase | Result and reason for the boundary | Requires | Lines | Status |
| --- | --- | --- | ---: | --- |
| SR1 | Reproducible model artifacts and package checks before inference | Source audit | 650–950 | Complete |
| SR2 | One cached inference and its provider tests before client changes | SR1 | 1,100–1,500 | Complete |
| SR3 | Task requests, accounting and stored masks before UI exposure | SR2 | 900–1,300 | Complete |
| SR4 | Grade parameters and document compatibility before dispatch | Source audit | 800–1,150 | Complete |
| SR5 | Color filtering, scheduling and memory as one render change | SR4 | 1,300–1,750 | Complete |
| SR6 | Editor controls and history after both owners work | SR3, SR5 | 900–1,300 | Complete |
| SR7 | End-to-end portrait, export and failure evidence | SR6 | 450–850 | Complete |

Each phase uses the named command groups in [Verification commands](#verification-commands).
Each empty record uses the [completion template](#completion-template).

### SR1 Package the model

1. Pin the Google source, digest, license, converter versions and input normalization under `scripts/ai_models/`.
   Record OpenSkinRetouch attribution and changes to adapted sources in `THIRD_PARTY_NOTICE.txt`.
2. Convert the same artifact to ONNX for Windows and compiled Core ML for macOS.
   Add a reproducible conversion command and tensor checks to the package tools. Keep weights outside Git.
3. Add a proposed `ai_mask_model_set_v2.json` beside `ai_mask_model_set_v1.json`.
   Preserve all existing roles. Add `selfie_multiclass`, platform digests and notices.
   Keep both versions in local feed tests. Leave live publication to the model release process.
4. Check the physical input and output axes against the reference model on fixed asymmetric inputs.
   Record per-class probability errors for each conversion. Reject a class swap or normalization mismatch.

**Success** — Source digest → conversion → package preparation → verified local archives.
**Failure** — A digest, shape or notice error stops preparation. Preserve the previous package and feed.

- [x] Run P. Add `PortraitPackagePreservesExistingRoles` and `ChangedPortraitWeightsRejectArchive` to the package tests.
- [x] Record reproducible artifact identities, probability checks and both platform results.

##### SR1 completion record (2026-12-31)

**Complete.** PR #1765 continues on `docs/skin-retouch` from the plan at
`b3560610b`. The [rebuild instructions](../../../../scripts/ai_models/selfie_multiclass.md)
pin the source, tools, tensor names, normalization and commands.
The [v2 definition](../../../../scripts/ai_models/ai_mask_model_set_v2.json) adds
`selfie_multiclass` to the six v1 roles. It pins the notice and each compiled file.
The default definition and installed version range still select v1.

**Success path.** Check the Google digest and labels → export ONNX → check the ONNX digest
before tracing on macOS → compile Core ML → compare each artifact with Lite on its host →
`stage_package` → `build_package` → `verify_package_archive` → unsigned local feed with both versions.

**Failure path.** A wrong source, tensor or probability stops conversion before the output rename.
A bad notice or model file stops preparation before the manifest write. A changed archived weight
fails inventory verification even when the archive descriptor matches the edited archive.
The signed base feed and its packages stay unchanged.

The first exports agreed numerically but differed in bytes. Ordering constants by first use
removed unstable ONNX names. Deterministic protobuf serialization and removal of the converter's
unordered metadata stabilized the compiled Core ML files. Three exports on each host gave
the same final hashes. The ONNX file is 16,434,985 bytes with SHA-256
`ea5da7b4efd8343a1cf61aeea38c7a285f34aedcc81700858d387bbb71535105`.
The compiled directory is 16,632,293 bytes with directory SHA-256
`ff03780b175a2ad9b649862a7cdccd89845d4268fd7056ee298e49c10ad6899b`.

**Maximum absolute probability error** over 131,072 positions per class, limit 0.0001.
All outputs were finite float32 NHWC logits. Each comparison applied one stable softmax.

| Host and provider | Background | Hair | Body skin | Face skin | Clothes | Others |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Windows i7-12700H, ONNX Runtime 1.21.0 CPU | 7.81e-6 | 7.45e-7 | 5.96e-6 | 4.51e-7 | 3.22e-6 | 1.39e-6 |
| Windows, ONNX Runtime DirectML 1.21.0 | 5.60e-6 | 5.59e-7 | 3.98e-6 | 5.81e-7 | 3.01e-6 | 1.01e-6 |
| Apple M4, macOS 27.0.1, compiled Core ML ALL | 1.51e-5 | 1.15e-6 | 1.23e-5 | 1.23e-6 | 8.23e-6 | 5.33e-6 |

For the extra DirectML check, run the converter's `verify` with `reference_model` and the
same ONNX file in a sequential DirectML session. Disable memory patterns and CPU assignment
(`session.disable_cpu_ep_fallback=1`). This checks the exported file independently of the Rust client.

**Executed checks.** The commands in [group P](#verification-commands) and the rebuild instructions
exited with 0. All listed tests passed with no skips.

| Suite | Passed / discovered | Evidence |
| --- | ---: | --- |
| `test_ai_model_packages.py` | 20/20 | Both required tests, missing notice digest, changed notice, inventory and base feed |
| `test_selfie_multiclass.py` | 4/4 Windows and 4/4 macOS | All 15 class swaps, BGR, unit range, swapped axes, bad shape, type, scores and source |
| `AiModelPackageManifestTest` | 9/9 | Windows debug, versions, signature and supported selection |
| `AiModelPackageServiceTest` | 26/26 | Windows debug, install, repair and retained installation |

Local preparation used signed base sequence `20261123220131` and output sequence
`20261231110200` with py7zr 1.1.0. Both archive checks include extraction and file hashes.

| v2 r1 archive | Bytes | SHA-256 |
| --- | ---: | --- |
| Windows x86-64 | 334611630 | `6ef9db5d62c143e50c0982f34e7d20a290507d321181160644b02f47f78d43b6` |
| macOS arm64 | 406265763 | `c0dbbe1125959c30db399650a39034d911ebfc398cb36c7fb1b6d77bcbf971ff` |

**Scope.** The change adds 813 lines and removes 11 across ten files. Each stays below 1,000 lines.
No weights entered Git. No feed was published. Runtime caching and memory measurements belong to SR2
and SR3. Portrait review and render timings belong to SR7.

### SR2 Run one inference per cached image

1. Extend `rust/puerh_mind/proto/segmentation.proto` with five task values after Person.
   Preserve existing numbers and the alpha reply. Add the role to model status.
2. In `rust/puerh_mind/src/service/segmentation/`, extend `model_set.rs`, `backend.rs`,
   `ort_backend.rs` and `coreml_backend.rs`. Accept v1 and v2. Reject unsupported versions.
   Load only the requested role through the current provider. Keep Windows DirectML and macOS Core ML.
3. Add a result slot to `image_entry.rs`. In `engine.rs`, read the image pixels directly.
   In `task_masks.rs`, implement the five projections above. Reject person indices for these tasks.
4. Map requests in `src/server/segmentation.rs` under the Rust crate. Return the full box and native grid dimensions.
   Check that model unload and image eviction release the corresponding results.

**Success** — Request → image result slot → lazy inference on a miss → task projection → alpha reply.
**Failure** — Missing role or failed inference → task error → no cached partial result. A new explicit request can retry.
A v1 installation must still run the original tasks.

- [x] Run R. `five_portrait_tasks_share_one_run` counts one call and no SAM, S3OD or head calls.
- [x] `failed_portrait_run_leaves_slot_empty` checks recovery. `skin_sums_before_quantization` checks fractional probabilities.
- [x] Record real provider runs with the pinned artifacts. Separate model tests from tests with a fake provider.

##### SR2 completion record (2026-12-31)

**Complete.** Branch `docs/skin-retouch`, starting at `6eabcd6e5`, PR #1765.
The sidecar accepts model sets 1 and 2. It checks the original files at load.
Only a portrait request needs the v2 role and opens its model. A failed portrait load
leaves the other tasks available. The host still selects v1 until SR3.

**Success path.** `RunSegmentationTask` (values 6–10) → validate the task and index →
`SegmentationEngine::portrait_task` → `result_of(ImageEntry::portrait)` → on a miss,
sample full-image RGB8 at the output pixel centers and normalize to [-1, 1] →
load and run Selfie Multiclass → validate NHWC float32 logits → stable softmax in place →
share six interleaved probabilities per cell → project one task → return one
256 × 256 float alpha grid with bounds (0, 0, 1, 1). An image retains 1,572,864 bytes of
probabilities. A found mask returns 262,144 bytes of alpha before protocol overhead.
One cell at or above 0.5 establishes presence. The reply retains all fractional values.
An absent task returns success with a message and no grid. It keeps the probabilities.

**Failure path.** Reject a person index before inference. A missing role or failed model load
returns `AI_ERROR_MODEL_NOT_READY`. A provider error, wrong shape or nonfinite score returns
`AI_ERROR_INTERNAL`. Neither error publishes a grid. The next explicit request can try again.
Eviction after session end and model unload both release the probabilities.

**Executed checks.** Group R ran with four Cargo build jobs. All commands below exited with 0.
Windows passed 101 regular unit tests. macOS passed 104, including three Core ML adapter tests.
Each run listed one ignored provider test, which passed separately on each host.
On Windows, `segmentation_port_check_matches_reference_masks` passed on DirectML in 145.22 s
with 14 photos and 76 prompts. Set `ALCEDO_SEGMENTATION_MODEL_DIR` to the v1 directory
and `ALCEDO_SEGMENTATION_PORT_REFERENCE_DIR` to `build/tmp/sm3e_coreml/port_reference` for R.
The test used a v1 descriptor and six files checked against the v1 digests.
On macOS this separate legacy comparison returned without checking images because the reference
directory was absent. The counts above exclude that comparison.

| Check | Evidence |
| --- | --- |
| `five_portrait_tasks_share_one_run` | Five concurrent requests across two sessions and a later key-only session. One fake load and one run. Zero encoder, decoder, S3OD, people head or sky head calls. |
| `failed_portrait_run_leaves_slot_empty` | Failed load, failed inference, transposed grid and last-cell NaN leave no result. Retry succeeds. |
| `skin_sums_before_quantization` | All five formulas preserve fractional inputs and suppress hair only for skin. |
| `half_alpha_is_present_and_smaller_values_remain_fractional` | One cell at 0.5 suffices. A 1/6 cell survives. An absent task shares the result. |
| `eviction_and_unload_release_portrait_probabilities` | Weak references expire. A new entry needs another run. |
| `missing_portrait_role_keeps_original_tasks_available` | Subject still works on v1 and a v2 descriptor without the role. Version 3 fails the existing range tests. |
| `portrait_requests_return_one_native_alpha_grid_and_report_the_loaded_role` | RPC numbers, person index rejection, grid size, bounds, class locations, model identity and residency. |
| `portrait_error_returns_no_mask_and_explicit_retry_succeeds` | RPC error codes and messages, empty output on error, complete result on retry. |
| `portrait_input_samples_both_axes_at_pixel_centers_in_rgb_order` | Every channel and position in both orientations, a single pixel and invalid input. |

**Real providers.** Extract the two SR1 v2 r1 archives. Set `ALTRAW_PORTRAIT_MODELS` to the
absolute directory with `model_set.json`. Use the [SR1 converter](../../../../scripts/ai_models/convert_selfie_multiclass.py)
and its pinned Lite source to create the reference files beside that directory.
Run this in the Windows conversion environment from the repository root. Copy only the two
reference grids to the same relative location on macOS.

```python
import sys
from pathlib import Path
import numpy as np
sys.path.insert(0, "scripts/ai_models")
from convert_selfie_multiclass import probabilities, reference_model

infer = reference_model(Path("build/artifacts/ai-mask-v2-r1/selfie.tflite"))
y, x = np.indices((256, 256))
for w, h in [(307, 173), (173, 307)]:
    u, v = (2*x+1)*w//512, (2*y+1)*h//512
    rgb = np.stack((u+2*v, u//17*31+v, 3*u-v), axis=-1) % 256
    scores = infer((rgb[None].astype(np.float32) - 127.5) / 127.5)
    probabilities(scores).tofile(f"build/tmp/skin_retouch/{w}x{h}.f32")
```

Run `cargo test --manifest-path rust/puerh_mind/Cargo.toml portrait_provider_matches_lite -- --ignored --nocapture`.
The Mac used the same crate sources in a temporary directory with `--locked`.
`portrait_provider_matches_lite_in_both_orientations` compared all 786,432 probabilities per host.
The limit was 0.0001. Both providers returned no mask for the landscape pattern.
The portrait pattern had 38 Skin cells and 29 Body Skin cells at or above 0.5.
Both providers reported only `selfie_multiclass`. Four more tasks per image reused the same
allocation and reported zero model time. The exact run count comes from the fake backend.

| Debug run | Max absolute error | First image including load | Next image | Cached task wall time |
| --- | ---: | ---: | ---: | ---: |
| Windows DirectML adapter 0, CPU assignment disabled | 6.55652e-6 | 623 ms | 26 ms | 2.16–2.88 ms |
| Apple M4, macOS 27.0.1, Core ML All | 1.50204e-5 | 223 ms | 76 ms | 2.00–2.12 ms |

These are single process runs with possible driver caches. The first runs took 1,363 ms on Windows and 1,755 ms on macOS.
The initial Mac build needed regenerated protocol bindings and exclusive access to the Core ML
handle under its model mutex. The macOS archive extractor gave files mode 000.
Restoring owner read access in the temporary directory allowed the test to read the original bytes.

**Scope and size.** The Rust and protocol changes add 847 lines and remove 78 across 12 files.
The existing engine and server modules have 2,733 and 1,137 lines, including inline tests.
The projection code and its unit tests occupy a separate 140-line module. The engine tests
for portrait masks occupy 264 lines. SR3 covers host admission and provider allocations.
SR7 covers portrait review and render measurements. No editor or Vulkan tests ran here.

### SR3 Reuse the AI Mask session

1. Extend the supported range in `ai_model_package_install.hpp` to include v2.
   Keep v1 selectable. Offer the model update when a new task needs v2.
2. Extend the segmentation DTO and `segmentation_client.cpp`. Make model needs explicit in
   `ai_mask_segmentation_service.cpp` and `sidecar_memory.cpp`. Include the new role, workspace and per-image result.
   Account for 1,572,864 bytes for six 256 by 256 float planes, plus measured provider allocations.
3. Extend `AiMaskTaskKind`, recipe parsing and writing. Keep current keys stable.
   Reject unknown tasks and invalid toggles before mutation. Use `AiMaskAlphaGain::kOne` for the five new grids.
4. Use the existing session guide, joint bilateral upsampling and R8 asset path.
   Keep Add, Subtract, Feather, Expand, temporary history and final confirmation in their existing owners.

**Success** — Task → memory admission → sidecar → output store → session coverage → confirmed mask asset.
**Failure** — Refused admission prevents dispatch. An invalid reply or empty selection preserves the previous preview.
A failed commit preserves the last document and permits another confirmation.

- [x] Run M and P. `PortraitTasksChargeOneRole` checks cold, warm, refused and failed calls.
- [x] `PortraitGridPreservesSoftEdges` checks non-square guides and partial alpha.
- [x] `PortraitRecipeReopensWithoutInference` checks all five keys, asset bounds, Undo, Redo and reopen.

##### SR3 completion record (2026-12-31)

**Complete.** Branch `docs/skin-retouch` from `0b3e39048`, PR #1765.
The package service accepts v1 and v2. The editor and the session cache use the recipe names
in [Selection and data flow](#selection-and-data-flow). The five actions enter the panel in SR6.

**Success path.** `EditorAiMaskTool::addTask` → worker → `AiMaskEditSession::EnsureOutputs`
→ `AiMaskModelOutputStore` → `AiMaskSegmentationService::RunTask` → `SidecarMemory::BeginMask`
→ gRPC task 6–10 → Selfie Multiclass → validate one 256 × 256 grid over the whole image
→ joint bilateral upsampling with unit gain → session Add or Subtract → `PrepareCommit`
→ store the cropped R8 asset → publish one editor change. Feather and Expand remain separate
from the pixels. Reopen reads the verified asset and recipe without running a model.

**Failure path.** Check the complete recipe before replay. An unknown task or illegal person
toggle cannot start a call. A v1 session that needs a new portrait result offers Open AI Models.
Settings leaves the active selection and original controls available. The next session reads
the installed version. A refused allocation stops dispatch. A failed call retains only the
roles that status confirms. If status fails, retain the possible load and workspace until unload.
An absent class or invalid grid leaves the preview and Redo intact. A failed asset write keeps
the document and edit lease. A second confirmation can commit the same selection.

**Provider memory.** The request and timeout use the same model list. The service adds the load allowance
until the first successful portrait call. No portrait task needs the SAM embedding.
Each v2 image reserves 1,572,864 additional host bytes, once for all six probabilities per cell.
A key-only start reuses the charge. Four retained keys need 6 MiB in addition to the existing
image estimates. Each selected float grid has 262,144 bytes before conversion to coverage.

| Provider | Resident estimate in MiB | Additional workspace per request in MiB |
| --- | --- | --- |
| DirectML, discrete | 128 device, 640 host | 128 device, 128 host |
| DirectML, unified | 768 unified | 128 unified, 128 host |
| Core ML, Apple silicon | 256 unified | 128 unified, 128 host |

On Windows, extract the SR1 v2 archive and start the debug Rust sidecar with `--no-download`.
Send six distinct keys with 307 × 173 black RGB8 pixels to DirectML adapter 0.
Request tasks 6–10 per key, then end each session. Sample the process private bytes and
Windows GPU Process Memory counters at 5 ms intervals on the RTX 3080 Laptop.
Dedicated usage peaked at 189.87 MiB and settled
at 98.55 MiB. Shared usage peaked at 55.82 MiB. Private bytes peaked at 606.21 MiB and
settled at 515.59 MiB. Status reported four keys and only `selfie_multiclass`. After unload,
dedicated usage fell to 0.02 MiB, shared usage to zero and private bytes to 289.38 MiB.
The estimates include initialization and allow scratch on later images. A separate three-key
run took 747, 27 and 29 ms for the first task on each key. The six-key run during compilation
took 6,099 ms on the first key and 52–100 ms on later keys. Each remaining task reported 0 ms.

On Apple M4, load the SR1 compiled model in Swift with `MLModelConfiguration.computeUnits = .all`.
Run five predictions with float32 [1, 256, 256, 3] input and release each output. Check
[1, 256, 256, 6] logits. `/usr/bin/time -l` reported 83,918,848 bytes maximum RSS and
223,527,680 bytes peak footprint. The Apple estimate rounds the footprint up to 256 MiB.
This measures the model in isolation. The Windows tests simulate the Apple budget.

**Verification on Windows.** Run [groups M and P](#verification-commands) with
`_LINK_=/CGTHREADS:2 /PDBTHREADS:2`. Build each additional target with the same loop.
For the live test, set `ALCEDO_SEMANTIC_LIVE_RUNTIME_PATH` to the absolute path of
`rust/puerh_mind/target/debug/alcedo_mind.exe` and `ALTRAW_PORTRAIT_MODELS` to the
extracted Windows directory. The process uses the local model without a download.
The commands below use the same test filters for discovery (`-N`) and execution.

```powershell
$core = '^((AiMaskSegmentationServiceTest|SegmentationClientTest|AiMaskEditSessionTest|' +
        'AiModelPackageServiceTest|AiModelPackageManifestTest|AiMaskCoverageTextureTest|' +
        'MaskAssetStoreTest)\.|AiSidecarRuntimeServiceTest\.AiSidecarRuntimeServiceLiveTest\.' +
        'PortraitProviderFeedsOneSessionAndReusesCachedImage$)'
$editor = '^((EditorAiMaskPanelQmlTest|EditorAiMaskModelSetTest)\.|' +
          'EditorComparisonServiceTest\.EditorAiMaskEditServiceTest\.)'
foreach ($pattern in @($core, $editor)) {
  ctest --test-dir build/debug -N -R $pattern
  ctest --test-dir build/debug -j 1 --no-tests=error --output-on-failure -R $pattern
}
```

| Target | Passed / discovered | Evidence |
| --- | ---: | --- |
| `test_ai_model_packages.py` | 20/20 | Local package preparation, integrity and earlier feed entries |
| `AiModelPackageManifestTest`, `AiModelPackageServiceTest` | 9/9, 27/27 | Prefer v2 over v1, reject v3, offer an update without disabling v1 |
| `SegmentationClientTest` | 13/13 | Task numbers and alpha response over gRPC |
| `AiMaskSegmentationServiceTest` | 30/30 | `PortraitTasksChargeOneRole` observes reservations during dispatch, failed loads, refusal, retry and timeouts. Other tests check four keys, release and unified memory. |
| `AiMaskEditSessionTest` | 29/29 | `PortraitGridPreservesSoftEdges` checks both orientations and all five tasks. `PortraitRecipeReopensWithoutInference` checks JSON, Undo, Redo, bounds, a reopened DuckDB asset and v1 replay refusal. Invalid replies preserve Redo. |
| `AiMaskCoverageTextureTest`, `MaskAssetStoreTest` | 8/8, 5/5 | Feather, Expand, borders, asset identity and damaged data |
| `AiSidecarRuntimeServiceTest` portrait case | 1/1 | `PortraitProviderFeedsOneSessionAndReusesCachedImage` starts Rust with real DirectML and Vulkan memory admission. The asymmetric 173 × 307 input produces Skin and Body Skin. Only one role loads. The cached request reports 0 ms. Reopen succeeds after service close. |
| `EditorComparisonServiceTest` AI Mask cases | 9/9 | `PortraitConfirmationRetriesThenRestoresAllTasksFromHistory` covers retry, confirmation and history. Other cases cover replacement, cancellation and publication errors. |
| `EditorAiMaskModelSetTest`, `EditorAiMaskPanelQmlTest` | 3/3, 4/4 | Missing, outdated and damaged packages. A portrait update keeps the original tasks and Confirm available. Open AI Models opens Settings. |

All 138 selected C++ tests and 20 Python package tests passed with exit code 0. None skipped.
The 10 focused C++ cases also ran in the larger groups and count once. Panel tests checked
state and actions programmatically. This run excluded manual input, portrait quality review,
rendering, export, native macOS and Linux C++ tests, and the full suite. No model was published.

**Size.** SR3 adds 1,002 lines and removes 226 across 26 files. The editor tool shrank when
recipe code took over task names. The package tests reuse their existing fixture.
The test build list and Chinese translation catalog register the new cases and messages.
Separate files cover session behavior and the live provider.

### SR4 Add a grade-owned adjustment

1. Add the proposed `GradeSkinRetouch` model under `edit/operators/models/` and register it in `adjustment_catalog.cpp`.
   Use one payload for the fields above. Validate mode, ranges and finite values before a write.
2. Follow the existing supplied adjustment rules in `adjustment_ownership.cpp`.
   Give old grades a neutral model when the field is absent. Reject invalid explicit values.
   Keep legacy render results and unrelated serialized fields unchanged.
3. Update the checkpoint, adjustment transfer, history and render cache keys. Keep parameters on each grade.
   Preserve existing mask asset transfer rules. Never copy the inference cache with the grade.
4. Define the neighborhood behavior and parameter mapping in `adjustment_runtime.cpp`.
   Keep the controls unavailable until the render path exists. Reject unsupported active execution explicitly.

**Success** — Validated update → grade model → save → restore identical values on the same grade.
**Failure** — Invalid mode or nonfinite input → validation error before commit → unchanged document and history.

- [x] Run D. `LegacyGradeKeepsNeutralRetouch` checks old checkpoints and independent grades.
- [x] `InvalidRetouchPayloadLeavesGradeUnchanged` checks rejection. `RetouchTransfersOnlyWithSelectedGrade` checks paste.

##### SR4 completion record (2026-12-31)

**Complete** on `docs/skin-retouch` in #1765, based on `36896441a`. The revision link is in #1584.

Each Color Grade owns one `alcedo.adjustment.grade_skin_retouch` model. Its instance ID ends in
`.grade_skin_retouch`. The stored order appends it after existing types to keep old positions.
Compile order puts it before Clarity and Sharpen. The DRT/Post list stays unchanged.

The field `grade_skin_retouch` takes a complete record. Mode uses `neutral_gray` or
`frequency_separation`. The eight numbers use the units and limits in [Controls and editing](#controls-and-editing).
An absent adjustment supplies the defaults. An explicit record must contain all nine fields.
The reader checks JSON numbers before conversion to float. The typed update checks the values
before locking and stamps only changed fields. Only an exact default with the standard ID is omitted.
Mode, Radius and Texture persist even when all six effect strengths are zero.

**Success and failure paths**

```text
CommitGradeFields -> MakeGradeFieldBatch -> selected grade and instance -> validate typed payload
  -> publish one edit -> ApplyEditorParameterValue -> GradeSkinRetouchModel
  -> checkpoint or version replay -> same values on the same grade
Selected transfer -> package builder -> validate -> remap grade -> paste -> selected values
Bad field or mode -> reject batch before publication -> same document, head, chain, journal and Redo
Active effect -> MakeGradeSchedule -> explicit Vulkan error before any substitute pass
```

The existing checkpoint, transfer and history paths use the registered model. The document and transfer
formats keep their versions. Transfer keeps manual masks and excludes image-specific AI assets. No inference state
enters the payload. The static plan uses compile algorithm 3. Field changes reuse that plan.
The existing Detail hash reads the complete model JSON before local tone. The runtime slot
packs the mode, source radius and normalized strengths. The neighborhood uses the scaled
two-radius support in [Color Grade processing](#color-grade-processing).

**Verification** on Windows x64, MSVC Debug. The first build of the new invalid-record test
reported C2666 comparing JSON with a string view. Reading the string explicitly fixed the assertion.

| Executed check | Result |
| --- | --- |
| `LegacyGradeKeepsNeutralRetouch` | The stored two-grade checkpoint re-encodes byte for byte. An edit to the second grade survives reopen. Reset restores the original bytes. |
| `InvalidRetouchPayloadLeavesGradeUnchanged` | A valid edit sets Exposure and retouch in one commit. After Undo, invalid writes leave the journal length, head, chain and commit count unchanged. Redo restores both fields. |
| `RetouchRejectsMalformedRecordsBeforeChangingAnyField`, `RetouchStoresInactiveSettingsAndStampsOnlyChangedFields` | Missing, extra, nonnumeric, nonfinite and out-of-range fields fail. Inactive settings survive reload. No retouch slider is registered. |
| `RetouchVersionKeepsItsOwnValuesAndInstance`, `RetouchTransfersOnlyWithSelectedGrade` | Reading an inactive version preserves the session. Selective paste keeps the other grade's settings and excludes the AI mask. |
| `RetouchMapsAllFieldsAndScalesSupportFromSourcePixels`, `EveryRetouchFieldChangesTheGradeAndLocalToneKeysOnlyAfterDevelop` | All strengths enable the operation independently. A 16 px radius needs 37 px of support at full size and 20 px at half size. Each field changes downstream keys while Develop and the static plan stay valid. |
| `SuppliedRetouchPreservesLegacyPixelsAndRejectsActiveExecution` | A 96 × 64 textured frame with Sharpen gives identical RGBA values before and after loading the supplied model. Only Sharpen runs. Brightness −1 reports the missing operation. Zero Mix returns the input. A hidden grade compiles no pass. |

CTest discovered and passed 263 distinct tests in 30.30 s. None failed or skipped.
Group D covered 111 tests. The other 152 covered the model graph (50), history (2),
pipeline commands (25), cache retention (1), runtime (64) and Vulkan Grade Detail (10).
The Vulkan tests used an NVIDIA GeForce RTX 3080 Laptop GPU. On Intel Iris Xe the same
compatibility test passed again (1 discovered, 1 passed, 0 failed, 0 skipped, 1.12 s).
The repeat does not increase the distinct count.

Use the Windows setup in [Verification commands](#verification-commands) and run these commands from the repository root.
Each build and test command below exited with code 0.

```powershell
$env:LINK = '/CGTHREADS:2'
$targets = 'EditorDetailFieldsTest VulkanGradeDetailTest GpuDagRawInputTest EditorSessionHistoryPortTest GraphImageCacheRetentionTest PipelineDocumentCheckpointTest EditorAdjustmentPipelineTest DocumentTransferTest AdjustmentTransferCatalogTest GpuDagModelGraphTest EditorPipelineCommandServiceTest'
foreach ($target in $targets.Split(' ')) {
  cmd /c scripts\msvc_env.cmd --build --preset win_debug --parallel 4 --target $target
  if ($LASTEXITCODE) { throw $target }
}
$env:ALCEDO_VULKAN_DEVICE = 'RTX 3080'
$tests = '^(PipelineDocumentCheckpointTest|DocumentTransferTest|AdjustmentTransferCatalogTest|EditorAdjustmentPipelineTest|EditorDetailFieldsTest)\.' +
         '|^GpuDagModelGraphTest\..*(Grade|BuiltinCatalogTypeIdsAreUnique|DefaultPipeline|Adjustment)|^EditorPipelineCommandServiceTest\.|^EditorSessionHistoryPortTest\.EditorDocumentHistoryTest\.(InvalidRetouchPayload|GradeBatchJournalRefusal)|^GraphImageCacheRetentionTest\..*AlgorithmRevisionRejects' +
         '|^GpuDagRawInputTest\.(GradeSchedule\.|GpuDagAdjustmentRuntime\.|GpuDagGraphCompiler\..*(Grade|Order)|GpuDagResultContentKey\..*(Retouch|Grade|LocalTone))|^VulkanGradeDetailTest\.'
ctest --test-dir build/debug -N -R $tests
ctest --test-dir build/debug -j 1 --no-tests=error --output-on-failure -R $tests
$env:ALCEDO_VULKAN_DEVICE = 'Iris'
$tests = '^VulkanGradeDetailTest\..*SuppliedRetouch'
ctest --test-dir build/debug -N -R $tests
ctest --test-dir build/debug -j 1 --no-tests=error --output-on-failure -R $tests
```

**Size and limits**

SR4 changes 31 files (+781/−63), including 30 code, build and test files (+695/−58).
 The model owns parsing, validation and updates. The existing
parameter parser only routes the new key. The larger history, checkpoint and transfer tests
reuse their own fixtures. No new shared fixture or owner was necessary. This phase adds no
filter buffers or model calls. SR5 implements the Vulkan passes and memory forecast. SR6
adds controls. No full suite, UI input, portrait review, Linux or macOS run was part of this check.

### SR5 Render Skin Retouch on Vulkan

1. Add the three entries in proposed `edit/runtime/vulkan/shader/skin_retouch.slang`.
   Register them in `altraw/src/vulkan/CMakeLists.txt`. Preserve upstream notices and identify adaptations.
2. Update `grade_schedule.cpp`, `NeighborExecutor` and `vulkan_neighbor_dispatch.cpp`.
   Schedule one Detail operation before Clarity. Skip inactive work before reserving scratch.
   Preserve the histogram and HLS sample after the last Detail operation.
3. Reserve two horizontal and two vertical RGB results through the existing scratch owner.
   Finish vertical reads before the apply pass writes. Use the same allocation description in
   `compiler/scene_memory.cpp` and execution. Include actual packing, alignment and simultaneous lifetimes.
   Release horizontal storage after its last reader. Check aliasing and barriers for consecutive grades.
4. Supply the scaled support to the region planner. Use the same algorithm for preview, Inspect and export.
   Keep original scene reads valid until the final grade blend. Never bind the AI mask inside the filter.

**Success** — Grade schedule → memory admission → horizontal → vertical → retouch → remaining grade operations → one blend.
**Failure** — Propagate allocation or Vulkan errors through the renderer. Keep the last valid frame.
Follow the existing single out-of-device-memory retry rule. Never reduce resolution or substitute a Gaussian pass.

- [x] Run V. `RetouchReducesMiddleBandAndKeepsFineDetail` measures bands on synthetic skin with Texture at 100.
- [x] `RetouchMaskAndMixApplyOnce` checks a fractional mask with Exposure and a separate observation pass.
- [x] `RetouchRegionMatchesFullFrame` checks corners, odd extents, maximum radius and adjacent regions.
- [x] `RetouchScratchMatchesPlacement` checks forecast, actual lifetime, aliasing and zero work when inactive.
- [x] Record finite output, alpha, HDR, hue wrap and edge behavior for both modes.

##### SR5 completion record (2026-12-31)

**Complete** on `docs/skin-retouch` after `2f86c5c58`. The three Slang kernels adapt
OpenSkinRetouch revision `2dcebc41cc372f5a36db6771536753bc9ed47db0`. See the upstream
links in [Color Grade processing](#color-grade-processing) and notice 36.

**Call paths**

```text
BindAndScheduleGrade -> active Detail operations -> DescribeSceneMemory -> frame placement
GradeExecutor -> NeighborExecutor::ExecuteGrade -> VulkanNeighborOps::ExecuteSkinRetouch
  -> skin_filter_h -> skin_filter_v -> skin_retouch -> Clarity -> Sharpen -> tone and color
  -> one Grade blend, after any observations of the unmixed output
Device allocation error -> cancel unpublished work -> release GPU caches -> repeat the same request once
  -> second device memory error reaches the caller -> previous host pixels remain valid
```

The existing region planner adds the two-scale support. The kernels split each offset into
an integer displacement and a fraction before adding the pixel position. This keeps the tap
weights independent of the crop origin. Both filters measure Oklab differences on the original
scene. They sum linear AP1 differences from the center, which preserves a constant field.
The apply pass reads only its own input pixel. It reads the existing Grade slot and has no
mask input. When retouch ends the grade, the existing point pass applies any required blend.

**Executed checks**

| Test | Observed result |
| --- | --- |
| `RetouchReducesMiddleBandAndKeepsFineDetail` | On the RTX 3080, Neutral Gray at Smoothing 100, Texture 100 and Radius 6.5 retained 97.13%, 55.32% and 94.86% of the 144, 18 and 2 pixel amplitudes. Halving Smoothing gave one quarter of the middle-band change. Frequency Separation at Texture 100 preserved RGB exactly. |
| `BothModesPreserveSceneRangeAlphaAndEdgesInPlace` | The separate and in-place outputs agreed exactly. Fractional alpha survived. The negative red channel remained negative and HDR blue stayed above one. The maximum linear change as a fraction of the channel step was 0.4192% and 0.9696% on NVIDIA. Both were below 1%. |
| `HueUsesTheShortArcAndColorControlsWorkWithoutSmoothing` | Both modes moved 172° toward 188° across the signed hue boundary. Gray was unchanged. Chroma, shadow, rosiness and negative brightness each worked alone. |
| `RetouchMaskAndMixApplyOnce` | R8 ramp × 0.4 Mix agreed within 0.000002 with and without Exposure. Zero coverage preserved the input. The curve histogram and HLS sample read unmixed pixels. |
| `RetouchFeedsClarityThenSharpenAcrossGradeBoundaries` | One grade matched the three ordered grades. A second retouch changed the image and repeated exactly. |
| `RetouchRegionMatchesFullFrame` | Both modes used Radius 64 on a 1024 × 768 frame. All four corners and three adjacent odd regions matched the full frame on NVIDIA with zero maximum absolute error. |
| `RetouchScratchMatchesPlacement` | Four packed RGB32F planes at 97 × 65 requested 302,640 bytes. Packed storage used 348 bytes of padding in one 16 MiB slab. Exact storage peaked at 303,104 bytes across four aligned slabs. Both ended with zero used bytes. Radius alone and zero Mix allocated nothing. |
| `InactiveRetouchPreservesLegacyPixelsAndBrightnessAddsOnePass` | The old grade retained all channels with inactive settings. Brightness added one operation. A hidden grade compiled no pass. |
| `RetouchRenderRetriesOnceAndKeepsThePreviousHostFrameOnFailure` | One injected allocation failure recovered. Two consumed both faults and returned the device memory error. The previous host frame stayed unchanged. A new request rendered the changed edit. |

The forecast and recorder use the same allocation order. They reserve the vertical pair first.
The dispatch barrier protects the two horizontal results through their final read.
A packed arena rewinds to the inner mark. Exact release waits and returns the two horizontal
slabs. The final pass then releases the vertical pair. The next grade can reuse the space.

**Windows verification**

MSVC x64 Debug with Vulkan validation. Configure, nine target builds, discovery, the final
run and both device repeats exited 0. The NVIDIA GeForce RTX 3080 Laptop GPU used Vulkan
1.4.341. The Intel Iris Xe used Vulkan 1.4.323.

| Selection | Discovered | Passed | Failed | Skipped | Disabled | Time |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| V on NVIDIA | 194 | 191 | 0 | 1 | 2 | Included below |
| Pipeline cache, point sample, neighborhood and selected DAG cases | 74 | 74 | 0 | 0 | 0 | Included below |
| Combined NVIDIA run | 268 | 265 | 0 | 1 | 2 | 172.36 s |
| Grade Detail repeat on NVIDIA | 18 | 18 | 0 | 0 | 0 | 10.44 s |
| Grade Detail repeat on Intel | 18 | 18 | 0 | 0 | 0 | 18.87 s |

Intel also reported zero region error in both modes and the same storage counts.
`MixerBranchCountsReportPeakStorage` requires Release. CTest disabled
`ThreeGradesKeepTwoWorkBuffersDuringExposureChanges` and
`ExposureChangesRenderFullSizeAndInspectionRegions`. The vendor check found no issues
in the three modules and exited 0.

Use the [Windows setup](#verification-commands) above the example build loop, then run the following.

```powershell
$env:LINK = '/CGTHREADS:2'
$targets = 'VulkanGradeDetailTest VulkanPrimaryGradeTest VulkanMaskTest RenderMemoryPlanTest ExportMemoryTest VulkanComputePipelineCacheTest VulkanPipelinePointSampleTest VulkanNeighborhoodTest GpuDagRawInputTest'
foreach ($target in $targets.Split(' ')) {
  cmd /c scripts\msvc_env.cmd --build --preset win_debug --parallel 4 --target $target
  if ($LASTEXITCODE) { throw $target }
}
$env:ALCEDO_VULKAN_DEVICE = 'RTX 3080'
$tests = '^(VulkanGradeDetailTest|VulkanPrimaryGradeTest|VulkanMaskTest|RenderMemoryPlanTest|ExportMemoryTest|VulkanComputePipelineCacheTest|VulkanPipelinePointSampleTest|VulkanNeighborhoodTest)\.|^GpuDagRawInputTest\.(GradeSchedule\.|NeighborExecutor\.|DrtPostSchedule\.|GpuDagAdjustmentRuntime\..*Retouch|GpuDagGraphCompiler\..*Grade.*Order|GpuDagResultContentKey\..*Retouch)'
ctest --test-dir build/debug -N -R $tests
ctest --test-dir build/debug -j 1 --no-tests=error --output-on-failure -V -R $tests
$tests = '^VulkanGradeDetailTest\.'
foreach ($device in 'RTX 3080', 'Iris') {
  $env:ALCEDO_VULKAN_DEVICE = $device
  ctest --test-dir build/debug -N -R $tests
  ctest --test-dir build/debug -j 1 --no-tests=error --output-on-failure -V -R $tests
}
python scripts/vulkan/spirv_vendor_lint.py build/debug/shaders/vulkan/skin_filter_h.spv build/debug/shaders/vulkan/skin_filter_v.spv build/debug/shaders/vulkan/skin_retouch.spv
```

**Kernel checks on two other systems**

A temporary Vulkan test program dispatched the three compiled modules on a 192 × 51 work
buffer with the synthetic bands above. It checked range, finite values, alpha and retained
amplitudes in both modes. Both runs exited 0. The permanent test in
`vulkan_skin_retouch_test.cpp` exercises the same signals through the Windows runtime.

| Device | Neutral Gray broad / middle / fine | Frequency Separation fine at Texture 0 |
| --- | --- | ---: |
| Apple M4, MoltenVK 1.4.2, Vulkan 1.4.357 | 0.971341 / 0.553191 / 0.948568 | 0.0747372 |
| Ubuntu 22.04 on WSL, llvmpipe LLVM 15.0.7, Vulkan 1.3.255 | 0.971341 / 0.553192 / 0.948569 | 0.0747378 |

```sh
# macOS
clang++ -std=c++20 -I/opt/homebrew/include -L/opt/homebrew/lib -Wl,-rpath,/opt/homebrew/lib check.cpp -lvulkan -o check && ./check
# Linux
g++ -std=c++20 -I/mnt/d/misc/VulkanSDK/Include check.cpp -l:libvulkan.so.1 -o check && ./check
```

**Corrections and limits**

- MSVC reported C2628 because a Windows macro used the name `small`. Renaming the member
  to `small_scale` fixed the build.
- The first edge test assumed a constant result even where fractional taps cross the step.
  The observed ACEScc change was 0.0000754 against a limit of 0.00001. The test now limits
  each linear channel change to 1% of its step and checks constant areas away from the edge.
- The first retry test supplied decoded pixels to Interactive, which requires encoded bytes.
  Batch accepts these pixels and bypasses the static plan cache. An assertion on cache use
  then failed in the combined run (CTest exit 8). The corrected test checks consumed faults,
  the returned error, the retained frame and recovery. It injects allocation failures.
- Only Windows ran the AltRaw runtime tests. Linux exposed only a software Vulkan device.
  The full suite and offscreen QML input tests did not run. SR6 covers controls.
  Portrait review and real photo export belong to SR7.

The change spans 19 files (+1009/−46). The implementation, notices, build and tests
account for 18 files (+881/−38). The remaining file is this plan.

### SR6 Expose both features in the editor

1. Confirm the mock against the controls above. Extend `EditorAiMaskPanel.qml` and
   `EditorAiMaskTool` with five actions. Register icons and translated names through the existing resources.
2. Extend `editor_detail_fields.hpp`, `editor_adjustment_pipeline.cpp` and `EditorDetailControls.qml`.
   Show Skin Retouch only for a Color Grade. Update the transfer catalog, history labels and translations.
3. Reuse the existing load-only control updates and edit transactions.
   Check node changes, workspace return, version switches, reset and copy across photos.
4. Test initial model setup, missing permissions and failed tasks on the existing worker path.
   Retain the user's active grade, mask and unsaved edits on a failed action.

**Success** — Task button → confirmed mask → grade slider → preview → one history edit per committed change.
**Failure** — Task or field error → existing error display → previous values and selection remain visible.

- [x] Run M, D, V and U. `RetouchFieldsFollowSelectedGrade` checks selection changes without new history.
- [x] `PortraitTaskFailureKeepsSelection` checks task failure and explicit retry.
- [x] Check keyboard use, accessible names, narrow layouts and both languages in the running application.

##### SR6 completion record (2026-12-31)

**Complete.** PR #1765 on `docs/skin-retouch` starts this phase at `e5545b824`.
The user approved the revised mock and five icons before the product UI changes.
General and Portrait each wrap within the available width. All Skin and Body Skin use
the same person. A dashed head marks the excluded face. The user requested the faceless
hair outline. The other two icons are Material Symbols Face and Tabler Shirt.

**Success path.** Task button → `EditorAiMaskTool::addTask` → worker → `AiMaskEditSession`
→ confirmed mask asset and history. A selected Color Grade exposes nine controls in Detail.
The slider model previews each change and commits on release. The preset model submits
one complete `SkinRetouchPayload` to that grade. The existing edit controller, document
and Vulkan renderer produce the frame. The panel, History and Copy read the same values.
The document stores no preset index.

**Failure path.** A failed installation read reports the error before the tool requests
a runtime or opens an edit. A task failure leaves the previous session view and temporary
history intact. An explicit retry uses the same worker path. The field owner rejects a
write to a DRT node. Invalid values fail before mutation.

**Verification.** Windows Debug, RTX 3080 Laptop GPU, Vulkan validation enabled.
Used the [Windows commands](#verification-commands) with M, D, V and U. Built each target
separately with four jobs and limited linker threads. Added these test targets and selected
only the AI Mask edit service and Detail cases in the two larger UI targets.

```powershell
$extra = 'EditorParameterCatalogTest EditorPanelProjectionTest EditorPipelineCommandServiceTest ' +
         'EditorDetailInspectorTest EditorAiMaskModelSetTest EditorAiMaskPanelQmlTest ' +
         'EditorAdjustmentSnapshotQmlTest SimplifiedChineseCatalogTest EditorAdjustmentModelTest ' +
         'EditorComparisonServiceTest'
$all = ($groups.M, $groups.D, $groups.V, $extra) -join ' '
$names = $all.Split(' ') | Where-Object { $_ -notin @(
    'EditorComparisonServiceTest', 'EditorAdjustmentSnapshotQmlTest') }
$pattern = '^(' + ($names -join '|') + '|EditorComparisonServiceTest\.EditorAiMaskEditServiceTest' +
           '|EditorAdjustmentSnapshotQmlTest\.EditorAdjustmentSnapshotQmlTest\.[^.]*Detail.*)(\.|$)'
ctest --test-dir build/debug -N -R $pattern
ctest --test-dir build/debug -j 1 --output-on-failure --no-tests=error -R $pattern
build/debug/altraw/src/alcedo_main.exe --verify-qml-imports
```

All builds, discovery and the final import check exited 0. CTest found 557 distinct cases.
The combined run took 254.16 s and exited 8 with 553 passes and one failure. The new
180 px assertion read the prompt strip before the layout had finished changing width.
The test now waits for both rows to settle. Rebuilt and reran `EditorAiMaskPanelQmlTest`
and `EditorParameterCatalogTest` after formatting the catalog assertion. Both passed
(65/65, 9.31 s, exit 0). The narrow case also passed five consecutive runs
(`--repeat until-fail:5`, exit 0). The final results across these runs are 554 passed,
zero outstanding failures, one Release-only Mixer measurement skipped and two existing
Vulkan Primary Grade measurements disabled. The 554 passes cover M (86), D (112),
V (191), catalog, projection and command services (101), and editor tests (64).

- `RetouchFieldsFollowSelectedGrade` used the production editor and a RAW image. The
  preview reached the display. One drag made one edit. Switching grades and returning from
  Library preserved the values. A first assertion expected the hidden panel cache to clear
  on DRT selection. The session keeps hidden values. The test now checks that DRT rejects
  the write and that both grades retain their values and history.
- `RetouchPresetIsOneEditAndFollowsVersionAndPhoto` checked one complete edit, the
  None → Soft history text, reset, Undo, Redo, version checkout and a neutral second photo.
  The transfer tests checked grade selection and independent version values.
- `PortraitTaskFailureKeepsSelection` injected a failed worker reply. The recipe, edge
  adjustments and pixels stayed intact through failure and returned after undoing the retry.
  `PermissionDeniedKeepsEditsAndAllowsExplicitRetry` injected a filesystem permission
  error at model lookup and checked the grade, edit, history, retry and runtime calls.
- Two native application runs per language used the production QML, resource icons and
  compiled translations in a temporary window with a recording tool and sample values.
  A standalone file import initially duplicated the module registration. The check used the
  application's normal module entry. Tab visited all five actions in order. Space submitted
  each expected task. Accessible names matched the English and Simplified Chinese labels.
  Tab moved from Preset to Smoothing. The Natural settings and expanded controls were legible.
  At 260 logical px the five actions fit on one row. At 220 px Clothes wrapped. The first
  narrow check exposed clipped Add/Subtract and slider values. The two tool strips now
  take separate rows when needed. The 180 px QML test also checks the action bounds and
  busy state. The temporary window was removed before the final build.

**Limits.** The real controller and service checks ran separately from the window checks.
No synthetic offscreen input, full suite, other OS, live portrait model run or new export
measurement was part of this phase. SR7 covers real portraits, preset quality, memory and
full-resolution export. The existing v1 installation still requests a model update for
portrait actions. SR6 does not publish the v2 package.

**Size.** 39 files (+1,315/−82), including this record, the translation catalog and icon notices.

### SR7 Verify portraits and export

1. Use rights-cleared photos outside Git. Include varied skin tones, backlight, mixed light, multiple people,
   a body without a visible face, small faces, colored clothes and a scene without people.
2. Inspect all five overlays before and after corrections. Check hairlines, eyes, brows, lips and clothing.
   Record unwanted selection separately from color or texture defects. Check the 256-pixel grid on small subjects.
3. Test manual-only retouch without the model. Reopen a confirmed AI mask with the sidecar unavailable.
   Check the full frame, 100% Inspect, a cropped region and a full-resolution export at the same settings.
4. Record cold and warm inference counts, adjustment time, peak scratch and export placement on the tested GPU.
   Check a constrained budget with the current simulator. Record the real error when admission fails.

**Success** — Saved edit → reopen → render and export with the same selection and grade.
**Failure** — Missing stored asset or refused export → report the specific error. Keep the saved edit intact.

- [x] Run P, R, M, D, V and U. Add `BodyOnlyRetouchChangesSkinWithoutFace` and
      `ManualRetouchNeedsNoModel` to the relevant owner tests.
- [x] Complete the matrix below. Record the portrait review separately from automated tests.

##### SR7 completion record (2026-12-31)

**Status.** Complete in Windows Debug on `docs/skin-retouch`, based on `afbc409ad`. 13 files (+617/−21).
This phase adds CLI access first so that the checks use the same editor, assets, history and
Vulkan export path as the panel. It changes no saved format, model, preset values or shader.

- Read `nodes.graph`. Insert a serial grade on the edge from the primary grade to DRT with
  `nodes.insert`. Use its returned `node_id` for the commands below. The test RAWs start at
  +1.5 EV on the primary grade. Masking that grade also restricted the exposure and darkened
  the background and excluded features. A new grade starts at zero exposure.
- Call `masks.add_ai` with `node_id`, `tasks: [{"task":"face_skin"}]`, `feather_px: 2` and
  `expand_px: -1`. Each step can add or subtract. Begin with Add. One worker uses one image.
  A failed step discards the candidate. A successful command returns the inserted mask ID
  and history head after the frame arrives. Read the recipe and edge values with `masks.list`.
  Use `masks.add` and `masks.set_operation` to subtract a Brush.
- Call `editor.skin_retouch_preset` with that grade and `preset` set to `Natural`, `Soft`,
  `Even Skin Tone` or `None`. This replaces all nine fields in one attributed edit.
  Use `editor.batch_set` with `grouped: true` to adjust the `grade_skin_retouch_*` fields.
  Use `render.preview` for the overlay, coverage, full frame and region. Save the project
  and call `export.run` with `resize_mode: "original"`.
- The first headless attempt failed with “No viewport coverage channel is bound” and kept
  the history empty. A frame sink with no viewport now leaves coverage display to
  `render.preview`. The GUI still sends candidates to its viewport.

**Executed paths**

```text
masks.add_ai → EditorAiMaskTool → AiMaskEditSession → CommitAiMaskEdit
  → stored asset and history → frame → CLI mask ID → project.save → reopen → export.run
Body Skin then Hair on the handshake → Hair absent → cancel → unchanged head and empty list
  → explicit Body Skin retry → stored selection
```

**Portrait review.** Local [Signature Edits RAWs](https://www.signatureedits.com/free-raw-photos/)
and [Unsplash photographs](https://unsplash.com/license) stayed outside Git. The review covered
ten RAWs and seven JPEGs. Four RAWs have saved corrections. Other samples exercised selection,
lighting and exclusions. The following are observations on these photos.

- **Selections.** On SE002, Skin covered the face, neck, arms and hands. Face Skin included
  brows, eyes and lips. Body Skin separated the arms and chest. Hair picked up the braids.
  Clothes picked up the dress and part of the turquoise wrap. The wrap and fingertips showed
  incomplete boundaries. Checked each overlay before and after subtracting a brush. Exposure
  also worked on Hair and Clothes. Face Skin included part of the yellow leaf on SE163.
  A handshake without faces produced Body Skin and a false Face Skin response on the hands.
  Small backlit heads merged at the 256-pixel grid. The restaurant scene missed some distant
  faces. On SE347 the face paint broke up coverage. On the empty lake all five tasks returned
  no class reaching 0.5 and kept the previous head. Feather did not correct classification.
- **Tone and texture.** Used the original Soft on SE076, Natural on SE086 and SE163 and Even Skin Tone
  on SE002. Smoothing / Texture / Brightness were 64/87/13, 48/86/11, 46/89/31 and 56/83/14
  respectively. Subtracted brows, eyes and lips and the leaf on SE163. At 1440 pixels the
  cheek transitions softened, freckles remained visible and the studio highlights retained
  shape. SE379 retained two distinct complexions beside the colored blanket. No visible
  seams or abrupt clothing color transfer appeared on the corrected samples. Low fractional
  coverage extends beyond obvious skin. Every zero code in the four 8-bit mask renders matched
  the original preview pixel exactly. These photos do not establish accuracy for all skin tones.

**Reopen and export.** Set `ALCEDO_MIND_BINARY` to a nonexistent file in a new host.
A new Skin request returned “Semantic runtime binary was not found” and left the masks and
head intact. Reopened the four edits from one packed project. Decoded 1440-pixel
previews, a 1305 × 1920 region on SE076 and all four full-size quality-97 JPEGs matched
their own pre-close renders pixel for pixel. Sizes were 2640 × 3960, 5488 × 3662,
5788 × 3862 and 3662 × 5488. The two four-image export waits took 7.98 s and 8.76 s.
The v1 installation returned `updateRequired` for Skin and then ran Subject successfully.

**Measurements.** NVIDIA GeForce RTX 3080 Laptop GPU, 8192 MiB, driver 610.62,
Vulkan 1.4.341 and DirectML device 0. First Skin took 1224 ms including 1211 ms load.
A separate five-task SE002 recipe logged one 623 ms run including 609 ms load, then
four tasks with no additional model run. The entire CLI call took 7.84 s including coverage and commit. A separate
live provider test reported 0 ms model time on the warm read. Separate mask edits unload
the model. Presets took 346–435 ms and grouped adjustments 292–371 ms across four calls each,
including CLI launch, commit and presentation. These are not shader timings.

- At 1536 × 1024 the four scratch planes used the planned 75,497,472 bytes. Queue reuse
  needed no swap. Forecast was 158,355,344 bytes and live peak was 132,140,944.
  A constrained export reported `DeviceLimit` at Sensor upload / RGB samples with a deficit
  of 18,878,576 bytes. The retained edit exported after explicit retry.
- The 6000 × 4000 simulator counted 1,152,000,000 bytes of scratch. With pressure on
  2 GiB VRAM / 16 GiB RAM it refused PrimaryColorGrade / Skin small with Device heap limit.
  With 8 GiB / 32 GiB the planned peak was 1,952,814,336 bytes with no swap.

**Verification.** Built the P, M, D, V and U groups with the Windows commands below.
Also built `AutomationMaskCommandsTest`, `AutomationEditorCommandsTest`, `VulkanExportTest`,
`EditorDetailInspectorTest`, `EditorAiMaskModelSetTest`, `EditorAiMaskPanelQmlTest`,
`EditorComparisonServiceTest` and `AiSidecarRuntimeServiceTest`. Selected the corresponding
CTest prefixes, limiting the last two to `EditorAiMaskEditServiceTest` and
`PortraitProviderFeedsOneSessionAndReusesCachedImage`. Set `ALCEDO_SEMANTIC_LIVE_RUNTIME_PATH`
and `ALTRAW_PORTRAIT_MODELS` to the local Debug sidecar and v2 installation.

- Python package checks passed 20/20. Rust segmentation passed 102 with one ignored provider
  comparison. Both commands exited 0. The live Windows provider ran separately.
- CTest discovered 499 distinct cases. The first run took 396.10 s and exited 8. The
  inspector assertion expected InteractivePrimary even after QualityBase arrived. It now
  compares the 100% patch with its corresponding full-frame cell and rejects DetailPatch
  on the main display. The simulation fixture now matches its normalized bounds to a
  768 × 1536 asset. A separate export timing test measured 8.010 ms against 8 ms. Its
  unchanged rerun measured maxima of 7.002, 7.023 and 6.955 ms. An earlier preset test
  read the head before submitting the edit. It now sequences the two calls explicitly.
  The three failed cases and all CLI mask cases passed on rerun (13/13 in 45.72 s, exit 0).
  Final results were 496 passed, one Release-only mixer measurement skipped and two
  existing Vulkan measurements disabled.
- `ManualRetouchNeedsNoModel` exercised a Brush without a model. The body-only Vulkan case
  checked selected skin, unchanged exclusions, the missing asset key and explicit recovery.
  The grade tests covered inactive scratch, middle-band reduction, fine detail, alpha,
  scene range, fractional coverage, region boundaries and failure recovery. Editor and
  document tests covered preset replacement, Undo, Redo, versions, paste and photo switches.
- Builds, discovery and `alcedo_main --verify-qml-imports` exited 0. Left the first-run
  privacy choice untouched. Opened a copy of the saved project in `alcedo_studio_test_host`
  with `--reuse-project`. The native editor showed the SE002 serial grade with the AI and
  subtractive Brush rows, exposure 0.00, Custom, Smoothing 56 and Preserve Texture 83.
  The 100% Detail view showed the pores and nose highlight.
- Skipped synthetic offscreen input and the full suite. Linux Vulkan, macOS MoltenVK and
  Core ML were unavailable on this Windows host. No v2 package was published.

##### SR7 follow-up on Soft and upstream coverage (2026-12-31)

This follow-up changes four files (+74/−10). The first review judged the full frame with several adjustments enabled. It did not isolate
smoothing. Soft retained too much fine detail. At full coverage and unit color weight, the
old Neutral Gray setting attenuates the fine band by only 0.60 × 0.38 × (1 − 0.75) = 5.7%.
Frequency Separation at 85/35 attenuates it by 55.25% before the grade blend. Radius is 12
source pixels. The other five fields keep their previous values. Natural and Even Skin Tone
are unchanged. The panel and CLI use the same preset table. A document stores the nine
values. The previous Soft values now read as Custom and retain their previous rendering.

**Portrait check.** Used four local [Signature Edits](https://www.signatureedits.com/free-raw-license-terms/)
RAWs. Compared no retouch, old Soft and new Soft on the same serial grade. Kept Face Skin,
Feather 2, Expand −1 and subtractive brush corrections fixed. Protected eyes, brows, nostrils,
lips and painted details. Raised primary exposure from +1.50 to +3.65 EV on the dark umbrella
portrait for all three renders. The source metadata does not identify the subjects' ethnicity.

| RAW | Full resolution | Cheek box | Eye box | Old Soft | New Soft |
| --- | --- | --- | --- | ---: | ---: |
| SE206, fan | 3992 × 5992 | 241,304–257,322 | 248,290–261,295 | 5.59% | 45.70% |
| SE346, umbrella | 4016 × 6016 | 369,366–391,391 | 349,341–371,347 | 6.28% | 46.10% |
| SE249, jewelry | 3456 × 5194 | 351,268–399,320 | 340,200–383,218 | 6.68% | 46.11% |
| SE245, garden | 3992 × 5992 | 379,334–393,348 | 383,324–392,328 | 7.80% | 28.07% |

The last two columns measure the reduction of local detail contrast relative to no retouch.
Scale each box from a 600 × 900 grid to the original output and round each bound. Read
the full-size PNG in grayscale with OpenCV. Subtract the Gaussian at sigma 4 from the one
at 0.8 px using 18 px of support around the box. Compare the standard deviation inside it.
Eye contrast changed by at most 0.11% with the new preset. This measures texture and noise
together. It does not measure blemish removal. The garden portrait retained raised spots.
The painted mark and lashes on the umbrella portrait remained visible at full size.

**Source comparison.** Checked the [OpenSkinRetouch revision used by SR1](https://github.com/alfred8huang/OpenSkinRetouch/tree/2dcebc41cc372f5a36db6771536753bc9ed47db0)
against upstream HEAD. Both resolved to `2dcebc4`. Compared the conversion helpers, GLSL,
Metal kernels and Swift configuration with the Rust mask path and Vulkan grade. This was
a source audit. It did not compare pixels between engines.

| Upstream operation | AltRaw behavior |
| --- | --- |
| Six-class segmentation and hair suppression | The Rust portrait code keeps the 0.85 hair factor for face, body and combined skin. Hair and Clothes remain separate tasks. |
| Two-scale Oklab filters and reconstruction | Both modes, the 11/13 sample filters, 2.15 radius ratio, hue, saturation, shadow, rosiness and brightness are present. The weak Soft result came from preset values. |
| Five guided refinement passes and optional RG packing | Omitted by design. Upstream solves local linear coefficients on a perceptual guide and optionally remaps low/high mask cuts. AltRaw uses the shared RGB-guided joint bilateral upscale, Feather and Expand. It has no equivalent cut controls. |
| Global Oklch reference and nearest face anchors | Upstream accepts references from the host. AltRaw uses the local broad filter for hue and chroma and 0.68 as the shadow reference. There is no face-wide or per-person reference supplied to the kernel. |
| Strict body weighting and fractional coverage | Upstream combines face and body weights by maximum and rejects body pixels without a valid reference. Its mask enters the smoothing amount. AltRaw accepts body-only and manual selections and blends the grade mask once at the end. Soft boundaries can therefore differ, especially in Neutral Gray. |
| Execution and color handling | AltRaw uses scene-linear AP1 within the ACEScc grade and the shared region support. It omits the Swift and native Metal host, direct sRGB and P3 output branches and their gamut searches. Upstream can skip decomposition for brightness or rosiness alone. AltRaw uses the broad result for local color weighting even then. |

Neither implementation includes automatic eye or lip exclusion or spot healing.
These differences do not imply a missing smoothing pass. This change affects preset values only.

**Verification.** On Windows Debug, built `alcedo_main`, `AutomationMaskCommandsTest`,
`EditorDetailInspectorTest`, `EditorAdjustmentSnapshotQmlTest`, `AdjustmentTransferCatalogTest`
and `VulkanGradeDetailTest` with the wrapper below. CTest discovered and passed all 70 selected
cases with `-j 1` in 243.25 s. The QML import check passed. CLI readback checked all nine
settings. The editor test also checked Mode across preset changes, Undo, Redo and photo switches.
Reopened a project copy with a missing sidecar. Reapplying Soft made no edit. Undo restored
the old values and Redo restored the new ones. During concurrent tests one of four exports
was refused at Export / Geometry with DeviceLimit on heap 0 and a 332,843,536-byte deficit.
An explicit repeat of the same batch after the tests succeeded. All four full-size JPEGs
matched the first exports after decoding. No model or shader changed. The full suite and
other platforms did not run.

## Acceptance matrix

| Case | Required observation |
| --- | --- |
| Five tasks on one cached photo | One inference. Hair and Clothes work with ordinary adjustments. |
| Old package or failed conversion | Original tasks still work. A new task reports the missing or invalid model. |
| Soft edges and exclusions | Fractional coverage survives. Excluded pixels stay unchanged after retouch and Exposure. |
| Body only and manual Brush | Both change selected skin without any face anchor. No hidden model request occurs. |
| Neutral controls or zero coverage | Original pixels and alpha remain unchanged. Inactive controls allocate no retouch scratch. |
| Pores, blotches and shadows | Middle-band variation falls. Texture at 100 retains fine detail. Broad shading remains with shadow adjustment off. |
| Multiple people | Local references keep different skin tones distinct. Check skin next to high-contrast colors for bleeding. |
| Undo, Redo, versions, paste and reopen | The intended grade and saved mask return. No model result leaks across images. |
| Inspect, region and export | Same-scale regions agree at their borders. No seams, nonfinite pixels or unintended SDR clipping appear. |
| Failure and recovery | An explicit retry can succeed. The previous edit survives missing assets, model failure and memory refusal. |

## Verification commands

Run from the repository root. The phase letters below select command groups.
Use the existing Windows debug preset with tests and Vulkan enabled. Configure again after build changes.
Run one build at a time. Limit build jobs to four and link large targets separately.
Use the current repository linker limits. Check test discovery before each targeted run.

```powershell
# P includes the package tests below and the P group in Windows setup.
python -m unittest discover -s scripts/ai_models/tests -p test_ai_model_packages.py
# R runs the Rust segmentation tests.
cargo test --manifest-path rust/puerh_mind/Cargo.toml segmentation

# Windows setup
cmd /c scripts\msvc_env.cmd --preset win_debug -DALCEDO_BUILD_TESTS=ON -DALCEDO_ENABLE_VULKAN=ON
$env:PATH = "$PWD\build\debug\vcpkg_installed\x64-windows\debug\bin;$env:PATH"
$groups = @{
  P = 'AiModelPackageManifestTest AiModelPackageServiceTest'
  M = 'SegmentationClientTest AiMaskSegmentationServiceTest AiMaskEditSessionTest AiMaskCoverageTextureTest MaskAssetStoreTest'
  D = 'PipelineDocumentCheckpointTest EditorDetailFieldsTest EditorAdjustmentPipelineTest DocumentTransferTest AdjustmentTransferCatalogTest'
  V = 'VulkanGradeDetailTest VulkanPrimaryGradeTest VulkanMaskTest RenderMemoryPlanTest ExportMemoryTest'
  U = 'alcedo_main'
}
# Select the C++ groups for the phase. This example runs SR5.
foreach ($target in $groups.V.Split(' ')) {
  cmd /c scripts\msvc_env.cmd --build --preset win_debug --parallel 4 --target $target
  if ($LASTEXITCODE) { throw "Build failed for $target" }
  if ($target -eq 'alcedo_main') { continue }
  ctest --test-dir build/debug -N -R "^$target\."
  ctest --test-dir build/debug -j 1 --no-tests=error --output-on-failure -R "^$target\."
  if ($LASTEXITCODE) { throw "Tests failed for $target" }
}
```

For U, launch the built application and check the real panel. Record skipped offscreen input checks.
For macOS, use `cmake --preset macos_debug -DALCEDO_BUILD_TESTS=ON` and
`cmake --build --preset macos_debug --parallel 4 --target VulkanGradeDetailTest`.
Run the same selected groups with `ctest --test-dir build/macos-debug -j 1 -R '^VulkanGradeDetailTest\.' --output-on-failure`
for that target. Adapt the target name for each group.
Record Windows DirectML and macOS Core ML model runs separately from Vulkan renders.
Check Vulkan rendering on Windows, Linux and macOS. Use MoltenVK on macOS.
Use operation invariants and same-render region checks. Do not compare Vulkan with another backend or stored pixel values.

## Risks and completion rules

- If a source owner or package format changes, update the affected steps before coding.
- If small faces lose boundaries, record overlays and false selections in #1584. Do not hide the error with more Feather.
- If scratch exceeds the forecast, correct the allocation description before accepting the phase.
- If the visual review finds color shifts, record the affected setting and reproduction in #1584.
- Store temporary evidence in `build/tmp/skin_retouch/`. Record durable measurements in this document before cleanup.
  Keep private portraits outside the repository. Distinguish failed, skipped and unavailable checks.

### Completion template

Copy this table into each phase when work starts. Keep prior failures and their resolution.

| Record | Evidence |
| --- | --- |
| Phase, date, status, branch and revision | |
| Modules, actual diff size, behavior and omissions | |
| Success path, error path and retained state | |
| Commands, exit codes and discovered, passed, failed and skipped counts | |
| Hardware, provider, timings, memory and evidence location | |
| Manual review, unavailable platforms and remaining defects | |
