# Mask algebra and range exclusion

2026-12-23 | MA1 through MA5 implemented | Coverage audit at `6be43c9a5`

[Tracking issue #1687](https://github.com/zidage/AltRaw/issues/1687) groups
[mask algebra #1688](https://github.com/zidage/AltRaw/issues/1688) and
[range exclusion #1689](https://github.com/zidage/AltRaw/issues/1689).

## 1. Product decision

Let a photographer combine editable masks inside one Color Grade. Let the photographer
exclude a range of colors or lightness without changing the area of the source mask.
Every adjustment in the grade uses the result.

Use Exposure to verify this portrait example before [skin smoothing #1584](https://github.com/zidage/AltRaw/issues/1584) exists.

1. Select a person with an AI People mask.
2. Intersect that mask with a Radial mask around the face.
3. Subtract the left eye, the right eye and the lips in three successive Radial rows.
4. Exclude highlights on the face mask. Increase Exposure.

The midtones of the face change. The background, eyes, lips and fully excluded highlights stay unchanged.
The photographer can still move one eye mask or change the highlight transition.

```text
face       = Radial with a luminance exclusion
grade mask = (((People AND face) SUBTRACT LeftEye) SUBTRACT RightEye) SUBTRACT Lips
```

Run MA3 after MA1. Run MA4 against MA3 with the existing range controls.
MA2 adds range exclusion independently. MA5 needs both MA2 and MA4 for step 4.
Use the current Include mode to check steps 1–3 before MA2.

Start with one level of rows. Apply each operation to the result above it and the current mask.
For the portrait, successive subtractions give the same result as subtracting the union of the three features.
This identity follows from the minimum and maximum rules in section 3.2. Keep other parentheses intact.

Select a mask to see its effective coverage in the context of its operation.
Select the grade header to see the final selection. Hover and press duration never change the target.
In an Add list, give the other coverage a different color. Keep the selected mask visible even
when a larger mask covers it. A range edit must remain visible when the final selection stays constant.

This plan covers Radial, Linear Gradient and AI masks. Keep AI prompt composition inside
the AI source. Keep the current Brush build policy. Skin detection, facial landmarks and
smoothing belong to #1584. No change to the Color Grade graph or its adjustment order is necessary.

## 2. Current implementation

The table describes the baseline at `e128c1b13`, before MA1. See the MA1 record for the delivered changes.
Paths in the following sections start at [altraw/src](../../../../altraw/src/) unless stated otherwise.

| Owner | Behavior at the audited revision | Consequence |
| --- | --- | --- |
| [ColorGradeNodeModel](../../../../altraw/src/edit/graph/color_grade_node_model.cpp) | Owns mask entries. `MoveMaskForDisplay` changes display order only. | An edit that changes subtraction order needs a distinct operation. |
| [MaskModel](../../../../altraw/src/include/edit/mask/mask_model.hpp) and `edit/mask/mask_model.cpp` | Store source inversion, opacity and optional ranges. A full interval becomes an empty optional. | Interval presence alone cannot express exclusion of a full interval. |
| [GraphCompiler](../../../../altraw/src/edit/runtime/graph_compiler.cpp) and [result keys](../../../../altraw/src/edit/runtime/result_content_key.cpp) | Sort sources by ID. A range reads the image entering its grade. | Preserve source lookup by ID. Keep the order of operations separately. |
| [Vulkan mask pass](../../../../altraw/src/edit/runtime/vulkan/vulkan_mask_pass.cpp) and [mask.slang](../../../../altraw/src/edit/runtime/vulkan/shader/mask.slang) | Apply source inversion, both range weights and opacity. Combine enabled R8 results by maximum. A single result can share its source texture. | A complement needs a distinct output even with one source. |
| `app/editor_mask_creation_controller.cpp` and `app/pipeline_history_applier.cpp` | Canonicalize range fields. Check the expected side of a history edit. | Include mode changes in validation, replay and undo. |
| `app/adjustment_transfer_package_builder.cpp` and `app/document_transfer_planner.cpp` | Omit AI masks and assign new mask IDs on paste. | An incomplete subtraction can select the wrong area. |
| `app/mask_thumbnail_spec.cpp` and `app/mask_thumbnail_evaluate.cpp` | Sort group layers and take their maximum. The spec has no grade input pixels. | A thumbnail needs the rendered coverage to show range exclusions. |
| `include/edit/runtime/plan_executor.hpp` and `app/editor_mask_coverage_preview.cpp` | A probe can show a stored leaf or an AI candidate. | The user also needs to inspect the final group. |
| `app/editor_node_graph_projection.cpp` and `ui/alcedo_main/qml/EditorMaskGroupMaskRow.qml` | Project a flat list. The Add icon is passive. | The projection must describe order and parentheses. |

### Coverage after MA1

At `6be43c9a5`, `EditorMaskCreationController::SetMaskExpression` accepts an expression edit.
`EditorNodeGraphProjection::BuildMaskGroups` still iterates the stored mask list.
`EditorMaskGroupMaskRow.qml` still shows a fixed Add icon.

[PlanExecutor](../../../../altraw/src/include/edit/runtime/plan_executor.hpp) can display an effective leaf or an AI candidate.
It binds the final R8 grade mask on both a cache hit and a new dispatch.
[ComposeMasks](../../../../altraw/src/edit/runtime/vulkan/vulkan_mask_pass.cpp) releases temporary results after their last read.
A cache hit skips composition. Neither path guarantees that the input to the selected operation survives.

[The display kernel](../../../../altraw/src/edit/runtime/vulkan/shader/mask.slang) writes one value in red.
[The viewport](../../../../altraw/src/ui/editor_rhi/shaders/editor_viewport.frag) reads red for both the base image and Detail.
`MaskRangeCoverageProbeTest` checks the leaf, the result keys and the Detail region.
`MaskCoveragePresentationTest` checks isolation from the photo and scopes.
The thumbnail service still takes the maximum of the source shapes.

This plan extends [NM3](node_mask_editor/phase_nm3_multi_mask_runtime_plan.md) for composition,
[NM9](node_mask_editor/phase_nm9_mask_group_panel_plan.md) for the panel and
[the range plan](node_mask_editor/mask_luminance_hue_range_plan.md) for selection.
It retains the existing [AI source and edit session](ai_segmentation_mask/phase_sm5_ai_mask_source_and_session_plan.md).
The current Vulkan implementation takes precedence over historical backend descriptions.

Retain the current tests for these behaviors. The new cases in section 5 extend them.

| Existing test | Behavior to preserve |
| --- | --- |
| `ExistingMaskJsonBytesAreUnchanged` | Old documents retain canonical mask bytes. |
| `MaskDisplayReorderKeepsStaticAndPixelKeys` | A display-only change keeps cached results. |
| `RangeInputUsesOwningGradeSceneInput` | Each range reads the input to its own grade. |
| `MaskUnionIsTheMaximumOfTheEnabledSourcesAndAliasesOneSource` | Default Add retains the maximum and the single-source optimization. |
| `RangeCommandsOfTheNewCandidateWriteNoDocumentUntilTheCommit` | A pending AI candidate remains local to its edit session. |

## 3. Coverage rules

Coverage is a value from 0 to 1. Zero protects the pixel. One applies the full adjustment
subject to the grade mix. A leaf is one mask in the grade. A group is a parenthesized
expression inside that grade. It has no adjustment, image input or separate Color Grade.

### 3.1 Evaluate one leaf

Read the source at the render position. Apply the existing source Invert to obtain S.
Compute H from the circular hue interval, its softness and the low-chroma transition.
Compute L from the lightness interval and its softness. Use the same incoming grade pixel for both.
An unrestricted interval has weight 1. Let P be mask opacity.

| Mode in the proposed data model | Range weight W | Selection |
| --- | --- | --- |
| `include` | `H × L` | Both conditions hold |
| `exclude_hue` | `(1 − H) × L` | Outside the hue interval, inside the lightness interval |
| `exclude_luminance` | `H × (1 − L)` | Inside the hue interval, outside the lightness interval |
| `exclude_each` | `(1 − H) × (1 − L)` | Outside both intervals |
| `exclude_overlap` | `1 − H × L` | Everywhere except the overlap |

Calculate `clamp(S × W × P, 0, 1)` once. Keep the existing R8 rounding at the leaf output.
Invert the complete hue weight after the chroma test. Preserve the endpoints and transition widths.
A zero source stays zero in all five modes.

For red hues and highlights, the two ways to exclude both ranges give different results.
The table assumes full source coverage, full opacity and hard interior samples.

| Pixel | Include | Exclude hue | Exclude luminance | Exclude each | Exclude overlap |
| --- | ---: | ---: | ---: | ---: | ---: |
| Bright red | 1 | 0 | 0 | 0 | 0 |
| Dark red | 0 | 0 | 1 | 0 | 1 |
| Bright blue | 0 | 1 | 0 | 0 | 1 |
| Dark blue | 0 | 0 | 0 | 1 | 1 |

Changing an interval to its full width preserves the mode. Explicit exclusion of that
interval gives zero on that axis. Resetting an axis removes its restriction and its exclusion.
For joint exclusion, reset removes the joint mode and keeps the other interval in Include.
Resetting both axes restores unrestricted Include. Keep existing handling of pending softness
and saturation values on full intervals.

### 3.2 Combine effective coverage

Use these proposed rules for fractional coverage. They preserve the current Add result.
Subtraction follows [AI component subtraction](../../../../altraw/src/app/ai_mask_coverage_composition.cpp#L316-L327).

| Operation | Result for inputs A and B | Example with A = 0.8 and B = 0.3 |
| --- | --- | ---: |
| Union | `max(A, B)` | 0.8 |
| Intersection | `min(A, B)` | 0.3 |
| Subtraction | `min(A, 1 − B)` | 0.7 |
| Symmetric difference (XOR) | `abs(A − B)` | 0.5 |
| Complement | `1 − A` | 0.2 |

The examples precede R8 rounding. Complement acts on the effective result of a leaf or group.
It can select pixels outside the source. Range exclusion cannot. For example, S = 0.5,
H = 0.8, L = 1 and P = 0.5 give 0.05 for hue exclusion and 0.8 for complement of Include.

Keep operand order and parentheses. At a pixel covered only by C, `A − (B ∪ C)` gives 0
and `(A − B) ∪ C` gives 1. Never flatten nested XOR. Fractional XOR is not associative.

### 3.3 Missing, disabled and empty operands

- A grade with no masks applies globally. A nonempty grade with no active operands has zero coverage.
- A disabled leaf or group contributes no operand. A zero-opacity leaf remains an operand with value zero.
- For union, intersection and XOR, use the remaining active operand. For subtraction, skip an absent right operand.
  An absent left operand produces no result. This prevents an eye protection mask from becoming the selection.
- A group with no result remains absent under complement. Convert absence to zero only at the nonempty root.
- A missing ID, failed AI asset read or unavailable required grade input is an error.
  Propagate the cause. Never evaluate an incomplete expression.

## 4. Ownership and persistence

The following API names and encodings are proposals for implementation. The source audit
above describes the existing code.

### 4.1 Grade and mask data

Keep `ColorGradeNodeModel` as the only owner of mask membership and composition.
Keep `MaskModel` as the only owner of source data, range values, mode and opacity.
Do not put an editable copy of either model in QML.

- Add `MaskExpression` in the proposed `include/edit/mask/mask_expression.hpp`.
  Store only ordered operations, references to existing `MaskId` values and group state.
  The current flat mask list cannot represent parentheses. Each leaf occurs exactly once.
- Use a linear sequence in postfix order. A leaf pushes its ID. A binary operation consumes
  the last two operands, with the right operand on top. A complement consumes one operand.
  An explicit group marker consumes one result and carries the group's enabled flag.
  This preserves user grouping even for two unions. Use iterative evaluation and validation.
- Keep the existing mask list for source ownership. Derive expression order from the sequence.
  Use the display order for an implicit Add list. Identify a group edit by the grade and
  the contiguous expression span in the current command. Validate the expected span before mutation.
  Resolve leaf selection by `NodeId` and `MaskId` after an edit.
- Add `ColorGradeNodeModel::SetMaskExpression(MaskExpression)`. Validate on the owning thread
  before replacing the expression. Return `void` on success. Throw `std::runtime_error` on invalid input.
  Expose a const view that expires on the next structural edit. Keep immutable render data
  under the existing document sharing rules.
- Add `MaskRangeMode` with the five values in section 3.1.
  Add `ColorGradeNodeModel::SetMaskRangeMode(const MaskId&, MaskRangeMode)`.
  Reject unknown values and missing IDs before a write. Follow the existing range setters for
  return type, error reporting and content revision. Do not change the source or its recipe.

For example, the postfix sequence below subtracts a group from a face selection.
The last two operands of `subtract` are the intersection and the group.

```json
[
  {"mask":"person"}, {"mask":"face"}, "intersect",
  {"mask":"left"}, {"mask":"right"}, "add", {"mask":"lips"}, "add",
  {"group":{"enabled":true}}, "subtract"
]
```

Reject empty groups, insufficient operands, extra results, unknown operations, duplicate IDs
and references outside the grade. Check disabled branches too. Require exactly one final result
for an explicit expression. The empty list has no expression.

### 4.2 Edits and history

Append a new mask by union with the root unless the command specifies an insertion point.
Keep a source replacement at the same leaf. A move changes expression order explicitly.
A display-only sort never changes pixels. Grouping wraps a contiguous expression.
Ungrouping removes the wrapper and retains the internal operations and their order.
Require the group to be enabled before ungrouping. Keep complement as a separate operation.

On deletion, remove the leaf and its empty ancestors. Collapse a binary operation to its
surviving child. Reject removal of the left operand of a subtraction if this would promote
the protected region. Allow explicit replacement of the whole subtraction in one edit.
Respect deletion protection. Removing the last mask restores the existing global grade behavior.

Use one `PipelineEditBatch` per user action. Store the affected expression changes with
the membership change. Record enough information to undo removed grouping and operand order.
Keep source data in the existing add and remove changes. Use `SetMaskFieldChange` for the range mode.
Resetting an interval and its mode is one batch. Validate the complete result before publication.
Replay checks the expected side in both directions. A failed check leaves the document,
selection and history position unchanged. A no-op creates no history entry.

### 4.3 Compatibility and transfer

Preserve the canonical `masks` array and existing field bytes for implicit Add with Include.
Use an explicit `masks` object for new semantics. The current document reader requires an array,
so an older reader rejects this form before it can render a different selection.
Keep `items` as the existing ordered mask records. Omit `range_mode` on Include.
Omit `expression` for implicit Add. Reject unsupported keys and malformed data.

```json
{
  "masks": {
    "items": [
      {"id":"face", "range_mode":"exclude_luminance"},
      {"id":"eyes"}
    ],
    "expression": [{"mask":"face"}, {"mask":"eyes"}, "subtract"]
  }
}
```

This excerpt shows only the fields relevant to the example. Each item still requires all
existing mask fields. A null interval with an exclusion mode retains that mode on reopen.
Apply the same encoding to checkpoints and transferable grade masks. Keep old history bytes
valid. Test old and new documents separately. Do not rewrite unrelated grades on load.

For a transferable expression, remap every reference through the same ID map as its source.
Keep the existing AI exclusion rule for implicit Add. If excluding an AI mask would break an
explicit expression, reject the selected mask transfer before publishing a package.
Identify the grade and the excluded operand. Leave the destination unchanged.
The user can select adjustments alone. Never send AI pixels to a different photograph.

### 4.4 Rendering and publication

```text
Editor command -> session owner -> validated grade edit -> history and document publication
Document -> GraphCompiler -> PlanExecutor -> MaskEvaluate per enabled leaf
         -> ordered composition -> grade mask -> adjustment mix -> preview, Detail or export
         -> selected operation inputs and final mask -> coverage display
         -> final mask -> group thumbnail
```

Use the existing render thread and submission order. Bind the incoming grade scene for H and L.
Preserve the sorted source table for independent evaluation. Resolve expression references by ID.
Keep one grade result at the current `mask_output` binding. All adjustment consumers read that result.

Use the live grade expression during the composition pass. Its structure does not change the
pass inputs when membership stays fixed. Compute the result key from the ordered operations,
group state and active leaf keys. Keep the existing sorted key for implicit Add.
Include the range mode in the effective leaf key. Changing opacity, mode or a range must
invalidate dependent results. A name change must retain the pixel keys.

Read cached leaf textures as immutable inputs. Allocate scratch from the Vulkan workspace only
for live intermediate results. Reuse a scratch image after its final read with the required
Vulkan barriers. Preserve the single-leaf alias only for an unchanged result.
Keep all arithmetic in 32-bit float. Use the existing R8 representation for mask storage.
Record peak live scratch images for a flat list and a nested expression of equal size.

Publish a probe with the matching photo and output region. A leaf probe shows the effective
leaf. A group probe shows the composed output. A relation probe also identifies the selected
operation and its inputs. Keep these requests outside document history and photo result keys.
Use the existing coverage sink to clear an unavailable probe.
On a render error, report the original error and keep failed results out
of the cache. A failed render does not reverse a valid history commit.

## 5. Five implementation phases

| Phase | Result | Dependency | Reason for the boundary | Estimated changed lines | Status |
| --- | --- | --- | --- | ---: | --- |
| [MA1](#ma1-backend-for-mask-algebra) | Backend for #1688 | Existing grade masks | Verify composition through native APIs before panel work | 1,550–1,900 | Complete |
| [MA2](#ma2-backend-for-range-exclusion) | Backend for #1689 | MA1 encoding and composition | Verify range weights independently of controls | 1,050–1,500 | Complete |
| [MA3](#ma3-backend-for-mask-coverage-and-thumbnails) | Backend for operation previews and group thumbnails | MA1 | Check GPU output, cache reuse and frame alignment before UI work | 1,450–1,850 | Complete |
| [MA4](#ma4-mask-group-ui) | Mask Group panel and viewport display | MA3 | Check selection, operations and existing range edits without MA2 | 1,200–1,750 | Implemented |
| [MA5](#ma5-range-ui) | Range UI and portrait verification | MA2 and MA4 | Check exclusions in a composed selection | 900–1,400 | Implemented |

Estimates include production code, tests, build registration, resources and documentation.
Use the verification commands in section 6 for each phase. Use section 7 for its completion record.
Keep #1688 open through MA4 and #1689 through MA5. Close #1687 after both issues and the
combined portrait checks pass.

### MA1. Backend for mask algebra

**Objective.** Give one grade an editable expression and a Vulkan result. Start with a
project containing two Add masks. Use the existing editor service and native tests.

1. Implement the sequence, validation and grade operations in section 4.1.
   Update `edit/graph/pipeline_document.cpp` and `edit/graph/color_grade_node_model.cpp`
   together. Register new sources in `edit/CMakeLists.txt`.
2. Add a typed expression edit to `include/edit/history/pipeline_edit_batch.hpp`.
   Update `pipeline_edit_batch.cpp`, `pipeline_edit_change_json.cpp` and
   `pipeline_edit_change_validate.cpp` under `edit/history/`.
   Apply forward and reverse edits in `app/pipeline_history_applier.cpp`.
   Expose the composition command through the editor session. Check membership edits in the same batch.
3. Extend `app/document_transfer.cpp`, the package builder and the transfer planner.
   Verify ID remapping and refusal of incomplete expressions.
4. Extend `edit/runtime/result_content_key.cpp`. Check the source table against
   `include/edit/runtime/compiled_mask_stack.hpp` and the compiler.
   Preserve the existing plan for changes to the operation alone.
5. Extend `ExecuteVulkanMaskUnion` and `include/vulkan/vulkan_mask_kernels.hpp`.
   Register the Slang entry points with the existing mask kernels. Evaluate section 3.2
   in `edit/runtime/vulkan/shader/mask.slang`. Check input sizes before recording work.

**Success.** Session command → grade validation → one history edit → ordered result key →
Vulkan composition → grade mix.

**Failure.** Invalid span or missing ID → reject the batch → retain prior document and history.
Missing GPU input → fail the pass → leave the result unpublished.

**Tests and exit criteria.** Run `MA1` in section 6. Add the following cases to the named suites.

- [x] `GpuDagModelGraphTest` — `InvalidExpressionLeavesMembershipAndOrderUnchanged` checks malformed sequences and duplicate IDs.
- [x] `PipelineHistoryApplierTest` — `UndoRestoresNestedSubtraction` checks delete, undo, redo and a mismatched before value.
- [x] `AdjustmentTransferServiceTest` — `PasteRemapsEachOperandOnce` checks two destinations and the mixed AI rejection path.
- [x] `GpuDagRawInputTest` — `ReversingSubtractionChangesOnlyDependentKeys` checks warm reuse and display-only moves.
- [x] `VulkanMaskTest` — `CompositionPreservesCoverageRules` checks binary pairs, soft edges, nesting, complement, disabled operands and immutable inputs.
- [x] Reopen an old Add project and a new grouped project. Record scratch use and the actual diff.

**Completion record MA1** — 2026-12-23, complete on `feature/grade-mask-algebra`.
[PR #1691](https://github.com/zidage/AltRaw/pull/1691) builds on #1690.
[Implementation `a407de821`](https://github.com/zidage/AltRaw/commit/a407de821b98a09066faf6a683eea689c67ca2e8)
changed 39 files (+1,353 / −101). The PR including this record changes 40 files (+1,436 / −111).

**Edit and recovery.** The editor session sends the grade ID and expected subtree to
`EditorMaskCreationController`. The grade validates the replacement and shares the immutable
sequence with render readers. One `PipelineEditBatch` publishes the change. A membership
edit records the old expression, the member edit and the new expression in the same batch.
The intermediate implicit list keeps each step valid in either direction. Only the member
edit stores the source. Undo and redo check the expected side and restore the exact grouping.

A stale span, duplicate or missing ID, or ungrouping a disabled group fails before publication.
Selection and history stay in place. A failed publish restores the prior expression.
Deleting the left input of subtraction requires an explicit replacement of that subtraction.
The [existing deletion rules](https://github.com/zidage/AltRaw/blob/3b5886102/docs/roadmap/altraw/ui/configurable_keyboard_shortcut_registry_plan.md#L1278)
protect the grade. Legacy flags on individual masks remain inert.

**Storage and transfer.** Implicit Add keeps the array. An explicit object requires
`items` and `expression`. The document and transfer readers share these checks. Paste
assigns each source and all its references the same new ID for each destination.
Copying an expression that needs an excluded AI mask reports the grade and the mask before
a package can reach the destination. Copying adjustments alone still works.
`ReopenedProjectKeepsImplicitAddAndGroupedSubtraction` wrote, closed and reopened two DuckDB
projects. It compared the complete serialized documents after reading the checkpoints.
The test created the old-format two-mask array with the current writer. It used no archived project.

**Render path.** The existing compiler already sorts the source table by ID. A change of
operations retains the plan and leaf images. The ordered terms and enabled source keys
identify the result. `ExecuteVulkanMaskUnion` reads the live expression and dispatches
`mask_compose_r8` into the grade mask for the adjustment mix. Missing or incorrectly sized
input fails before dispatch and leaves the result unpublished. A valid edit stays in history.
The Exposure test reverses subtraction on the same plan and checks the affected pixels.

The Vulkan tests checked all 65,536 input pairs for each binary operation, complement,
disabled operands and zero coverage, grouping and preservation of cached inputs. For eight
leaves the peak was **2** live R8 scratch images for a left fold and **4** for a balanced
tree. These counts exclude inputs and final output. The pass releases each temporary after
its final read on the same queue.

**Verification.** Windows `win_debug`, NVIDIA GeForce RTX 3080 Laptop GPU, Vulkan 1.4.341.
The first build reported MSVC C2666 for a JSON comparison with a string view.
Reading the JSON string by reference resolved it. The section 6 commands used `MA1` with
`PresetFileTest`, `EditorSessionHistoryPortTest`, `AnalyticMaskCreationTest`,
`DocumentTransferTest` and `EditorPendingInputSessionTest` appended to `$tests`.
The build included `alcedo_main` and all 13 test binaries. Build and discovery exited 0.
The first serial CTest run exited 8 with 955 passes, 7 failures and 2 skips.
`SessionCommitsOnlyTheMatchingExpressionSpan` checked rejection while the next command
was waiting for the first frame. The test now reports scheduler completion before retrying
the stale span. Only this test changed. The same build command exited 0. Repeating the
section 6 serial command with `-R` selecting the entire `EditorPendingInputSessionTest`
suite and all 14 new cases passed 29/29 (exit 0). All five named cases above passed.
Across both runs, the latest results for the 964 discovered cases were **956 passed,
6 failed and 2 skipped**. The remaining failures correspond to open issues.

- [#553](https://github.com/zidage/AltRaw/issues/553) covers four stored root comparisons.
  The differing fields were import saturation and, for film grain, automatic film settings
  and OpenDRT. The mask fields matched.
- [#554](https://github.com/zidage/AltRaw/issues/554) covers the transfer test that rejects
  the existing `version` key.
- [#555](https://github.com/zidage/AltRaw/issues/555) covers the pinned Paste head and chain.
  This case transfers a document without masks. Checkout and Exposure assertions passed.
  The head and chain here were `c609b37491b4f7a2af7d146f7d0694c7` and
  `6066b2afb0170a803d22c19dca59cfa2`. The base was not rebuilt for a byte comparison.
- The film grain lab check lacked `ALCEDO_FILM_PRINT_EXPECTED_DIR`. The Windows account
  lacked permission to create a symbolic link for the preset check.

**Review and limits.** Expression validation, editing and encoding live in the mask module.
Four existing files exceed 1,000 lines. The creation controller (1,317), session service
(4,270) and history mutation owner (1,051) keep their existing command responsibilities.
The analytic creation tests (1,264) use the existing controller fixture.
The results above replace the temporary logs in `build/tmp/mask_algebra/`.
No full suite, offscreen QML input, interactive UI, Linux Vulkan or macOS MoltenVK run.
MA2–MA5 cover range exclusion, coverage display, panel work and the combined portrait checks. #1688 stays open.

### MA2. Backend for range exclusion

**Objective.** Apply the five modes to analytic sources, stored AI masks and new AI candidates.
Use MA1 to check the result inside an expression.

1. Implement `MaskRangeMode` in `include/edit/mask/mask_model.hpp` and its strict JSON
   conversion in `edit/mask/mask_model.cpp`. Keep the full interval independent of mode.
2. Extend the existing field validation, canonical JSON and replay paths from MA1.
   In `app/editor_mask_creation_controller.cpp`, admit the mode as a range field.
   Route candidate edits to the open AI session. Extend `MaskCoverageProbeCandidate` and
   `ProbeCandidateMaskModel` in `include/edit/runtime/mask_coverage_probe.hpp` with the mode.
   Cancel discards the candidate changes.
   Finish writes its ranges and mode with the new mask.
3. Extend `MaskRangeParamsFromMask` and the Slang decoder together.
   Reuse bits in the existing 32-bit restriction words. Reserve bit 0 of each word for
   interval presence. Use bits 1–3 of the hue word for the five modes in table order, starting at zero.
   Mask the presence bit in every scene-read check. Reject unknown mode values before dispatch.
   Preserve the nine-word layout and the 128-byte analytic push constants.
4. Split `MaskRangeWeight` into H and L calculations. Apply the selected formula once.
   For two full intervals, evaluate the mode with H = L = 1 without reading the scene.
   Use this path for both `RangeWeightAt` and candidate display. Update result keys.
5. Verify mode-only edits through checkpoint, history, paste, Version switches and reopen.
   Keep the contents of a disabled mask editable without changing its disabled state.

**Success.** Range field change → grade setter or candidate owner → packed mode →
grade input weights → effective leaf → MA1 composition.

**Failure.** Invalid mode → reject before mutation. Missing required scene → report the
render error. Cancelling an open edit restores the previous interval and mode together.

**Tests and exit criteria.** Run `MA2` in section 6.

- [x] `GpuDagModelGraphTest` — `FullExclusionSurvivesCanonicalJson` distinguishes reset from excluded full width and rejects unknown modes.
- [x] `PipelineEditBatchTest` — `RangeResetReplaysAsOneEdit` checks both directions of a compound reset.
- [x] `VulkanMaskTest` — `IncludeAndExcludePartitionTheSource` checks their sum against source times opacity within one R8 step.
- [x] `VulkanMaskTest` — `JointExclusionKeepsDarkRedAndBrightBlue` checks section 3.1, wraparound at 0 degrees, low chroma, softness and source inversion.
- [x] `EditorMaskCoveragePreviewTest` — `CandidateModeStaysLocalUntilCommit` checks cancel, commit and a stored AI mask.
- [x] Verify that changing an upstream grade can change the range. Changing the owning grade's Exposure must leave its own range unchanged.

**Completion record MA2 — 2026-12-23.** Complete on `feature/mask-range-exclusion`,
commit `b01476929` above #1694. [PR #1695](https://github.com/zidage/AltRaw/pull/1695)
implements the backend of #1689. The issue also requires the MA5 controls and portrait checks.

**Editing and persistence.** A range command goes through `EditorSessionService` and
`EditorMaskCreationController` to `ColorGradeNodeModel::SetMaskRangeMode`. A new AI candidate
keeps the mode in its edit session. Its probe uses that mode immediately. Cancel discards it.
Confirm writes it in the same Add Mask batch as the source. A stored AI mask keeps its own
fields when its source changes. A disabled mask stays disabled.

The existing adapter sends a settled null interval for an explicit reset. The command and
history entry points use `MakeMaskRangeResetBatch` to record only changed fields. A live edit
or a full interval object preserves the mode. Reset of one axis retains the other exclusion
in Exclude Each and ends Exclude Overlap. Undo and redo apply the two changes as one action.
A rejected mode makes no write. A mismatch during replay reverses prior writes. If publication
fails, inverse replay restores the interval and mode. A no-op adds no commit.

Implicit Add with Include keeps the original array. Exclusion uses the masks object even
when both intervals are full. The shared reader rejects a mode in a legacy array.
Checkpoints and transfer packages use this encoding. Paste assigns new IDs to the masks
and their expression operands. Switching Versions and reopening the project restore the result.

**Rendering.** The effective leaf key includes the mode. `MaskRangeParamsFromMask` packs it
in bits 1–3 of the hue word before Vulkan dispatch, even without an image binding.
`RangeWeightAt` tests bit 0 of each interval and reads the input of the owning grade only
when necessary. Missing required input fails the pass. Analytic masks, AI masks and candidate
displays use the same calculation. The shader combines the two weights after the chroma
transition. Source inversion and opacity apply once before R8 rounding. Composition then
feeds the adjustment, group coverage and relation display. The nine words and 128-byte
analytic push constants did not grow. No new pass or texture is necessary.

**Verification.** Windows Debug, NVIDIA GeForce RTX 3080 Laptop GPU, Vulkan 1.4.341 with
validation. Ran the section 6 commands with `$phase = 'MA2'`. Added `AnalyticMaskCreationTest`,
`AdjustmentTransferServiceMiniGitTest`, `EditorSessionHistoryPortTest`, `EditorMaskRangeAdapterTest`,
`MaskCoveragePresentationTest` and `DocumentTransferTest` to `$tests`. The build included
`alcedo_main`. Build and discovery exited 0. All 17 new or extended cases passed in the
focused run (exit 0, 8.67 s). The five named cases above passed.

- `RangeResetReplaysAsOneEdit` checks the stored batch and forward and inverse order.
  `RangeModeAndIntervalResetShareOneUndoStep` checks the working document through undo and redo.
  `AxisResetUndoesBothFieldsAndRestoresThemOnPublishFailure` checks rollback and disabled state.
- `ExclusionReadsUpstreamExposureAndIgnoresItsOwnExposure` verifies the grade input.
  `ModeOnlyEditRecomputesSubtractionAndKeepsTheEyeClear` verifies M, P and G on the first
  frame after each change. The selected range also changes inside an unchanged Add group.
- The candidate and committed AI mask give the same R8 codes. Detail shows the excluded
  selection on its own channel. `RangeModesFollowPastedOperandsAcrossVersionsAndReopen`
  checks both remapped operands after a project close and reopen.

The serial run of the 16 targets exited 8 in 189.64 s. Of 1,022 cases, **1,015 passed,
6 failed and 1 skipped**. The six failures match the MA1 record. No expected data changed.

- [#553](https://github.com/zidage/AltRaw/issues/553) covers the four root comparisons.
  The logged JSON differences were saturation, automatic film settings and OpenDRT.
  The mask fields matched.
- [#554](https://github.com/zidage/AltRaw/issues/554) covers the rejected transfer key `version`.
- [#555](https://github.com/zidage/AltRaw/issues/555) covers the two paste hashes.
  Both actual hashes matched the MA1 results. No separate base build ran.
- `FilmGrainPlanLabTest.LabValuesAreConfigured` skipped because this build does not set
  `ALCEDO_FILM_PRINT_EXPECTED_DIR`.

**Scope and size.** 27 implementation and test files (+877 / −90) before this record.
The session service and its header retain AI edit state. The mask controller and history mutation owner share reset construction.
These files and the analytic creation and document history fixtures exceed 1,000 lines.
No new copy of the editable mask or history state is necessary. Temporary logs under
`build/tmp/mask_algebra/` were removed after recording the results. No full suite, manual
application input, offscreen QML input, native export, Linux Vulkan or macOS MoltenVK run.

### MA3. Backend for mask coverage and thumbnails

**Objective.** Give the editor the inputs to the selected operation and the final grade mask.
Generate the group thumbnail from the same final coverage. Use MA1 and existing Include ranges.
MA3 requires no MA2 field, panel change or choice of overlay colors.

**Data for one selected row.** Let M be the current operand after source inversion, ranges,
opacity and any expression complement on that operand. Let P be the accumulator just before
that row. Let G be the final grade mask after all rows. Preserve the distinction between
an absent P and a present P with zero coverage. Apply section 3.3 in both cases.

For `((People ∩ Face) − LeftEye) − RightEye`, selecting LeftEye requires
`P = People ∩ Face`, `M = LeftEye` and the complete G. A later row can change G independently.
The display cannot recover P from M and G. A group request needs G alone.

1. Extend `MaskCoverageProbe` in `include/edit/runtime/mask_coverage_probe.hpp`.
   Give leaf, AI candidate, relation and grade requests distinct targets.
   Validate the grade and mask IDs in `app/editor_session_service.cpp`.
   Reject conflicting targets. Keep the candidate local to its AI edit.
   Use `app/editor_mask_coverage_preview.cpp` to publish the active target.
2. Resolve the selected operation from the grade expression on the render thread.
   Use display order for implicit Add. Read the existing effective R8 leaf images by ID.
   Keep their input scene, range weights and opacity unchanged. Never apply them twice.
   Use the local operands of a stored subtree. Preserve its parentheses.
3. In `edit/runtime/vulkan/vulkan_mask_pass.cpp`, keep the required intermediate alive through
   its last display read. On a composition cache hit, evaluate only the required missing
   subexpression from the bound leaves. Use the same MA1 operations and scratch allocator.
   Reuse G when available. For Add, M and G suffice for the selected color and the remaining area.
   Skip extra composition when the display needs no P. Release temporary images after use.
4. In `include/edit/runtime/plan_executor.hpp`, record the display write after binding
   `compiled_grade.mask_output` on either path. Extend the existing display kernel in
   `edit/runtime/vulkan/shader/mask.slang`. Use the existing RGBA target for M, P, G and 1.
   Identify the operation and presence of P in the matching presentation.
   Preserve the red channel for single-value probes. Keep the base and Detail regions aligned.
   Leave photo pixels, scopes, export and result keys unchanged.
5. For each requested group thumbnail, sample the final grade mask on the GPU.
   Use the full photo geometry, including crop and rotation. Keep letterbox pixels black.
   Transfer only the small R8 result to `ui/alcedo_main/album_backend/mask_thumbnail_coordinator.cpp`.
   Use the grade coverage key and geometry for reuse. Keep thumbnail requests independent
   of overlay visibility. Never reconstruct a group from a sorted maximum of source shapes.
6. Clear unavailable coverage and thumbnail bindings on image changes.
   Keep a missing target distinct from a valid zero result. Preserve the current empty grade behavior.
   Do no relation work in export or when the editor requests no relation preview.

**Success.** Session request → effective leaves → selected inputs and final mask → existing frame
presenter and coverage sink. The thumbnail coordinator receives the reduced group result.

**Failure.** Invalid target → reject before changing the selection. Missing input or failed GPU work
→ clear the affected display → report the cause. Publish no partial result. Keep the committed edit.

**Tests and exit criteria.** Run `MA3` in section 6.

- [x] `MaskRangeCoverageProbeTest` — `RelationProbeKeepsTheInputBeforeLaterSubtraction` checks M, P and G on a fresh render and a cache hit. Check crop and Detail coordinates.
- [x] `MaskRangeCoverageProbeTest` — `GroupProbeReadsComposedCoverageOnCacheHit` checks G alone after a cache hit and a dispatch.
- [x] `VulkanMaskTest` — `SelectedRangeChangesInsideAnUnchangedUnion` checks partial coverage inside a full Add operand. M changes and G stays constant.
- [x] `EditorMaskCoveragePreviewTest` — `ConflictingTargetsLeaveTheCandidateIntact` checks rejection, candidate lifetime and image changes.
- [x] `MaskCoveragePresentationTest` — `RelationPreviewLeavesPhotoAndScopeInputsUnchanged` checks the display channels and clearing.
- [x] `MaskThumbnailCoordinatorTest` — `GroupThumbnailUsesOperationAndGradeInput` checks an operation change, order reversal, range edit, black margins and image switch.
- [x] Record dispatch counts and peak live scratch images with the probe off and on. Check an Add list and a mixed expression on both cache paths.

**Completion record MA3 — 2026-12-23.** Complete on `feature/grade-coverage-preview`.
Implementation `82ae0fa2b` builds on #1691. [PR #1693](https://github.com/zidage/AltRaw/pull/1693) joins stack #1692. Keep #1688 open for MA4.
The implementation and tests change 32 files (+889 / −71). No document field or history entry changed.

**Coverage.** `ShowMaskCoverage` validates the grade, target and AI edit before
`ShowRangeProbe` changes the selection. The render request takes that selection to
`PlanExecutor`. Vulkan reads the live expression and the effective R8 sources. It retains
the selected operand and the required left input until the display write. On a hit, only
their missing operations run. The presenter copies the photo region and the matching coverage
region to their separate channels. The frame identifies the row, operation and presence of P.
Add omits the P sample. Single-value probes keep the value in red.

**Thumbnails.** The full photo sink requests all compiled groups independently of the probe.
`GradeThumbnailBatch` matches each grade by its coverage and geometry keys. It samples the
composed R8 on the cropped and rotated edit grid. A changed grade costs one dispatch and a
128 × 128 R8 transfer (16 KiB). The sink shares the completed batch with the coordinator.
A Detail patch cannot replace it. The coordinator still uses the source service for individual rows.

**Failure.** A conflicting target leaves the AI candidate intact. An absent target clears
coverage. A disabled group has no selectable operand. A zero-opacity input is still present.
A failed render clears its requested channels after the last attempt and reports the error.
The sink checks the photo session before it accepts a batch. The edit remains committed.

**Measured work.** Each cell gives composition dispatches / display dispatches / peak live
temporary R8 images. The counts exclude leaf evaluation, the final result, the RGBA display
and independent thumbnail work. At 80 × 64, one temporary image holds 5 KiB of texels.

| Expression | Fresh, off | Fresh, on | Hit, off | Hit, on |
| --- | --- | --- | --- | --- |
| Two implicit Add rows | 1 / 0 / 0 | 1 / 1 / 0 | 0 / 0 / 0 | 0 / 1 / 0 |
| Four rows, select the first subtraction after intersection | 3 / 0 / 2 | 3 / 1 / 2 | 0 / 0 / 0 | 1 / 1 / 1 |

**Verification.** Windows Debug, NVIDIA GeForce RTX 3080 Laptop GPU, Vulkan validation enabled.
Run the section 6 commands for MA3 with `PipelineFrameSinkTest`, `PresentationRegistryTest`,
`EditorSessionRenderSchedulerPortTest`, `ViewportCoverageCompositeTest` and
`EditorNodeGraphProjectionTest` added to `$tests`. The build included `alcedo_main`.
Build and serial CTest exited with 0. All 221 discovered cases passed (119 in MA3 and 102 in callers).
No case failed or skipped. The nine new cases passed. CTest took 77.36 seconds.
The first thumbnail test lacked a Vulkan context. It now uses the Vulkan workspace fixture.
The full-frame test now creates the raster document from the encoded PNG color description.
The tests cover the real Vulkan and QRhi paths, nested complement, absent versus zero input,
and late delivery after an image change. No manual QML input, other platforms or full suite run.

### MA4. Mask Group UI

**Objective.** Edit the ordered masks of one grade. Show the selected mask as its range changes.
Use MA3 with the existing Include controls. Leave the range exclusion controls to MA5.

**Interaction.** Apply the following layout to the existing Mask Groups panel.

```text
[Group thumbnail]  Portrait
  [AI]             People      Add
  [Thumbnail]      Face        Intersect v
  [Thumbnail]      Left eye    Subtract  v
  [Thumbnail]      Right eye   Subtract  v
  [Thumbnail]      Lips        Subtract  v
```

1. Extend `EditorNodeGraphProjection::BuildMaskGroups` in `app/editor_node_graph_projection.cpp`.
   Project operation order, inversion and stored group boundaries from the owner.
   Use one level for new rows. The first row displays Add and starts the selection.
   Each later row combines its operand with the accumulated result above it.
   Preserve existing nested expressions on load, edit, undo and save. Never flatten them.
2. In `EditorMaskGroupsPanel.qml`, `EditorMaskGroupDelegate.qml` and `EditorMaskGroupMaskRow.qml`,
   replace the fixed Add icon with a dropdown. Offer Add, Intersect, Subtract and XOR.
   Give Invert a separate checkable item. Use **反相** in Chinese.
   This item inverts the effective operand. Keep the source Invert control in the mask properties.
   The first row has no binary choice. Keep Invert available there.
3. A click on the row or its thumbnail selects that mask. A click on the group header selects G.
   The disclosure arrow only opens or closes the list. Keep action buttons independent.
   Hover, a long press and pointer exit do not switch previews.
   Selection alone creates no edit. Keep the selected ID during a move.
4. Send operation edits and moves through `ui/alcedo_main/album_backend/editor_node_controller.cpp`
   to `EditorMaskCreationController::SetMaskExpression`. Use one batch per edit.
   A move changes evaluation order. Keep the operation with its row.
   If a row moves to the top, give its operation to the old first row.
   If the first row moves down, give it the operation of the new first row.
   Check the resulting order before publication. Preserve explicit group boundaries.
5. In `ui/editor_rhi/shaders/editor_viewport.frag`, use MA3 data in the existing viewport composite.
   Show only the selected mask's editing controls. Keep the overlay independent of those controls.
   Update the preview during edits to geometry, feather, opacity, hue and lightness.
   Use the table below for a row with both operands present. Keep the whole M visible for Add and Intersect.
   The group header always shows G, including all later operations.

| Selected operation | Information to show |
| --- | --- |
| Add, including the first row | Give M visual priority even inside a larger mask. Use a different color for the remaining group coverage. |
| Intersect | Highlight the retained overlap and show the remaining coverage of P, M and G. |
| Subtract | Show the remaining group coverage G. Leave holes clear so the photo is visible. |
| XOR | Tint the unmatched parts of M and P. Leave the shared amount clear and keep surrounding group coverage visible. |

**Visual review before QML edits.** Read [DESIGN.md](../../../../altraw/src/ui/alcedo_main/DESIGN.md)
and `alcedo-qml-ui`. Record the selected presentation here.
Selected presentation (2026-12-23). Use filled area diagrams and a disclosure mark at
260 px and labeled controls on wider rows. Parentheses mark stored subtrees. Use continuous
coverage weights for soft edges. Hatching would vary with zoom and interrupt feather gradients.
Use the same diagrams with full labels and check marks in the menu. Cyan shows surrounding
coverage. Subtraction and XOR cancellation expose the photo without a tint. Draw one check mark per checked menu item.

Reuse AppTheme and the shared menu controls.
Update `DESIGN.md` and the applicable VI entries. Register any new QML resources.
Keep the neutral row outline. Give each action a localized accessible name.
Use Tab for focus, arrow keys inside the menu, Enter to choose and Escape to dismiss.
Support drag and Ctrl+Up or Ctrl+Down on the focused mask row.

**Success.** Select a row → session requests its relation → viewport displays MA3 coverage.
Change the operation → MA1 commits once → projection, overlay and group thumbnail agree.

**Failure.** Rejected move → retain the rows, selection and scroll position → show the owner error.
Clear unavailable coverage. Keep disabled masks out of evaluation. Respect deletion protection.

**Tests and exit criteria.** Run `MA4` in section 6.

- [x] `EditorNodeGraphProjectionTest` — `MaskRowsFollowExpressionOrderAndKeepGroupBoundaries` checks implicit Add, explicit order and both groupings from section 3.2.
- [x] `EditorSessionHistoryPortTest` — `GroupEditCommitsOnceAndRestoresSelection` checks a move across the first row, rejection, undo, redo and reopen.
- [x] `MaskCoveragePresentationTest` — `RangeEditRemainsVisibleInsideAFullAddMask` checks that the selected display changes when G stays fixed.
- [ ] Check all four operations in the application with partial overlap. Check row, thumbnail and header selection. Verify that hover does not change the preview.
- [ ] Check pointer and keyboard input at 260, 320 and 460 px in both themes. Include empty, loading, disabled, protected and error states.
- [x] Reopen `A − (B ∪ C)` and `(A − B) ∪ C`. Check that their rows and results remain distinct.

**Completion record MA4 — 2026-12-23.** Implementation complete on
`feature/mask-group-operations`, commit `c449fbecc`, based on #1693. The implementation,
tests and VI changes cover 23 files (+862 / −138) before this plan update.
The two open checks above require a manual pass in the full application.

**Selection and editing.** Click a row or thumbnail → `selectMask` → `ShowMaskCoverage(Relation)`
→ the renderer publishes M, P and G → the base or Detail composite uses the operation of
that frame. Click the header → finish the mask controls → `ShowMaskCoverage(Grade)` → show G.
The thumbnail uses the grade result even when a child is an AI mask. The AI edit keeps its
own candidate. No new texture, render pass or persistent field is necessary.

Menu or move → `EditorNodeController::editMaskRow` → `MakeMaskRowEdit` → session queue →
`EditorMaskCreationController::SetMaskExpression` → one history batch → projection and render.
The first slot in a subtree retains the operation of the subtree. Its local successor supplies
the binary operation when the leading operand moves down. A move across a boundary returns
an error before publication. A mismatched span fails in the owner. Neither path edits the
selection or rebuilds the list. Undo and redo restore the expression. New edits use one level.
The broader request for controls to create and dissolve subgroups remains in #1688.

**Verification.** Windows Debug, NVIDIA GeForce RTX 3080 Laptop GPU, Vulkan 1.4.341.
Used the section 6 commands with `$phase = 'MA4'`, plus `ViewportCoverageCompositeTest`
and the build target `EditorNodesPanelQmlTest`. Build and discovery returned 0. Serial CTest
returned 8. Of 302 discovered cases, 301 passed and one failed. The existing paste history
assertions in `CheckoutAndPasteHashesAreUnchanged` failed (#555). No expected values changed.

- The three named cases above passed. The history test checks the selected ID through the move
  and rejection, the expression through undo and redo, and the row ID after serialization.
- `PartialOverlapDisplaysEachOperationWithDistinctWeights` ran all four operations through
  the production Vulkan and QRhi composite. The range case changed the displayed pixels
  while G stayed full. `ReopenedSubtractionKeepsTheGroupedUnionDistinct` read both document
  forms back and rendered different group results. The GPU test uses the document JSON API
  because its target does not link the history checkpoint library.
- Ran `EditorNodesPanelQmlTest.exe -platform windows` with
  `--gtest_filter=*MaskGroup*:*MaskMenu*:*MaskRow*:*AiMaskKeeps*:*GroupHeader*` (40/40).
  After adding deletion protection and extending keyboard checks, ran
  `--gtest_filter=*MaskGroupProtection*:*MaskMenu*:*MaskGroupOperationMenu*:*MaskGroupsNarrow*:*MaskGroupHeaderClears*:*SimplifiedChineseMaskGroup*:*MaskGroupChevron*:*MaskRowDeleteQueues*`
  (8/8, seven repeated). Both runs returned 0. The windows used production QML and a test
  session. They checked both themes at 260, 320 and 460 px, pointer and keyboard selection,
  hover, drag, Ctrl+arrows, all four menu choices, inversion, empty and disabled rows,
  deletion protection, rejection and Chinese accessible names. The tests did not check each
  state at every width or inspect thumbnail loading by eye.
- No manual full-application pass, offscreen QML input run, Linux, macOS or full suite run.
  The test sources and commands above reproduce the evidence. Temporary logs were under
  `build/tmp/mask-group-operations/`.

**Operation display revision.** Rows and menu items use the same filled area diagrams.
Intersect and XOR retain surrounding coverage. Subtract shows G in cyan and leaves the
removed area clear. Windows Debug passed 42/42 serial Vulkan cases in
`MaskCoveragePresentationTest`, `ViewportCoverageCompositeTest` and `MaskRangeCoverageProbeTest`.
`OtherMasksStayVisibleAndSubtractionExposesThePhoto` checked the context at zero current
opacity and pixel equality with the original photo after complete subtraction. Five native
Windows menu, layout and localization tests passed, including all five menu icon sources.

**XOR and menu check marks.** The shared menu draws one check mark in its state gutter.
The native Windows menu checks passed (5 mask panel cases and 3 image context menu cases).
The same 42 Vulkan cases passed with the expanded
`OtherMasksStayVisibleAndSubtractionAndXorLeaveHoles` test. Full and half coverage cancelled
to the original photo in XOR. Each operand alone remained visible.

### MA5. Range UI

**Objective.** Let users exclude luminance and hue independently. Check the coverage of each choice.

**Selected design (2026-12-23).** The approved panel has one Exclude checkbox for each
range. No menu or joint exclusion control. Both checks read one mode from the adapter.
Neither checked means Include. Checking only one excludes that axis. Both checked means
Exclude Each. Preserve the existing Overlap value on load and show mixed checks for it.
An explicit axis choice starts independent exclusion. No read or selection submits an edit.

Keep the full gradients fixed. Cover unselected spans with a uniform dark rectangle on
each side, or one in the middle. Reverse these spans for exclusion and for wrapped hue.
Softness and saturation only affect the photo. A full excluded bar is entirely dim.
Double-click a bar or press Home to reset that axis. The header resets both in one edit.
Source Invert acts before the ranges. Invert in the row menu acts after ranges and opacity.

Tab visits the header reset, then each axis check, endpoints, handles and sliders, then Show selection.
Space or Enter toggles the check. Arrows step the focused handle. Name each check by axis.
Keep the endpoints together at narrow widths. Show selection follows row clicks.
Drags and steps show coverage until settle unless pinned. Mode changes keep that choice.
A new AI candidate keeps its values until Confirm or Cancel. Disable input during AI work
and without a target. On rejection hide the probe, restore the committed fields and show
‘Could not apply the mask range.’ with the reason. Keep the original selection on failure.

1. Read the current design rules again. Complete the design in this section.
   Map every reachable state to one mode in section 3.1. Do not keep independent persistent UI flags.
2. Extend `ui/alcedo_main/album_backend/editor_mask_creation_adapter.cpp`.
   Finish a pending field edit before switching targets. On failure, retain the original target.
   Load the mode without submitting an edit. Send each mode change through the MA2 range commands.
3. Implement the design in `EditorMaskRangeSection.qml` and `EditorMasksContextPanel.qml`.
   Keep the interval, softness, saturation threshold and source inversion intact on mode changes.
   Make reset one reversible action. Close the probe when the target disappears.
4. Check the new AI candidate and a stored AI mask separately. Verify preview, Detail and export
   with the portrait example. Repeat the transfer check with analytic masks on a second photo.

**Success.** User changes exclusion → adapter submits one edit → leaf probe changes →
the group recomputes its coverage → preview and export apply the same selection.

**Failure.** Missing target or rejected field → stop the probe → restore the committed controls →
report the error without modifying another mask.

**Tests and exit criteria.** Run `MA5` in section 6.

- [x] `EditorMaskRangeAdapterTest` — `ModeChangePreservesEndpointsAndCommitsOnce` checks edits, reset, undo and changing the selected mask.
- [x] `EditorMaskCoveragePreviewTest` — `SwitchingPhotosClearsTheExcludedRangeProbe` checks that no old overlay remains.
- [x] `EditorAdjustmentTransferRealProjectE2eTest` — `PastedExpressionRetainsRangeModes` checks new IDs, Version changes and reopening the destination.
- [x] Record the completed design and the manual results in section 6. Report any missing platform evidence separately.

**Completion record MA5** — Implemented on 2026-12-23 on `feature/mask-range-controls`,
commit `0b9b5fc0d`, [PR #1697](https://github.com/zidage/AltRaw/pull/1697) on #1695.
The implementation and VI notes changed 21 files (+859/−144). The phase record is separate.

- Each check derives from one range mode. A toggle sends one settled field to the session.
  The controller applies a reversible batch. Reset of both axes uses a command with no new
  persisted key. An unchanged reset adds no history. The candidate owner applies the same
  controls locally until Confirm. The document, shader, display transform and file format
  retain the MA2 behavior.
- Finish typed or stepped input against its original target before a switch. A missing mask
  leaves the selection in place. A rejected range command ends the probe and restores the
  document values. The next valid edit clears the error.
- Reused the existing controller, session, adapter and their tests because they own selection,
  command processing and input. No new lifetime or cache. The existing large translation
  catalog and UI test registration contain the added strings and links.
- Keep the gradient stops from `MaskHueBarColor`. The shader decodes the grade input from
  ACEScc into linear AP1, then takes the OKLab hue angle. The bar fixes L at 0.75 and C at
  0.12, converts the representative color to AP1 and encodes adapted Rec.709 primaries as
  sRGB. A hue alone cannot predict the final pixel after downstream adjustments and display
  rendering. No display sampling or new picker is part of this change.

See [MA5 verification](#ma5-verification) for checks, failures and limitations.

## 6. Verification

Before implementation, read the current `AGENTS.md`, applicable nested instructions and
the relevant project skills again. Use `execute-phase-plan` for implementation.
Check the source audit against the branch. Resolve a changed owner or format rule in this
document before coding. If a phase risks exceeding 2,000 changed lines, split the work into
independently verifiable changes before implementation. Keep each state change atomic.

### Commands for each phase

Run from the repository root in PowerShell. Use the existing Windows Debug preset with
`ALCEDO_BUILD_TESTS=ON`. Configure only when necessary. The target names come from
[edit](../../../../altraw/tests/edit/CMakeLists.txt), [app](../../../../altraw/tests/app/CMakeLists.txt)
and [UI](../../../../altraw/tests/ui/CMakeLists.txt) test registration.

```powershell
cmd /c scripts\msvc_env.cmd --preset win_debug -DALCEDO_BUILD_TESTS=ON
```

Set `$phase` to the phase under verification. Run this block once for that phase.

```powershell
$phase = 'MA1'
$common = @('GpuDagModelGraphTest', 'GpuDagRawInputTest', 'PipelineEditBatchTest',
            'PipelineDocumentCheckpointTest', 'PipelineHistoryApplierTest',
            'AdjustmentTransferServiceTest', 'VulkanMaskTest', 'VulkanGradeDetailTest')
$sets = @{
  MA1 = $common
  MA2 = $common + @('EditorMaskCoveragePreviewTest', 'MaskRangeCoverageProbeTest')
  MA3 = @('EditorMaskCoveragePreviewTest', 'MaskThumbnailServiceTest',
          'MaskThumbnailCoordinatorTest', 'MaskCoveragePresentationTest',
          'MaskRangeCoverageProbeTest', 'VulkanMaskTest', 'VulkanGradeDetailTest')
  MA4 = @('EditorNodeGraphProjectionTest', 'EditorSessionHistoryPortTest',
          'EditorPendingInputSessionTest', 'EditorMaskRangeAdapterTest',
          'EditorMaskCoveragePreviewTest', 'MaskOverlayControlTest',
          'MaskCoveragePresentationTest', 'MaskRangeCoverageProbeTest',
          'MaskThumbnailCoordinatorTest')
  MA5 = @('EditorMaskRangeAdapterTest', 'EditorMaskCoveragePreviewTest',
          'EditorAdjustmentTransferRealProjectE2eTest', 'MaskRangeCoverageProbeTest',
          'MaskThumbnailCoordinatorTest', 'VulkanMaskTest', 'VulkanGradeDetailTest')
}
if (!$sets.ContainsKey($phase)) { throw 'Unknown phase' }
$tests = $sets[$phase]
$targets = $tests + @('alcedo_main')
cmd /c scripts\msvc_env.cmd --build --preset win_debug --parallel 4 --target $targets
if ($LASTEXITCODE) { throw 'Build failed' }
$env:PATH = "$PWD\build\debug\vcpkg_installed\x64-windows\debug\bin;$env:PATH"
$pattern = '^(' + ($tests -join '|') + ')\.'
ctest --test-dir build/debug -N -R $pattern
if ($LASTEXITCODE) { throw 'Discovery failed' }
ctest --test-dir build/debug -j 1 -R $pattern --no-tests=error --output-on-failure
if ($LASTEXITCODE) { throw 'Targeted tests failed' }
```

Confirm that discovery lists each expected suite and each new case. Add direct callers if
implementation changes the scope. Run Vulkan tests serially. Check dimensions, finite values,
bounds and operation invariants. Do not use another backend or stored reference pixels.
Use C++ owner tests and an interactive application for input behavior. Report any skipped
offscreen QML input tests. Only the user starts the full suite.

### Combined acceptance

| Check | Required observation |
| --- | --- |
| Add with full overlap | Change the selected mask's lightness range. Its overlay changes while the group thumbnail and the adjustment stay constant. |
| Selection and operation | Switch between two masks and their header. Check Add, Intersect, Subtract and XOR with partial overlap. Hover leaves the selection unchanged. |
| Portrait with Exposure | Brighten facial midtones. Keep fully protected skin highlights, eyes, lips and background unchanged. |
| Preview, 100% Detail and export | Check equivalent image coordinates and aligned region edges. Check the full export at native resolution. |
| Order and cache reuse | Change only operator, grouping or range mode with warm caches. Observe the new selection on the first completed frame. |
| Source and range inversion | Reverse the source twice. Toggle exclusion twice. Each pair restores the original selection. |
| Edit recovery | Undo and redo across grouping and range changes. Switch Versions and reopen. Check expression, mode and source identity. |
| Rejected transfer | Try to transfer a subtraction that requires People. Report the excluded operand and leave the target unchanged. |
| UI | Check both themes, narrow width, keyboard operation, accessible state and selection after reordering. |

Keep temporary evidence under `build/tmp/mask_algebra/`. Record results before removing temporary files.
Record Windows Vulkan, Linux Vulkan and macOS MoltenVK evidence separately when available.
Name the GPU and build. Identify unavailable checks. Do not claim manual verification from automated tests.

### MA5 verification

Windows Debug, NVIDIA GeForce RTX 3080 Laptop GPU, Vulkan 1.4.341. Used the section 6
commands for MA5 and added `AnalyticMaskCreationTest` and `PipelineEditBatchTest`.
Build, discovery and serial CTest returned 0. All nine suites were present. Of 193 cases,
192 passed and one skipped. The existing packed-project tone test needs
`ALCEDO_REAL_ADJUSTMENT_PROJECT`. The new two-photo test used its own project and passed
after paste with new IDs, Version changes and reopen.

- Native Windows QML runs with `-platform windows` passed 6/6 in `EditorMasksPanelQmlTest`,
  3/3 in `RangeSelectorBarQmlTest` and 3/3 in `EditorAiMaskPanelQmlTest`. Each returned 0.
  The tests covered 260 and 320 px, both theme indices, accessible names, focus changes,
  typed input, Space, Enter, Home, drag, wheel, wrapped intervals and disabled controls.
- Inspected panel captures from a Windows test window. The first showed a wrapped Exclude
  label and hatched slider tracks. Reserved the checkbox margins, narrowed numeric fields
  and supplied the missing rail limits and edge default (#1696). The next input check found
  an undefined locale. Using the same Qt locale for display, validation and parsing restored
  the endpoints. The final test used the production gradient stops and emitted no warnings.
- The portrait test used a generated 256 × 192 raster and a stored synthetic AI asset.
  Intersected the face, subtracted two eyes and lips, excluded highlights and applied +1 EV.
  The cheek brightened. The forehead, eyes, lips and background samples stayed unchanged.
  Full preview and a native 128 × 96 Detail region matched the corresponding batch pixels
  within 0.0001. The same checks on the protected points passed after writing and reading
  full-size 16-bit PNG files. This exercises the renderer and writer directly.
- No real People inference, manual full-application export, offscreen QML input run, full
  suite, Linux or macOS run. Logs and captures were under `build/tmp/mask_algebra/range_ui/`
  and were removed after recording the results.

## 7. Completion record

Replace the pending record in each phase with the following information when work finishes.
Keep earlier failures and explain any design change in the affected phase.

| Item | Evidence to record |
| --- | --- |
| Identity | Phase, date, status, branch, commit and PR |
| Delivery | Actual diff, changed modules, implemented behavior and omissions |
| Data flow | Successful call chain, rejected edit, recovery and persistence behavior |
| Verification | Commands, exit codes, discovered, passed, failed and skipped cases |
| Product checks | Completed UI design where applicable, manual observations, platform and GPU |
| Resources and defects | Scratch use, evidence location, unavailable checks and related issues |
