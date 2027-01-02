<!-- Copyright 2026 Yurun Zi -->
<!-- SPDX-License-Identifier: Apache-2.0 -->

# Spot healing for dust and blemishes

Planned on 2026-12-31. Revised on 2027-01-01. [Feature #1768](https://github.com/zidage/AltRaw/issues/1768) owns SH1 through SH9.
This standalone plan uses [AltRaw 0aafb8d8d](https://github.com/zidage/AltRaw/tree/0aafb8d8d60efd381079e6db51b1ba88a374f20d).
SH1 through SH9 are complete. See the [workflow results](#sh9-completion-record-2027-01-01).
The [SH9 CLI extension](#sh9-spot-healing-cli) adds direct commands for individual repairs and batches.

## What photographers need

A dust spot can recur at the same position across a series of photos.
On the first photo it covers clear sky. On the next it covers a roof.
Let the photographer click once to remove the spot.
Let them reuse the position and choose fresh texture on each photo.

In a portrait, one raised blemish can remain after a photographer evens out the skin.
The [SE245 garden portrait](skin_retouch_plan.md#sr7-follow-up-on-soft-and-upstream-coverage-2026-12-31)
showed this limit. A stronger smoothing setting also changes nearby pores.
Let the photographer replace just the blemish with texture from clean skin.
They can keep freckles, move the source and change the grade afterwards.

The **target** is the area to repair. The **source** is the area that supplies texture.
A **repair** pairs one target with one source. A **patch** is the local image data for an operation.
Only the repair belongs to the photo edit. Keep the original file intact.

## Product decisions

1. Give each photo Version its own ordered repairs. Keep them in the pipeline document beside Geometry.
2. Run Spot Healing inside Develop, after Lens and before Geometry and Camera Color.
   Apply the same order before raster color conversion. Keep this stage fixed outside Color Grade.
3. Use Poisson blending for Spot Heal and Heal. Offer Clone as an explicit choice.
4. Keep both positions in full-image ReferenceSpace, the image coordinates before the user's rotation and crop.
5. Keep the source after selection. Only creation, explicit search and dust sync can start a search.
6. Click Spot Healing beside the Mask tools to open a temporary panel. Radius is the only brush parameter.
7. Undo individual actions inside the session. Finish writes one photo edit. Cancel restores the opening state.
8. Let the user correct any source. Transfer spots only on explicit selection. Keep repairs out of presets.

A photographer often adjusts white balance or straightens a horizon after removing dust.
Neither action changes the original texture at a given reference position.
Solve on the post-Lens grid so a slider drag can reuse the same patches across frames.
Putting the solve between Geometry and Camera Color would still tie it to the resampled grid.

A repair determines the content that every downstream branch sees.
A Grade mask or a Mixer weight could otherwise bring the dust back.
The target already defines the blend area. A portrait selection cannot describe the source.
Keep Skin Retouch, Grade Mix, mask algebra, camera processing and DRT controls unchanged.

An empty or entirely inactive list must add no GPU pass, image allocation, pipeline variant or search.
Keep the existing graph edges and cache behavior in that case.
Do not require a model, a face selection or a sidecar.
This work excludes automatic blemish detection, generative fill and changes to the RAW decoder.

## Current implementation

Paths in this table refer to the audited revision.

| Owner | Current behavior | Required change |
| --- | --- | --- |
| [PipelineDocument](../../../../altraw/src/edit/graph/pipeline_document.cpp) | Serializes Geometry, nodes and edges. It restricts node types. | Add an ordered photo property. Keep node types and ports intact. |
| [History formats](../../../../altraw/src/include/edit/history/pipeline_history_format.hpp) and [checkpoints](../../../../altraw/src/edit/history/pipeline_document_checkpoint.cpp) | Document format 7 contributes to root identity. Mixer projects require a compatible reader. | Preserve existing roots. Protect new repair records before an older reader can recover them. |
| [GraphCompiler](../../../../altraw/src/edit/runtime/graph_compiler.cpp) and [scene lowering](../../../../altraw/src/edit/runtime/compiler/scene_lowering.cpp) | Lens produces sensor_linear_output. Geometry resamples that image. CameraToAp1 or DisplayToAp1 produces develop_output. Scene resolution starts with this value. | Insert repair reads before Geometry. Preserve the public Develop output and existing scene connections. |
| [Region requirements](../../../../altraw/src/edit/runtime/compiler/region_requirements.cpp) | Neighborhood operators expand a contiguous view by a margin. | Request separate source and target patches. Keep the margin independent of source distance. |
| [Geometry and camera color](../../../../altraw/src/edit/runtime/vulkan/shader/geometry_camera.slang) and [raster color](../../../../altraw/src/edit/runtime/vulkan/shader/display_to_ap1.slang) | Both paths produce ACEScc AP1. The RAW path can combine resampling and color conversion. | Resolve repaired input texels before interpolation. Preserve fusion for unaffected frames. |
| [Grade lowering](../../../../altraw/src/edit/runtime/compiler/grade_lowering.cpp) | Mask evaluation reads geometry_output and a separate scene input for range selection. | Keep camera reads intact. Let range selection see the repaired scene through its Grade input. |
| [Brush samples](../../../../altraw/src/include/edit/mask/brush_raster_encoding.hpp) and [overlay](../../../../altraw/src/ui/editor_rhi/editor_overlay_item.cpp) | Brush uses reference pixels. The viewport draws controls above the photo. | Reuse mapping and tip coverage. Keep repair selection separate from Brush history and mask assets. |
| [Transfer planner](../../../../altraw/src/app/document_transfer_planner.cpp) | Plans changes against the destination document. | Retain destination repairs during ordinary transfers. Include spots only when selected. |

[Content keys](../../../../altraw/src/edit/runtime/result_content_key.cpp) separate lens and decode settings from white balance and profile parameters.
[Runtime invalidation](../../../../altraw/src/edit/runtime/runtime_invalidation.cpp) starts a white balance change at develop_output.
A change to Lens starts at sensor_linear_output.
[Frame reads](../../../../altraw/src/edit/runtime/compiler/frame_reads.cpp) can alias geometry_output to sensor_linear_output.
The [Vulkan encoder](../../../../altraw/src/edit/runtime/vulkan/vulkan_geometry_camera_pass.cpp) can read sensor_linear_output directly.
Both shortcuts need explicit repair coverage tests.

Use the [scene graph plan](scene_graph_compilation_plan.md) for value lifetime and branch execution.
Reuse the [Brush plan](brush_mask_architecture_master_plan.md) for coordinate and input conventions.
The [Skin Retouch plan](skin_retouch_plan.md) remains responsible for smoothing within a Grade.
Keep the [Vulkan backend](vulkan_only_backend_plan.md) and the existing render failure policy.

[Compiler tests](../../../../altraw/tests/edit/runtime/graph_compiler_test.cpp) check the current pass order.
[Checkpoint tests](../../../../altraw/tests/edit/history/pipeline_document_checkpoint_test.cpp) check serialized identity.
[Export tests](../../../../altraw/tests/edit/runtime/vulkan_export_test.cpp) cover full-size rendering and memory.
Extend those checks where Spot Healing changes a caller.

## Interaction

The user approved the simplified interaction on 2027-01-01. Put the Tabler bandage beside the Mask tools.
Keep the selected node and the rail. Slide the navigation strip to a temporary page as for Mask.
Show the tool on any editable photo without requiring a Develop or Grade selection.

```text
Node name                   [Radial] [Gradient] [Brush] [AI] [Spot Healing]
Navigation                  [Spot Healing]
Temporary page              Brush radius [---------]       24 px
                            Repairs in order    [Show or hide] [Delete]
Fixed footer                [                Done                 ]

Viewport                    source O -------- (target)
```

- Clicking the brush opens one session for the active photo and Version. Arm automatic Heal immediately.
  No Grade selection or mask is necessary. Retain zoom and pan. Restore the previous page and focus on exit.
  Finish the active mask or crop under its own rules before taking pointer ownership.
- Radius is in reference pixels. Show its value beside the slider. Brackets adjust the same value.
  The displayed 24 px is an example. Remember the last radius separately from Mask Brush preferences.
  Capture the radius at press for the whole stroke. A slider change alone creates no photo edit.
  Do not expose diameter, feather, opacity, hardness or strength.
  Below Radius, show a scrolling list with order, shape, mode and radius.
  Hover over a row to preview its guides. Select it to show the repair. Center a target outside the
  viewport without changing zoom. Let each row enable, disable or delete that repair.
- Click for a disc. Drag for a continuous stroke with one source offset.
  Draw the cursor immediately. On release, keep the target visible while the worker prepares a preview.
  Accept consecutive releases in order. A failed release must not let later work use an incorrect image.
- Show one set of guides. Reveal the target handle of a nearby repair and highlight its row.
  Click its center to select it. Drag the source or target independently. Drag the solid edge
  to resize a spot or the entire stroke. Keep Brush radius for new strokes only.
  Start the next repair anywhere clear of the handles and selected edge. No mode switch is necessary.
  Alt-click (Option-click on macOS) sets a manual source. Give keyboard users the same action in the viewport menu.
  Keep Find source, explicit Clone, Enable, Delete and selection navigation in that menu.
  Open the same menu from the viewport or a repair row. Copy completed spots in Copy Adjustments.
- Use Undo and Redo locally while the panel is open. Escape dismisses a menu or cancels an active
  drag or source pick first. Otherwise Escape finishes the session like Enter or Done. Omit Cancel.
  Record one Spot Healing edit with the net count of added, modified and removed repairs.
  Hide guides on exit. Restore shortcut ownership. Leave text input and graph shortcuts intact elsewhere.
- Disable actions without a valid selection. Report a failed search beside the target.
  Keep the draft for manual source selection, explicit retry or discard. Never silently switch to Clone.
- Follow [DESIGN.md](../../../../altraw/src/ui/alcedo_main/DESIGN.md#editor-viewport-mask-overlay).
  Use the shared icon buttons, slider, focus outlines, AppTheme type and spacing.
  Use dual strokes of constant screen width. Scale the repair radius with the image.
  Keep the radius value readable at minimum panel width. Provide English and Chinese accessible names and values.

### Reuse of Brush and session history

| Existing owner | Reuse | Repair-specific work |
| --- | --- | --- |
| [BrushCanonicalSampler](../../../../altraw/src/include/edit/mask/brush_canonical_sampler.hpp) | Reuse BeginStroke, AppendReference, ResumeReference, FinishStroke and CancelStroke. Keep spacing, pointer re-entry and the final sample. | Pass Paint, zero translation and fixed strength and hardness of one. Store the reference path and one radius. |
| [BrushStroke](../../../../altraw/src/include/edit/mask/brush_stroke.hpp) and [sample fields](../../../../altraw/src/include/edit/mask/brush_raster_encoding.hpp) | Read canonical samples directly. Follow the immutable sample ownership pattern. | A repair has a source, target and mode. Do not serialize a parallel paint stroke or mask tiles. |
| [MaskEditHistory](../../../../altraw/src/include/app/mask_edit_history.hpp) | Use the existing generic template with reversible repair batches. Reuse Push, Step, CanUndo, CanRedo and Applied. | Supply repair replay and the final batch. The template needs no mask identity. |
| [BrushEditSession and BrushEditHistory](../../../../altraw/src/include/app/brush_edit_session.hpp) | Follow owner-thread ordering, local shortcuts, failure handling and Finish behavior. | These classes bind a Grade, MaskId, coverage roots and tile storage. Give repairs their own session on the photo. |
| [Brush session tests](../../../../altraw/tests/app/brush_session_test.cpp) | Reuse the scenarios for branch-after-undo, failed Finish and photo changes. | Assert source coordinates, operation order and the number of photo edits instead of mask coverage. |

[EditBrushSampling](../../../../altraw/src/edit/CMakeLists.txt) compiles the sampler and dab encoding once.
EditGraph uses it in every build. EditMaskBrush uses it when the Brush Mask option is on.

The editor owner holds one proposed `RepairEditSession` for the active photo and Version.
Keep reversible changes for affected operations only. Use the working document for previews.
Do not copy the whole document or save a second list of repairs.
The render worker computes candidate sources and patches. The editor owner accepts results in release order.

1. After a successful preview, push one local step per stroke or completed repair edit.
   A failed or unchanged action leaves Redo intact. A new effective action after Undo drops the redo branch.
2. Drain pending input before stepping. Replay the typed change before moving the local cursor.
   Stop at the opening state. Never consume an earlier photo edit through local Undo.
3. Finish drains accepted releases. Combine only the applied prefix into one reversible photo batch.
   Compare affected IDs, order and values with their opening values. Skip a net-zero edit.
   Keep the session and local history on a failed write. Allow retry without a duplicate journal record.
4. Cancel discards pending results and reverses applied changes. Write no photo history.
   Finish before a photo or Version change. Block the switch on failure.
   A completion from the previous photo must never modify the next photo.
5. Reopening the tool starts fresh local history. Outside the tool, Undo and Redo act on the whole finished batch.

## Data and execution

### Document and history

The proposed `RepairOperation` stores a unique nonempty ID, target path, radius, source anchor, mode and enabled state.
One point makes a disc. A stroke uses its first point as the anchor.
Translate each target point by the same source offset. Save the actual source even when search chose it.
Spot Heal writes the same Heal mode as manual selection. Search provenance has no effect on replay.

Use finite reference pixel centers and a positive radius. Validate sample counts, extents and allocation arithmetic.
Reject unknown modes, duplicate IDs, malformed paths and nonfinite coordinates.
Check manual placements and search results for complete source support on the current grid.
When rendering a saved repair, ignore pixels outside the decoded image on either side of the translation.
Keep the original offset for every remaining pixel. A larger decode can restore the excluded pixels.
Never count an area outside the physical image as valid skin or sky.

Keep a single list in `PipelineDocument`. Omit the optional `repairs` field when empty.
Preserve the current canonical bytes and root IDs for documents without repairs.
Read an absent field as empty. Reject invalid present fields before publication.
Use the existing project compatibility check to require a newer reader for repair data.
Repairs require project version 0.20.0. Mixer projects without repairs still use 0.19.0.
Persist the requirement before the first repair journal write. Keep it while history can reference repairs.
An older build must refuse the project before recovery. Keep existing document and root identities for old records.
Do not rewrite old history or store rendered patches in the database.

Use typed insert, replace and remove edits with list position and the affected values for reversal.
One finished session creates at most one photo history step. A cancelled drag or unchanged release creates none.
Reopen, version switching, Undo and Redo must restore order, source and shape without a search.

### Rendering and region reads

```text
Develop
  Decode and Lens -> sensor_linear_output (immutable input for repairs)
                     |                    |
                     |                    +-> original camera samples for white balance
                     v
                 Spot Healing (cached patches on the post-Lens grid)
                     |
                 Geometry (crop, rotation and view sampling)
                     |
                 CameraToAp1 or DisplayToAp1 -> develop_output
                                                    |
                                          Grades / Mixers / DRT
```

1. Map the required scene area back through Geometry. Include downstream margins and interpolation taps.
   Find enabled targets intersecting that footprint. Include previously invisible targets as they enter the view.
2. Walk the repairs backwards. Include earlier writes intersecting a needed source, target or boundary.
   Carry these reads transitively. Ignore later writes. Execute the resulting set in document order.
3. Map reference points to the decoded grid with the existing decoded-to-reference mapping and its inverse.
   Gather complete patches from the post-Lens input, including boundaries outside the view or crop.
   Never resample a patch to screen resolution for the solve. Keep separate rectangles for distant reads.
4. Read each repair from the image immediately before it. Finish its reads before writing the target.
   Run independent patches together. Retain earlier results needed outside the view.
   Keep the shared sensor image unchanged for cache reuse, undo and original camera observations.
5. Publish sparse corrected texels with an index of affected regions. Read each covered texel from the latest applicable result.
   Resolve each tap before bilinear or bicubic interpolation in [Geometry sampling](../../../../altraw/src/edit/runtime/vulkan/shader/geometry_sample.slangh).
   Use the same rule for separate Geometry, fused Geometry and Camera Color, and identity sampling.
   Do not alias the repaired input to the original texture when a contributing repair exists.
   Never allocate a full-frame copy for each spot.
6. Keep the existing Develop output, range selection, Grade and Mixer connections.
   Keep original camera observations, including white balance sampling, on the original input with the same geometry.
   Keep stored mask coverage intact. The visual scene and direct DRT must see repaired pixels.
7. Apply the same order in preview, thumbnails and full-size export. Report missing data and failed solves.
   Never substitute an untreated export, a smaller decode, Clone or a CPU implementation.

### Poisson blending and Clone

Implement the source-gradient method from [Pérez, Gangnet and Blake, Poisson Image Editing](https://www.cs.cornell.edu/courses/cs5670/2020sp/resources/Perez_PoissonImageEditing.pdf).
Write original Slang code. Use 32-bit floats. Work directly in the linear RGB channels that enter Geometry.
Use post-Lens camera RGB for RAW and linearized source RGB for raster images.
Do not apply user white balance, a camera profile, AP1 conversion or ACEScc encoding inside the repair.
Let T be the prior target image and S the aligned source. Let Ω contain the covered target pixels.

```text
D(q) = T(q) - S(q)                   for known exterior neighbors q
degree(p) D(p) = sum D(q)            for p in Ω and its valid four-neighbors q
H(p) = S(p) + D(p)                   for Heal
H(p) = S(p)                          for Clone
out(p) = T(p) + w(p) (H(p) - T(p))   with w = geometric edge coverage
```

Use the union of the stroke discs. Give the interior full weight.
Use subpixel edge coverage only at the outline. Retracing inside one stroke must not increase the weight.
Keep the defective interior of T out of the boundary calculation.
At a target or source edge, count only valid neighbors. Reject a component without a known exterior neighbor.
Preserve target alpha. Keep RGB in the input encoding. Preserve untouched texels exactly.
Use no display clamp. Test HDR, negative intermediate values and finite results.

Use red-black Gauss-Seidel sweeps with a Vulkan dependency between colors.
Group independent patches. Measure the maximum absolute equation residual per channel after each group of sweeps.
Start with a tolerance of 1e-5 times the larger of one and the maximum absolute boundary difference.
Test small discs, broad strokes and narrow shapes before fixing the work limit.
Record the limit, convergence and latency in SH4. Report nonconvergence explicitly.

### Search and reuse

Use the same post-Lens input for selection. Express candidate positions in full reference pixels. Keep the candidate order deterministic.
Search nearby offsets with a coarse grid and refine the best offsets at pixel spacing.
Compare the intact outer ring with each candidate ring. Exclude the target interior from matching.
Reject unsupported reads and overlap with the defect. Penalize strong interior edges, repeated texture,
distance, mismatched gradients and local color differences. Break ties by distance, then row and column.
Test a dark defect beside a bright edge and two similar defects. Report when no candidate qualifies.

Keep patch results in the existing GPU cache budget. Derive their keys from the sensor content key,
decoded extent, reference mapping, repair data and earlier contributing writes.
Do not include user white balance, camera color, user crop, rotation, zoom, pan or Grade parameters.
Use the view only to select required patches. Keep the full repair set independent of view clipping.

| Change | Required work |
| --- | --- |
| White balance or tint | Reuse resident repairs. Run camera color and its consumers. |
| User crop, rotation, zoom or pan on the same decoded grid | Reuse overlapping patches. Sample Geometry again. Solve only newly required or evicted patches. |
| Grade or DRT edit | Reuse the upstream result. Do not search or solve again on a cache hit. |
| Source, radius, position, order or enabled state | Invalidate affected patches and dependent reads. Retain the original sensor image. |
| Source pixels, demosaic, denoise, highlight recovery, Lens correction or decoded grid change | Recompute affected patches from the new input. Keep saved anchors. Ignore pixels that lack source taps on this grid. |

A Lens setting that changes the sensor image differs from a user crop.
Eviction can require a new solve. Neither eviction nor a decode change permits a new automatic search.
Budget source reads, patches, coverage, region indices, solver buffers, reductions and cached results.
Let the pipeline own admission. Propagate its error to the editor or exporter.

### Dust sync

Right-click the source photo and open **Copy Adjustments**. Select **Spot Healing** in the node list.
Choose one or more enabled circular Heal targets. Select any Grade items to include.
Open **Paste Adjustments** on the destination selection. Exclude the source photo.
Show the selection count and any incompatible photos before applying the edit.
Require matching camera identity when available, reference extent, orientation and lens mapping.
Reject an ambiguous mapping. Different user crops are valid.
Keep target positions and radii. Allocate new IDs. Append in the selected document order.
Search each destination independently. Preserve its repairs. A spot-only paste retains all corrections.
When adjustments are selected, use the normal new Version and search on the proposed grid.
Apply the complete selection as one reversible edit per destination through the existing transfer service.
Report success or failure per photo. Retry only the selected failures on request.
Never copy rendered pixels or reuse a source from another photo.

## Implementation phases

Read [AGENTS.md](../../../../AGENTS.md) and the applicable skills again before each phase.
Use [PR #1769](https://github.com/zidage/AltRaw/pull/1769) and `docs/spot-healing-plan` for the plan and all phases of #1768.
Commit each completed phase there. Keep #1768 open through product verification.
Update both bodies and record evidence below each phase.
Each estimate includes code, tests, resources, build registration and the completion record.
Keep each phase under 2,000 changed lines. Check the combined PR size before each commit.

| Phase | Result and reason for separate review | Requires | Lines | Status |
| --- | --- | --- | ---: | --- |
| SH1 | Document values and compatibility before mutations | Audit | 550–800 | Complete |
| SH2 | Local Undo and atomic session publication | SH1 | 800–1,050 | Complete |
| SH3 | Region planning and independent reads before solving | SH2 | 900–1,200 | Complete |
| SH4 | Numerical behavior independent of scheduling | SH3 | 850–1,150 | Complete |
| SH5 | Develop sampling, cache and peak memory | SH4 | 1,150–1,550 | Complete |
| SH6 | Deterministic source selection without UI | SH5 | 550–800 | Complete |
| SH7 | Spot Healing beside the Mask tools | SH6 | 1,100–1,500 | Complete |
| SH8 | Multi-photo transfer and partial failure | SH7 | 650–950 | Complete |
| SH9 | Product verification and evidence | SH8 | 300–550 | Complete |

The source paths below start at `altraw/src/`. Headers start under `include/` there.
New types, functions and files below are proposals. Register each new source in the owning CMake target.
Use the named test groups in [Build and verification](#build-and-verification) for each phase.
Each empty record uses the [completion template](#completion-template).

### SH1 Save ordered repairs

1. Add `edit/graph/repair_operation.hpp` and its codec to EditGraph in `edit/CMakeLists.txt`.
   Reuse the canonical sampler as specified in [Brush reuse](#reuse-of-brush-and-session-history).
   Define the values and validation from [Document and history](#document-and-history).
2. Extend `PipelineDocument` in `edit/graph/pipeline_document.cpp`.
   Return a const view of the ordered operations for the document lifetime.
   Validate a complete input list before installing it. Preserve repairs across document copies.
3. Check standalone reads, checkpoints, existing root IDs and unrelated Geometry updates.
   Do not expose a product write action yet.

Success — JSON read → validated document → canonical write → checkpoint read.
Failure — Invalid source or duplicate ID → reject the input. Leave the open document unchanged.

Run **D** and **B**. Check that a click emits one point and a resumed path retains its radius. Add `AbsentRepairsKeepRootIdentity`, `StrokeOrderAndSourceSurviveCheckpoint`
and `DuplicateRepairIdRejectsDocument`. Check both RAW and raster documents.

- [x] Old documents retain their bytes. The new list round-trips with all fields in order.

##### SH1 completion record (2027-01-01)

**Complete** on `feature/spot-healing`, based on `99683250a`. The phase adds 668 lines and removes 31.
The largest touched file is the edit test registration file (938 lines).
The repair value and codec have a separate module and separate document and checkpoint tests.

- [RepairOperation](../../../../altraw/src/include/edit/graph/repair_operation.hpp) stores
  `id`, `target` (ordered pairs of reference coordinates), `radius`, `source` (one pair),
  `mode` (`heal` or `clone`) and `enabled`. The reader preserves sample order.
  The source corresponds to the first point. A resumed stroke keeps both segment ends.
- [The reader](../../../../altraw/src/edit/graph/repair_operation.cpp) limits each document to
  65,536 repairs and 1,048,576 points (8 MiB of positions). It checks the remaining count
  before allocating each path. Both bounds must fit `RectI` with a one-pixel boundary.
  The RGBA float byte count must fit `size_t`. Only SH3 has the resolved grid for clipping
  and for checking physical source support.
- `PipelineDocument::Repairs()` returns a read-only view. Freeze shares the immutable list.
  Clone reads the canonical values. A standalone empty array normalizes to an absent field.
  Checkpoints require canonical bytes. The document format stays at 7.
  SH2 owns project compatibility and journal writes. SH1 exposes no editor write action.

```text
BrushCanonicalSampler -> RepairOperation::FromSamples -> reference path and one radius
PipelineDocument::FromJson -> ReadRepairs -> immutable ordered list -> ToJson
  -> EncodePipelineDocumentCheckpoint -> DecodePipelineDocumentCheckpoint -> same bytes
Invalid source, repeated ID or malformed path -> ReadRepairs throws
  -> no document replacement -> open photo retains its previous values
```

**Windows Debug verification** on 2027-01-01. All commands returned 0.

| Configuration and target | Discovered | Passed | Evidence |
| --- | ---: | ---: | --- |
| Brush Mask off, BrushCanonicalSamplerTest | 5 | 5 | Press, spacing, parameter changes, draft and cancel |
| Brush Mask on, GpuDagModelGraphTest | 299 | 299 | Document values, graph structure, model serialization and repair validation |
| Brush Mask on, PipelineDocumentCheckpointTest | 38 | 38 | Historical formats, root identities and checkpoint recovery |
| Brush Mask on, BrushCanonicalSamplerTest | 10 | 10 | Spacing, endpoints, cancellation and Brush state |
| Brush Mask on, BrushHistoryTest | 10 | 10 | Brush history, journal failures and recovery |
| Brush Mask on, BrushSessionTest | 22 | 22 | Brush input, local undo, session publication and photo changes |
| Brush Mask on, PipelineDocumentCopyCostTest | 5 | 5 | Sharing and the cost of document copies and slider edits |
| Brush Mask on, PipelineEditBatchTest | 30 | 30 | Edit serialization, validation and replay |

`AbsentRepairsKeepRootIdentity` compares a saved RAW root with the original bytes and checkpoint ID.
`StrokeOrderAndSourceSurviveCheckpoint` checks RAW and raster round trips, including disabled Clone.
`DuplicateRepairIdRejectsDocument` checks that the existing photo survives a failed replacement.
The tests also check geometry edits, malformed values and point limits.

```powershell
$env:LINK = '/CGTHREADS:2'
$env:PATH = "$PWD\build\debug\vcpkg_installed\x64-windows\debug\bin;$env:PATH"
cmd /c scripts\msvc_env.cmd --preset win_debug -DALCEDO_BUILD_TESTS=ON -DALCEDO_ENABLE_BRUSH_MASK=OFF
cmd /c scripts\msvc_env.cmd --build build\debug --target BrushCanonicalSamplerTest --parallel 4
ctest --test-dir build/debug -R '^BrushCanonicalSamplerTest\.' -j 1 --no-tests=error --output-on-failure
cmd /c scripts\msvc_env.cmd --build build\debug --target EditGraph --parallel 4
cmd /c scripts\msvc_env.cmd --preset win_debug -DALCEDO_BUILD_TESTS=ON -DALCEDO_ENABLE_BRUSH_MASK=ON
cmd /c scripts\msvc_env.cmd --build build\debug --target GpuDagModelGraphTest PipelineDocumentCheckpointTest BrushCanonicalSamplerTest BrushHistoryTest BrushSessionTest PipelineDocumentCopyCostTest PipelineEditBatchTest --parallel 4
foreach ($pattern in @('^(GpuDagModelGraphTest\.RepairDocument|PipelineDocumentCheckpointTest\.RepairCheckpoint)\.', '^(GpuDagModelGraphTest|PipelineDocumentCheckpointTest|BrushCanonicalSamplerTest|BrushHistoryTest|BrushSessionTest|PipelineDocumentCopyCostTest|PipelineEditBatchTest)\.')) {
  ctest --test-dir build/debug -N -R $pattern
  ctest --test-dir build/debug -R $pattern -j 1 --no-tests=error --output-on-failure
}
```

With Brush Mask on, all 414 tests passed in 55.27 s, including the 11 tests from the focused run. The table counts each test once per configuration.
No failures or skips. These runs exclude the full suite, Linux, macOS, manual input, photo review and repair rendering.

### SH2 Replay repair edits

1. Extend [PipelineEditBatch](../../../../altraw/src/edit/history/pipeline_edit_batch.cpp) with reversible repair edits.
   Check identity, list position and expected prior value before mutation. Reject malformed batches atomically.
2. Extend [ProjectMetadataWriter](../../../../altraw/src/app/project_metadata_writer.cpp), project open and package validation.
   Require repair support before journal append. Preserve the highest requirement through Brush, Mixer and later saves.
3. Implement the [local history rules](#reuse-of-brush-and-session-history) in the proposed `app/repair_edit_session.cpp`.
   Use `app/editor_working_document.cpp` for preview and `app/pipeline_document_history.cpp` for the final batch.
   Test cold recovery from a journal and from a checkpoint. Keep Version histories independent.

Success — Three strokes → three local steps → Undo once → Finish → one photo edit containing two repairs.
Failure — Metadata or journal error → keep the panel open with local Undo. Preserve the prior photo head.
A successfully raised reader requirement stays valid even if the next write fails.

Run **H**, **D**, **B** and **S**. Add `RepairUndoRestoresSourceAndOrder`, `RepairJournalSurvivesRestart`,
`OlderReaderRefusesBeforeRecovery`, `UndoThenNewStrokeDropsRedo` and `FailedFinishRetriesOnce`.
Inject each write failure. Test Cancel after several releases and a session with no net change.

- [x] Finish produces one reversible photo edit for a changed session. Cancel and net-zero sessions produce none.

##### SH2 completion record (2027-01-01)

**Complete** on `docs/spot-healing-plan` after `0a8e21bf4`. [PR #1769](https://github.com/zidage/AltRaw/pull/1769)
contains the plan, the original SH1 commit and this phase. The SH2 diff adds 1,202 lines and removes 126.

[RepairChange](../../../../altraw/src/include/edit/history/pipeline_edit_batch.hpp) identifies an
insert, replacement or removal by position and the two optional sides. A replacement keeps its ID.
[Replay](../../../../altraw/src/app/pipeline_history_applier.cpp) checks each intermediate position,
ID, previous value, count and point budget using references to the document and batch.
It installs the result once. Frozen previews retain their original paths. Ordinary Paste rejects repair changes.

[RepairEditSession](../../../../altraw/src/app/repair_edit_session.cpp) uses the history port's
`WithWorkingDocument` and its existing publication callback. This keeps pending input out of
checkpoints and committed snapshots. The owner starts each release after publishing the previous one.
Undo and Redo use `MaskEditHistory`. Finish compares the current values with the inverse order of
references from the applied steps. No second document or persistent list is needed.
The combined batch uses the existing history presentation and render rules.
The caller must Finish or Cancel before releasing the lease. SH7 connects the tool to the editor controls.

```text
Release -> Preview -> ApplyPipelineEditBatch -> SetRepairs -> EditorWorkingDocument::PublishPreview
Three edits -> local Undo -> Finish -> two changes -> PublishAppliedTypedBatch
  -> ProtectProjectEdit -> ProjectMetadataWriter::Require -> journal append -> one photo head
Reopen -> journal replay -> PersistEditorHistory -> clear journal -> next open reads checkpoint
Bad expected value -> reject order before publication -> previous preview and cursor remain
Metadata or journal failure -> no new head -> retain steps and preview -> retry once or Cancel
Failed release -> stop dependent work -> discard pending input before continuing
Cancel -> drop pending results -> restore opening order -> no journal write
```

The first durable repair requires project metadata 0.20.0. The same check covers database commits
outside the active Version, roots and checkpoints. An earlier successful upgrade survives a failed
journal write. Brush and Mixer saves retain it. The document, checkpoint and journal format numbers stay unchanged.

**Windows Debug verification** with the Brush Mask option on. The required H, D, B and S groups passed 454/454.
The combined run passed 703/704 in 135.00 s (CTest exit 8). No tests skipped.
All 17 new tests passed. The one failure among 250 additional tests is [#555](https://github.com/zidage/AltRaw/issues/555).
[`CheckoutAndPasteHashesAreUnchanged`](https://github.com/zidage/AltRaw/issues/555) returned Paste head
`c609b37491b4f7a2af7d146f7d0694c7` and chain `6066b2afb0170a803d22c19dca59cfa2`.
Both match the [recorded clean base run](https://github.com/zidage/AltRaw/blob/0aafb8d8d60efd381079e6db51b1ba88a374f20d/docs/roadmap/altraw/edit/brush_mask_architecture_master_plan.md#L660-L667).
The expected values stay unchanged.

| Target | Passed / discovered | Checks |
| --- | ---: | --- |
| `RepairSessionTest` | 16/16 | Repair replay, local history, write failures, Versions and restart |
| `BrushHistoryTest` | 11/11 | Brush storage, recovery and mixed repair history |
| `PipelineEditBatchTest` | 30/30 | Typed batch validation and serialization |
| `EditorMiniGitMaterializerTest` | 17/17 | Database writes and journal truncation |
| `EditorMiniGitJournalRecoveryTest` | 11/11 | Recovery of missing or interrupted journal records |
| `GpuDagModelGraphTest` | 299/299 | Graph structure and document values |
| `PipelineDocumentCheckpointTest` | 38/38 | Checkpoints, roots, compatibility and Mixer metadata |
| `BrushCanonicalSamplerTest` | 10/10 | Stroke samples, endpoints and cancellation |
| `BrushSessionTest` | 22/22 | Brush sessions, local history and navigation |
| `BrushSourceFormatBoundaryTest` | 9/9 | Brush format identities and rejected inputs |
| `ProjectServiceTest` | 11/11 | Workspace creation, saves and unsupported versions |
| `ProjectPackageBackendTest` | 8/8 | Package integrity and workspace extraction |
| `CommitGraphTest` | 52/52 | Commit identities, Version heads and replay |
| `EditorSessionHistoryPortTest` | 158/159 | Editor history, applied previews and Version checkout |
| `ProjectCompatibilityTest` | 11/11 | Opening projects from earlier releases |

- `RepairUndoRestoresSourceAndOrder` checks the applied prefix, a single photo commit, Clone,
  disabled repairs, independent frozen previews and complete photo Undo and Redo.
- `UndoThenNewStrokeDropsRedo` checks a rejected insertion and an unchanged replacement before branching.
- `FailedFinishRetriesOnce` checks a missing metadata file and a directory at the journal path.
  `LockedMetadataStopsReplacementBeforeJournalAppend` denies replacement on Windows.
  `FailedWriteBlocksVersionSwitchUntilRetry` checks that the old Version stays active.
- `RepairJournalSurvivesRestart` opens the project twice and checks the stored checkpoint and head.
  `OlderReaderRefusesBeforeRecovery` checks the written version with the historical parser and the
  0.19.0 reader limit. It does not launch an older executable.
- The remaining tests cover transient duplicates, malformed payloads, cancellation, net-zero edits,
  release ordering and late results, independent Versions, package reopen and mixed Brush history.

```powershell
$env:LINK = '/CGTHREADS:2'
$env:PATH = "$PWD\build\debug\vcpkg_installed\x64-windows\debug\bin;$env:PATH"
$targets = 'RepairSessionTest BrushHistoryTest PipelineEditBatchTest EditorMiniGitMaterializerTest EditorMiniGitJournalRecoveryTest GpuDagModelGraphTest PipelineDocumentCheckpointTest BrushCanonicalSamplerTest BrushSessionTest BrushSourceFormatBoundaryTest ProjectServiceTest ProjectPackageBackendTest CommitGraphTest EditorSessionHistoryPortTest ProjectCompatibilityTest'.Split(' ')
foreach ($target in $targets) {
  cmd /c scripts\msvc_env.cmd --build build\debug --target $target --parallel 4
}
$pattern = '^(' + ($targets -join '|') + ')\.'
ctest --test-dir build/debug -N -R $pattern
ctest --test-dir build/debug -R $pattern -j 1 --no-tests=error --output-on-failure
ctest --test-dir build/debug -R '^(RepairSessionTest|BrushHistoryTest|PipelineEditBatchTest|EditorMiniGitMaterializerTest|EditorMiniGitJournalRecoveryTest|GpuDagModelGraphTest|PipelineDocumentCheckpointTest|BrushCanonicalSamplerTest|BrushSessionTest)\.' -j 1 --no-tests=error --output-on-failure
foreach ($brush in 'OFF','ON') {
  cmd /c scripts\msvc_env.cmd --preset win_debug -DALCEDO_BUILD_TESTS=ON -DALCEDO_ENABLE_BRUSH_MASK=$brush
  cmd /c scripts\msvc_env.cmd --build build\debug --target BrushCanonicalSamplerTest --parallel 4
  ctest --test-dir build/debug -R '^BrushCanonicalSamplerTest\.' -j 1 --no-tests=error --output-on-failure
}
```

The required rerun passed 454/454 in 73.45 s. The sampler passed 5/5 with Brush Mask off and
10/10 after restoring it. All builds and these separate test runs returned 0.
The new session has 175 implementation lines, 67 header lines and 528 test lines.
The existing package reader and journal exceed 1,000 lines. Their changes only check the reader requirement.
The long test files retain their version assertions and CMake registration. New session tests are separate.
No full suite, Linux, macOS, QML input, photo review or repair rendering ran in this phase.

### SH3 Read repair regions

1. Add `edit/runtime/compiler/repair_regions.cpp`. Implement `PlanRepairReads` for the document view and resolved frame geometry.
   Return frame-owned rectangles and ordered operation indices. Check bounds before allocation.
2. Extend `region_requirements.cpp` and `frame_reads.cpp` in that directory.
   Include downstream margins and transitive earlier writes. Preserve separate rectangles for distant reads.
3. Add post-Lens patch reads under `edit/runtime/vulkan/`. Read from `sensor_linear_output` before Geometry.
   Include the boundary on the same decoded grid. Never run a camera color conversion on a patch.
   Keep these reads internal until SH5.

Success — Visible footprint → ordered reads → complete source and target patches on the post-Lens grid.
Failure — Invalid patch storage → reject the read before dispatch. Release temporary allocations.

Run **G**. Add `DistantSourceKeepsSmallReadRegions`, `EarlierOffscreenRepairFeedsVisibleSource`
and `RotatedCropKeepsReferenceCenters`. Test a clipped stroke, an image corner and nonintegral scale.

- [x] Keep all valid boundary samples. Moving a source farther away does not grow the view margin.

##### SH3 completion record (2027-01-01)

**Complete** on `docs/spot-healing-plan` after `875c71662` in [PR #1769](https://github.com/zidage/AltRaw/pull/1769).
This phase adds 781 lines and removes 4.

[PlanRepairReads](../../../../altraw/src/edit/runtime/compiler/repair_regions.cpp) uses the padded
frame and the Geometry filter taps. It visits enabled repairs backwards and tests the covered
discs against each required rectangle. A test reproduced an invalid source request in the empty
space between two dabs. Testing the discs after the bounding box check removed this false dependency.
The frame owns only operation indices, two rectangles per repair and the fractional source offsets.

Clip target coverage to the decoded image. Add one texel for the valid four-neighbors.
Translate that region by the source offset on each axis of the decoded grid.
A fractional translation needs one additional source texel on that axis for bilinear sampling.
Keep those texels even for an export with bicubic Geometry. The solve precedes Geometry.
[RequiredRepairReads](../../../../altraw/src/edit/runtime/compiler/frame_reads.cpp) borrows the ordered
reads when the scene needs Geometry. A camera observation alone uses the original input.

[ReadVulkanRepairPatches](../../../../altraw/src/edit/runtime/vulkan/vulkan_repair_reads.cpp)
acquires both textures before it records either copy. Both reads use the original RGBA32F
sensor image. The internal reader does not submit commands, run Camera Color or change the scene.
SH4 owns solving. SH5 owns reading earlier solved pixels, memory admission and rendering the result.

```text
BindFrameGeometry -> ResolveReads -> PadRenderGeometry -> PlanRepairReads
  -> earlier target and source dependencies -> document order -> RequiredRepairReads
ExecuteVulkanDevelop -> sensor_linear_output -> ReadVulkanRepairPatches
  -> CopyTexture2DRegion twice -> two leased patches on the decoded grid
Source tap outside this decode -> exclude that target pixel -> retain all supported pixels
Invalid region -> reject before allocation
Second allocation fails -> release first lease -> return allocation error -> caller cancels recording
```

**Windows Debug** on NVIDIA GeForce RTX 3080 Laptop GPU, driver 610.62, Brush Mask on.
Group G passed 410 of 411 discovered tests in 86.51 s. All 15 new tests also passed separately. No test failed.
`FilmGrainPlanLabTest.LabValuesAreConfigured` skipped because `ALCEDO_FILM_PRINT_EXPECTED_DIR` was unset.

| Target | Passed / discovered | Evidence |
| --- | ---: | --- |
| `GpuDagGeometryTest` | 39/39 | 11 new tests plus crop, rotation and view requests |
| `GpuDagRawInputTest` | 357/358 | Input layout, frame dependencies, scheduling and static plans |
| `VulkanGeometryColorTest` | 14/14 | Four new patch tests plus Geometry, RAW and raster color |

- `DistantSourceKeepsSmallReadRegions` moved the source 640 pixels. Both rectangles stayed
  11 by 11. The view margin, output region, decoded footprint and scene bytes stayed unchanged.
- `EarlierOffscreenRepairFeedsVisibleSource` retained indices 1, 3 and 4 through a source
  boundary. A separate stroke test covered an earlier write at the target boundary.
- `RotatedCropKeepsReferenceCenters` checked a 1001 by 799 reference, 421 by 313 decode,
  27° rotation and 0.63 render scale. The recovered source was within 0.0001 reference pixel.
- The other region tests checked a gap, clipped corners, Sharpen support, both filters,
  a missing source tap, byte overflow and a camera observation on a cache hit.
- A 96 by 64 Develop input at 0.63 scale produced a 9 by 9 target and a 10 by 10 source.
  The two leases added 2,896 bytes. Every channel matched its post-Lens texel.
  Further tests checked negative and HDR values, unchanged input, invalid reads and allocation failure.

```powershell
$env:LINK = '/CGTHREADS:2'
$env:PATH = "$PWD\build\debug\vcpkg_installed\x64-windows\debug\bin;$env:PATH"
$env:ALCEDO_VULKAN_DEVICE = 'RTX 3080 Laptop'
foreach ($target in 'GpuDagGeometryTest','GpuDagRawInputTest','VulkanGeometryColorTest') {
  cmd /c scripts\msvc_env.cmd --build build\debug --target $target --parallel 4
}
foreach ($pattern in '^GpuDagGeometryTest\.RepairRegions\.', '^VulkanGeometryColorTest\.VulkanRepairReads\.',
         '^(GpuDagGeometryTest|GpuDagRawInputTest|VulkanGeometryColorTest)\.') {
  ctest --test-dir build/debug -N -R $pattern
  ctest --test-dir build/debug -R $pattern -j 1 --no-tests=error --output-on-failure
}
```

All final builds, discovery and test commands returned 0. The new planner has 157 lines.
The Vulkan reader has 48 implementation lines and 29 header lines. Its tests and the planner tests
have 184 and 238 lines. No changed file exceeds 1,000 lines.
No full suite, Linux, macOS, manual UI input, photo review or end-to-end repair render ran here.

### SH4 Solve and blend

1. Add `edit/runtime/vulkan/shader/repair.slang` and register its entries in `vulkan/CMakeLists.txt`.
   Implement [Poisson blending and Clone](#poisson-blending-and-clone) with separate input and output storage.
2. Add `edit/runtime/vulkan/vulkan_repair_pass.cpp` to the Vulkan passes in `edit/CMakeLists.txt`.
   Dispatch the coverage, difference, solve, reduction and composite steps. Skip the solve for explicit Clone.
3. Measure residuals and sweep counts for discs of radius 2, 12, 32 and 128 reference pixels.
   Include an irregular stroke. Verify the selected limit on real hardware.

Success — Patches → known boundary → converged correction → weighted RGB with original alpha.
Failure — Missing boundary, nonfinite result or exceeded limit → return the solve error. Publish no partial patch.

Run **V**. Add `ConstantOffsetKeepsSourceGradients`, `ExteriorAndAlphaStayUnchanged`,
`CloneUsesTheChosenSource` and `UnconvergedSolveReportsFailure`. Check dimensions, range and finite values.

- [x] The solver meets its residual criterion. Tests cover edge coverage, HDR, negative values and failure.

##### SH4 completion record (2027-01-01)

**Complete** on `docs/spot-healing-plan` after `e87760bb9` in [PR #1769](https://github.com/zidage/AltRaw/pull/1769).
The phase adds 1,117 lines and removes 4.

[SolveVulkanRepairs](../../../../altraw/src/edit/runtime/vulkan/vulkan_repair_pass.cpp) takes independent
pairs of post-Lens patches. The [kernels](../../../../altraw/src/edit/runtime/vulkan/shader/repair.slang)
map decoded texels to reference pixels. They give a full interior texel weight one.
At the outline they count the union of 8 by 8 samples inside the clipped bounds and scale by area.
Only intersecting dabs contribute to the sample mask. The source uses the fractional taps from SH3.
Clone allocates no correction field. It uses one readback to check the composite.

Heal starts with zero interior correction. Only exterior four-neighbors supply differences and the
boundary maximum. A covered texel may lack a neighbor only at a physical image edge.
Every proper connected component of the covered set has an edge to the exterior on this rectangular grid.
A completely covered grid has none. Reject it before division.

The solver dispatches independent grids together along Z. Each red or black dispatch records a write.
The next dispatch inserts the Vulkan memory dependency. Red-black Gauss-Seidel uses over-relaxation
to speed up broad repairs. For the shorter patch dimension n, use `clamp(2 / (1 + pi/n), 1, 1.95)`.
Check after 16 sweeps, then every 64 sweeps and at the limit. Remove converged grids from later groups.
Read 24 bytes per patch at each check. Require all three maxima to meet
`1e-5 * max(1, max(abs(T - S)) on the boundary)`. The 4,096-sweep limit gives more than three
times the largest measured count. Larger or more difficult shapes can still report nonconvergence.
The SPIR-V check caught the Iris Xe array access from #1614. Scalar loads at the grid address passed.

```text
PlanRepairReads -> ReadVulkanRepairPatches -> SolveVulkanRepairs -> coverage
  -> Heal -> boundary differences -> red and black sweeps -> maximum residual per channel
  -> Clone -> aligned source directly
  -> blend RGB into separate textures -> check finite output -> return all leases in input order
Missing support, nonfinite arithmetic or exceeded limit -> throw with repair ID
  -> release private outputs -> caller cancels render -> no partial result
```

**Windows Debug** with Brush Mask on, NVIDIA GeForce RTX 3080 Laptop GPU, driver 610.62,
Vulkan 1.4.341 and validation on. The 640 by 300 synthetic image uses a 1:1 reference grid.
The red boundary difference is 2. Green and blue vary linearly. A larger defect at (150, 150)
must not affect the tolerance of 2e-5. Each bent stroke has 97 points.
Maxima are absolute equation residuals. Wall time covers allocation, dispatch, waits and composite
after both input copies finish. Only the first disc includes initial pipeline creation.
The median covers five more solves per shape with the same input leases and fresh output.
These times exclude full-frame rendering.

| Shape | Radius (px) | Sweeps | Max R | Max G | Max B | First (ms) | Median (ms) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Disc | 2 | 16 | 5.722e-6 | 3.725e-9 | 8.345e-7 | 59.079 | 1.093 |
| Disc | 12 | 80 | 1.907e-6 | 4.470e-8 | 5.960e-7 | 3.384 | 2.678 |
| Disc | 32 | 144 | 7.629e-6 | 4.470e-7 | 1.192e-6 | 5.390 | 4.850 |
| Disc | 128 | 1104 | 1.860e-5 | 2.027e-6 | 2.265e-6 | 41.215 | 39.407 |
| Bent stroke | 18 | 144 | 8.583e-6 | 1.431e-6 | 1.073e-6 | 7.771 | 5.016 |
| Bent stroke | 1 | 80 | 2.861e-6 | 4.768e-7 | 2.980e-7 | 3.391 | 3.198 |

**Group V** passed 14/14 in 6.45 s. The three related suites passed 42/42 in 14.78 s.
No failures or skips. The start check created all 127 pipelines and reported zero nonfinite
values in the built-in Bayer Develop. The probe built. No simulated device ran.

- `DiscAndStrokeResidualsMeetBoundaryScaledLimit` checks the three residuals, the repaired center and the inner disc equation.
- `ConstantOffsetKeepsSourceGradients` checks the recovered texture under a constant RGB offset.
- `ExteriorAndAlphaStayUnchanged` checks exterior pixels, target alpha, separate output storage and the intact sensor image.
- `CloneUsesTheChosenSource` checks fractional taps at half decode scale, outline weights and zero sweeps.
- `RetracingKeepsTheUnionAndTheGap` checks that overlapping dabs keep the same weights after retracing and leave the gap intact.
- `ImageCornersCountOnlyPhysicalNeighbors` checks the correction at all four corners.
- `IndependentGridsFinishInDifferentGroupsWithCloneInTheBatch` checks two different convergence times and a Clone in input order.
- `UnconvergedSolveReportsFailure` checks a one-sweep limit and the repair ID in the error.
- `FullImageWithoutExteriorFailsBeforeIteration` rejects a Heal without any known boundary.
- `MissingApronInsideImageIsNotAnImageEdge` rejects a truncated target.
- `NonfiniteCompositeDiscardsEveryOutput` checks that a NaN in the second source releases both outputs.
- `SubpixelDiscKeepsPartialWeight` checks the area of a disc with radius 1/32 pixel.
- `MissingFractionalTapRejectsBeforeDispatch` checks that missing support stops work before buffer allocation.
- `NonfiniteBoundaryStopsBeforeSweeps` checks that an infinite difference stops work at the first readback.

| Related target | Passed / discovered | Evidence |
| --- | ---: | --- |
| `VulkanGeometryColorTest` | 14/14 | Post-Lens reads, Geometry and color |
| `VulkanComputePipelineCacheTest` | 15/15 | Catalog matches every module and creates each pipeline |
| `VulkanShaderModuleRegistryTest` | 13/13 | Kernel inventory and module loading |

```powershell
$env:LINK = '/CGTHREADS:2'
$env:PATH = "$PWD\build\debug\vcpkg_installed\x64-windows\debug\bin;$env:PATH"
$env:ALCEDO_VULKAN_DEVICE = 'RTX 3080 Laptop'
foreach ($target in 'RepairVulkanTest','VulkanGeometryColorTest','VulkanComputePipelineCacheTest',
         'VulkanShaderModuleRegistryTest','alcedo_gpu_check','alcedo_vulkan_pipeline_probe') {
  cmd /c scripts\msvc_env.cmd --build build\debug --target $target --parallel 4
}
ctest --test-dir build/debug -N -R '^RepairVulkanTest\.'
ctest --test-dir build/debug -R '^RepairVulkanTest\.' -j 1 --no-tests=error --output-on-failure -V
$pattern = '^(VulkanGeometryColorTest|VulkanComputePipelineCacheTest|VulkanShaderModuleRegistryTest)\.'
ctest --test-dir build/debug -N -R $pattern
ctest --test-dir build/debug -R $pattern -j 1 --no-tests=error --output-on-failure
& build/debug/altraw/src/alcedo-gpu-check.exe --vulkan
```

All final commands returned 0. The pass has 221 lines, its header 53, the shader 205,
the kernel descriptors 54 and the tests 465. No changed file exceeds 1,000 lines.
SH5 owns dependencies between repairs, memory admission and scene integration.
No full suite, manual UI input, photo review, end-to-end repaired export, Linux or macOS run here.

### SH5 Share the repaired image

1. Extend `graph_compiler.cpp`, `compiler/frame_reads.cpp` and `execution_plan.cpp` under `edit/runtime/`.
   Bind repairs between Lens and Geometry. Preserve camera observations and the empty plan.
   Update `vulkan/vulkan_geometry_camera_pass.cpp` and the Geometry shaders for all sampling paths.
   Keep the direct and fused paths consistent when Geometry uses the identity mapping.
2. Extend `compiler/value_lifetime.cpp`, `compiler/scene_memory.cpp` and the Vulkan executor.
   Budget all SH3 and SH4 work before submission. Respect final reads before storage reuse.
3. Extend `result_content_key.cpp`, `runtime_invalidation.cpp` and static plan selection.
   Test adding the first repair and removing the last. Count searches, solves, cache hits and allocations.
4. Route preview, thumbnail and export through the same scene computation.
   Check serial Grades, both Mixer types, a disabled Grade, range selection and direct DRT.

Success — Lens → corrected texels → Geometry → camera or raster color → original scene consumers.
Failure — Admission refusal or dispatch error → release work buffers. Return the actual failure without an untreated output.

Run **G**, **V** and **R**. Add `EmptyListKeepsPassesAndAllocations`, `BothBranchesReadOneRepair`,
`GradeChangeReusesResidentRepair` and `PeakIncludesOffscreenDependencies`.
Add `WhiteBalanceDragReusesRepairs`, `RotationReusesResidentPatches` and `IdentitySamplingIncludesRepairs`.
Count searches and solves across 30 successive changes to temperature, tint, crop and angle.
Hold the decoded grid and visible targets constant. Require zero new searches and solves after warm-up.
Check that a source edit recomputes only affected repairs and keeps the Lens result.
Change a Lens setting separately. Verify that the repaired input updates without another search.

- [x] All consumers see the expected input. The measured managed peak fits the plan. Empty frames incur no repair work.

##### SH5 completion record (2027-01-01)

**Complete** on `docs/spot-healing-plan` after `ff3fb23ee` in [PR #1769](https://github.com/zidage/AltRaw/pull/1769).
This phase adds 1,252 lines and removes 54 across 38 files.

The static graph still connects Lens, Geometry and color. Frame binding selects the repairs for
the padded view. Identity Geometry aliases the sensor only when no repair contributes.
Each patch key combines the sensor and Lens settings, decoded grid, reference mapping,
operation and earlier writes that can reach its target, boundary or source. The ordered list
invalidates Geometry and its consumers. Changing white balance or the view keeps the patch keys.
Deleted and disabled entries leave the workspace. Offscreen results can stay for the return view.

[BindVulkanRepairs](../../../../altraw/src/edit/runtime/vulkan/vulkan_repair_index.cpp)
groups consecutive independent reads and waits for each group's status before the next group.
Each cached buffer holds linear RGB and coverage. Each 64 by 64 tile points to intersecting patches
in reverse order. [ResolveRepair](../../../../altraw/src/edit/runtime/vulkan/shader/repair_sample.slangh)
takes RGB from the latest covered texel and alpha from Lens. It resolves each source tap before
interpolation. A group reads only earlier groups. Geometry can read all completed groups.
Separate and fused dispatches use the same function. A white balance request reads the sensor
directly at identity or resamples the original camera image once at the requested transform.

```text
BindFrameGeometry -> PlanRepairReads -> InspectScene -> TraceRepairs -> PlanVulkanScene
  -> BindVulkanRepairs -> retained patch or ReadVulkanRepairPatches and SolveVulkanRepairs
  -> ResolveRepair -> Geometry -> CameraToAp1 or DisplayToAp1 -> Grades, Mixers or direct DRT
DeviceLimit -> refuse before submission -> CancelRender -> no display image
Missing exterior boundary -> ReadStatus and Solve -> discard unpublished groups
  -> release patch leases -> CancelRender -> report the repair ID and reason
```

The memory plan includes the tile index, cached buffers, input and composite textures, path,
coverage, correction, grids, staging and status. A resident patch needs no new solve storage.
The trace conservatively counts patch textures the pool may keep across groups.
The GPU receives no full-frame copy per repair. Only the last successful group publishes the new patches. The caller can correct the document and retry.

**Windows Debug verification** used Vulkan 1.4.341 with validation on, NVIDIA GeForce RTX 3080
Laptop GPU and driver 610.62. The start check created 127 pipelines, including five repair kernels.
The Bayer check reported zero nonfinite values.

Two dependent Heal operations on a 192 by 96 input produced a 48 by 48 crop.
The first target lay outside the crop. Both modes made 16 repair allocations.
These peaks cover managed device allocations for this request.

| Export allocation mode | Planned bytes | Measured bytes |
| --- | ---: | ---: |
| Independent | 692,336 | 692,336 |
| Queue reuse | 842,256 | 829,968 |

The following `RepairVulkanTest.RepairScene` checks passed. Each drag kept the decoded grid
and visible target fixed. After warm-up the five 30-step runs made zero searches and zero solves.
The source coordinates came from the document. Automatic search belongs to SH6.

- `EmptyListKeepsPassesAndAllocations` Empty and disabled lists keep the same passes and allocation counts. Both use the identity alias.
- `IdentitySamplingIncludesRepairs` Adding and removing the only repair changes the displayed pixels with one static compilation and one sensor render.
- `WhiteBalanceDragReusesRepairs` Thirty temperature changes and thirty tint changes run camera color 61 times including warm-up. Geometry runs once.
- `RotationReusesResidentPatches` Thirty crop changes and thirty rotations reuse the same patch 60 times.
- `GradeChangeReusesResidentRepair` Thirty exposure edits reuse camera color. Releasing the session requires one more solve.
- `ReturningToAnEarlierViewReusesItsPatchAndOmitsSolverMemory` Panning between two spots solves each once. Returning needs the index and cached pixels without solver scratch.
- `EditedSourceOnlyRecomputesDependentReads` Changing the first source repeats two of three solves and retains the Lens image.
- `LensChangeRefreshesThePatchWithoutMovingItsSource` Lens correction changes the copied value and recomputes Heal and Clone at the saved coordinates.
- `LatestCoveredTapWinsAcrossGapsOrderAndFractionalReads` Reordering overlapping patches changes the fractional read. The gap between two dabs preserves earlier writes.
- `CameraSampleKeepsOriginalPixelsOnColdAndCachedViews` White balance reads original camera values at full scale and 0.8 scale while Geometry shows the correction.
- `BothBranchesReadOneRepair` Parallel and Layer mixers share one solve across both inputs with the first Grade disabled.
- `SerialRangeAndDirectDisplayReadTheCorrection` Serial Grades change range coverage from 0 to 255. Direct DRT also displays the correction.
- `RasterConvertsRepairedLinearTexels` A PNG uses the copied linear value before conversion to AP1.
- `PreviewThumbnailAndExportResolveEveryTapBeforeColor` Separate and fused results match a clean input within 2e-5 at 0 and 12.5 degrees, for a 79-pixel preview and full-size export.
- `PeakIncludesOffscreenDependencies` The measured peak fits the plan when a visible spot uses another repair outside the crop.
- `RefusedAdmissionSubmitsNothingAndReportsTheLimit` A 1 KiB limit returns DeviceLimit with no submission or display image.
- `FailedSecondGroupReleasesReadsAndPublishesNoPatch` A missing exterior boundary releases all leases. Retrying the first repair requires a new solve.

The initial run discovered 657 tests. It passed 652 with one timing failure, two skips and two disabled tests. After the additional return-view check, all 31 repair tests passed, including 17 new scene tests.
The initial CTest run took 284.98 s and returned 8. The isolated rerun and final repair suite
returned 0. The latter took 17.74 s with no skips. Build, discovery and the GPU check returned 0.

`FullResolutionExportStaysInTheSubmissionBudget` on an unretouched Nikon Z8 input reached 8.273, 6.653 and 8.268 ms against the 8 ms limit ([#1308](https://github.com/zidage/AltRaw/issues/1308)). The isolated rerun passed in 7.33 s with 7.705, 6.803 and 6.069 ms. The threshold and image settings stayed unchanged.

`MixerBranchCountsReportPeakStorage` needs Release. `LabValuesAreConfigured` needs `ALCEDO_FILM_PRINT_EXPECTED_DIR`. `ThreeGradesKeepTwoWorkBuffersDuringExposureChanges` and `ExposureChangesRenderFullSizeAndInspectionRegions` are disabled in the source.

| Test executable | Passed / discovered | Behavior |
| --- | ---: | --- |
| G / `GpuDagGeometryTest` | 39/39 | Resolves decoded mappings, crop bounds, filter support and repair dependencies. |
| G / `GpuDagRawInputTest` | 357/358 | Checks prepared inputs, static compilation, content keys and invalidation. |
| G / `VulkanGeometryColorTest` | 14/14 | Reads post-Lens patches and converts the sampled image. |
| V / `RepairVulkanTest` | 31/31 | Checks Heal, Clone, scene integration, reuse, placement and failures. |
| R / `RenderMemoryPlanTest` | 61/61 | Checks allocation schedules against the last use of each resource. |
| R / `GraphImageCacheRetentionTest` | 22/22 | Reuses valid leases and releases expired results. |
| R / `VulkanPrimaryGradeTest` | 52/55 | Checks Grade execution, Mixer inputs and scene transfers. |
| R / `VulkanGradeDetailTest` | 18/18 | Checks neighborhood operations, detail processing and their scratch space. |
| R / `VulkanExportTest` | 19/20 initially | Checks export placement, readback and submission timing. |
| `VulkanPipelinePointSampleTest` | 12/12 | Checks camera and Grade samples on cold and cached renders. |
| `VulkanComputePipelineCacheTest` | 15/15 | Builds the catalog and checks pipeline reuse. |
| `VulkanShaderModuleRegistryTest` | 13/13 | Loads the registered shader modules and checks their inventory. |

```powershell
$env:LINK = '/CGTHREADS:2'
$env:PATH = "$PWD\build\debug\vcpkg_installed\x64-windows\debug\bin;$env:PATH"
$env:ALCEDO_VULKAN_DEVICE = 'RTX 3080 Laptop'
$tests = 'GpuDagGeometryTest','GpuDagRawInputTest','VulkanGeometryColorTest',
         'RenderMemoryPlanTest','GraphImageCacheRetentionTest','VulkanPrimaryGradeTest',
         'VulkanGradeDetailTest','VulkanExportTest','VulkanPipelinePointSampleTest',
         'VulkanComputePipelineCacheTest','VulkanShaderModuleRegistryTest','RepairVulkanTest'
foreach ($target in ($tests + 'alcedo_gpu_check')) {
  cmd /c scripts\msvc_env.cmd --build build\debug --target $target --parallel 4
}
& build/debug/altraw/src/alcedo-gpu-check.exe --vulkan
$pattern = '^(' + ($tests -join '|') + ')\.'
ctest --test-dir build/debug -N -R $pattern
ctest --test-dir build/debug -R $pattern -j 1 --no-tests=error --output-on-failure
ctest --test-dir build/debug -j 1 -R '^VulkanExportTest\.VulkanExportTest\.FullResolutionExportStaysInTheSubmissionBudget$' --no-tests=error -V
cmd /c scripts\msvc_env.cmd --build build\debug --target RepairVulkanTest --parallel 4
ctest --test-dir build/debug -N -R '^RepairVulkanTest\.'
ctest --test-dir build/debug -R '^RepairVulkanTest\.' -j 1 --no-tests=error --output-on-failure -V
```

The scene tests exercise the interactive and batch renderers with controlled input and a PNG.
They do not exercise the thumbnail service, encoded photo files or physical input.
No full suite, manual photo review, Linux or macOS run. SH9 covers real-photo workflow checks.

<details>
<summary>File sizes after this phase with added and removed lines</summary>

```text
edit/CMakeLists.txt 343 (+1/-0)
runtime/compiler/frame_reads.cpp 199 (+3/-2)
runtime/compiler/input_memory.cpp 475 (+7/-1)
runtime/compiler/region_requirements.cpp 130 (+5/-2)
runtime/compiler/repair_regions.cpp 177 (+20/-0)
runtime/compiler/scene_memory.cpp 697 (+70/-0)
runtime/compiler/scene_memory.hpp 20 (+4/-0)
runtime/compiler/value_lifetime.cpp 294 (+2/-0)
runtime/execution_plan.cpp 422 (+18/-0)
runtime/graph_compiler.cpp 288 (+1/-0)
runtime/result_content_key.cpp 707 (+31/-0)
runtime/runtime_invalidation.cpp 488 (+3/-0)
runtime/vulkan/shader/geometry_camera.slang 108 (+8/-5)
runtime/vulkan/shader/geometry_sample.slangh 79 (+11/-9)
runtime/vulkan/shader/repair.slang 216 (+19/-8)
runtime/vulkan/shader/repair_sample.slangh 25 (+25/-0)
runtime/vulkan/vulkan_geometry_camera_pass.cpp 214 (+27/-5)
runtime/vulkan/vulkan_memory_transfer.cpp 466 (+8/-0)
runtime/vulkan/vulkan_repair_index.cpp 126 (+126/-0)
runtime/vulkan/vulkan_repair_pass.cpp 226 (+6/-1)
include/runtime/basic_render_workspace.hpp 622 (+9/-0)
include/runtime/execution_plan.hpp 535 (+8/-0)
include/runtime/gpu_node_pass_stats.hpp 81 (+5/-0)
include/runtime/node_result_cache.hpp 117 (+11/-0)
include/runtime/plan_executor.hpp 690 (+7/-4)
include/runtime/result_content_key.hpp 172 (+7/-0)
include/runtime/runtime_invalidation.hpp 238 (+1/-0)
include/runtime/scene_memory.hpp 49 (+2/-0)
include/runtime/vulkan/vulkan_backend.hpp 812 (+4/-0)
include/runtime/vulkan/vulkan_geometry_camera_pass.hpp 70 (+8/-2)
include/runtime/vulkan/vulkan_pass_encoder.hpp 138 (+8/-5)
include/runtime/vulkan/vulkan_repair_index.hpp 23 (+23/-0)
include/runtime/vulkan/vulkan_repair_pass.hpp 56 (+3/-0)
include/vulkan/vulkan_geometry_camera_kernels.hpp 94 (+4/-3)
include/vulkan/vulkan_repair_kernels.hpp 56 (+3/-1)
tests/edit/CMakeLists.txt 953 (+7/-2)
tests/edit/runtime/vulkan_repair_scene_test.cpp 577 (+577/-0)
spot_healing_plan.md 1083 (+170/-4)
```

The plan retains the design and the evidence for each phase. The shared test build file
only registers the new source, fixture locations and input library. The largest new file
contains the scene tests. The numerical solver tests remain separate.

</details>

### SH6 Find a source

1. Add `edit/runtime/vulkan/shader/repair_search.slang` to the Vulkan kernel list.
   Implement the candidate checks and ranking in [Search and reuse](#search-and-reuse).
   Measure the candidate count and search time. Record the weights, search bounds and evidence.
2. Add `FindRepairSource` in `edit/runtime/vulkan/vulkan_repair_pass.cpp`.
   Read the prior post-Lens patches and proposed shape. Return one reference anchor or an explicit search error.
   The render worker owns the temporary scores until reduction completes.
3. Let the session request search only for the documented actions. Keep normal frame execution independent of search.

Success — Request → matched ring → accepted anchor → ordinary Heal operation.
Failure — No valid candidate → report the reason. Keep the prior source or the uncommitted target.

Run **V**. Add `DefectInteriorDoesNotSelectAnotherDefect`, `TiesUseStableCoordinates`
and `ReplayNeverSearches`. Include sky, a horizon, a portrait and an invalid search region.

- [x] Repeated searches on identical inputs select the same source. Reopen and export perform zero searches.

##### SH6 completion record (2027-01-01)

**Complete** on `docs/spot-healing-plan` after `31c9e0e91` in [PR #1769](https://github.com/zidage/AltRaw/pull/1769).
The change adds 1013 lines and removes 14 across 16 files.

[RepairEditSession](../../../../altraw/src/app/repair_edit_session.cpp) starts each job after the preceding preview.
The worker holds the frozen document and the proposed path until it returns a typed change.
Creation appends an enabled Heal. Find source replaces only the selected anchor.
The owner keeps the draft for manual correction. The existing queue stops on the first failure.

```text
EnqueueSpot or EnqueueFindSource -> release at front -> FindRepairSource
  -> PlanRepairReads for earlier operations -> TraceRepairs and PlanVulkanScene
  -> BindVulkanRepairs -> repair_outline -> repair_score -> RankSources
  -> RepairChange -> Preview -> Finish -> saved source -> ordinary Heal or retained mode
No supported candidate -> worker exception -> Drain stops before Preview
  -> prior source or caller's draft survives -> DiscardPending -> manual choice or retry
Insufficient memory -> refuse before the first search dispatch -> no partial edit
```

[Search](../../../../altraw/src/edit/runtime/vulkan/vulkan_repair_pass.cpp) uses a 25 by 25 grid centered on the first point.
The step is the next power of two at or above half the radius, from 2 to 65,536 reference pixels.
Keep offsets within 12 steps per axis. Include the four axial offsets just beyond the covered box.
Around each of the best four offsets, halve the step and test a 5 by 5 grid. Stop at one pixel.
Skip duplicates and the zero offset. Check the translated rectangle and fractional taps against the photo.
The memory plan includes earlier solves, the path, the outline, scores and staging.

[The shader](../../../../altraw/src/edit/runtime/vulkan/shader/repair_search.slang) compares only the intact one-texel ring around the union of discs.
Each tap reads the latest earlier write or the post-Lens pixel. Reject any source tap in the defect.
Reject nonfinite samples, an empty ring and centers at most two radii apart.
Each group reduces 64 lanes in fixed order. The worker sorts scores, then squared distance, row and column.

| Score term in linear RGB | Weight |
| --- | ---: |
| Mean absolute ring difference | 1 |
| Mean absolute difference of horizontal and vertical ring gradients | 0.75 |
| Peak interior edge above the peak target ring gradient | 0.5 |
| Peak reversal of consecutive gradients, to penalize alternating texture | 0.25 |
| Euclidean distance divided by the search limit on one axis | 0.002 |

**Windows Debug** used the RTX 3080 Laptop GPU, Vulkan 1.4.341, driver 610.62 and validation.
The startup check loaded 129 kernels, including `repair_outline` and `repair_score`. It reported zero nonfinite Bayer values.

| Radius in reference pixels | Candidates | Median ms | p95 ms |
| ---: | ---: | ---: | ---: |
| 3 | 688 | 3.966 | 5.960 |
| 8 | 764 | 4.100 | 5.868 |
| 16 | 344 | 4.227 | 6.790 |

The sky measurements use a 129 by 129 constant image. Each radius has one warm-up and 30 repeated searches.
Wall time includes planning, dispatch, readback and ranking. It excludes Develop and Heal.
The counts include every distinct offset sent to the shader, including those it rejects.

On the local SE245 garden RAW, both searches used the same 3992 by 5992 oriented reference grid.
The test uses the center of the [cheek box](skin_retouch_plan.md#sr7-follow-up-on-soft-and-upstream-coverage-2026-12-31).
The loader already applies orientation. The final run used (2568.19, 2270.30) at radius 12.
Both searches tested 757 offsets and returned (2541.19, 2267.30). The second took 4.665 ms.
The ordinary Poisson solve reached a maximum residual of 4.47e-8. No photo data enters the repository.

The first eight checks passed six and failed two. Coarse diagonal offsets displaced the nearest axial
match at radius 16. Clipping reduced tap support enough to admit an offset of 8 at radius 6.
The axial probes and the reference distance check fixed both cases with the original assertions intact.

- `TiesUseStableCoordinates` checked all 93 choices and identical counts at each radius.
- `DefectInteriorDoesNotSelectAnotherDefect` changed the defect from black to HDR. Both searches avoided the second blemish.
- `DarkSpotAtBrightHorizonKeepsEdgeAndRefinesToOnePixel` kept the horizon row and chose the left match.
- `OnlyEarlierWritesSupplyTextureOutsideTheCrop` changed the winner with an earlier Clone and reused that patch.
- `StrokeAvoidsEveryDabAndKeepsSupportOnOddDecodedGrid` checked every pair of dabs and solved with fractional taps.
- `PortraitUsesStableTextureOnTheFullSensorGrid` repeated the search and checked convergence on SE245.
- `InvalidRegionAndNonfiniteCandidatesReportFailure` rejected invalid shapes, a blocked region and nonfinite data.
- `RefusedStorageSubmitsNoSearch` checked the submission count under a 1 KiB limit.
- `ReplayNeverSearches` restored the document, rendered it twice and ran full-size batch export with zero new searches.
- `OnlyCreationAndExplicitSearchRequestAnAnchorThroughReopen` counted two requests across manual editing, local history, project reopen and photo history.
- `FailedSearchRetainsDraftAndPreviousSourceForManualCorrection` kept the previous source and saved the manual correction after a failed search.

The final run passed 150 of 150 tests in 56.91 s. No tests failed or skipped.
The builds, GPU check, discovery and final CTest run returned 0. The initial failed run returned 8.

| Target | Passed / discovered | Checks |
| --- | ---: | --- |
| `RepairVulkanTest` | 40/40 | Search, Heal, Clone, preview, cache and export |
| `RepairSessionTest` | 18/18 | Search requests, history, failed releases and reopen |
| `GpuDagGeometryTest` | 39/39 | Decoded mappings, bounds and dependencies |
| `VulkanGeometryColorTest` | 14/14 | Post-Lens reads and color conversion |
| `VulkanComputePipelineCacheTest` | 15/15 | Kernel creation and cache reuse |
| `VulkanShaderModuleRegistryTest` | 13/13 | Shader inventory and loading |
| `BrushHistoryTest` | 11/11 | Brush persistence and mixed repair history |

```powershell
$env:LINK = '/CGTHREADS:2'
$env:PATH = "$PWD\build\debug\vcpkg_installed\x64-windows\debug\bin;$env:PATH"
$env:ALCEDO_VULKAN_DEVICE = 'RTX 3080 Laptop'
$tests = 'RepairVulkanTest','RepairSessionTest','GpuDagGeometryTest','VulkanGeometryColorTest',
         'VulkanComputePipelineCacheTest','VulkanShaderModuleRegistryTest','BrushHistoryTest'
foreach ($target in ($tests + 'alcedo_gpu_check')) {
  cmd /c scripts\msvc_env.cmd --build build\debug --target $target --parallel 4
}
& build/debug/altraw/src/alcedo-gpu-check.exe --vulkan
$pattern = '^(' + ($tests -join '|') + ')\.'
ctest --test-dir build/debug -N -R $pattern
ctest --test-dir build/debug -R $pattern -j 1 --no-tests=error --output-on-failure -V
```

The tests run the session jobs through futures with a local Vulkan device. SH7 owns editor scheduling,
input and the UI mock. SH8 owns sync. SH9 covers visual review and encoded exports.
No full suite, physical input, Linux or macOS run.

<details>
<summary>File sizes and added and removed lines</summary>

```text
src/app/CMakeLists.txt 915 (+1/-0)
app/repair_edit_session.cpp 226 (+51/-0)
compiler/region_requirements.hpp 37 (+4/-0)
compiler/repair_regions.cpp 187 (+16/-6)
shader/repair_search.slang 141 (+141/-0)
vulkan/vulkan_repair_pass.cpp 441 (+215/-0)
app/repair_edit_session.hpp 90 (+23/-0)
vulkan/vulkan_repair_pass.hpp 72 (+16/-0)
vulkan/vulkan_repair_kernels.hpp 73 (+20/-3)
src/vulkan/CMakeLists.txt 351 (+5/-0)
tests/app/repair_session_test.cpp 632 (+104/-0)
tests/edit/CMakeLists.txt 954 (+1/-0)
tests/edit/runtime/vulkan_repair_scene_test.cpp 617 (+40/-0)
tests/edit/runtime/vulkan_repair_search_test.cpp 239 (+239/-0)
tests/ui/CMakeLists.txt 3866 (+2/-1)
spot_healing_plan.md 1214 (+135/-4)
```

The existing UI test registration file adds the Vulkan dependency for the session tests.
The plan keeps each phase with its evidence. Neither file owns the search implementation.
</details>

### SH7 Edit spots and strokes

1. Use the [approved interaction](#interaction). Connect the SH2 session to `EditorSessionService`.
   Route input through the existing editor owner. Queue searches and solves on the render worker.
   Keep input responsive during consecutive clicks. Test switching photos during search through the real session path.
2. Extend `ui/editor_rhi/editor_overlay_item.cpp`. Map clicks, drags and handles through the reference transform.
   Keep source selection, Clone and repair actions in the viewport. Reuse the SH1 sampler for drag input.
3. Add a hidden `SpotHealingPanel.qml` under `ui/alcedo_main/qml/` and register it in `ui/alcedo_main/CMakeLists.txt`.
   Bind the header action, Radius, repair list, Done, Escape, translations and focus restoration.
   Keep the panel hidden until entry. Keep the Mask Brush settings independent.

Success — Bandage beside Mask tools → temporary panel → local previews → Done → one photo edit → previous page.
Failure — Search error → retain the draft. Failed Finish → keep the panel and local history.
Service cancellation restores the opening repairs and prior page. Block publication to a different photo.

Run **U**, **B**, **S** and **V**. Add `BrushOpensRadiusOnlyPanel`, `EscapeDropsOnlyActiveStroke`,
`PhotoSwitchFinishesBeforeLeaving` and `CancelRestoresOpeningRepairs`.
Check real input at fit and 100% on a narrow and wide window.

- [x] The panel shows only Radius as a brush setting. All three modes work. Exit restores focus and shortcut ownership.

##### SH7 completion record (2027-01-01)

The second mock replaced the Develop entry with a bandage beside the Mask tools.
The icon opens a temporary page of the same navigation rail. Radius is the only
brush setting. The list follows document order. Each row selects the guides,
toggles the repair or removes it. Done stays below the scrolling area. The [interaction update](#sh7-interaction-update)
replaces the original Escape behavior.

The editor owner accepts releases in order. The render worker uses the prepared
input for the displayed photo and its post-Lens image. It returns a source to the
owner before the next search starts. Only changed repairs request a new preview.
Manual placement checks the source bounds used by the solver before changing the
document. An invalid source leaves the draft available. Shift+F10 opens the menu.
Pick source, the arrow keys and Enter provide keyboard placement.

**Windows GUI check.** The desktop test host opened the repository DSC00830.ARW
sample in a temporary project. Its input probe sent mouse and keyboard events to
the visible Qt window on an RTX 3080 Laptop GPU with Vulkan validation enabled.
This check used injected input, without a physical mouse or tablet.

At 100%, moving into the image could request a live color reading while a repair
was starting. Two obsolete detail requests returned empty results after newer
base frames. Pause live color sampling during repairs as for Mask. Request the
visible region again when the repair rows change. The same drags then produced
detail frames. All 20 requests finished with zero failures in the final run.

- At 970 by 660 with a 260 px panel and 1420 by 840, check Fit and 100%.
  The name moved above the tools at minimum width. The rail and Done stayed visible.
- Check single clicks, successive spots, strokes, row selection and deletion,
  the Clone menu, bracket sizing, keyboard placement, local Undo and Redo,
  Escape during a drag, session cancellation, Enter and Done. Reopening after
  Done showed all five rows. The previous Detail page returned on exit.
- The first frame still reported the known placeholder warning in [#1748](https://github.com/zidage/AltRaw/issues/1748).

**Executed checks.** Windows Debug with Brush masks on. The shared sampler also
builds without Brush masks as verified in SH1. No full suite, Linux or macOS run.
SH8 covers transfer. SH9 covers image quality and export.

| Result | Evidence |
| --- | --- |
| 4/4 controls | `BrushOpensRadiusOnlyPanel`, `EscapeDropsOnlyActiveStroke`, invalid manual placement and ordered row actions |
| 21/21 session | `PhotoSwitchFinishesBeforeLeaving` ran a Vulkan search on an interactive frame. The old photo received one commit and one journal record. The new photo had no repairs. |
| Failure and cancellation | `MissingFrameKeepsDraftAndBlocksPhotoSwitchUntilDiscard` and `CancelRestoresOpeningRepairs` checked refusal and local Undo and Redo. |
| 40/40 Vulkan, 54/54 Brush | Source selection, replay, solves, brush input, history and navigation |
| 197/197 direct callers, 12/12 catalog | Editor commands, action policy, scheduler, controller, header, overlay and Chinese translations |

```powershell
# Run the four groups and the direct callers with the commands under Build and verification.
$groups['C'] = 'EditorSessionRenderSchedulerPortTest','EditorSessionActionPolicyCq3Test',
  'EditorSessionServiceFacadeTest','EditorAdjustmentHeaderQmlTest','MaskOverlayControlTest',
  'EditorOverlayInteractionTest','EditorSessionControllerPhase5ATest','SimplifiedChineseCatalogTest'
Test-RepairGroup U,B,S,V,C
cmd /c scripts\msvc_env.cmd --build build\debug --target alcedo_studio_test_host --parallel 4
```

<details>
<summary>File sizes and added and removed lines</summary>

```text
src/app/editor_action_policy.cpp 474 (+3/-0)
src/app/editor_session_service.cpp 5064 (+134/-2)
src/app/repair_edit_session.cpp 278 (+56/-4)
src/config/panel_icons/bandage.svg 18 (+18/-0)
src/config/resource.qrc 195 (+1/-0)
src/edit/runtime/compiler/repair_regions.cpp 195 (+8/-0)
include/app/editor_action_policy.hpp 164 (+1/-0)
include/app/editor_image_render_port.hpp 127 (+3/-0)
include/app/editor_repair_input.hpp 44 (+44/-0)
include/app/editor_session_command_queue.hpp 366 (+1/-0)
include/app/editor_session_service.hpp 1753 (+11/-0)
include/app/repair_edit_session.hpp 96 (+15/-9)
include/edit/input/prepared_source_cache.hpp 186 (+7/-0)
include/edit/pipeline/pipeline_executor.hpp 257 (+3/-0)
include/edit/runtime/repair_placement.hpp 12 (+12/-0)
include/ui/alcedo_main/album_backend/editor_repair_controls.hpp 110 (+110/-0)
include/ui/alcedo_main/album_backend/editor_session_controller.hpp 833 (+3/-0)
include/ui/alcedo_main/album_backend/editor_session_render_scheduler_port.hpp 373 (+1/-0)
include/ui/edit_viewer/mask_overlay_geometry.hpp 251 (+19/-16)
include/ui/editor_rhi/editor_overlay_item.hpp 216 (+3/-0)
main/CMakeLists.txt 1669 (+4/-0)
main/DESIGN.md 2271 (+4/-0)
main/album_backend/editor_repair_controls.cpp 424 (+424/-0)
main/album_backend/editor_session_controller.cpp 2883 (+40/-3)
main/album_backend/editor_session_render_scheduler_port.cpp 1411 (+11/-0)
main/i18n/alcedo_main_en.ts 7956 (+33/-0)
main/i18n/alcedo_main_zh_CN.ts 12834 (+34/-0)
main/qml/EditorAdjustmentHeader.qml 292 (+24/-7)
main/qml/EditorAdjustmentStack.qml 537 (+48/-0)
main/qml/EditorNodesPanel.qml 812 (+1/-1)
main/qml/EditorWorkspace.qml 1614 (+44/-5)
main/qml/RepairViewport.qml 165 (+165/-0)
main/qml/SlidingIconNav.qml 252 (+1/-0)
main/qml/SpotHealingPanel.qml 151 (+151/-0)
main/shortcut_registration.cpp 256 (+2/-2)
src/ui/editor_rhi/editor_overlay_item.cpp 763 (+10/-1)
tests/app/repair_session_test.cpp 793 (+161/-0)
tests/ui/CMakeLists.txt 3882 (+17/-1)
tests/ui/repair_controls_test.cpp 153 (+153/-0)
tests/ui/simplified_chinese_catalog_test.cpp 503 (+5/-3)
docs/VI/README.md 928 (+9/-0)
docs/roadmap/altraw/edit/spot_healing_plan.md 1326 (+128/-16)
```

The 1,992 changed lines include the list, the keyboard actions and the GUI checks.
The existing session, controller, scheduler and workspace files connect their owners.
The new input model owns selection and drawing. Separate QML components own the panel
and viewport menu. Registration, translation and design files stay with their modules.
</details>

##### SH7 interaction update

On 2027-01-01 the user approved direct editing on the photograph after a desktop review.
The previous interface let a click on an old target add another spot. Offscreen selections
were invisible. Escape discarded the entire session. A pointer outside the viewport could
leave a partial circle on a zoomed photo. The history displayed a generic Edit label.

The brush always sets the radius of the next mark. The target outline changes the selected
repair. This keeps continuous painting independent of selection. The row menu reuses the
viewport commands. A hover preview never changes the keyboard source.

- Success path. Pointer input reaches EditorRepairControls. The owner maps the target and
  source to reference pixels. A resize measures the shortest distance to the sampled path.
  One release makes one local change. Finish publishes the batch. History compares the first
  and last values for each ID, so several drags do not inflate the counts.
- Cancellation and failure. Escape during a drag clears the preview. Invalid placement
  leaves the stored repair intact. A failed search keeps its draft and blocks Finish.
  Normal Escape, Done and photo changes preserve completed work.
- Windows Debug. Build each target below and alcedo_studio_test_host separately with
  `cmd /c scripts\msvc_env.cmd --build build\debug --target <target> --parallel 4`.
  Rebuild SimplifiedChineseCatalogTest to refresh its compiled translation file before CTest.

```powershell
$env:PATH = "$PWD\build\debug\vcpkg_installed\x64-windows\debug\bin;$env:PATH"
ctest --test-dir build/debug -R '^(RepairControlsTest|RepairSessionTest|SimplifiedChineseCatalogTest|PipelineEditBatchTest|EditorSessionHistoryPortTest\.EditorHistoryCommitPresentationTest)\.' -j 1 --no-tests=error --output-on-failure
```

All 76 checks passed. RepairControlsTest passed 9, RepairSessionTest 21, PipelineEditBatchTest 30,
EditorSessionHistoryPortTest.EditorHistoryCommitPresentationTest 4 and SimplifiedChineseCatalogTest 12.
The first catalog run used an older compiled translation. Rebuilding the catalog corrected it.

Computer Use operated the visible Debug test host with copies of DSC00132.ARW and DSC00830.ARW.
The host used an RTX 3080 Laptop GPU with Vulkan validation and a Qt scale factor of 0.78.
At 100%, dragging a spot from 22 to 50 px left the next stroke at 22 px. Clicking the old
target kept two rows. Moving its source and switching the stroke to Clone worked. Escape
returned to Detail. History showed Spot Healing and Added 2. At 190%, selecting an offscreen
stroke centered it without changing zoom. Resizing from 22 to 41 px took one Undo and one Redo.
The upper-left corner stayed clear when Brush radius changed to 62 px outside the viewport.
Done produced Added 1, Modified 1. Switching photos preserved a disabled repair on the first
photo and left the second photo unchanged.

The final build also checked hover with keyboard input. While the pointer was on row 1,
Shift+F10 opened the menu at target 2. Pick source and the arrow key acted on row 2.
After Escape and reopen, row 1 remained disabled and row 2 retained its new 40 px radius.
The known initial frame warning in [#1748](https://github.com/zidage/AltRaw/issues/1748) remains.
Tests cover deletion and Escape during a drag. The desktop runs did not exercise those two actions.
No full suite, other platform or packaged application run.

The changes add 134 lines and remove 26 in the repair input owner. The existing workspace
connects the view and the hint row. History presentation stays with its existing formatter.

### SH8 Sync dust spots

1. Add the explicit operation to `app/adjustment_transfer_service.cpp` and `app/document_transfer_planner.cpp`.
   Read selected circular Heal operations by ID. Validate each mapping before any destination edit.
2. Use SH6 on each destination. Build one ordered batch with fresh IDs per photo.
   Apply through the existing transfer and Version publication path. Keep portable packages and presets independent of repairs.
3. Connect the selection, compatibility report and retry action from [Dust sync](#dust-sync).
   Preserve successful destinations when a different photo fails.

Success — Selected positions → destination search → validated batch → one reversible change per successful photo.
Failure — Incompatible geometry, failed search or write → name the photo and cause. Leave that destination unchanged.

Run **T** and **H**. Add `SameSpotUsesDifferentTextureOnRoofAndSky`, `PasteKeepsDestinationRepairs`
and `FailedSecondSpotLeavesPhotoUnchanged`. Include a mixed selection and a retry.

- [x] Only selected targets transfer. Undo restores the previous destination. No source pixels cross photos.

#### SH8 completion record (2027-01-01)

**Interaction.** The approved revision puts **Spot Healing** in the node list of Copy Adjustments.
It starts unchecked. Select individual spots or the whole node, alone or with a Grade.
The right-clicked photo supplies the Version. Paste Adjustments excludes it from the destinations.
The list checks compatible photos, shows each refusal and offers only failed photos for retry.
The clipboard retains the selected Version for geometry and keeps spots out of portable presets.

**Success.** Copy → `SelectSpots` → `SpotSync` inspects the proposed destination → `SyncSpots`
checks it again → full-resolution Vulkan Develop → `FindRepairSource` in document order →
one EditRepairs batch → one `PersistHistory` call → refresh the successful photos.
Spot-only paste appends to the current Version. Mixed paste prepares a new Version with
the selected adjustments and the spot batch as separate undo steps. Both publish together.
Ordinary Paste keeps the destination repairs through a repair-only parent when needed.

**Failure.** A different camera, orientation, reference grid or lens mapping disables the row.
A failed search discards the private edits and proposed Version. A refused write leaves the
destination unchanged. The dialog shows the error beside the filename. Retry rechecks only
the requested failures and never replays a success.

**Verification.** Windows Debug, NVIDIA GeForce RTX 3080 Laptop GPU, Vulkan validation enabled.
All builds and both CTest runs exited 0. History and transfer passed 90 of 91 with one skip.
UI and direct callers passed 60 of 60. The SH8 commit on `docs/spot-healing-plan` adds 1,164 lines and removes 83.
The 129 × 129 sky and roof inputs produced different source coordinates for the same spot.
The inverse batch restored the original document including its crop. The second search failed
without a partial write, including with adjustments. A project with five imported PNGs exercised
a 1.25 EV Grade, a grid mismatch, two editor leases, one retry and a spot-only append.
The QML test drives the production dialog with result signals. The controller test uses the
real service. The button checks now read the visible label and the current theme colors.
The exposure check resolves the Grade ID assigned at paste. No full suite, physical input,
manual photo review, Linux or macOS run. The optional packed-project case skipped because
`ALCEDO_REAL_ADJUSTMENT_PROJECT` was unset. SH9 covers the real-photo checks.

```powershell
$env:LINK = '/CGTHREADS:4'
$env:PATH = "$PWD\build\debug\vcpkg_installed\x64-windows\debug\bin;$env:PATH"
$history = 'AdjustmentTransferControllerTest EditorAdjustmentTransferRealProjectE2eTest PipelineEditBatchTest EditorMiniGitMaterializerTest EditorMiniGitJournalRecoveryTest AdjustmentTransferServiceTest AdjustmentTransferServiceMiniGitTest'
$ui = 'AdjustmentTransferDialogQmlTest EditorAdjustmentTransferActionsQmlTest AdjustmentTransferDialogModelTest SimplifiedChineseCatalogTest PresetControllerTest EditorSessionHistoryPortTest alcedo_main'
foreach ($target in "$history $ui".Split(' ')) {
  cmd /c scripts\msvc_env.cmd --build build\debug --target $target --parallel 4
}
ctest --test-dir build/debug -R '^(AdjustmentTransferControllerTest|EditorAdjustmentTransferRealProjectE2eTest|PipelineEditBatchTest|EditorMiniGitMaterializerTest|EditorMiniGitJournalRecoveryTest|AdjustmentTransferServiceTest|AdjustmentTransferServiceMiniGitTest)\.' -j 1 --no-tests=error --output-on-failure
ctest --test-dir build/debug -R '^((EditorAdjustmentTransferActionsQmlTest|AdjustmentTransferDialogModelTest|SimplifiedChineseCatalogTest|PresetControllerTest)\.|EditorSessionHistoryPortTest\.EditorDocumentPasteTest\.|AdjustmentTransferDialogQmlTest\.[^.]+\.(SpotPaste|LoadsInPaste|TransferSurface|CopyDialog|TransferDialogAction|TransferDialogHas|MasksAppear|CheckboxChanges|TransferDialogUses|SimplifiedChinese))' -j 1 --no-tests=error --output-on-failure
```

**Review.** The combined clipboard and retry UI increased the estimate. The service owns
publication, the planner owns search and the existing coordinator owns background work.

**File sizes** (lines, additions/deletions). The existing dialog test shares a single window
fixture. Keeping the signal test there avoids duplicating that fixture. Translation catalogs
remain in their existing Qt contexts. All changed production code files stay below 1,000 lines.

| Files | Lines (+/−) in the same order |
| --- | --- |
| App CMake, catalog header, lens header | 916 (+2/−1), 212 (+2/−0), 122 (+2/−0) |
| Service and planner, source then header | 361 (+207/−2), 161 (+83/−3), 759 (+57/−0), 172 (+19/−0) |
| Apply coordinator and controller, source then header | 452 (+73/−10), 154 (+16/−0), 315 (+38/−6), 153 (+7/−0) |
| Dialog model source and header, editor history transfer | 563 (+28/−0), 166 (+10/−0), 210 (+16/−5) |
| Dialog, item pane, AppDialogs, editor actions | 656 (+164/−6), 311 (+1/−0), 622 (+5/−1), 73 (+3/−2) |
| English and Chinese catalogs | 7,977 (+21/−0), 12,867 (+21/−0) |
| Controller, dialog and real-project tests | 421 (+127/−20), 1,087 (+49/−14), 587 (+136/−0) |
| Chinese catalog test and this plan | 503 (+3/−3), 1,446 (+74/−10) |

### SH9 Verify the workflow

1. Extend `altraw/tests/edit/runtime/vulkan_export_test.cpp` and the real-project transfer tests.
   Exercise save, process restart, thumbnail regeneration and full-resolution export.
2. Use a dust series, a portrait with raised blemishes and a raster image. Include the default tone curve.
   Inspect the target and surrounding texture at 100%. Repeat after white balance, crop, rotation, Skin Retouch and sharpening.
3. Capture the [acceptance evidence](#acceptance-evidence). Record the device, driver, build, input dimensions and render scale.
   Keep private pictures local. Record reproducible crop coordinates and measurements in this section.

Success — Saved repairs → reopen → thumbnail, preview and exported file with the same repairs.
Failure — Inject a truncated patch or refused allocation → specific editor and export errors. Verify no false success.

Run **D**, **H**, **B**, **S**, **G**, **V**, **R**, **U** and **T**. Add `CropOutsideSourceSurvivesFullExport`
and `ReopenedThumbnailUsesSavedRepairs`. Report missing platforms and skipped manual checks separately.

- [x] Record every acceptance result and any remaining defect. Keep #1768 open through review.

#### SH9 completion record (2027-01-01)

Windows Debug on `docs/spot-healing-plan`, after `ac70c853d`. NVIDIA GeForce RTX 3080 Laptop
GPU (8 GB), driver 610.62, Vulkan 1.4.341 with validation. The local demonstration uses
the desktop test host, Computer Use and a separate headless AltRaw process. No private
photo, project, screenshot or absolute user path belongs in the repository.

**Portrait.** Import a copy of SE245.arw. Keep the default tone curve. At 201% apply a
disc to the raised cheek blemish and a short stroke on the chin with an 8 px brush.
Add a third mark, undo it locally and choose Done. History shows one Spot Healing edit
with two additions. Global Undo removes both. Redo in the same session restores both.
After save and restart, `editor.history` returned that same head and one `edit_repairs`.
The library generated a 682 × 1024 thumbnail. Closing an editor after Undo clears its
in-memory Redo list. Save a separate copy before using Undo for the control export.

Use `editor.batch_set` on matched copies with and without the two repairs. Set 5500 K,
tint 22, exposure +0.12 EV, crop (0.28, 0.18, 0.62, 0.57), rotation +3°, Skin Retouch
smoothing 32 and sharpening 27. Use `export.run` at original size, 16-bit PNG, then
check both `tasks.wait` and each item in `export.status`. Inspect unscaled crops at 100%.
Coordinates below start at the top left. Standard deviation uses encoded grayscale
values divided by 257 within 8 pixels of the cheek center.

| Pair | File size in pixels | 320 × 260 crop origin | Center | Standard deviation before / after | Changed pixels |
| --- | --- | --- | --- | --- | --- |
| Default | 3992 × 5992 | (2320,2246) | (2566,2309) | 17.51 / 6.99 | 724 |
| Adjusted | 2475 × 3415 | (1230,1180) | (1474,1243) | 14.18 / 5.25 | 4,943 |

The raised highlight and shadow disappear. Neighboring freckles and pores remain visible.
No visible seam or guides. Default changes stay in the cheek and chin regions. After
resampling and sharpening all changes stay inside (1229,1211)–(1505,1419). All four
alpha planes remain 65535. These are file observations. The float tests below check range.

**Dust and recovery.** Use 1200 × 800 crops of camera JPEGs. Take sea from `_DSC2296`
at (2660,1760), sky and roof from `_DSC2297` at (2300,0) and (4830,1986). No confirmed
sensor dust was available. For a repeatable defect multiply luma at distance r from
(600,400) by 1 − 0.88 exp(−r²/36) on the copies. Include a 1000 × 800 crop at (100,0).
Import PNGs with `library.import`. Heal the sea with radius 17. Escape saves the session.
Copy only Spot Healing and select all photos. Paste excludes the source, selects two
compatible destinations and disables the fourth photo with “Different reference grid”.

- At 1200 × 760 the destination column took the width of the list of repairs.
  Give that list a preferred width, keep the destination column at its preferred
  width and wrap the heading. The desktop now shows the 17 px item and both destinations.
  `SpotPasteKeepsItemsBesideDestinations` checks the two panes at 900 and 1200 px.
- Take the roof file offline after selection. Paste reports one applied, one failed
  (ByteBufferLoader could not open the file) and one skipped. Restore the file.
  Retry only the selected failure. The totals become two applied, zero failed and one
  skipped. Reopen each photo. The three compatible photos have one repair edit each.
  The incompatible photo has none and its two exported files match byte for byte.
- At 100%, inspect 220 × 150 at (490,325). The mean gray difference between the center
  (r ≤ 3) and ring (8 < r ≤ 11) falls from 140.4 to 0.62 on water, 140.1 to 0.20 on sky
  and 150.2 to 0.04 on the roof. Check the boundary too. The 17 px disc crossed the roof
  and blurred its edge. Resize it to 11 px on that photo. History shows one modification.
  Return to Library, exit and reopen. The full export now preserves the roof line.
- A direct window close in the automation host twice dropped an unsaved resize.
  `Main.qml` bypasses the save dialog in automation mode. Use Library to persist before
  exit or explicitly close the editor with save. This does not test the normal quit dialog.
  The independent Detail preview failure after retry is in #1774. Reopening Detail recovered.
- Remove the roof file again before starting a fresh process. `editor.open` and
  `library.thumbnail` returned −32007 with a byte-load error. No editor opened.
  Mixed export wrote only the sky and reported `source_file_missing` for the roof.
  Restore the input in the same session. The same head opens and the roof export
  matches its earlier bytes. No new edit or duplicate repair appeared.

**Automated checks.** These tests use production owners for the operations they verify.

| Scenario | Evidence |
| --- | --- |
| Empty and disabled | `EmptyListKeepsPassesAndAllocations` checks identical passes, buffer and texture counts and zero repair work. |
| Crop and export | `CropOutsideSourceSurvivesFullExport` uses `_DSC0155.NEF` with the central half at original scale. All four edge discs change their regions with sources beyond the crop. The interior stays within 2e-5. |
| Preview and restart | `ReopenedThumbnailUsesSavedRepairs` imports a 129 × 129 PNG, saves two repairs, reopens storage and checks the exact ordered repairs and head. A fresh ThumbnailService renders the corrected center without a disk cache. `PreviewThumbnailAndExportResolveEveryTapBeforeColor` checks all three paths. |
| Grade branches | `MaskedSkinMixAndSharpenNeverRevealTheDefect` checks a masked skin branch and a sharpened branch at Mix 0, 0.5 and 1. One solve supplies all three frames. |
| Drag and eviction | `WhiteBalanceDragReusesRepairs`, `RotationReusesResidentPatches` and `GradeChangeReusesResidentRepair` run 30 frames each for temperature, tint, crop, rotation and exposure. No new searches or solves. Releasing session resources adds one solve and no search. |
| Invalidation | `LensChangeRefreshesThePatchWithoutMovingItsSource` keeps the anchor. `EditedSourceOnlyRecomputesDependentReads` retains the independent patch. |
| Session and journal | `CancelAndNetZeroPreservePhotoHeadJournalAndOrder`, `FailedFinishRetriesOnce`, `FailedWriteBlocksVersionSwitchUntilRetry` and `RepairJournalSurvivesRestart` check rejection, retry and replay. |
| Transfer and refusal | `SameSpotUsesDifferentTextureOnRoofAndSky` checks independent searches. `FailedSecondSpotLeavesPhotoUnchanged` prevents partial publication. `RefusedAdmissionSubmitsNothingAndReportsTheLimit` checks allocation refusal. |
| Output | `ExteriorAndAlphaStayUnchanged` and `NonfiniteCompositeDiscardsEveryOutput` check the float path. The RAW and raster PNGs above check encoded files. |

**Timing and memory.** `ExposureReusesUpToOneHundredPatchesWithinThePlannedPeak`
uses the same 192 × 96 scene at 1:1 with independent 2 px discs. Warm up the process,
then use a fresh photo for each count. Time source search on the original input for
each point and a separate batch solve including pending patch reads. These numbers
are independent of the cold render. The first search and solve include first-use costs.
Time 30 successive exposure changes of 1/64 EV including planning, GPU wait, readback
and pixel checks. The p95 is the 29th sorted value. Each row had zero new searches
and solves after the first render. Compare the last frame with a fresh batch export.
Peaks count managed bytes for that export. These times do not describe a full RAW frame.

| Spots | Target pixels | Search ms | Solve ms | Cold ms | Warm median ms | Warm p95 ms | Planned bytes | Observed bytes |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 0 | 0 | 0 | 0 | 9.83 | 3.22 | 4.54 | 790,768 | 790,768 |
| 1 | 49 | 13.64 | 12.72 | 15.39 | 3.30 | 4.07 | 794,688 | 794,688 |
| 25 | 1,225 | 86.68 | 5.52 | 21.24 | 3.44 | 4.50 | 888,000 | 841,920 |
| 100 | 4,900 | 336.10 | 16.92 | 37.87 | 5.90 | 7.01 | 1,179,600 | 903,120 |

For an independent zero-repair comparison, alternate the order of the two executables
for 30 pairs of `BrushVulkanTest.NewDabsChangeThePhotoWithoutASelectionProbe`.
All 60 passed. The second 128 × 128 brush render (`photo_us`, execution and wait)
had median / p95 of 1289.5 / 1713 µs on the retained pre-feature binary and
1312.5 / 1702 µs here. The new binary took longer in 17 pairs and less time in 13.
The 23 µs median difference did not show a consistent change across runs.
The reference was a local build from the preceding Brush work. It differs from
a clean build of the exact merge base. Use this as a separate timing check.

**Build and checks.** Use the PowerShell commands below with
`$env:LINK = '/CGTHREADS:4'` and Brush enabled. Build each target separately with
`cmd /c scripts\msvc_env.cmd --build build\debug --target $target --parallel 4`.
Include `alcedo_main`, `alcedo_studio_test_host`, `alcedo_cli`, `BrushVulkanTest`
and `AdjustmentTransferDialogQmlTest`. Use a disposable packed project with a nonzero
first-photo exposure and at least two photos for `ALCEDO_REAL_ADJUSTMENT_PROJECT`.
The test writes a new version to the second photo. Run D, H, B, S, G, V, R, U and T
and the dialog subset with this combined filter.

```powershell
$pattern='^(RepairVulkanTest|VulkanExportTest|GpuDagModelGraphTest|PipelineDocumentCheckpointTest|PipelineEditBatchTest|EditorMiniGitMaterializerTest|EditorMiniGitJournalRecoveryTest|GpuDagGeometryTest|GpuDagRawInputTest|VulkanGeometryColorTest|RenderMemoryPlanTest|GraphImageCacheRetentionTest|VulkanPrimaryGradeTest|VulkanGradeDetailTest|BrushCanonicalSamplerTest|BrushHistoryTest|BrushSessionTest|RepairSessionTest|BrushControlsTest|RepairControlsTest|AdjustmentTransferControllerTest|EditorAdjustmentTransferRealProjectE2eTest)\.|^AdjustmentTransferDialogQmlTest\.[^.]+\.(SpotPaste|LoadsInPaste|TransferSurface|CopyDialog|TransferDialogAction|TransferDialogHas|MasksAppear|CheckboxChanges|TransferDialogUses|SimplifiedChinese)'
ctest --test-dir build/debug -N -R $pattern
ctest --test-dir build/debug -R $pattern -j 1 --no-tests=error --output-on-failure
ctest --test-dir build/debug -R '^EditorAdjustmentTransferRealProjectE2eTest\.' -j 1 --no-tests=error --output-on-failure
ctest --test-dir build/debug -R 'MaskedSkinMixAndSharpen|ExposureReusesUpToOneHundred' -j 1 --no-tests=error -V
```

All listed builds and discovery exited 0. The combined run discovered 1,133 tests
and exited 8 with one failure, 1,128 passes, two skips and two disabled tests.
`RealPackedProjectCopyPasteReloadsToneSnapshot` waited for Library navigation to close
the editor. The router saves the photo and retains the session. The fixture now
follows the application exit order and shuts down the host before the QML engine
destroys its frame sink.
The test now waits for the paste worker and for the backend to reach NoImage after
Finalize. Checking only the visible image flag let the old close clear a reopened
session. Before the fix, the version count fell from two to zero during editor paste.
The offscreen test uses Vulkan for the project, the workspace router for opening
photos and the QML menus for Copy and Paste. Its scheduler completes requests without
a native display slot. Only the desktop and GPU tests verify rendered content.

**Crash during save.** Repeated close and reopen exposed an access violation even
after the fixture followed the application shutdown order. On the fourth debugger
run, CDB stopped on 0xc0000005 during the final close. QML read
`BackgroundTaskController::Tasks` → `ToVariantMap` → `QString` while copying the task ID.
`EditorSaveCheckpointService` starts a task on the session owner. The task port
registered it directly in the UI vector and dispatched only the finish to the UI.
`WorkerSavesPublishOnTheRegistryThreadInOrder` failed before the fix. Both starts
emitted changes on the worker and the UI saw rows before it processed any events.

Dispatch registration to the task controller's thread. Keep same-thread publication
synchronous. When a close finishes a save before the UI has assigned the ID, queue
completion after registration. The two calls share only that ID, read and written
on the controller thread. They can finish after the port is destroyed. The test
checks the four running counts (1, 0, 1, 0), both outcomes and lock release.
`ChangingRegistryDoesNotFinishAnUnrelatedSave` checks that the original controller
gets the completion even if another registry has assigned the same local ID.

The final save and transfer run passed 63/63 (exit 0). It includes the six
real-project transfer tests. The timing and branch rerun passed 2/2. Count each
test name once across both selections. That gives 1,190 selected and 1,186 passed
after the targeted reruns. Rebuild the additional targets in the filter below using
the same command. To check repeated saves, copy the original project before each run.

```powershell
$pattern='^(EditorSessionTaskPortTest|EditorAdjustmentTransferRealProjectE2eTest|AlbumBackendInteractionPolicyTest|AlbumBackendBackgroundTaskTest|EditorSaveCheckpointServiceTest|EditorCheckpointNavigationTest|EditorCheckpointQmlIntegrationTest)\.'
ctest --test-dir build/debug -N -R $pattern
ctest --test-dir build/debug -R $pattern -j 1 --no-tests=error --output-on-failure
ctest --test-dir build/debug -R 'RealPackedProjectCopyPasteReloadsToneSnapshot' -j 1 --no-tests=error --output-on-failure
```

The final packed project test passed five consecutive runs, including four more
fresh copies with and without repairs (24.44, 24.89, 24.22 and 24.15 seconds).
On the rebuilt host, four cycles of opening the roof, sea, incompatible crop and
sky, inspecting history and closing each editor kept all four heads and the
respective edit counts of 2, 1, 0 and 1. All four original-size 16-bit PNG exports
matched the earlier files byte for byte.

`MixerBranchCountsReportPeakStorage` requires Release and `LabValuesAreConfigured`
requires lab data. `ThreeGradesKeepTwoWorkBuffersDuringExposureChanges` and
`ExposureChangesRenderFullSizeAndInspectionRegions` are disabled in source.
No full suite, Linux, macOS, Release or fresh Brush-off build. SH2 records the
Brush-off sampler check. No sampler change here.

**Review and size.** Nine files changed (+606/−77), including this plan (+190/−5).
Production changes cover the Paste layout and save task publication. Keep the new
layout check with its existing window fixture. The shared dialog test already
exceeded 1,000 lines. No format or rendering policy changed. Line counts (+/−)
are 661 (+5/−0) in the dialog, 990 (+31/−0) in export tests, 738 (+121/−0) in
repair scene tests, 1,109 (+22/−0) in dialog tests and 686 (+152/−53) in
real-project tests. The task port source has 98 lines (+19/−16), its header 45
(+9/−3) and its tests 123 (+57/−0). The maintainer approved keeping the full plan on #1769
with 10,000 lines as a review guideline. The extra checks cover the failures observed here.

#### SH9 Spot Healing CLI

The maintainer requested direct repair commands on #1769 after the portrait workflow.
The [CLI guide](../../../dev/spot_healing_cli.md) gives PowerShell examples for one
spot, a path and a long batch sent on standard input.

**Implementation.** The GUI and headless hosts register `repairs.list`, `repairs.add`,
`repairs.update`, `repairs.find_source`, `repairs.remove` and `repairs.batch`.
The existing CLI sends these commands and reads their schemas through `session.describe`.
List returns ordered rows or a page of samples for one repair. The presented frame supplies
the uncropped reference size and the mapping for placement checks. Use reference pixels
for coordinates and a radius from 1 to 128 pixels.

The editor session applies each request through the same repair history, stroke sampler
and Vulkan search as the desktop tool. A new Heal can request automatic search.
Clone and initially disabled repairs require a source. Updates retain unspecified fields.
Only an explicit search recalculates the saved source of an existing repair.
The owner applies up to 1024 changes in order and cancels the session on an invalid edit
or failed search. A changed batch writes one attributed history entry. A frame failure
after publication returns the committed head and repair IDs. No file format changed.

**End-to-end check (2027-01-01).** Built `alcedo_main` and `alcedo_cli` on Windows Debug.
In a separate headless project, imported a copy of a 4498 × 6742 portrait RAW and enabled
denoise. Discovered all six commands and sent 101 manual repairs as one JSON request.
Checked every returned ID, first target, radius and source against the input in order.
The single `edit_repairs` entry had the previous head as its parent, author `agent` and
the supplied note. Undo restored zero repairs. Redo restored 101. After save, process
restart and reopen, the complete list response matched. Export wrote one JPEG at quality
98 with no failures. The decoded header reported 4498 × 6742.

**Targeted tests.** All 77 tests in group C below passed serially on Windows Debug.
`AutomationRepairCommandsTest` (3) checked control, automatic Heal, manual Clone,
pagination, field preservation, explicit search, history and rollback. `RepairSessionTest`
(21) checked repair replay and session recovery. `HeadlessFrameSinkTest` (5) checked
frame delivery. `AutomationMaskCommandsTest` (10) and `AutomationEditorCommandsTest`
(9) checked the existing mask and editor commands. `AutomationCommandRegistryTest`
(15) and `AlcedoCliTest` (14) checked command registration, schemas and CLI transport.
This extension did not run the full suite, Release, Linux, macOS, manual desktop input
or the optional reference comparison with the separate alcedo-skills repository.

#### SH9 repairs after a decode size change

The maintainer confirmed that the renderer must ignore points outside the image when a demosaic changes its size.
At `88523b1d4`, one missing source tap stopped the entire frame. Closing the editor saved the new decode setting.
The next open failed at the same repair.

[PlanRepairReads](../../../../altraw/src/edit/runtime/compiler/repair_regions.cpp) intersects the target with the area that supplies all translated source taps.
It uses this intersection for the visible region and for dependencies between repairs.
An empty intersection produces no write on that grid. Earlier repairs remain visible there.
[Vulkan coverage](../../../../altraw/src/edit/runtime/vulkan/shader/repair.slang) accepts an edge at the last valid source tap.
It still reports a missing neighbor inside both images. The document keeps its path and source.
Manual placement and automatic search still require complete support.

**Windows Debug, RTX 3080 Laptop GPU, driver 610.62.** A saved portrait had 101 repairs.
The source of repair 100 ended at x = 4498. The Bayer image ended at 4490.
The thumbnail needed 1120 columns on a grid with 1116 columns.
The headless application opened copies of the original project with AI Denoise off and on.
Both produced a 341 × 512 thumbnail and a 1366 × 2048 preview.
On a separate copy, the editor switched from 4490 × 6734 to 4498 × 6742 and back.
After save and restart, the document matched the original, including all 1088 repair samples.
The thumbnail and preview each matched their respective files before the switch byte for byte.
Windows Release also opened a fresh copy with AI Denoise off and rendered both sizes.
Repair 100 retained its 160 samples and source (4235, 593).

All 134 Debug cases passed with one CTest worker.
The run covered `GpuDagGeometryTest` (41), `RepairVulkanTest` (46), `VulkanGeometryColorTest` (14),
`RepairSessionTest` (21), `RepairControlsTest` (9) and `AutomationRepairCommandsTest` (3).
The new geometry cases check original offsets, empty intersections and unchanged dependencies outside the supported area.
The Vulkan cases check fractional source edges and preservation of an earlier Clone on the first and repeated frames.
The full suite, manual desktop input, Linux and macOS were not run for this fix.

## Acceptance evidence

| Scenario | Required observation |
| --- | --- |
| No repairs or all disabled | Same pass sequence and allocation counts as the original path. No repair dispatch. |
| Dust across a crop boundary | Same source anchor after crop, rotation and reopen. Check all four edges and one source outside the crop. |
| Raised spot beside freckles | The selected defect disappears. Nearby freckles and skin texture survive. Check the seam at 100%. |
| Masked skin grade plus a Mixer | Every branch starts from the repaired scene. Check that Grade Mix cannot reveal the original spot. |
| Temperature, tint, crop and rotation drags | Count dispatches across 30 frames per control. Resident spots on the same grid need no new search or solve. |
| Lens correction changes the input | Invalidate affected patches. Keep source coordinates. |
| Three strokes, Undo, Done | Two repairs remain in one photo edit. Global Undo removes both. Redo restores both. |
| Cancel or failed Finish | Cancel restores the opening photo. Failed Finish retains the panel for retry and local Undo. |
| Exposure drag after a warm solve | Zero searches and zero new solves for unchanged resident patches. Verify cache eviction separately. |
| Two dependent repairs and one independent repair | Editing the first updates its dependent. The independent patch stays reusable. |
| Sync to sky, roof and an incompatible photo | Two independent searches. Report the incompatible photo without changing it. |
| Project write error or restart | Preserve the previous head on rejection. Restore accepted edits with exact positions and order. |
| Full-size RAW export and raster export | Finite HDR-aware results, unchanged alpha and no guide marks. Verify actual output files. |

For 0, 1, 25 and 100 spots, record cold and warm times, search time, solve time, patch area and peak managed bytes.
Use the same photo, crop, scale and device. Measure 30 warm frames per case. Report median and p95.
Compare the empty case with the base build. Investigate any repeatable slowdown before completion.
Report the planned and observed peak separately. A memory estimate alone cannot prove that a render succeeded.

## Build and verification

Use [build and test rules](../../../dev/build_and_test.md). Register the proposed `RepairVulkanTest`
in `altraw/tests/edit/CMakeLists.txt` and `RepairSessionTest` in `altraw/tests/ui/CMakeLists.txt`.
Register the proposed `RepairControlsTest` with the C++ control tests in SH7.
Run the Brush groups with `ALCEDO_ENABLE_BRUSH_MASK=ON`. Verify the shared sampler also builds with the option off.
Use the executable name plus a period as each CTest prefix. Recheck discovery after registration.
Build and run only the groups named by the phase and the direct callers of changed code.

```powershell
# Windows PowerShell from the repository root. Configure when needed.
cmd /c scripts\msvc_env.cmd --preset win_debug -DALCEDO_BUILD_TESTS=ON
$env:PATH = "$PWD\build\debug\vcpkg_installed\x64-windows\debug\bin;$env:PATH"
$groups = @{
  D = 'GpuDagModelGraphTest','PipelineDocumentCheckpointTest'
  H = 'PipelineEditBatchTest','EditorMiniGitMaterializerTest','EditorMiniGitJournalRecoveryTest'
  G = 'GpuDagGeometryTest','GpuDagRawInputTest','VulkanGeometryColorTest'
  V = 'RepairVulkanTest'
  R = 'RenderMemoryPlanTest','GraphImageCacheRetentionTest','VulkanPrimaryGradeTest','VulkanGradeDetailTest','VulkanExportTest'
  B = 'BrushCanonicalSamplerTest','BrushHistoryTest','BrushSessionTest'
  S = 'RepairSessionTest'
  U = 'BrushControlsTest','RepairControlsTest'
  T = 'AdjustmentTransferControllerTest','EditorAdjustmentTransferRealProjectE2eTest'
  C = 'AutomationRepairCommandsTest','RepairSessionTest','HeadlessFrameSinkTest',
      'AutomationMaskCommandsTest','AutomationEditorCommandsTest','AutomationCommandRegistryTest','AlcedoCliTest'
}
function Test-RepairGroup([string[]]$Names) {
  $targets = $Names | ForEach-Object { $groups[$_] } | Sort-Object -Unique
  foreach ($target in $targets) {
    cmd /c scripts\msvc_env.cmd --build build\debug --target $target --parallel 4
    if ($LASTEXITCODE) { throw "Build failed for $target" }
    $pattern = "^$target\."
    ctest --test-dir build/debug -N -R $pattern
    if ($LASTEXITCODE) { throw "Discovery failed for $target" }
    ctest --test-dir build/debug -R $pattern -j 1 --no-tests=error --output-on-failure
    if ($LASTEXITCODE) { throw "Tests failed for $target" }
  }
}
# Example for SH5
Test-RepairGroup G,V,R
# SH7 through SH9 also require the application for manual checks.
cmd /c scripts\msvc_env.cmd --build build\debug --target alcedo_main --parallel 4
```

Run Vulkan tests serially. Check dimensions, finite values, range and mathematical properties.
Use C++ owner tests for input state. Record physical input coverage separately from automated checks.
On macOS configure with `cmake --preset macos_debug -DALCEDO_BUILD_TESTS=ON`.
Build each target with `cmake --build --preset macos_debug --target <target>`.
Run the same CTest filters in `build/macos-debug`. Use the [Linux Vulkan setup](../../../build_from_source.md) on Linux.
Record Windows, Linux and macOS through MoltenVK separately. Never count an unavailable device as a pass.
Keep temporary evidence under `build/tmp/spot-healing/`. Record results before removing temporary files.

## Stop conditions and completion

If ownership, format numbers or APIs change, correct the affected section before implementation.
Split a phase that risks exceeding 2,000 lines within this issue.
Stop on an unsupported read, unsafe format change or missing quality path. Report the cause in #1768.
Require a production reproduction and a test before introducing any new ordering mechanism.
Keep each phase buildable. Document implementation decisions and their reasons in its record.

### Completion template

- Phase, date, status, branch, revision and actual diff size
- Changed modules, delivered behavior, decisions and omissions
- Success path, failure path and state after failure
- Commands, exit codes, discovered, passed, failed and skipped counts
- Manual input, photo review and platform coverage
- Measurements, evidence location, remaining defects and unavailable checks
