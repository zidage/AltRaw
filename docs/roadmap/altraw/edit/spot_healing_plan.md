<!-- Copyright 2026 Yurun Zi -->
<!-- SPDX-License-Identifier: Apache-2.0 -->

# Spot healing for dust and blemishes

Planned on 2026-12-31. [Feature #1768](https://github.com/zidage/AltRaw/issues/1768) owns SH1 through SH9.
This standalone plan uses [AltRaw 0aafb8d8d](https://github.com/zidage/AltRaw/tree/0aafb8d8d60efd381079e6db51b1ba88a374f20d).
All phases are planned. The estimates below describe future work.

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
2. Run Retouch once after Develop and before the scene branches. Keep it fixed outside Color Grade.
3. Use Poisson blending for Spot Heal and Heal. Offer Clone as an explicit choice.
4. Keep both positions in full-image ReferenceSpace, the image coordinates before the user's rotation and crop.
5. Keep the source after selection. Only creation, explicit search and dust sync can start a search.
6. Let the user correct any source. Keep ordinary copy, paste and presets independent of repairs.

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
| [GraphCompiler](../../../../altraw/src/edit/runtime/graph_compiler.cpp) and [scene lowering](../../../../altraw/src/edit/runtime/compiler/scene_lowering.cpp) | Lens produces sensor_linear_output. Geometry resamples that image. CameraToAp1 or DisplayToAp1 produces develop_output. Scene resolution starts with this value. | Keep the original Develop result. Resolve its scene consumers to one repaired value. |
| [Region requirements](../../../../altraw/src/edit/runtime/compiler/region_requirements.cpp) | Neighborhood operators expand a contiguous view by a margin. | Request separate source and target patches. Keep the margin independent of source distance. |
| [Geometry and camera color](../../../../altraw/src/edit/runtime/vulkan/shader/geometry_camera.slang) and [raster color](../../../../altraw/src/edit/runtime/vulkan/shader/display_to_ap1.slang) | Both paths produce ACEScc AP1. The RAW path can combine resampling and color conversion. | Share these transforms with patch reads. Preserve fusion for unaffected frames. |
| [Grade lowering](../../../../altraw/src/edit/runtime/compiler/grade_lowering.cpp) | Mask evaluation reads geometry_output and a separate scene input for range selection. | Keep camera reads intact. Let range selection see the repaired scene through its Grade input. |
| [Brush samples](../../../../altraw/src/include/edit/mask/brush_raster_encoding.hpp) and [overlay](../../../../altraw/src/ui/editor_rhi/editor_overlay_item.cpp) | Brush uses reference pixels. The viewport draws controls above the photo. | Reuse mapping and tip coverage. Keep repair selection separate from Brush history and mask assets. |
| [Transfer planner](../../../../altraw/src/app/document_transfer_planner.cpp) | Plans changes against the destination document. | Retain destination repairs during ordinary transfers. Add an explicit dust action. |

Use the [scene graph plan](scene_graph_compilation_plan.md) for value lifetime and branch execution.
Reuse the [Brush plan](brush_mask_architecture_master_plan.md) for coordinate and input conventions.
The [Skin Retouch plan](skin_retouch_plan.md) remains responsible for smoothing within a Grade.
Keep the [Vulkan backend](vulkan_only_backend_plan.md) and the existing render failure policy.

[Compiler tests](../../../../altraw/tests/edit/runtime/graph_compiler_test.cpp) check the current pass order.
[Checkpoint tests](../../../../altraw/tests/edit/history/pipeline_document_checkpoint_test.cpp) check serialized identity.
[Export tests](../../../../altraw/tests/edit/runtime/vulkan_export_test.cpp) cover full-size rendering and memory.
Extend those checks where Retouch changes a caller.

## Interaction

The layout below proposes the controls for SH7. Confirm the mock with the maintainer before changing the UI.

```text
Photo tools    [Retouch]

Viewport                                  Retouch
                                          Spot Heal | Heal | Clone
    source O ------- (target)             Diameter     [--------]
                                          Feather      [--------]
                                          Opacity      [--------]
                                          Find source   Enable   Delete
                                          Previous      Next     Sync spots
```

- Open Retouch without selecting a Grade. Keep zoom and pan available.
  Give one tool ownership of pointer input. Follow the current rules to finish or cancel a pending mask or crop.
- Start in Spot Heal. Click for a disc. Drag for a stroke with one source offset.
  Use the Brush diameter convention in photo pixels. Start with 25% feather and 100% opacity.
- For Heal or Clone, Alt-click to set the source first. Use Option on macOS.
  Provide a focusable **Set source** action for the same operation.
  A manual source stays fixed until the user changes it.
- On release, show the pending target while the worker finds or reads the source.
  Publish the result after validation. Keep the tool ready for the next click.
  Do not create a second edit while the first action awaits a result.
- Select a repair by its target or with Previous and Next. Show both outlines only for the selection.
  Drag the source independently. Move the target without moving the source.
  Let the user resize, change feather or opacity, disable, delete, or choose another mode.
  **Find source** explicitly replaces the source for Heal. Keep the prior source on failure.
- Escape discards the current draft. With no draft, Escape or Done exits the tool.
  Keep completed edits. Restore focus to the previous tool. Hide all repair guides outside Retouch.
  Limit Delete, arrow nudges and bracket diameter changes to the focused tool.
  Leave text input and graph shortcuts intact elsewhere.
- Disable selection actions when the list is empty. Show a short, localized error at the failed action.
  If search finds no valid source, keep the draft for manual selection or cancel.
  Allow another attempt only on request. Do not change the mode or the saved image.
- Follow [DESIGN.md](../../../../altraw/src/ui/alcedo_main/DESIGN.md#editor-viewport-mask-overlay).
  Use the shared icon buttons, sliders, focus outlines, AppTheme type and spacing.
  Use dual strokes of constant screen width. Scale the repair radius with the image.
  Scroll controls on narrow panels. Supply accessible names, values and selection state in English and Chinese.

## Data and execution

### Document and history

The proposed `RepairOperation` stores a unique nonempty ID, target path, diameter, source anchor,
mode, feather, opacity and enabled state. One sample makes a disc. A stroke uses the first sample as its anchor.
Translate each target sample by the same source offset. Save the actual source even when search chose it.
Spot Heal writes the same Heal mode as manual selection. Search provenance has no effect on replay.

Use finite reference pixel centers and positive diameters. Limit feather and opacity to [0, 1].
Validate extents, sample counts, allocation arithmetic and image support before a write.
Reject unknown modes, duplicate IDs, malformed paths and nonfinite coordinates.
Clip a target to the image. Require matching source support for all affected samples and the boundary.
Never count an area outside the physical image as valid skin or sky.

Keep a single list in `PipelineDocument`. Omit the optional `repairs` field when empty.
Preserve the current canonical bytes and root IDs for documents without repairs.
Read an absent field as empty. Reject invalid present fields before publication.
Use the existing project compatibility check to require a newer reader for repair data.
At this revision the next project level is 0.20.0. Recheck availability before SH2.
Persist the requirement before the first repair journal write. Keep it while history can reference repairs.
An older build must refuse the project before recovery. Keep existing document and root identities for old records.
Do not rewrite old history or store rendered patches in the database.

Use typed insert, replace and remove edits with list position and the affected values for reversal.
One completed action creates one history step. A cancelled drag or unchanged release creates none.
Reopen, version switching, Undo and Redo must restore order, source and shape without a search.

### Rendering and region reads

```text
Lens -> sensor_linear_output -> Geometry -> CameraToAp1 or DisplayToAp1 -> develop_output
                 |                                                           |
                 +-> separate source and target reads -> local solve --------+-> Retouch
                                                                                   |
                                                            Grades / Mixers / direct DRT
```

1. Start with the scene area required by downstream work, including its neighborhood margin.
   Find each enabled target with positive opacity that intersects this area.
2. Walk the repairs backwards. Include earlier writes that intersect a needed source, target or boundary.
   Carry these reads transitively. Ignore later writes. Execute the resulting set in document order.
3. Read full patches, including the boundary, even when a view clips the target.
   Map independent rectangles through the same geometry, pixel centers, profile, sampling footprint and scale as Develop.
   A crop limits output only. Read outside it from the pre-crop image.
   Include these reads in upstream residency and memory planning before dispatch.
4. Read one repair from the image immediately before that repair. Complete its reads before writing any target pixel.
   Permit parallel work only for independent repairs. Retain earlier results needed outside the view.
5. Composite each covered pixel once per repair. Do not overwrite shared Develop storage.
   Route all consumers of the developed scene through the repaired value, including a direct DRT path.
   Keep raw camera probes and existing stored mask coverage unchanged.
6. Use the same path for interactive renders, thumbnails and full-resolution export.
   An absent patch, invalid transform, refused memory request or failed solve must produce a specific error.
   Never substitute an untreated export, a smaller decode, Clone or a CPU implementation.

### Poisson blending and Clone

Implement the source-gradient method from [Pérez, Gangnet and Blake, Poisson Image Editing](https://www.cs.cornell.edu/courses/cs5670/2020sp/resources/Perez_PoissonImageEditing.pdf).
Write original Slang code. Use 32-bit floats. Decode ACEScc AP1 to scene-linear AP1 for the operation.
Let T be the prior target image and S the aligned source. Let Ω contain the covered target pixels.

```text
D(q) = T(q) - S(q)                   for known exterior neighbors q
degree(p) D(p) = sum D(q)            for p in Ω and its valid four-neighbors q
H(p) = S(p) + D(p)                   for Heal
H(p) = S(p)                          for Clone
out(p) = T(p) + w(p) (H(p) - T(p))   with w = opacity times feathered coverage
```

Use the union of the stroke tips. Keep the inner disc solid. Taper the outer fraction once.
Keep the solve independent of opacity. This prevents the blemish inside T from guiding the reconstruction.
At an image edge, count only valid neighbors. Reject a component without a known exterior neighbor.
Preserve target alpha. Encode changed RGB back to ACEScc. Preserve untouched pixels exactly.
Use no display clamp. Test HDR and the permitted range of the shared color functions.

Use red-black Gauss-Seidel sweeps with a Vulkan dependency between colors.
Group independent patches. Measure the maximum absolute equation residual per channel after each group of sweeps.
Start with a tolerance of 1e-5 times the larger of one and the maximum absolute boundary difference.
Test small discs, broad strokes and narrow shapes before fixing the work limit.
Record the limit, convergence and latency in SH4. Report nonconvergence explicitly.

### Search and reuse

Use the photo's full reference grid for automatic selection. Keep the candidate order deterministic.
Search nearby offsets with a coarse grid and refine the best offsets at pixel spacing.
Compare the intact outer ring with each candidate ring. Exclude the target interior from matching.
Reject unsupported reads and overlap with the defect. Penalize strong interior edges, repeated texture,
distance, mismatched gradients and local color differences. Break ties by distance, then row and column.
Test a dark defect beside a bright edge and two similar defects. Report when no candidate qualifies.

Keep patch results in the renderer's existing cache budget. Include the upstream image, sampling transform,
scale, repair parameters and earlier contributing writes in the relevant content keys.
Exclude unrelated Grade parameters and viewport translation from patch identity when the sampled grid is unchanged.
Reuse a resident result on a Grade edit. An eviction can require another solve with the saved source.
A source edit invalidates that repair and its dependents. Retain the original Develop result.
Account for source reads, patches, coverage, solver buffers, reductions, cache entries and the composite output.
Let the pipeline own admission. Propagate its error to the editor or exporter.

### Dust sync

Select one or more circular Spot Heal targets. Choose **Sync spots** and the destination photos.
Show the selection count and any incompatible photos before applying the edit.
Require matching camera identity when available, reference extent, orientation and lens mapping.
Reject an ambiguous mapping. Different user crops are valid.
Keep target positions, diameter, opacity and feather. Allocate new IDs. Append in the selected document order.
Search each destination independently. Keep all existing corrections and repairs.
Apply the complete selection as one reversible edit per destination through the existing transfer service.
Report success or failure per photo. Retry only the selected failures on request.
Never copy rendered pixels or reuse a source from another photo.

## Implementation phases

Read [AGENTS.md](../../../../AGENTS.md) and the applicable skills again before each phase.
Use one implementation branch and PR for all phases of #1768. Commit each completed phase there.
The documentation PR records the plan only. Keep the issue open until implementation verification.
Update the issue and implementation PR bodies. Record evidence below each phase.
Each estimate includes code, tests, resources, build registration and the completion record.
Keep each phase under 2,000 changed lines. Check the combined PR against the repository limit before each commit.

| Phase | Result and reason for separate review | Requires | Lines | Status |
| --- | --- | --- | ---: | --- |
| SH1 | Document values and compatibility before mutations | Audit | 550–800 | Planned |
| SH2 | Durable history and write failures | SH1 | 800–1,050 | Planned |
| SH3 | Region planning and independent reads before solving | SH2 | 900–1,200 | Planned |
| SH4 | Numerical behavior independent of scheduling | SH3 | 850–1,150 | Planned |
| SH5 | Scene routing, cache and peak memory | SH4 | 1,150–1,550 | Planned |
| SH6 | Deterministic source selection without UI | SH5 | 550–800 | Planned |
| SH7 | Viewport input and editor actions | SH6 | 1,100–1,500 | Planned |
| SH8 | Multi-photo transfer and partial failure | SH7 | 650–950 | Planned |
| SH9 | Product verification and evidence | SH8 | 300–550 | Planned |

The source paths below start at `altraw/src/`. Headers start under `include/` there.
New types, functions and files below are proposals. Register each new source in the owning CMake target.
Use the named test groups in [Build and verification](#build-and-verification) for each phase.
Each empty record uses the [completion template](#completion-template).

### SH1 Save ordered repairs

1. Add `edit/graph/repair_operation.hpp` and its codec to EditGraph in `edit/CMakeLists.txt`.
   Define the values and validation from [Document and history](#document-and-history).
2. Extend `PipelineDocument` in `edit/graph/pipeline_document.cpp`.
   Return a const view of the ordered operations for the document lifetime.
   Validate a complete input list before installing it. Preserve repairs across document copies.
3. Check standalone reads, checkpoints, existing root IDs and unrelated Geometry updates.
   Do not expose a product write action yet.

Success — JSON read → validated document → canonical write → checkpoint read.
Failure — Invalid source or duplicate ID → reject the input. Leave the open document unchanged.

Run **D**. Add `AbsentRepairsKeepRootIdentity`, `StrokeOrderAndSourceSurviveCheckpoint`
and `DuplicateRepairIdRejectsDocument`. Check both RAW and raster documents.

- [ ] Old documents retain their bytes. The new list round-trips with all fields in order.

**Completion record** — Pending.

### SH2 Replay repair edits

1. Extend [PipelineEditBatch](../../../../altraw/src/edit/history/pipeline_edit_batch.cpp) with reversible repair edits.
   Check identity, list position and expected prior value before mutation. Reject malformed batches atomically.
2. Extend [ProjectMetadataWriter](../../../../altraw/src/app/project_metadata_writer.cpp), project open and package validation.
   Require repair support before journal append. Preserve the highest requirement through Brush, Mixer and later saves.
3. Use `app/editor_working_document.cpp` and `app/pipeline_document_history.cpp` for edit publication and replay.
   Test cold recovery from a journal and from a checkpoint. Keep version histories independent.

Success — Valid edit → project compatibility write → journal append → accepted edit → history publication.
Failure — Metadata or journal error → refuse the edit. Preserve the prior head and image.
A successfully raised reader requirement stays valid even if the next write fails.

Run **H** and **D**. Add `RepairUndoRestoresSourceAndOrder`, `RepairJournalSurvivesRestart`,
`OlderReaderRefusesBeforeRecovery` and `FailedAppendKeepsPreviousVersion`. Inject each write failure.

- [ ] Undo, Redo, restart and Version switching recover the same repairs. An old reader cannot discard them.

**Completion record** — Pending.

### SH3 Read repair regions

1. Add `edit/runtime/compiler/repair_regions.cpp`. Implement `PlanRepairReads` for the document view and resolved frame geometry.
   Return frame-owned rectangles and ordered operation indices. Check bounds before allocation.
2. Extend `region_requirements.cpp` and `frame_reads.cpp` in that directory.
   Include downstream margins and transitive earlier writes. Preserve separate rectangles for distant reads.
3. Extend `edit/runtime/vulkan/vulkan_geometry_camera_pass.cpp` and `vulkan_display_to_ap1_pass.cpp`.
   Gather local patches from the pre-crop source with the current transform and input profile.
   Share the existing Slang sampling functions. Keep these reads internal until SH5.

Success — Visible output → ordered reads → source and target patches at the requested scale.
Failure — Missing source support → return the offending repair ID and region. Release temporary allocations.

Run **G**. Add `DistantSourceKeepsSmallReadRegions`, `EarlierOffscreenRepairFeedsVisibleSource`
and `RotatedCropKeepsReferenceCenters`. Test a clipped stroke, an image corner and nonintegral scale.

- [ ] The complete boundary remains available. Moving a source farther away does not grow the view margin.

**Completion record** — Pending.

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

- [ ] The solver meets its residual criterion. Tests cover opacity zero and one, HDR, edges and failure.

**Completion record** — Pending.

### SH5 Share the repaired image

1. Extend `graph_compiler.cpp`, `compiler/scene_lowering.cpp` and `execution_plan.cpp` under `edit/runtime/`.
   Bind one repaired scene value before resolving branches. Preserve original camera reads and empty plans.
2. Extend `compiler/value_lifetime.cpp`, `compiler/scene_memory.cpp` and the Vulkan executor.
   Budget all SH3 and SH4 work before submission. Respect final reads before storage reuse.
3. Extend `result_content_key.cpp`, `runtime_invalidation.cpp` and static plan selection.
   Test adding the first repair and removing the last. Count searches, solves, cache hits and allocations.
4. Route preview, thumbnail and export through the same scene computation.
   Check serial Grades, both Mixer types, a disabled Grade, range selection and direct DRT.

Success — Develop → shared repaired value → scene consumers → requested output.
Failure — Admission refusal or dispatch error → release work buffers. Return the actual failure without an untreated output.

Run **G**, **V** and **R**. Add `EmptyListKeepsPassesAndAllocations`, `BothBranchesReadOneRepair`,
`GradeChangeReusesResidentRepair` and `PeakIncludesOffscreenDependencies`.
Check that a source edit recomputes only affected repairs and keeps Develop.

- [ ] All consumers see the expected input. The measured managed peak fits the plan. Empty frames incur no repair work.

**Completion record** — Pending.

### SH6 Find a source

1. Add `edit/runtime/vulkan/shader/repair_search.slang` to the Vulkan kernel list.
   Implement the candidate checks and ranking in [Search and reuse](#search-and-reuse).
   Measure the candidate count and search time. Record the weights, search bounds and evidence.
2. Add `FindRepairSource` in `edit/runtime/vulkan/vulkan_repair_pass.cpp`.
   Read the prior scene and proposed shape. Return one reference anchor or an explicit search error.
   The render worker owns the temporary scores until reduction completes.
3. Let the session request search only for the documented actions. Keep normal frame execution independent of search.

Success — Request → matched ring → accepted anchor → ordinary Heal operation.
Failure — No valid candidate → report the reason. Keep the prior source or the uncommitted target.

Run **V**. Add `DefectInteriorDoesNotSelectAnotherDefect`, `TiesUseStableCoordinates`
and `ReplayNeverSearches`. Include sky, a horizon, a portrait and an invalid search region.

- [ ] Repeated searches on identical inputs select the same source. Reopen and export perform zero searches.

**Completion record** — Pending.

### SH7 Edit spots and strokes

1. Confirm the [interaction mock](#interaction). Add `app/repair_edit_session.cpp` beside `brush_edit_session.cpp`.
   Keep one pending change on the editor owner. Route search and solve through the existing render worker.
   Publish accepted changes through `EditorSessionService`. Use existing session close and input ownership rules.
2. Extend `ui/editor_rhi/editor_overlay_item.cpp`. Map clicks, drags and handles through the current reference transform.
   Cancel a draft on photo change. Test switching photos during search through the production session path.
3. Add `RetouchPanel.qml` under `ui/alcedo_main/qml/` and register it in `ui/alcedo_main/CMakeLists.txt`.
   Connect the C++ controls, translations and focus actions. Keep the tool independent of the active Grade.
   Expose Sync spots when SH8 supplies the action.

Success — Pointer release → search or manual anchor → validated preview → one durable edit → selected repair.
Failure — Escape, failed search or rejected edit → discard unpublished work or keep the editable target for correction.
Do not apply a late result to another photo.

Run **U** and **V**. Add `OneStrokeCreatesOneUndoStep`, `EscapeKeepsCommittedSource`
and `PhotoSwitchCannotApplyPendingRepair`. Check real input at fit and 100% on a narrow and wide window.

- [ ] All three modes work. Closing Retouch clears its guides and returns shortcuts to their previous owner.

**Completion record** — Pending.

### SH8 Sync dust spots

1. Add the explicit operation to `app/adjustment_transfer_service.cpp` and `app/document_transfer_planner.cpp`.
   Read selected circular Heal operations by ID. Validate each mapping before any destination edit.
2. Use SH6 on each destination. Build one ordered batch with fresh IDs per photo.
   Apply through the existing transfer and Version publication path. Keep ordinary paste and presets unchanged.
3. Connect the selection, compatibility report and retry action from [Dust sync](#dust-sync).
   Preserve successful destinations when a different photo fails.

Success — Selected positions → destination search → validated batch → one reversible change per successful photo.
Failure — Incompatible geometry, failed search or write → name the photo and cause. Leave that destination unchanged.

Run **T** and **H**. Add `SameSpotUsesDifferentTextureOnRoofAndSky`, `PasteKeepsDestinationRepairs`
and `FailedSecondSpotLeavesPhotoUnchanged`. Include a mixed selection and a retry.

- [ ] Only selected targets transfer. Undo restores the previous destination. No source pixels cross photos.

**Completion record** — Pending.

### SH9 Verify the workflow

1. Extend `altraw/tests/edit/runtime/vulkan_export_test.cpp` and the real-project transfer tests.
   Exercise save, process restart, thumbnail regeneration and full-resolution export.
2. Use a dust series, a portrait with raised blemishes and a raster image. Include the default tone curve.
   Inspect the target and surrounding texture at 100%. Repeat after crop, rotation, Skin Retouch and sharpening.
3. Capture the [acceptance evidence](#acceptance-evidence). Record the device, driver, build, input dimensions and render scale.
   Keep private pictures local. Record reproducible crop coordinates and measurements in this section.

Success — Saved repairs → reopen → thumbnail, preview and exported file with the same repairs.
Failure — Inject a missing source or refused allocation → specific editor and export errors. Verify no false success.

Run **D**, **H**, **G**, **V**, **R**, **U** and **T**. Add `CropOutsideSourceSurvivesFullExport`
and `ReopenedThumbnailUsesSavedRepairs`. Report missing platforms and skipped manual checks separately.

- [ ] Record every acceptance result and any remaining defect. Keep #1768 open until the required behavior passes.

**Completion record** — Pending.

## Acceptance evidence

| Scenario | Required observation |
| --- | --- |
| No repairs, all disabled, or all at zero opacity | Same pass sequence and allocation counts as the original path. No repair dispatch. |
| Dust across a crop boundary | Same source anchor after crop, rotation and reopen. Check all four edges and one source outside the crop. |
| Raised spot beside freckles | The selected defect disappears. Nearby freckles and skin texture survive. Check the seam at 100%. |
| Masked skin grade plus a Mixer | Every branch starts from the repaired scene. Check that Grade Mix cannot reveal the original spot. |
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
  U = 'RepairSessionTest','BrushSessionTest'
  T = 'AdjustmentTransferControllerTest','EditorAdjustmentTransferRealProjectE2eTest'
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
