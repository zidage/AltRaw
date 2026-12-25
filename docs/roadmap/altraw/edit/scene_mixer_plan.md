<!-- Copyright 2026 Yurun Zi -->
<!-- SPDX-License-Identifier: Apache-2.0 -->

# Combine independent Color Grades with Parallel and Layer Mixers

2026-12-25 · [Plan 2 of 3, #1736](https://github.com/zidage/AltRaw/issues/1736) · 6/6 implementation steps complete.

Base: [#1738 at 64dd83d74](https://github.com/zidage/AltRaw/commit/64dd83d7414c5d3ebd4c95a52910f0d2a2b892ae).
[Scene graph compilation](scene_graph_compilation_plan.md) records CG1–CG6.
Keep one branch and one draft PR above #1738. Commit each step there.
Keep #1736 open through acceptance. Update the issue and PR bodies after each step.

## Product decision

Give the photographer two ways to combine corrections from the same image.
Keep independent skin and eye selections stable when the photographer changes a look.

```text
                    +-- Cool look -------------------+
Balance (R) --------+                                +-- Mixer --> DRT
                    +-- Skin Grade with a mask ------+
```

Both branches start at Balance. A range inside a branch still reads its own Grade input.

- **Parallel Mixer** gives corrections equal priority. Both corrections affect the face.
  Moving an input leaves the photo unchanged. There is no Composite Mode control.
- **Layer Mixer** gives the last input foreground priority. Normal lets the skin branch
  replace the cool look inside the mask. A visible, unchanged skin Grade can restore the
  balanced face. Hiding that Grade reveals the cool look.
- Each Mixer has at least two required scene inputs and one scene output.
  Add, remove, reconnect and reorder inputs. Convert either type in place.
  The source Grades own Mix and masks. Neither Mixer accepts a mask or Grade adjustments.

[Blackmagic's overlapping windows](https://documents.blackmagicdesign.com/UserManuals/DaVinci_Resolve_10_Reference_Manual.pdf#page=575)
and [skin correction exercise](https://documents.blackmagicdesign.com/UserManuals/DaVinci-Resolve-18-Colorist-Guide.pdf#page=191)
give behavioral examples. Use them to check priority, conversion and strength.
The equations below are an AltRaw proposal. The examples do not establish pixel equivalence with Resolve.

### Recommended scope

Use one mode for the whole Layer Mixer. Start with Normal. Nest Mixers for different modes.
These eight modes cover the six families in #1736. Each has a distinct use and a test below.

| Family | Mode | Reason to include it |
| --- | --- | --- |
| Basic | Normal | Restore natural skin over a global look. |
| Components | Color | Apply skin color while retaining the lower layer's lightness. |
| Components | Luminosity | Change facial lightness while retaining the lower layer's color coordinates. |
| Arithmetic | Multiply | Darken a region with a second image. |
| Arithmetic | Add | Combine linear light contributions. |
| Light | Screen | Lighten highlights with a bounded overlap term. |
| Contrast | Soft Light | Shape local contrast with a softer transition than a hard threshold. |
| Comparison | Difference | Show which parts of a face changed after retouching. |

A Key Mixer would combine masks. [Mask expressions](../../../../altraw/src/include/edit/mask/mask_expression.hpp)
already support Add, Intersect, Subtract, Xor and Complement within a Grade.
A separate node would require a reason to route a mask between owners.
A two-look fade follows from Normal above a full background and the upper Grade's Mix.
Keep ordinary Grade behavior unchanged. Linear Light needs a defined neutral value for
frequency reconstruction. No operator in this plan supplies that signal.

[Plan 3, #1737](https://github.com/zidage/AltRaw/issues/1737) owns Nodes, Layers, keyboard input
and the selection-dependent Mixer card. Expose the two types, ordered ports and mode choices
through the model. Show the last Layer input at the top of Layers. Canvas coordinates have no effect.
Keep the card hidden without a Mixer selection. Never offer mask creation on a Mixer.
This plan adds no QML controls or portrait operators.

## Source audit

Paths start at `altraw/src/`. Tests start at `altraw/tests/`.
These observations apply to the base commit.

| Owner | Current behavior | Change |
| --- | --- | --- |
| [Scene topology](../../../../altraw/src/edit/graph/scene_topology.cpp) | Visits inputs in declaration order. Checks reachability between Develop and DRT. | Resolve a shared split for each group before visibility changes. |
| [Document](../../../../altraw/src/edit/graph/pipeline_document.cpp) | The validator, reader and writer accept Develop, Color Grade and DRT. | Register both Mixer types at all three sites. |
| [Graph](../../../../altraw/src/edit/graph/pipeline_graph.cpp) and [history validator](../../../../altraw/src/edit/history/pipeline_edit_change_validate.cpp) | The graph can replace a removed ID. The history validator rejects reuse. | Permit a checked Mixer replacement in one graph edit. Preserve Grade checks. |
| [History replay](../../../../altraw/src/app/pipeline_document_history.cpp) | Both directions of InsertedFromStored call ColorGradeNodeModel::FromJson. | Decode the actual node type on replay. |
| [Transfer](../../../../altraw/src/include/app/transfer_scene_path.hpp) and [projection](../../../../altraw/src/app/editor_node_graph_projection.cpp) | Transfer accepts one serial Grade list. KindOf rejects unknown nodes. | Preserve explicit transfer errors. Expose Mixer kinds to C++ callers. |
| [Scene lowering](../../../../altraw/src/edit/runtime/compiler/scene_lowering.cpp) | Resolves disabled Grades to the input. Only supplied operations can produce SceneJoin. | Keep participation separate from scene aliases. Register product operations. |
| [Pass checks](../../../../altraw/src/edit/runtime/execution_plan.cpp) and [executor](../../../../altraw/src/include/edit/runtime/plan_executor.hpp) | SceneJoin accepts scene values only. The executor requires a caller's encoder. | Add typed contribution reads and production dispatch. Preserve test isolation. |
| [Grade executor](../../../../altraw/src/include/edit/runtime/grade_executor.hpp) and [last write](../../../../altraw/src/edit/runtime/vulkan/shader/primary_grade.slang) | The final write applies Mix and the mask in ACEScc AP1. It preserves the fourth channel. | Supply the adjustment before this mix when a contribution needs it. |
| [Result keys](../../../../altraw/src/edit/runtime/result_content_key.cpp) | SceneJoin hashes bound inputs and port names. | Include the operation, active mode, reference and coverage dependencies. |
| [Branch tests](../../../../altraw/tests/edit/runtime/branch_join_plan_test.cpp) and [Vulkan tests](../../../../altraw/tests/edit/runtime/vulkan_scene_schedule_test.cpp) | A test operation exercises scheduling and storage. | Exercise real documents and shaders through the default compiler and executor. |

Extend the [Grade runtime](node_mask_editor/phase_nm2_multi_grade_runtime_plan.md) and
[mask runtime](node_mask_editor/phase_nm3_multi_mask_runtime_plan.md) through the current Vulkan owners.
CG6 measured four work slots for four and eight branches with a test selector.
A product Mixer also needs a reference and contribution data. Measure its own peak.

## Document and editing rules

`MixerNodeModel` implements `INodeModel` for two distinct type IDs.
Keep one ordered list of input descriptors on the model. Use the existing edge array for connections.
The approved Layer Mixer payload has four fields.

```json
{
  "id": "mixer.face",
  "type": "alcedo.node.layer_mixer",
  "inputs": ["in.look", "in.skin"],
  "mode": "normal"
}
```

- Use `alcedo.node.parallel_mixer` for Parallel. Omit `mode` for Parallel.
  Layer accepts exactly `normal`, `color`, `luminosity`, `multiply`, `add`, `screen`, `soft_light` and `difference`.
  Use the fixed output `image`. Derive the display name from the type.
- Give a new input an opaque, unique PortId. Keep the ID through move, reconnect and conversion.
  Validate a complete permutation on reorder. Require one producer per input.
  Reject empty or duplicate IDs, repeated branch tips, cycles, islands and missing connections.
  Report the Mixer, port and reason. Keep the primary Grade and name counter intact.
- Convert Parallel to Layer in saved order with Normal. Conversion to Parallel removes the mode.
  Undo restores the exact previous mode. A fresh conversion is a new edit.
  Remove an input and its edge together. Reject fewer than two inputs.
  Remove the whole group only with explicit replacement edges and a valid final graph.
- Keep [document 7 and batch 4](../../../../altraw/src/include/edit/history/pipeline_history_format.hpp).
  Keep existing serial JSON, hashes, checkpoints and journal bytes unchanged.
  Before the first persistent Mixer write, atomically mark the project as 0.19.0.
  Stop the write if the metadata update fails. Retain the version on save and package capture.
  The base reader must reject the project before journal recovery. See the
  [MX1 compatibility experiment](#mx1-completion-record-2026-12-25).
- Preserve the explicit rejection of unsupported transfer and preset operations on either side.
  Test this before ID allocation, asset writes or destination edits. Never flatten branches.
  Persist complete documents and version history. Changing the serial transfer format needs a separate decision.

### Reference and participation

Determine the reference on the connected graph before dropping any disabled Grade.
Walk each incoming path upstream. Treat a previously resolved inner Mixer as one step
from its own split to its output. Find the nearest common output on these paths.
Use that output as R. Stop at the split. Count each operation after it once per branch.
For two paths R → A and R → B, use R. For R → A and R → A → B, use A.
In the second case the first input is a direct reference.
Reject a missing or ambiguous split. Reject branches that share only part of their work
after R within one Mixer. Group the shared work explicitly with an inner Mixer.
A producer may still feed a preview, another group or a downstream observer.
Never infer the split from image equality or schedule order.

A direct connection from R supplies the unchanged image with full coverage.
A hidden Grade contributes nothing of its own. Pass through prior contributions on its branch.
Zero Mix has the same pixel effect. Retain any requested observation.
An enabled identity Grade retains its coverage. This distinction matters even when the
runtime forwards the same scene storage for all three cases.

## Pixel rules

Use FP32. All equations use ACEScc AP1 code values unless a mode says otherwise.
Keep the original scene's fourth channel. Use a separate internal RGBA32F value for
the weighted change D and coverage a. Its RGB stores D. Its fourth component stores a.
Never bind this value to a scene port. The displayed branch color is R + D.

### Serial Grades and nested groups

Start a branch at (0, 0). Let U be a Grade's adjusted color before its final mix.
Use the same mask sample and Mix as the Grade. With no active mask use the Grade's own
unmasked rule. Let t be the resulting weight in [0, 1].

```text
D' = (1 - t) D + t (U - R)
a' = a + (1 - a) t
```

The next Grade reads the normal mixed scene. By substitution, R + D' equals
(1 - t)(R + D) + t U. Do not multiply the mixed scene change by t again.
Compute D directly from the contributions. Subtracting two rounded scene values
and dividing by a small t loses the foreground color.
For a direct reference input use (0, 1). For a fully hidden path use (0, 0).

If an inner group starts at S = R + D and returns (d, c) relative to S,
continue the outer branch with (D + d, a + (1 - a)c). Bind the inner output once.
Keep separate contributions for consumers with different references.

### Parallel Mixer

Accumulate changes in ascending stable PortId order. Keep the saved order for conversion.
Start with (0, 0). For each input (d, c) set D to D + d and a to a + (1 - a)c.
Return R + D. Coverage describes the group's support for an enclosing Layer Mixer.
It never scales D again.

This rule adds exposure changes in the log region. Opposite changes cancel.
Two equal corrections can reinforce each other. An unchanged input adds zero,
so it cannot dilute an existing correction. An average of complete images fails this test.
Do not assume that the result stays between the two branch colors.
An unchanged, visible input can still extend coverage when this group feeds a Layer Mixer.
Test that case separately from a hidden input.

### Layer Mixer

Process the saved inputs from background to foreground. Start with (0, 0).
For current (D, a) and foreground (d, c), skip c = 0. If a = 0, take (d, c).
Otherwise use the two colors conditional on coverage, B = R + D/a and F = R + d/c.
Let M be the selected mode. Apply it only where the two inputs overlap.

```text
D' = (1 - c) D + (1 - a) d + a c (M(B, F) - R)
a' = a + (1 - a) c
Normal simplifies to D' = (1 - c) D + d
```

The three terms cover background alone, foreground alone and overlap.
Use the simplified form for Normal. Never divide by zero. Preserve small positive weights.
With a full background and a half-covered foreground, Normal gives half of each color.
A visible unchanged foreground at full strength gives R. A hidden foreground leaves the background.
An isolated branch gives its ordinary result in every mode. Do not regroup the ordered steps.

### Mode definitions

Use [the shared transfer functions](../../../../altraw/src/include/color/color_encoding_math.h)
and [OkLab conversions](../../../../altraw/src/edit/runtime/vulkan/shader/oklab.slangh).
For linear operations decode B and F to linear AP1 b and f. Encode the result once
before applying the overlap equation. Use componentwise arithmetic. Preserve signed
values and highlights above one through the project's extended ACEScc functions.

| Mode | M on the overlap | Required check at full coverage |
| --- | --- | --- |
| Normal | F in ACEScc AP1 | Top wins. Swapping distinct inputs changes the result. |
| Color | Convert b and f to OkLab. Use L from b and both chromatic coordinates from f. Convert back to linear AP1. | Preserve background L even for a neutral foreground. |
| Luminosity | Use L from f and both chromatic coordinates from b in OkLab. Convert back to linear AP1. | Preserve background chromatic coordinates. L means perceptual lightness here. |
| Multiply | b times f | Unit white preserves b. Half intensity halves linear light. |
| Add | b + f | Black preserves b. Adding two unit whites gives two. |
| Screen | b + f - sat(b) sat(f), where sat limits only its argument to [0, 1] | Black preserves b. Two values of 0.5 give 0.75. An HDR input of 2 with white stays 2. |
| Soft Light | Use the code-space function below. | A foreground code of 0.5 preserves B. Lighter and darker codes move midtones in opposite directions. |
| Difference | Absolute value of b - f | Identical inputs give linear black. Reversing a pair preserves the result. |

For Soft Light set x = sat(B) and y = sat(F) per ACEScc channel.
Keep the unbounded B in the first term. This leaves codes outside [0, 1] unchanged.

```text
g(x) = ((16x - 12)x + 4)x   for x <= 0.25, otherwise sqrt(x)
M    = B - (1 - 2y)x(1 - x) for y <= 0.5
M    = B + (2y - 1)(g(x) - x) otherwise
```

Do not clamp the output to display white. Check the transfer toe, negative linear components,
neutral colors, saturated colors and bright HDR patches. Reject nonfinite parameters before dispatch.
Report arithmetic overflow before publishing a result. Do not silently replace a mode.

## Implementation sequence

Before implementation, read AGENTS.md, the applicable skills and current development rules again.
Use [edit targets](../../../../altraw/src/edit/CMakeLists.txt), [shader registration](../../../../altraw/src/vulkan/CMakeLists.txt),
[edit tests](../../../../altraw/tests/edit/CMakeLists.txt) and [application tests](../../../../altraw/tests/app/CMakeLists.txt).
Names introduced below are proposals. Each estimate includes tests, build changes and documentation.
Split a step before it risks 2,000 changed lines. Keep the PR below 10,000 additions.
Revise this plan if an owner changes or an assumption fails. Record the reason in the affected step.

| Step | Result and reason for separation | Depends on | Changed lines | Status |
| --- | --- | --- | ---: | --- |
| MX1 | Validate models and persisted data before commands | CG6 and payload approval | 800–1,150 | Complete |
| MX2 | Prove atomic editing and replay apart from rendering | MX1 | 1,050–1,500 | Complete |
| MX3 | Define contribution math and compile typed values before allocating them | MX2 | 950–1,400 | Complete |
| MX4 | Verify frame reads, reuse and invalidation independently of device code | MX3 | 850–1,300 | Complete |
| MX5 | Execute production Mixer operations on Vulkan | MX4 | 1,300–1,700 | Complete |
| MX6 | Verify clients, numerical limits and resource use on actual renders | MX5 | 850–1,300 | Complete |

Each step uses the matching command in [Verification](#verification).
Keep the draft open until all six records have evidence. Never expose incomplete operations as identity nodes.

### MX1 · Models and codecs

From CG6, add both type IDs in `include/edit/operators/models/builtin_type_ids.hpp`.
Add `edit/graph/mixer_node_model.cpp` and its defining header under `include/edit/graph/`.
Register the source with EditGraph.

1. Implement clone, type, display name and stable port spans. Keep old frozen nodes immutable.
2. Add a strict node reader shared by the document and graph edits. Accept only the fields above.
   Keep the existing Grade-only readers for Grade-specific operations.
3. Extend `edit/graph/scene_topology.cpp`. `ResolveMixerSplit(const PipelineGraph&, const NodeId&)`
   returns one output endpoint or a graph diagnostic. Read the graph without mutation.
   Resolve inner groups first. Use local traversal indices. Discard them after validation.
4. Update `edit/graph/pipeline_document.cpp` and test checkpoints, default Grade lookup and legacy rejection.
   Check the node type before reading any type-specific fields.

Success runs from JSON through node construction and full graph validation to a frozen document.
Failure returns the offending field or endpoint. Keep the live document and checkpoint unchanged.

- `ReopenPreservesPortIdentityAndOrder` checks shuffled edge storage and nested groups.
- `InvalidMixerCannotReplaceDocument` covers missing edges, ID collisions, masks, unknown modes and invalid splits.
- `SerialDocumentsKeepCanonicalBytes` checks existing roots and checkpoint hashes.
  Record the base reader's actual error and verify the project remains unchanged after a failed open.

Run `Test-SceneMixer 1`. Exit when valid inputs round-trip and all invalid reads leave the owner intact.

##### MX1 completion record (2026-12-25)

**Complete** on `feature/scene-mixers` above `0189d006c` (production base `64dd83d74`).
The maintainer approved the node fields, document 7, batch 4 and project metadata 0.19.0.

**Manual compatibility experiment and decision**

A temporary Windows Debug test linked against the base reader opened two disposable DuckDB
projects, one for each Mixer type. Each contained a Mixer root (image 42), a serial root
with a committed insertion and matching checkpoint (43), and a serial root with only a
pending journal insertion (44). No user project was opened.

- Root decoding reported `Unknown node type: alcedo.node.parallel_mixer at nodes[3]`
  and the equivalent `alcedo.node.layer_mixer` error. Acquiring image 42 failed with
  `immutable root state is invalid for image 42`.
- Both batch reads reported `NodeGraphTopologyChange inserted node: ColorGrade FromJson: display_name must be non-empty`.
  The editor refused image 43 with `EditCommit: stored payload is invalid`.
  Root and checkpoint JSON and commit counts stayed unchanged. The new reader reopened both histories with matching checkpoints.
- Direct journal load failed without changing the bytes. Startup recovery returned an error
  and moved each journal to an isolated file. The files still contained the complete edits
  (1,317 and 1,329 bytes). A second open found no journal at the active path and could
  acquire the earlier serial state. This failed the original compatibility requirement.
- The revised format stops the base reader at project open. With 0.19.0 metadata set on each test copy, the reader
  reported `project file version '0.19.0' is not supported (supported 0.10.0 to 0.18.0)`.
  The database, metadata and journal file hashes stayed unchanged.

**Implementation and call paths**

- Document or topology JSON → `ReadSceneNode` → Grade or immutable Mixer.
  The model owns the ordered port descriptors. Parallel has no mode. Layer requires one of
  eight modes. The fixed output is `image`. Inputs reserve `image` and the old Mask port `mask`.
- Document → graph validation → reachability and inner-first split resolution → default
  Grade check → freeze. A reduced path jumps over each resolved group. A second walk through
  the original edges detects shared work in sibling branches, including inner branch reuse.
  A bad field or edge stops the read before the caller replaces its document or checkpoint.
- First Mixer root, checkpoint, stored topology edit or journal append → project metadata
  writer → atomic file replacement → database transaction or journal write.
  The editor creates project metadata before enabling editing. Missing metadata stops the
  write and leaves the head and journal unchanged. The writer keeps 0.19.0 for subsequent
  saves and package captures, including after undo. A failed data write after the metadata
  replacement can leave the project at 0.19.0. This prevents an unsafe downgrade.
  Serial projects retain their previous version and bytes.
- The typed topology codec accepts both node types. Grade operations still require a Grade.
  Same-ID replacement, application replay, editor commands and projection belong to MX2.
  The default compiler still reports an unsupported operation until product lowering exists.

**Automated verification**

Windows Debug with Brush enabled. The following commands ran from the repository root.
Each build used four jobs and `_LINK_=/CGTHREADS:2`. Builds and discovery returned 0.

```powershell
Test-SceneMixer 1
$targets = 'ProjectServiceTest CommitGraphTest EditorMiniGitJournalRecoveryTest EditorSessionHistoryPortTest PipelineGraphTopologyDeltaTest PipelineHistoryApplierTest BrushHistoryTest'.Split(' ')
foreach ($target in $targets) {
    cmd /c scripts\msvc_env.cmd --build --preset win_debug --parallel 4 --target $target
}
$pattern = '^(' + ($targets -join '|') + ')\.'
ctest --test-dir build/debug -N -R $pattern
ctest --test-dir build/debug -j 1 -R $pattern --no-tests=error --output-on-failure
```

| Target | Passed / discovered | Checks |
| --- | ---: | --- |
| `GpuDagModelGraphTest` | 288/288 | Graph validation, immutable ports, all eight modes and split selection |
| `PipelineDocumentCheckpointTest` | 33/33 | Serial bytes, nested round trips, invalid inputs, project and journal recovery |
| `PipelineEditBatchTest` | 29/29 | Typed graph edits, Grade restrictions and canonical payloads |
| `ProjectServiceTest` | 11/11 | Workspace and package version checks |
| `CommitGraphTest` | 52/52 | Roots, checkpoints, commit identity and journal integrity |
| `EditorMiniGitJournalRecoveryTest` | 11/11 | Recovery and isolation of invalid logs |
| `EditorSessionHistoryPortTest` | 149/150 | Editing, checkout, paste and rollback |
| `PipelineGraphTopologyDeltaTest` | 7/7 | Graph changes and validation |
| `PipelineHistoryApplierTest` | 18/18 | Existing history replay |
| `BrushHistoryTest` | 10/10 | Brush history with the shared editor ports |

The MX1 command passed 350/350 in 22.40 s (exit 0), including all 12 new cases.
The additional tests passed 258/259 in 55.27 s (exit 8). Neither run skipped or disabled a test.
The only failure, `CheckoutAndPasteHashesAreUnchanged`, returned paste head
`c609b37491b4f7a2af7d146f7d0694c7` and chain `6066b2afb0170a803d22c19dca59cfa2`.
Both match the [pre-existing failure in CG6](scene_graph_compilation_plan.md#cg6-optimization-and-evidence)
tracked in [#555](https://github.com/zidage/AltRaw/issues/555). The expected hashes remain unchanged.

- `ReopenPreservesPortIdentityAndOrder` and `InvalidMixerCannotReplaceDocument` checked
  nested groups, shuffled edges, the name counter, invalid connections and unchanged owners.
  `SerialDocumentsKeepCanonicalBytes` reproduced base root `1b587aee33d01c2daf191a77973ef635`
  and checkpoint hash `1c8cfb1ac7a03ac51952fe830c6f4629`. Existing serialized document,
  commit and journal checks passed.
- `MixerRootRequiresNewReaderThroughWorkspaceAndPackageReopen` checked a serial Grade named
  like a Mixer, the first real Mixer root and the unpacked document and root identity.
  `JournalRequiresNewReaderBeforeFirstByteAndSurvivesRecovery` verified the version before
  file creation, then recovered the original batch. `MissingMetadataStopsRootCommitAndJournalWithoutMovingHead`
  checked missing metadata, a JSON null value, rollback and retry after repair.
- The compatibility experiment above ran separately. In both protected trials the old
  test process exited 1 on the expected exception. SHA-256 comparisons of all three files
  passed for each project. The temporary test programs and disposable projects were removed.

All four items and the MX1 exit checks are complete. The version protection adds storage,
journal and package work to the original estimate. The 41 code and build files add 1,238 lines
and remove 127. New files have 34–204 lines. Three existing files exceed 1,000 lines.
The package backend (1,263) checks the version, working history (1,001) calls the write
check and the commit graph tests (1,541) check the supported version. Separate files own
metadata replacement, Mixer detection and the new tests.
`python scripts/check_std_jthread.py` and `python scripts/check_storage_boundary.py` returned 0.
Windows Debug was the only configuration tested. No full suite, QML input, Linux, macOS,
Brush-disabled build or Mixer render was run.

### MX2 · Commands, history and consumers

Use MX1 and the graph owner's existing rollback. Extend `app/pipeline_document_history.cpp`,
`edit/history/pipeline_edit_change_json.cpp` and `edit/history/pipeline_edit_change_validate.cpp`.

1. Add a proposed `MakeMixerEdit(const PipelineDocument&, const MixerEdit&)` to the application history owner.
   Return one validated `PipelineEditBatch` or a diagnostic. The request carries only the changed IDs,
   order, edges or mode. Support group creation, removal, port edits, conversion and mode selection.
2. Use `NodeGraphTopologyChange` for the net edit. Permit same-ID removal and insertion only for a
   validated Mixer replacement. Preserve its node index. Store the two Mixer payloads for inverse replay.
   Reject a mismatched live value, Grade replacement, unchanged edit or invalid final binding.
3. Apply through `ApplyNodeGraphTopologyChange` and `PipelineGraph::ApplyTopologyDelta`.
   Route accepted requests through the editor command service. Publish one history entry and one notification.
4. Extend `app/editor_node_graph_projection.cpp` with both kinds and ordered ports.
   Keep Grade parameter and mask commands unavailable. Check transfer rejection on both source and target.

Success goes from command to batch, graph validation, history and the next render request.
On failure restore removed nodes and indexed edges. Keep selection, counters, undo position and prior render unchanged.

- `ConversionAndUndoRetainConnectionsAndMode` checks redo, journal replay, version switch and reopen.
- `FailedMixerEditRestoresEveryIndex` throws at disconnect, removal, insertion, connection and validation.
- `MixerTransferFailsBeforeAssetWrites` checks copy, paste and presets in both directions.
- `MixerProjectionKeepsPortOrderWithoutGradeControls` checks both kinds after conversion.

Run `Test-SceneMixer 2`. Exit when each edit survives replay and each injected failure leaves identical state.

##### MX2 completion record (2026-12-25)

**Complete** on `feature/scene-mixers` above `70bed18c1`. All four items and the replay
and rollback exit checks are complete. The document, batch and project versions are unchanged.

**Decisions and call paths**

- `EditorSessionService::EditMixer` queues the typed request as a graph command.
  On the owner thread, `MakeMixerEdit` assigns fresh input IDs and records the changed
  node values and indexed edges. The graph checks the proposed indices and connections
  in private vectors that share the immutable nodes. No Grade or Mask data is cloned for
  this check. A reconnect changes only edges. A mode change, reorder or conversion
  preserves the edges. Deletion requires a replacement for every consumer.
- `EditNodeGraph` → history port → `ApplyPipelineEditBatch` → `ApplyNodeGraphTopologyChange`
  → `PipelineGraph::ApplyTopologyDelta` → journal append → preview and panel publication
  → one history revision, change notification and topology render request. Both replay
  directions read the stored node type. Only a changed Mixer can reuse an ID at the same
  index. Undo restores the prior mode. A new conversion to Layer starts at Normal.
- An invalid request stops before publication. A mismatched stored value fails before removal.
  On an exception or invalid final graph the graph restores the retained nodes and edges at
  their original indices. The history owner restores the counter. A rejected command leaves
  the head, redo position and previous render reason intact.
- The C++ projection carries the two kinds, declared port order and optional Layer mode.
  Mixer selections have no Grade fields or Mask rows. A selected Mixer cannot redirect
  a Grade write to the default Grade.
- Paste and preset previews start at the import root. A serial root can have a Mixer on
  the active Version. The live paths now check the current document too. Batch Paste reads
  the net Mixer count on the active first-parent chain before remapping. A replacement
  contributes zero and a removal cancels an insertion. The root check still runs in the
  planner. Copy and preset creation use the same serial-path check.

**Verification**

Windows Debug with Brush and Vulkan enabled. Build one target at a time from the repository
root. The first projection build found a duplicate test definition. Removing the duplicate
fixed compilation. The first focused run passed 9/10. The existing checkpoint fixture
constructed a store without the project metadata callback and received
`Mixer requires project metadata`. It now materializes through the project's
`Storage::OpenSession()`, with the version check active.

The focused rerun passed 14/14 in 5.39 s (exit 0), including the twelve new cases.
The required and additional suites below include these cases. The focused counts are
separate and do not increase the suite totals.

```powershell
$env:_LINK_ = '/CGTHREADS:2'
Test-SceneMixer 2
$targets = 'EditorSessionHistoryPortTest EditorSessionNodeCommandTest PresetPreviewImageTest AdjustmentTransferServiceMiniGitTest AdjustmentTransferServiceTest AdjustmentTransferCatalogTest EditorAdjustmentContextTest EditorPanelProjectionTest EditorNodeGraphDraftTest GpuDagModelGraphTest PipelineDocumentCheckpointTest'.Split(' ')
foreach ($target in $targets) {
    cmd /c scripts\msvc_env.cmd --build --preset win_debug --parallel 4 --target $target
    if ($LASTEXITCODE) { throw "Build failed for $target" }
}
$pattern = '^(' + ($targets -join '|') + ')\.'
ctest --test-dir build/debug -N -R $pattern
ctest --test-dir build/debug -j 1 -R $pattern --no-tests=error --output-on-failure
```

The focused command used the same Debug build and runtime path.

```powershell
ctest --test-dir build/debug -j 1 -R '^(EditorSessionHistoryPortTest|PipelineEditBatchTest|PipelineGraphTopologyDeltaTest|EditorSessionNodeCommandTest|EditorNodeGraphProjectionTest|PresetPreviewImageTest|PresetFileTest|DocumentTransferTest)\..*(SceneMixer|Mixer|ConversionAndUndo)' --no-tests=error --output-on-failure
```

| Required target | Passed / discovered |
| --- | ---: |
| `EditorMiniGitJournalRecoveryTest` | 11/11 |
| `PipelineEditBatchTest` | 30/30 |
| `EditorPipelineCommandServiceTest` | 25/25 |
| `PipelineHistoryApplierTest` | 18/18 |
| `EditorNodeGraphProjectionTest` | 19/19 |
| `PipelineGraphTopologyDeltaTest` | 12/12 |
| `DocumentTransferTest` | 42/42 |
| `PresetFileTest` | 26/27 |

`Test-SceneMixer 2` returned 0 in 118.03 s of test time. Of 184 cases, 183 passed,
one skipped, none failed and none were disabled. Windows denied symbolic link creation
in `SymbolicLinkPresetIsRefused`. The junction test passed. The 10,000 preset mutations
completed in 101.31 s.

| Additional target | Passed / discovered |
| --- | ---: |
| `EditorSessionHistoryPortTest` | 150/151 |
| `PipelineDocumentCheckpointTest` | 33/33 |
| `GpuDagModelGraphTest` | 288/288 |
| `EditorPanelProjectionTest` | 16/16 |
| `EditorAdjustmentContextTest` | 20/20 |
| `EditorNodeGraphDraftTest` | 25/25 |
| `PresetPreviewImageTest` | 5/5 |
| `AdjustmentTransferCatalogTest` | 13/13 |
| `AdjustmentTransferServiceMiniGitTest` | 10/10 |
| `AdjustmentTransferServiceTest` | 10/10 |
| `EditorSessionNodeCommandTest` | 16/16 |

All builds and discovery commands returned 0. The additional run passed 586/587 in
66.55 s (exit 8). No cases skipped or were disabled. Only
`CheckoutAndPasteHashesAreUnchanged` failed. Its paste head
`c609b37491b4f7a2af7d146f7d0694c7` and chain `6066b2afb0170a803d22c19dca59cfa2`
match MX1 and [CG6](scene_graph_compilation_plan.md#cg6-optimization-and-evidence).
[#555](https://github.com/zidage/AltRaw/issues/555) tracks this failure. Expected hashes did not change.

| New case | Evidence |
| --- | --- |
| `ReplacementRequiresTwoDifferentMixerValuesAtTheSameIndex` | Only changed Mixer values can reuse a node ID and index. |
| `EveryGroupAndPortEditReplaysWithoutChangingTheDefaultGrade` | Each edit survives encoding, forward replay, undo and redo. All eight modes retain their values. |
| `IndependentGradesAndNestedMixerRestoreTheSerialConnectionsOnRemoval` | Removing nested groups restores the original serial graph. |
| `InvalidBindingsOrUnchangedOperationsCannotProduceABatch` | Invalid and unchanged requests leave the document and its revision intact. |
| `FailedMixerEditRestoresEveryIndex` | Exceptions at each step in both directions restore object identity and every edge position. |
| `StaleReplacementOrInvalidFinalEdgeLeavesTheCurrentMixerIntact` | A mismatched value or bad final port preserves the live graph. |
| `ConversionAndUndoRetainConnectionsAndMode` | The editor restores Difference, input order and connections after journal recovery, Version checkout and checkpoint reopen. |
| `MixerCommandPublishesOneChangeAndNoRenderOnFailure` | One accepted command publishes one change and one topology render request. Rejection preserves the revision and render count. |
| `MixerProjectionKeepsPortOrderWithoutGradeControls` | Both kinds expose ordered inputs. Grade adjustments and masks stay unavailable. |
| `MixerTransferFailsBeforeAssetWrites` | Copy and Paste reject Mixer graphs before ID allocation or a Version change. Paste works after removal. |
| `MixerCannotWriteAPresetOrReceiveOneFromDisk` | No preset file appears on rejection. A preset from disk cannot change a Mixer document. |
| `ActiveMixerRejectsPreviewBeforeRemappingTheSerialRoot` | A Mixer in the current document stops preset preview before the planner allocates IDs. |

The 32 code, test and build files add 1,027 lines and remove 32. The new command builder
(202 lines) owns request validation and change construction. The existing session source
(4,781) and header (1,693) only route the command through the existing queue and history
port. The application test registration (1,286) adds a source and test dependencies.
The new command tests occupy 247 lines. No new persistent state or dependency on QML.

`python scripts/check_std_jthread.py` and `python scripts/check_storage_boundary.py`
returned 0. Tests checked render requests only. No Mixer rendering, manual UI or QML input
test, full suite, Brush-disabled build, Linux or macOS run.

### MX3 · Typed contributions and reduction order

Use MX2 documents. Extend `edit/runtime/graph_compiler.cpp`, `compiler/scene_lowering.cpp`,
`compiler/grade_lowering.cpp` under `edit/runtime/` and `edit/runtime/execution_plan.cpp`.
Keep the equations in focused tests. Do not add a CPU render path.

1. Prove the serial recurrence, the Normal simplification and the nested reference change by substitution.
   Check the examples below before enabling ordered accumulation.
   Record a portrait comparison with disjoint masks and overlapping skin corrections.
   Include two +1 stop corrections in the log region. The proposed rule gives +2 stops.
   Compare that outcome with the intent of the corrections before accepting the rule.
2. Add proposed `edit/runtime/compiler/mixer_lowering.cpp` to EditRuntime.
   `LowerMixer(const PipelineDocument&, NodeId, ExecutionPlan&)` appends passes to the unpublished plan.
   Resolve the split and original branch owners before aliasing. Bind each actual producer and port.
3. Add distinct internal kinds for U and (D, a) in `include/edit/runtime/execution_plan.hpp`.
   Give each intermediate a unique owner and runtime output port. Keep one public scene output.
   A participating Grade supplies U after its final adjustment. One mix operation produces its ordinary
   scene and the required contribution from U, the previous scene, R, prior contribution, Mix and mask.
   Share U for multiple references. Produce the ordinary scene only once.
4. Lower each Mixer to ordered binary steps and one final scene write. Keep the inner contribution
   available to outer readers. Feed the actual result to the next Grade or DRT.
   Use dedicated pass kinds. Keep the test SceneJoin validator strict.
5. Validate types, required reads, keys and single definitions. Reject a missing reference or mismatched
   encoding before publication. Keep parameters on the frozen owner. Preserve the existing serial path.

Success goes from Freeze through CompileStatic and typed validation to the static plan cache.
A failure identifies the node, port and operation. Retain the previous cache entry without serving it for this request.

- `TwoHalfStrengthCorrectionsDoNotSquareCoverage` uses R = 0.40 and U values 0.60 and 0.30.
  With both weights at 0.5, the changes are +0.10 and -0.05. Parallel gives 0.45.
  Normal with the darker input on top gives 0.40. Reversing Normal gives 0.475.
- `NestedGroupCountsSharedPrefixOnce` checks an outer serial prefix and two inner branches.
- `HiddenAndUnchangedInputsKeepDistinctParticipation` checks zero Mix, a hidden tip and a direct input.
- `InvalidContributionCannotReplaceCompiledPlan` swaps a scene and a contribution of identical byte size.

Run `Test-SceneMixer 3`. Exit when all examples hold and the default compiler needs no test registration.

##### MX3 completion record (2026-12-25)

**Complete** on `feature/scene-mixers` above `f5060c19b`. The default compiler accepts both
Mixer types. Only the two-reference test supplies an extra observer. It reads two groups
that share work. Combining those groups in another product Mixer would count that work twice.

**Equations and portrait comparison**

The four scalar tests passed before the compiler changes. Substitution gives
`R + D' = R + (1-t)D + t(U-R) = (1-t)(R+D) + tU`. In Normal, the overlap term
`ac(F-R)` equals `ad` for positive coverage. Thus `(1-a)d + ad = d`. Zero foreground
coverage leaves the background unchanged. For a nested split, `S+d = (R+D)+d`.
The uncovered fraction is `(1-a)(1-c)`, so the combined coverage is `a+(1-a)c`.

These are analytic samples of a portrait in the log region. The balanced input is
0.18 in linear AP1. The samples use the shared ACEScc transfer functions.

| Location | Parallel | Normal | Intent |
| --- | ---: | ---: | --- |
| Outside both masks | 0.18 | 0.18 | Keep the balanced value. |
| Skin or eye only, one +1 stop adjustment | 0.36 | 0.36 | Keep the local correction at full strength. |
| Cheek inside two +1 stop skin adjustments | 0.72 | 0.36 | Add both changes in Parallel. Give the upper adjustment priority in Normal. |

Keep addition for Parallel. It preserves the strength of independent corrections.
For a single one-stop lift in the overlap, use Normal or separate the masks.
The portrait check uses numerical samples only. It makes no claim about rendered photos.

**Call paths and decisions**

- `Freeze` → `CompileStatic` or a cache miss → `CompilePlan` → `TraverseScene` →
  `LowerScene` → `ValidateExecutionPlan` → return the plan or insert it into the static cache.
  The traversal returns the predecessors it already computes. This avoids a full graph
  validation for each Mixer. Resolve each original split before forwarding hidden scenes.
- `LowerGrade` keeps the serial path. A participating Grade writes U once in `GradeAdjust`.
  `GradeMix` reads U, the previous scene, the reference, the prior change and any mask.
  It writes one scene and one change. An extra reference needs only `GradeContribution`.
  The separate operation keeps the number of outputs fixed. Zero Mix stays a parameter.
- `MixerLowering::LowerMixer` uses stable PortId order for Parallel and saved order for Layer.
  It binds the first pair, then each next branch to the previous result. One `MixerScene`
  feeds the next Grade or DRT. An outer reader can use the inner change directly or
  read `RebaseContribution` with its own prefix. The frozen node owns the Layer mode.
- A missing edge fails traversal. An invalid type, reference, parameter or write fails
  validation before publication. A failed cache miss throws and leaves the old entry available
  only for its own key. The direct-input test initially exposed two accepted errors (exit 8).
  Validation now tracks the original split and the operation that produced each change.
  Both the invalid initial coverage and the renamed change fail. The rerun passed 9/9.
- Frame binding reports the Mixer and output until MX4 supplies the required reads.
  This prevents an executor from skipping an unsupported operation.

**Verification**

macOS 27.0.1 arm64, Debug, Brush and Vulkan enabled. The following commands implement
the macOS equivalent of `Test-SceneMixer 3` and two additional suites. Run them from the
repository root with the installed Vulkan tools on the search path.

```bash
source ~/Projects/vulkan_tools/env.sh
cmake --preset macos_debug -DALCEDO_BUILD_TESTS=ON
for target in GpuDagModelGraphTest GpuDagRawInputTest GpuDagGeometryTest PipelineEditBatchTest
do
  cmake --build --preset macos_debug --parallel 4 --target "$target" || exit 1
done
pattern='^GpuDag(ModelGraph|RawInput)Test\.'
ctest --test-dir build/macos-debug -N -R "$pattern"
ctest --test-dir build/macos-debug -j 1 -R '^GpuDag(ModelGraphTest\.MixerMath|RawInputTest\.MixerPlan)\.' --no-tests=error --output-on-failure
ctest --test-dir build/macos-debug -j 1 -R "$pattern" --no-tests=error --output-on-failure
ctest --test-dir build/macos-debug -j 1 -R '^(GpuDagGeometryTest|PipelineEditBatchTest)\.' --no-tests=error --output-on-failure
python3 scripts/check_std_jthread.py
python3 scripts/check_storage_boundary.py
```

All final commands returned 0. The focused run passed 13/13 in 0.61 s.
The required run passed 633/641 in 29.85 s. Eight tests skipped. The additional
run passed 58/58 in 3.25 s. No tests failed or were disabled. The focused tests
are part of the required totals.

| Target | Passed / discovered | Skips |
| --- | ---: | --- |
| `GpuDagModelGraphTest` | 292/292 | None |
| `GpuDagRawInputTest` | 341/349 | Five RAW loader and two profile tests lacked camera samples. The grain test lacked lab data. |
| `GpuDagGeometryTest` | 28/28 | None |
| `PipelineEditBatchTest` | 30/30 | None |

| New test | Result |
| --- | --- |
| `TwoHalfStrengthCorrectionsDoNotSquareCoverage` | Pass. Half coverage gives 0.45 in Parallel and 0.40 or 0.475 in Normal. |
| `SerialAndNormalAgreeWithWeightedColorsIncludingTinyCoverage` | Pass. The recurrence matches two interpolations and the expanded Normal equation down to weights of 1e-8. |
| `NestedGroupCountsSharedPrefixOnce` | Pass. The shared prefix contributes once to the final color and coverage. |
| `DisjointPortraitMasksStayLocalAndOverlappingSkinCorrectionsAdd` | Pass. Two one-stop corrections give two stops in Parallel and one in Normal where they overlap. |
| `StablePortOrderForParallelAndSavedOrderForLayerFeedTheConnectedGrade` | Pass. Three inputs reduce in the required order and feed the next Grade. |
| `HiddenAndUnchangedInputsKeepDistinctParticipation` | Pass. Direct, hidden, zero Mix and unchanged inputs retain their own bindings even with a hidden split. |
| `SerialChangesUseThePriorContributionAndTheSameRangeInputAsTheMask` | Pass. A hidden tip forwards its prefix and the mask reads the adjusted Grade’s input. |
| `InnerGroupChangesReferenceOnlyWhenItsSplitDiffers` | Pass. A nested group reuses its result at the same split and combines it with a different outer prefix once. |
| `TwoReferencesShareTheAdjustmentAndWriteOnlyOneOrdinaryScene` | Pass. Two groups use one adjustment, one ordinary scene and separate changes. |
| `ModeValuesStayOnTheFrozenOwnerWhileOrderKindAndEdgesChangeTheKey` | Pass. All eight Layer modes share a static plan. Reordering, conversion and reconnection each change the key. |
| `ADirectInputCannotInitializeASerialBranchOrRenameItsReference` | Pass. A direct input cannot supply a zero-coverage prefix. The change must name its original split. |
| `InvalidContributionCannotReplaceCompiledPlan` | Pass. Validation rejects a scene and change swap. A graph with a missing input leaves the previous cache entry intact. |
| `RejectsMissingReadsWrongReferencesRepeatedOutputsAndCrossGradeAdjustments` | Pass. Invalid reads, parameter IDs, outputs and reduction steps fail validation. |

The 17 code, test and build files add 915 lines and remove 28. The Mixer compiler
uses 133 source lines and a 46-line header. The plan validator file has 403 lines.
The math and compiler tests have 92 and 349 lines. No changed file exceeds 1,000 lines.
The static plan allocates no device images. Frame costs and device results belong to
MX4–MX6. No full suite, QML input, Mixer render, Windows or Linux run in this step.

### MX4 · Frame reads, regions and storage

Use the MX3 passes. Work under `edit/runtime/` and `include/edit/runtime/`.

1. Extend `compiler/frame_reads.cpp` and `compiler/region_requirements.cpp`.
   Retain R, masks, requested branch results and observations through their final reads.
   Apply each neighborhood radius on its branch. Take the union at a shared input.
2. Extend `result_content_key.cpp` and `runtime_invalidation.cpp`.
   Include ordered producer keys, the reference, participation, Mix, mask, type and active mode.
   Use stable port order for Parallel result keys. A change to mode invalidates the group and its consumers.
   Read the mode from the frozen model per frame. Keep upstream keys unchanged.
3. Teach `compiler/value_lifetime.cpp` and `bound_scene.hpp` to bind typed intermediates.
   Use the existing scheduler and slot allocator. Include every output in live bytes and last-use counts.
   Forbid overlapping reads and writes. Never count a retained or leased image as free storage.
4. Exercise observations with and without cached masks. An input alias cannot remove a required
   contribution. Keep the schedule local to the frame. Never store bindings in the document.

Success goes from BindFrameReads through ScheduleFrameWork to checked bindings.
Reject invalid storage, missing reads and byte overflow before any device allocation. Release acquired leases.

- `ModeChangeKeepsSiblingKeys` checks a warm edit, a reorder and type conversion.
- `ProbeExtendsOnlyItsBranchLifetime` checks preview, histogram, HLS sample and partial cache hits.
- `UnequalBranchesRequestTheUnionAtTheSplit` checks dissimilar margins at all four crop edges.
- `MixerScratchNeverOverwritesALiveRead` checks widths 2, 4, 8 and 32 with a delayed consumer.

Run `Test-SceneMixer 4`. Exit when each read has a valid owner and planned bytes include all intermediates.

##### MX4 completion record (2026-12-25)

**Complete** on `feature/scene-mixers` above `aaed2a43a`. All four items and the exit
checks passed. Each read resolves to a live owner. Both outputs of a Grade mix count
toward the peak, including an ordinary scene with no later reader.

**Call paths and decisions**

- `BindFrameGeometry` → `ResolveReads` → `ExpandRegion` adds neighborhood support at
  the adjustment. The split takes the largest path sum. Masks read the Grade input.
- `BoundScene` → `BindFrameReads` → `ScheduleFrameWork` → `BindWork` → `SchedulePasses`
  → `AnalyzeUses` → `AssignSlots` binds each output through its final read.
  An inactive adjustment can use its scene input for U. The separate mix still writes
  the contribution. A cached scene cannot replace that write. Internal buffers stay local
  to the frame. The document and static plan store no physical bindings.
- `BuildFrameResultContentKeys` hashes the compiled port order, producer identities,
  input keys, participation, operation, Mix and active mode. `CollectAndPropagate`
  reads the frozen Layer mode every frame. A change starts at the first reduction.
  A Mix edit invalidates all changes of that Grade and keeps its adjusted result.
- Missing producers fail during read selection. Invalid storage, destructive writes
  and byte overflow fail during work planning. Grade selection needs packed host
  parameters, so the arena now reserves device space only after binding succeeds.
  Cache lookup borrows the published lease. Rejection leaves no extra lease.
- `PlanExecutor::Execute` rejects an unsupported Mixer before device preparation.
  The error path publishes nothing. A separate serial request succeeds on the same
  device. MX5 supplies the Mixer encoders and replaces this rejection test.

**Executed checks**

| Test | Result |
| --- | --- |
| `ModeChangeKeepsSiblingKeys` | A warm mode edit reuses one static plan. Layer order and conversion change the display key. Parallel order preserves all keys. |
| `MixMaskAndAdjustmentInvalidateOnlyTheirReaders` | Mix and mask edits preserve U. Exposure changes U and its consumers. The sibling remains current. |
| `NestedLayerInvalidatesOuterChangeWithoutAnInnerSceneWrite` | A mode edit reaches the outer group through a change of reference. Hidden and direct inputs have distinct keys. The earlier frozen document keeps its keys. |
| `TwoReferencesShareTheAdjustmentAndWriteOnlyOneOrdinaryScene` | Both readers keep U live. A Mix edit changes both group results. |
| `ProbeExtendsOnlyItsBranchLifetime` | A leaf preview survives a cached union. Histogram and HLS observe the selected input even on a display hit. An input sample retains only its branch. |
| `UnequalBranchesRequestTheUnionAtTheSplit` | The common 8 pixels plus the larger of 8 and 32 gives 40 pixels at all four crop corners. Zero Mix reduces this to 16. |
| `MixerScratchNeverOverwritesALiveRead` | A replay of slot contents checks every read, both writes, last use, the delayed sample and simultaneous bytes. |
| `InvalidStorageReadsAndOverflowFailBeforeDeviceAllocation` | An image binding for a change, an in-place reduction, a missing reference and byte overflow fail. No device allocation occurs before a valid request. |
| `RejectedMixerKeepsPublishedInputWithoutAnExtraLease` | The split stays leased across failure. Clearing the cache makes its handle reusable. |
| `MissingMixerEncoderPublishesNothingAndLeavesDeviceReady` | MoltenVK reports the missing encoder. No work bytes or writes remain. The next serial image has the expected extent, finite values and range. |

The 8 × 8 test uses RGBA32F, one delayed sample of the split and direct decode in DRT.
These counts cover planned frame values. They exclude encoder-private scratch and
device allocation overhead. They do not measure a Mixer render.

| Inputs | Peak live bytes | Reserved bytes | Retained bytes |
| ---: | ---: | ---: | ---: |
| 2 | 6,144 | 8,192 | 2,048 |
| 4 | 7,168 | 8,192 | 2,048 |
| 8 | 7,168 | 8,192 | 2,048 |
| 32 | 7,168 | 8,192 | 2,048 |

**Verification** on macOS 27.0.1 arm64 Debug with Brush and MoltenVK.
The first four targets implement the macOS equivalent of `Test-SceneMixer 4`.
The fifth checks the executor and existing Grade clients.

```bash
source ~/Projects/vulkan_tools/env.sh
cmake --preset macos_debug -DALCEDO_BUILD_TESTS=ON
for target in GpuDagRawInputTest GpuDagGeometryTest GraphImageCacheRetentionTest GpuDagVulkanWorkspaceTest VulkanPrimaryGradeTest
do
  cmake --build --preset macos_debug --parallel 4 --target "$target" || exit 1
done
for pattern in '^(GpuDagRawInputTest\.Mixer(Frame|Plan)\.|GraphImageCacheRetentionTest\..*RejectedMixer|VulkanPrimaryGradeTest\..*MissingMixerEncoder)' '^(GpuDagRawInputTest|GpuDagGeometryTest|GraphImageCacheRetentionTest|GpuDagVulkanWorkspaceTest)\.' '^VulkanPrimaryGradeTest\.'
do
  ctest --test-dir build/macos-debug -N -R "$pattern" || exit 1
  ctest --test-dir build/macos-debug -j 1 -R "$pattern" --no-tests=error --output-on-failure || exit 1
done
mkdir -p build/tmp/scene_mixers
build/macos-debug/altraw/tests/edit/GpuDagRawInputTest --gtest_filter='MixerFrame.*' --gtest_output=xml:build/tmp/scene_mixers/frame.xml
python3 scripts/check_std_jthread.py
python3 scripts/check_storage_boundary.py
python3 scripts/relicense_headers.py --check
```

All commands returned 0. The focused run passed 18/18 in 1.05 s. These cases also
appear in the suite totals. The four required suites passed 436/444 in 21.99 s.
The additional suite passed all 23 enabled cases in 3.35 s. No tests failed.

| Target | Discovered | Passed | Skipped | Disabled |
| --- | ---: | ---: | ---: | ---: |
| `GpuDagRawInputTest` | 356 | 348 | 8 | 0 |
| `GpuDagGeometryTest` | 28 | 28 | 0 | 0 |
| `GraphImageCacheRetentionTest` | 22 | 22 | 0 | 0 |
| `GpuDagVulkanWorkspaceTest` | 38 | 38 | 0 | 0 |
| `VulkanPrimaryGradeTest` | 25 | 23 | 0 | 2 |

Five loader and two profile tests lacked camera samples. One grain test lacked lab data.
Two existing cost measurements are disabled. The linker warned that some Homebrew
libraries target newer systems than macOS 13.3. This run checks the installed OS only.
No Windows, Linux, full suite, QML input or Mixer pixel test ran.

**Size review** — The source, test and build changes add 800 lines and remove 89.
The frame tests have 431 lines. The shared graph builder has 81. The largest changed
runtime file has 676 lines. No changed file exceeds 1,000 lines.

### MX5 · Vulkan execution

Use MX4 bindings. Add proposed `edit/runtime/vulkan/vulkan_mixer_pass.cpp` to EditRuntimeVulkanPasses.
Add proposed `edit/runtime/vulkan/shader/mixer.slang` to the Vulkan kernel build.

1. Implement typed `PassEncoder` operations in `include/edit/runtime/plan_executor.hpp` and the Vulkan owner.
   Each encoder reads the immutable pass, model and bound step. Record to the existing Vulkan command context.
   Validate every input kind, extent, stride and destination. Use the step's assigned storage.
2. Extend `grade_executor.hpp` and `vulkan_primary_grade_pass.cpp` for the pre-mix output.
   Cover pointwise, neighborhood and Local Laplacian endings. Keep histogram and HLS reads at their original stages.
   Include the direct Grade execution entry point. Leave serial last writes intact.
3. Implement contribution, ordered combination and finalization kernels. Use shared AP1 and OkLab helpers.
   Preserve scene alpha. Track nonfinite arithmetic with a per-submission error flag.
   Read it at existing completion before cache or client publication. Report the offending operation.
4. Insert the required buffer and image dependencies. Keep destinations distinct.
   Do not enable in-place accumulation, fusion or recomputation from selector measurements.
   A rewrite requires a proof for these equations, an observation test and measured savings.

Success goes from BoundScene through device recording and completion to the requested scene output.
On error discard incomplete results and release work after device use. Report the original error.
Only the existing device-memory retry in #1301 may repeat the same request.

- `HalfCoverageRestoresHalfTheBalancedFace` checks a visible unchanged foreground over a changed background.
- `AllLayerModesRespectTheirOverlapRules` checks all eight rows, partial overlap, HDR, negative values and tiny weights.
- `NestedMixersKeepBranchSamplesAndSceneAlpha` checks multiple readers, mask edges and a non-unit fourth channel.
- `FailedMixerPublishesNoFrameOrCacheEntry` injects invalid bindings, recording failure and overflow.
  A subsequent independent valid request must succeed.

Run `Test-SceneMixer 5`. Exit when production dispatch passes with Vulkan validation and no test callback.

##### MX5 completion record (2026-12-25)

**Complete** on `feature/scene-mixers` above `21198fc81`. Both entries ran on Vulkan without a test callback.

- `BoundScene` → `GradeExecutor` writes U to its assigned buffer. An inactive adjustment reads
  the Grade input. The serial last write stays intact. Both entries keep curve and HLS reads
  before Mix. `MixerDispatch` → `VulkanMixerSubmission` → four Slang kernels initialize, mix,
  combine and finalize. The ordinary scene carries the reference alpha. Each change carries coverage.
- `RecordKernelDispatch` orders buffer and image access through the command context. Each step
  checks types, storage, extent, packed row size and distinct writes. No in-place accumulation.
- Invalid parameters fail before upload. The first nonfinite operation records its pass index
  in a four-byte word. The final transfer waits for the recording before publication. Exact
  release uses its existing wait before DRT. A full cache hit has no status transfer.
  Failure → `CancelRender` → wait for device use → drop work and unpublished images → report
  the operation and owner. The next request can use the same device.

| VulkanMixer test | Verified behavior |
| --- | --- |
| `HalfCoverageRestoresHalfTheBalancedFace` | Half Mix restores half the original color. Hiding or reversing the foreground reveals the look. |
| `AllLayerModesRespectTheirOverlapRules` | All eight modes follow the overlap equations for signed, neutral and HDR patches down to a foreground weight of 1e-8. |
| `NestedMixersKeepBranchSamplesAndSceneAlpha` | The inner group keeps its mask edge. The outer group counts the prefix once and preserves alpha and the sampled input. |
| `DetailAndLocalToneKeepObservationsBeforeFractionalMix` | Sharpen and Local Laplacian keep the same histogram and HLS sample when Mix changes. |
| `ParallelOrderAndLayerPriorityHoldForThreeOverlappingMasks` | All six orders give identical Parallel pixels. Normal follows the saved order. |
| `ADirectForegroundRestoresTheSplitAndAHiddenPathLeavesTheLook` | A direct input restores the split. A hidden input contributes zero coverage. |
| `FailedMixerPublishesNoFrameOrCacheEntry` | Invalid bindings, invalid parameters, an upload failure and FP32 overflow leave no new image. The next render succeeds. |
| `ExactReleaseCompletesTheMixerBeforeReturningItsWorkSlots` | Exact release frees the work slots. Both allocation policies produce the same display within tolerance. |
| `WarmLayerModeUsesTheCurrentOwnerAndCachedCoverage` | One plan reads both frozen modes, reuses the mask and avoids a status transfer on a display hit. |

Apple M4, macOS 27.0.1 arm64 Debug, Vulkan 1.3.357 via MoltenVK with validation. All commands returned 0.

```bash
source ~/Projects/vulkan_tools/env.sh
required='VulkanPrimaryGradeTest VulkanMaskTest VulkanPipelinePointSampleTest VulkanGradeDetailTest VulkanLocalToneTest VulkanDrtTest'
extra='GpuDagRawInputTest GpuDagGeometryTest GraphImageCacheRetentionTest GpuDagVulkanWorkspaceTest'
for target in $required $extra; do
  cmake --build --preset macos_debug --parallel 4 --target "$target" || exit 1
done
for pattern in '^VulkanPrimaryGradeTest\.VulkanMixer\.' "^(${required// /|})\." "^(${extra// /|})\."; do
  ctest --test-dir build/macos-debug -N -R "$pattern" || exit 1
  ctest --test-dir build/macos-debug -j 1 -R "$pattern" --no-tests=error --output-on-failure || exit 1
done
build/macos-debug/altraw/tests/edit/VulkanPrimaryGradeTest --gtest_filter='VulkanMixer.*'
python3 scripts/check_std_jthread.py && python3 scripts/check_storage_boundary.py
python3 scripts/relicense_headers.py --check
```

The focused 9/9 in 1.30 s are part of the required 132/134 in 15.85 s. Two cost tests were disabled.
Primary Grade passed 31, Mask 41, Point Sample 12, Grade Detail 9, Local Tone 12 and DRT 27.
The extra suites passed 436/444 in 22.22 s. Seven camera cases lacked samples. One grain case
lacked lab data. No test failed in the final run. Maximum absolute errors were 1.1921e-7 for arithmetic and 3.5763e-7
after conversion. The absolute and relative limits stayed at 1e-5 and 1e-4 respectively.

The first test range excluded valid negative AP1 after a saturated blue lightness change.
The revised bound uses the input peak and checks the mode equation. A mismatched owner failed
during invalidation, so the test also injects an upload failure during recording.
Some Homebrew libraries target newer systems than macOS 13.3. No Windows, Linux, QML input,
full suite or client measurements ran. Source, build and tests add 1,123 lines and remove 59.
The new tests have 527 lines. The largest changed runtime file has 614.

### MX6 · Client and resource evidence

Use MX5 through the editor render service, detail requests, committed thumbnails and export.
Extend the existing test suites in `altraw/tests/edit/runtime/` and `altraw/tests/app/`.

1. Render the cool look and skin example. Change only the look. Verify the same skin selection.
   Convert to Normal. Check the unchanged face at full coverage and the blend at 30%.
   Reverse order. Reopen the document and repeat on the same inputs.
2. Check full-frame and 1:1 regions on the same grid. Use the same display transform and sampling coordinates.
   Verify branch previews alongside the final frame. Check the default tone curve.
3. Measure Release with the CG6 24 MP and 45 MP workloads. Use serial and 2, 4 and 8 branches.
   Include Parallel, Normal, Color and a nested group. Run one cold frame, five warm-ups and 30 edits.
   Record median and p95 GPU time, dispatch count, slot count, reserved bytes, peak live bytes,
   temporary allocations and leases. Separate estimates from measurements. Include device and driver.
4. Compare serial behavior at the base revision. Investigate extra serial writes or allocations.
   Check that the schedule consumes completed branches in legal order without retaining every leaf.
   Document any increase caused by a reference, preview or extra output.

Success goes from saved edits through the normal client request and Vulkan completion to the requested sink.
Inject a failed join. Check that no client accepts an incomplete frame, thumbnail or export.
Keep committed history readable. Report the failure through the owning service.

- `CoolLookLeavesSiblingSkinRangeStable` checks the selection, both priorities and undo after conversion.
- `InspectionMatchesItsFullFrameRegion` checks common pixels, boundaries and dimensions.
- `ReopenedMixerReachesThumbnailAndExport` checks saved type, mode, port order and client results.
- `MixerFailureLeavesCommittedOutputsIntact` checks error propagation and resource release.
- Add a proposed Release measurement case `MixerBranchCountsReportPeakStorage` to VulkanPrimaryGradeTest.
  Require nonzero sample counts and agreement between recorded work and the schedule.

Run `Test-SceneMixer 6` and the Release command below. Exit when every client has evidence,
resource counts reconcile and the serial path still uses its original work slots.

##### MX6 completion record (2026-12-25)

**Complete** on macOS arm64, `feature/scene-mixers` above `93250e171`. All four clients
used the production renderer. No change to the product, the saved format or the quality settings.

- The test imports a 512 × 320 scene-linear OpenEXR chart. The two patches vary along both
  axes. The primary Grade uses the default Cl. Digit curve. The branches share its output.
  `PipelineTask::MakeApplyRequest` → `PipelineExecutor::ApplyImage` → Vulkan → the headless
  RGBA16F frame image and an RGBA32F readback. The test checks each publication and its size.
- An indexed graph edit → `PersistHistory` → close and open the project → `AcquireCommittedSnapshot`.
  The scheduler presents the saved state. `ThumbnailService` returns a 256 × 160 image.
  `ExportService` replaces a 512 × 320 16-bit TIFF. Reversing the saved ports changes all
  three RGB channels in the same direction on all clients.
- Five +16 EV Grades per side → Multiply overflows in linear light → the Mixer status check
  rejects the frame before publication. The scheduler, thumbnail callback and export result
  report `Nonfinite arithmetic in LayerMix on mix`. Neither the settled frame nor the detail
  request advances the sink count. The editor holds no work buffers or unpublished images.
  The earlier thumbnail pixels and TIFF bytes survive. The original state presents again.
  The saved head and Multiply mode remain readable after project reopen.

| Case | Evidence |
| --- | --- |
| `CoolLookLeavesSiblingSkinRangeStable` | Change the look from 4000 K to 3000 K. The full R8 selection remains identical. Normal restores the warm patch. A 30% foreground matches a 70% look. Undo and reversed priority recover Parallel's pixels. Repeat after a document round trip. |
| `InspectionMatchesItsFullFrameRegion` | All pixels in nine 256 × 160 regions match the full frame, including the split, corners and outer edges. The render-to-reference transform has unit scale and the requested origin. |
| `SwitchingBranchPreviewsKeepsBothMasksAndTheFinalFrame` | Select A, B and A on a cached display. The two Grade thumbnails and the selected coverage retain 25% and 75% support. The display stays unchanged. |
| `ReopenedMixerReachesThumbnailAndExport` | The saved Normal layer preserves ports z, a in that order. The editor, thumbnail and export respond to a committed reversal. |
| `MixerFailureLeavesCommittedOutputsIntact` | A real shader overflow reaches all clients. No new frame, thumbnail or replacement file appears. Recovery and history checks pass. |
| `MixerBranchCountsReportPeakStorage` | 52 workloads, each with one cold frame, five warm-ups and 30 measured exposure edits. Every measured edit has a positive GPU duration. Dispatches and pooled buffers match the schedule. |

Maximum absolute difference was zero for the equivalent display renders, coverage comparisons
between edits and full-frame crops. The display bound was 1e-4. The preview test allows 1e-5
absolute plus 1e-5 relative for the display and one R8 code for coverage. The chart tests
control the colors and mask boundary. They do not measure skin recognition or judge a portrait.

**Release measurements.** Apple M4, macOS 27.0.1, Vulkan 1.3.357 with validation,
MoltenVK 1.4.2 (driver 0.2.2210). Use the CG6 Direct RGB inputs, default curve and display.
Change primary exposure from +0.10 to +0.45 EV in 0.01 EV steps. Serial adds two Grades
at +0.25 and −0.25 EV. The other cases alternate these corrections at 50% Mix.
Nested puts a Parallel group on the first branch of Normal. Its direct input keeps the
same number of adjusted leaves. The central quarter uses the same pixel grid as the full frame.

Queue timestamps give the median and nearest-rank p95 in ms. Cold time is wall time through
the fence, in ms. Frame readback follows timing. The base rows use the unmodified CG6 test at
`64dd83d74`. The final measurement ran separately from compilation and all other tests.

Each cell gives cold wall time · GPU median / p95. Dispatches show cold region / cold full / warm.

| Workload | 3000 × 2000 | 6000 × 4000 | 4128 × 2752 | 8256 × 5504 | Dispatches |
| --- | ---: | ---: | ---: | ---: | ---: |
| Base serial | 446.9 · 16.88 / 16.93 | 297.1 · 67.17 / 67.51 | 201.7 · 31.95 / 32.34 | 683.6 · 129.48 / 130.26 | 8/7/4 |
| Serial | 221.1 · 16.90 / 17.16 | 180.4 · 67.10 / 67.19 | 184.1 · 31.94 / 32.19 | 349.8 · 131.40 / 135.52 | 8/7/4 |
| Parallel 2 | 140.1 · 33.60 / 33.64 | 307.9 · 138.45 / 140.78 | 293.7 · 65.11 / 65.61 | 1014.9 · 280.20 / 284.12 | 13/12/9 |
| Parallel 4 | 156.9 · 53.19 / 53.61 | 385.4 · 219.37 / 224.34 | 446.0 · 105.42 / 113.91 | 790.5 · 451.02 / 468.71 | 19/18/15 |
| Parallel 8 | 214.5 · 92.77 / 93.63 | 555.3 · 383.68 / 389.71 | 619.9 · 183.29 / 188.50 | 1152.5 · 794.05 / 824.38 | 31/30/27 |
| Normal 2 | 145.8 · 33.59 / 33.65 | 306.7 · 135.91 / 136.01 | 447.5 · 70.41 / 72.14 | 656.3 · 296.40 / 332.93 | 13/12/9 |
| Normal 4 | 172.8 · 53.22 / 53.27 | 387.7 · 217.01 / 224.62 | 317.3 · 107.36 / 109.40 | 761.5 · 454.42 / 459.99 | 19/18/15 |
| Normal 8 | 206.8 · 92.88 / 94.12 | 551.0 · 382.52 / 384.20 | 405.1 · 184.78 / 193.61 | 1100.7 · 781.32 / 812.52 | 31/30/27 |
| Color 2 | 146.8 · 34.60 / 34.63 | 307.6 · 139.81 / 142.42 | 268.3 · 74.53 / 77.29 | 605.4 · 300.89 / 347.91 | 13/12/9 |
| Color 4 | 167.8 · 56.11 / 57.13 | 397.8 · 228.60 / 230.50 | 405.2 · 120.47 / 126.03 | 823.1 · 497.45 / 535.31 | 19/18/15 |
| Color 8 | 217.9 · 100.17 / 101.11 | 594.3 · 416.20 / 423.36 | 595.6 · 213.19 / 219.45 | 1178.5 · 892.89 / 919.03 | 31/30/27 |
| Nested 2 | 139.9 · 37.67 / 39.33 | 312.5 · 153.50 / 155.60 | 345.8 · 81.42 / 83.79 | 672.5 · 333.63 / 338.36 | 15/14/11 |
| Nested 4 | 168.0 · 57.44 / 58.42 | 411.7 · 239.92 / 242.72 | 347.3 · 118.04 / 120.50 | 795.9 · 496.24 / 529.60 | 21/20/17 |
| Nested 8 | 215.0 · 97.07 / 97.26 | 569.2 · 395.69 / 398.10 | 525.6 · 194.36 / 197.66 | 1213.7 · 821.91 / 825.95 | 33/32/29 |

**Resource accounting.** The table uses bytes. The warm schedule includes the display
image in its reservation. The peak live value counts the Develop lease during its lifetime.
The pool columns count actual scene buffers and exclude textures. Backend peak counts
live allocations of the rendering backend. Texture leases include cached sources at their
own resolution. They overlap the backend peak and must not be added to it.

The rows for 2, 4 and 8 apply to all modes with that number of leaves. Separate rows show
the nested exception. Warm reservation and peak live bytes were equal on each grid.

| Grid | Leaves | Pool slots | Pool bytes | Warm reserved / peak live | Backend peak | Cumulative device allocation | Texture leases |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 3000 × 2000 | Serial | 2 | 192,000,000 | 288,000,000 | 965,150,864 | 1,877,500,160 | 672,000,000 |
| 3000 × 2000 | 2 | 6 | 576,000,000 | 672,000,000 | 1,349,150,868 | 2,347,262,208 | 672,000,000 |
| 3000 × 2000 | 4 | 6 | 576,000,000 | 672,000,000 | 1,349,158,364 | 2,347,262,208 | 672,000,000 |
| 3000 × 2000 | 8 | 6 | 576,000,000 | 672,000,000 | 1,349,173,356 | 2,347,262,208 | 672,000,000 |
| 6000 × 4000 | Serial | 2 | 768,000,000 | 1,152,000,000 | 2,308,118,672 | 3,076,923,648 | 1,152,000,000 |
| 6000 × 4000 | 2 | 6 | 2,304,000,000 | 2,688,000,000 | 3,844,118,676 | 4,612,923,648 | 1,152,000,000 |
| 6000 × 4000 | 4 | 6 | 2,304,000,000 | 2,688,000,000 | 3,844,126,172 | 4,612,923,648 | 1,152,000,000 |
| 6000 × 4000 | 8 | 6 | 2,304,000,000 | 2,688,000,000 | 3,844,141,164 | 4,612,923,648 | 1,152,000,000 |
| 6000 × 4000 | Nested 2 | 7 | 2,688,000,000 | 2,688,000,000 | 4,228,118,676 | 4,996,923,648 | 1,152,000,000 |
| 4128 × 2752 | Serial | 2 | 363,528,192 | 545,292,288 | 1,817,663,632 | 3,272,409,344 | 1,272,348,672 |
| 4128 × 2752 | 2 | 6 | 1,090,584,576 | 1,272,348,672 | 2,544,720,020 | 3,999,465,728 | 1,272,348,672 |
| 4128 × 2752 | 4 | 6 | 1,090,584,576 | 1,272,348,672 | 2,544,727,516 | 3,999,465,728 | 1,272,348,672 |
| 4128 × 2752 | 8 | 6 | 1,090,584,576 | 1,272,348,672 | 2,544,742,508 | 3,999,465,728 | 1,272,348,672 |
| 8256 × 5504 | Serial | 2 | 1,454,112,768 | 2,181,169,152 | 4,362,360,976 | 5,817,106,688 | 2,181,169,152 |
| 8256 × 5504 | 2 | 6 | 4,362,338,304 | 5,089,394,688 | 7,270,586,516 | 8,725,332,224 | 2,181,169,152 |
| 8256 × 5504 | 4 | 6 | 4,362,338,304 | 5,089,394,688 | 7,270,594,012 | 8,725,332,224 | 2,181,169,152 |
| 8256 × 5504 | 8 | 6 | 4,362,338,304 | 5,089,394,688 | 7,270,609,004 | 8,725,332,224 | 2,181,169,152 |
| 8256 × 5504 | Nested 2 | 7 | 5,089,394,688 | 5,089,394,688 | 7,997,642,900 | 9,452,388,608 | 2,181,169,152 |

- The serial case still records four warm dispatches and uses two scene buffers. On the same
  four grids, the base and the branch have identical dispatch counts, work bytes, backend
  peaks, cumulative allocation bytes and leased texture bytes. Full-frame serial medians
  changed from 67.17 to 67.10 ms and from 129.48 to 131.40 ms. These single runs do not
  establish a speed change. At 45 MP, eight leaves take 781–893 ms per full frame at the
  median. Buffer reuse limits storage. Each added adjustment still processes the full grid.
- At N leaves the flat groups record 3N + 3 warm dispatches. Each new leaf adds an adjustment,
  a Grade mix and a reduction. The nested group adds a direct contribution and one reduction.
  One cold full frame adds three dispatches. A cold region adds four. Each warm frame has
  one Develop cache hit. The test compares actual dispatches with the bound steps.
- The common input, the adjustment, the scene and contribution writes, and the reduction
  use six warm buffers. At most two leaf contributions are live at once in a flat group.
  The nested case has at most one live leaf contribution. A group can consume its first
  input before all the other branches finish. Increasing from four to eight keeps the same pool.
- The two-input nested full frame binds seven cold buffers and six warm ones. This workload adds a direct input
  and an inner reduction. The pool retains the seventh allocation. The test
  checks cold members, final members, allocation count and bytes against both schedules.
  The two-input nested region and the wider groups bind six in both recordings.
- Across 1,560 measured edits the Vulkan counters show zero new buffers, images or device
  memory allocations. Peak transient slab capacity is zero. The counters cover GPU resources.
  They exclude host memory. Branch previews run in a separate small test. They add two R8 tiles
  and a selected coverage target. The timing cases request only the final display.

**Commands and results.** Run from the Mac checkout. Use one build and one GPU test at a time.

```bash
source ~/Projects/vulkan_tools/env.sh
# Before editing the clean branch, measure its base in the same build tree.
git switch --detach 64dd83d74
cmake --preset macos_release -DALCEDO_BUILD_TESTS=ON -DALCEDO_ENABLE_VULKAN=ON
cmake --build --preset macos_release --parallel 4 --target VulkanPrimaryGradeTest
build/macos-release/altraw/tests/edit/VulkanPrimaryGradeTest --gtest_also_run_disabled_tests --gtest_filter='SerialSceneCost.*'
git switch feature/scene-mixers

targets='ExecutorSnapshotRenderTest VulkanPrimaryGradeTest VulkanGradeDetailTest VulkanExportTest ThumbnailCommittedRenderTest ExportServiceTest'
for target in $targets; do
  cmake --build --preset macos_debug --parallel 4 --target "$target" || exit 1
done
focus='^(ExecutorSnapshotRenderTest\.(MixerClients|CommittedMixer)\.|VulkanPrimaryGradeTest\.VulkanMixer\.SwitchingBranchPreviews)'
for pattern in "$focus" "^(${targets// /|})\."; do
  ctest --test-dir build/macos-debug -N -R "$pattern" || exit 1
  ctest --test-dir build/macos-debug -j 1 -R "$pattern" --no-tests=error --output-on-failure || exit 1
done

# In a fresh shell
source ~/Projects/vulkan_tools/env.sh
cmake --build --preset macos_release --parallel 4 --target VulkanPrimaryGradeTest
pattern='^VulkanPrimaryGradeTest\..*MixerBranchCountsReportPeakStorage$'
ctest --test-dir build/macos-release -N -R "$pattern"
ctest --test-dir build/macos-release -j 1 -R "$pattern" --no-tests=error -V
ctest --test-dir build/macos-debug -j 1 -R '^VulkanPrimaryGradeTest\.' --no-tests=error --output-on-failure
python3 scripts/check_std_jthread.py && python3 scripts/check_storage_boundary.py
python3 scripts/relicense_headers.py --check
```

All final commands returned 0. The base passed 1/1 in 12.49 s. Release passed 1/1 in
453.52 s. The five new Debug cases passed in 2.27 s. They are part of the six suites
below. Debug discovered 94 cases and passed 88 in 61.08 s. Zero failed. The Release
measurement skipped in Debug. Five cases were disabled.

| Debug target | Passed | Skipped | Disabled |
| --- | ---: | ---: | ---: |
| VulkanPrimaryGradeTest | 32 | 1 | 2 |
| VulkanGradeDetailTest | 9 | 0 | 0 |
| VulkanExportTest | 10 | 0 | 0 |
| ExecutorSnapshotRenderTest | 13 | 0 | 0 |
| ThumbnailCommittedRenderTest | 13 | 0 | 0 |
| ExportServiceTest | 11 | 0 | 3 |

After adding the cold member check, Debug Primary Grade again passed 32 of 35 in 5.35 s
with one skip and two disabled cases. The disabled cases measure the two CG6 workloads
or export HDR JPEG, a batch and files for manual inspection. The Mac used DNG, NEF, ARW
and RAF samples for the existing suites. The new cases generate their own inputs.

**Corrections during verification.** The original editor target could not find
`vma/vk_mem_alloc.h`. Linking the Vulkan pass target supplies its include path.
The new test project must save its metadata before the first Mixer commit. The chart uses the
minimum accepted chroma of 0.015. A settled render releases the mask after presentation.
The selection test reads the Interactive frame, which retains the mask. The scheduler
tests still require settled and detail frames. The first resource check counted only the
warm schedule and rejected the extra cold buffer. The revised check accounts for both.
The first complete run took 489.49 s and overlapped a Debug build. The tables use the
isolated repeat. Some Homebrew libraries target systems newer than the 13.3 deployment target.

The new client and cost tests have 488 and 123 lines. The Vulkan Mixer tests have 580
lines and the cost helper has 151. The edit and app CMake lists have 884 and 1,290 lines.
They register sources and dependencies only. The roadmap keeps one record per step.
No Windows, Linux, QML input, full suite or manual portrait review ran. The editor controls
and accessibility checks belong to #1737.

## Planning checks

At 64dd83d74, a separate NumPy calculation checked 100,000 FP32 scalar cases.
It used random values in [0, 1] and included zero, full, half and 1e-8 weights.
The serial recurrence, Normal simplification, nested reference change and reversal of two
Parallel inputs each had a maximum absolute difference of 1.20e-7 or less.
The calculation also checked the three MX3 example results. It did not execute a shader,
measure a portrait or establish the behavior of another editor.

## Verification

Run from the repository root in PowerShell. Use `win_debug` and `win_release` with
`ALCEDO_BUILD_TESTS=ON` and `ALCEDO_ENABLE_VULKAN=ON`. Configure through
`cmd /c scripts\msvc_env.cmd --preset win_debug -DALCEDO_BUILD_TESTS=ON -DALCEDO_ENABLE_VULKAN=ON`
when necessary. Substitute `win_release` for measurements. Build one target at a time.

```powershell
function Test-SceneMixer([ValidateRange(1,6)][int]$Step) {
    $groups = @{
        1 = 'GpuDagModelGraphTest PipelineDocumentCheckpointTest PipelineEditBatchTest'
        2 = 'PipelineEditBatchTest PipelineGraphTopologyDeltaTest PipelineHistoryApplierTest EditorMiniGitJournalRecoveryTest EditorPipelineCommandServiceTest EditorNodeGraphProjectionTest DocumentTransferTest PresetFileTest'
        3 = 'GpuDagModelGraphTest GpuDagRawInputTest'
        4 = 'GpuDagRawInputTest GpuDagGeometryTest GraphImageCacheRetentionTest GpuDagVulkanWorkspaceTest'
        5 = 'VulkanPrimaryGradeTest VulkanMaskTest VulkanPipelinePointSampleTest VulkanGradeDetailTest VulkanLocalToneTest VulkanDrtTest'
        6 = 'VulkanPrimaryGradeTest VulkanGradeDetailTest VulkanExportTest ExecutorSnapshotRenderTest ThumbnailCommittedRenderTest ExportServiceTest'
    }
    $targets = $groups[$Step].Split(' ')
    foreach ($target in $targets) {
        cmd /c scripts\msvc_env.cmd --build --preset win_debug --parallel 4 --target $target
        if ($LASTEXITCODE) { throw "Build failed for $target" }
    }
    $env:PATH = "$PWD/build/debug/vcpkg_installed/x64-windows/debug/bin;$env:PATH"
    $pattern = '^(' + ($targets -join '|') + ')\.'
    ctest --test-dir build/debug -N -R $pattern
    if ($LASTEXITCODE) { throw 'Discovery failed' }
    ctest --test-dir build/debug -j 1 -R $pattern --no-tests=error --output-on-failure
    if ($LASTEXITCODE) { throw 'Mixer tests failed' }
}
```

Check the discovery list for every expected case. Run MX6 measurements in a fresh shell.

```powershell
cmd /c scripts\msvc_env.cmd --build --preset win_release --parallel 4 --target VulkanPrimaryGradeTest
if ($LASTEXITCODE) { throw 'Release build failed' }
$env:PATH = "$PWD/build/release/vcpkg_installed/x64-windows/bin;$env:PATH"
$pattern = '^VulkanPrimaryGradeTest\..*MixerBranchCountsReportPeakStorage$'
ctest --test-dir build/release -N -R $pattern
if ($LASTEXITCODE) { throw 'Release discovery failed' }
ctest --test-dir build/release -j 1 -R $pattern --no-tests=error --output-on-failure -V
if ($LASTEXITCODE) { throw 'Release measurement failed' }
```

Use analytic examples for host tests. Vulkan tests check size, finite values, ranges and invariants.
Compare live Vulkan renders of equivalent operations. Never compare against stored pixels or another backend.
Use absolute plus relative tolerances of 1e-5 each in code space for simple arithmetic.
Use 1e-4 each after color conversion. Report maximum errors and explain deviations.
Test zero, fractional and full coverage. Check permutations of three overlapping masks,
an unchanged branch, equal and opposite corrections, a nested group and a second reader.
Check Vulkan on Windows. Record Linux Vulkan and macOS MoltenVK separately when available.
Leave QML input and accessibility verification to #1737. Do not run the full suite.

For each completion record, enter date, revision, branch, changed owners, decisions and omissions.
Include successful and failed call paths, commands, exit codes and discovered, passed, failed,
skipped and disabled counts. Keep manual checks separate. Record timings, bytes, defects and
unavailable platforms. Summarize evidence here before removing temporary files from
`build/tmp/scene_mixers/`. Keep failures visible with their resolution.
