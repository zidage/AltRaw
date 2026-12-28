<!-- Copyright 2026 Yurun Zi -->
<!-- SPDX-License-Identifier: Apache-2.0 -->

# Compile branched scene graphs and reuse Vulkan work images

Planned on 2026-12-25. Source audit at [61b59ba48](https://github.com/zidage/AltRaw/commit/61b59ba48).
[Plan 1 of 3, #1724](https://github.com/zidage/AltRaw/issues/1724) owns all six implementation commits.
Use one branch and one pull request for this work. Keep each commit buildable.
[PR #1738](https://github.com/zidage/AltRaw/pull/1738) has completed CG1–CG6.
Record evidence below. Keep the issue open until the implementation passes the acceptance checks.

## Decisions and scope

A colorist can correct skin and eyes independently from the same balanced image.
Each branch reads the specified producer, even when another branch runs first.
Use one deterministic schedule on the existing Vulkan queue.
Keep the same precision, render resolution, sampling coordinates and output transform.
The same execution path must serve a single chain, a split, a join and nested branches.

- Extend [NM1](node_mask_editor/phase_nm1_pipeline_document_editing_plan.md) for document operations.
- Implement the graph and resource work from [NM2 section 5](node_mask_editor/phase_nm2_multi_grade_runtime_plan.md#5-extension-boundary-for-parallel-nodes).
- Extend [detail inspection](node_detail_and_inspection_plan.md) for region requests on branches.
- Keep the [Vulkan backend](vulkan_only_backend_plan.md) and its existing error policy.
- [Plan 2, #1736](https://github.com/zidage/AltRaw/issues/1736) owns Parallel and Layer Mixer models, math, codecs and shaders.
  It must define coverage, neutral inputs, color space and reduction order. A Mixer owns no mask.
- [Plan 3, #1737](https://github.com/zidage/AltRaw/issues/1737) owns Nodes, Layers and the contextual Mixer card.
  It consumes the same document. Canvas positions never select a producer or a layer priority.

CG1–CG6 deliver the graph infrastructure and real Vulkan branch execution.
Use a test node with typed inputs to exercise a join before #1736.
Keep it out of the product registry, saved projects and menus.
Do not give an unknown Mixer a default operation. Reject unsupported node types explicitly.
No new queue, worker, device backend, persistent render plan or project format is necessary here.

## What the source does now

Paths below start at `altraw/src/`. Headers start at `include/` there.
The file names in this table exist at the audited revision.

| Owner | Current behavior and limitation |
| --- | --- |
| [PipelineGraph](../../../../altraw/src/edit/graph/pipeline_graph.cpp) | GraphEdge identifies both ports. TopologicalOrder checks validity first. ValidateImageBackbone requires a single scene path. Detached Grades have no edges. |
| [PipelineDocument](../../../../altraw/src/edit/graph/pipeline_document.cpp) | JSON stores nodes and endpoint pairs. PrimaryGrade can search the backbone. Freeze shares nodes until a write. |
| [Document history](../../../../altraw/src/app/pipeline_document_history.cpp) | Edits use indexed topology changes. Some operations assume a single successor. Checkpoints validate the graph. |
| [GraphCompiler](../../../../altraw/src/edit/runtime/graph_compiler.cpp) | CompileStatic carries one scene through visible Grades. BindFrameGeometry sums neighborhood radii across Grades. |
| [ExecutionPlan](../../../../altraw/src/include/edit/runtime/execution_plan.hpp) | Pass inputs have ports and typed values. SceneInputForDrt infers the last Grade. RemainingValueConsumers counts reads. |
| [PlanExecutor](../../../../altraw/src/include/edit/runtime/plan_executor.hpp) | One loop supplies the previous scene to mask ranges and Grades. Some release paths free Develop after the first work write. |
| [GradeExecutor](../../../../altraw/src/include/edit/runtime/grade_executor.hpp) | DestinationWorkMember selects the peer. Two readers of the same input would write the same destination. A zero Mix can return the input. |
| [VulkanSceneView](../../../../altraw/src/include/edit/runtime/vulkan/vulkan_scene_view.hpp) | Cached RGBA32F images and row-major work buffers use different bindings. A mask uses R8. |
| [Result keys](../../../../altraw/src/edit/runtime/result_content_key.cpp) and [invalidation](../../../../altraw/src/edit/runtime/runtime_invalidation.cpp) | Some keys follow one running scene. Invalidation already reads pass edges and adds special dependencies. |
| [Branch tests](../../../../altraw/tests/edit/runtime/branch_join_plan_test.cpp) | A hand-built plan uses a DRT pass as a join. It checks counts and hashes. It does not dispatch the branches. |

The Grade chain carries ACEScc AP1. The display path can decode it to linear AP1.
Do not reinterpret a scene value as linear RGB because it uses floats.
The Grade can apply its mask and Mix in its last write. Preserve this fact through lowering.

## Ownership and design

Keep PipelineDocument as the only editable graph. Keep ExecutionPlan as the compiled representation.
A graph value identifies a producer and output port. A slot identifies reusable storage during one render.
A pass reads named values and defines results. A dispatch is a device command inside a pass.
A dependency orders operations. A port defines their meaning.

```text
PipelineDocument.Freeze
  -> GraphCompiler.CompileStatic -> typed passes and root bindings -> static plan cache
  -> BindFrameGeometry -> required reads and active aliases -> schedule -> slot assignments
  -> PlanExecutor -> workspace leases -> Vulkan encoders -> display or export
```

### Module boundaries

Use GraphCompiler as a facade. Compose small algorithms with explicit inputs.
Keep model validation, operation selection, scheduling and resource management in separate translation units.
The following names are proposals. Use public headers under `altraw/src/include/` only for cross-module use.
Register sources in [edit CMake](../../../../altraw/src/edit/CMakeLists.txt).
Use EditGraph, EditRuntime and EditRuntimeVulkan in that dependency order.

| Proposed module under edit/ | Operation and result | Limits and failure |
| --- | --- | --- |
| `graph/scene_topology.cpp` | ValidateSceneTopology(const PipelineGraph&) returns graph diagnostics. VisitSceneInputs visits edges in declared port order. | Read the owner directly. Report the node and port. Keep temporary adjacency indices local. |
| `runtime/compiler/scene_lowering.cpp` | LowerScene(const PipelineDocument&, ExecutionPlan&) appends typed passes and records the actual DRT input. | Write only the plan under construction. Reject an unsupported operation before publication. |
| `runtime/compiler/grade_lowering.cpp` | Move Grade and mask lowering here. Consume a resolved scene value and the Grade model. | Preserve current stage ordering. Keep algorithm selection with the adjustment catalog. |
| `runtime/compiler/region_requirements.cpp` | ResolveRegion(plan, request, document) computes margins and alignment from output to input. | Read current parameters. Reject overflow and invalid extents. |
| `runtime/compiler/pass_schedule.cpp` | SchedulePasses(pass span, required roots, costs) returns indices in legal order. | Own ready counts for this invocation. Report blocked inputs on failure. |
| `runtime/compiler/value_lifetime.cpp` | AnalyzeUses(schedule, bindings) returns intervals for distinct storage owners. | Collect alias reads before release. Reject unbound reads. |
| `runtime/compiler/work_slot_allocator.cpp` | AssignSlots(intervals, access rules) returns slot indices and compatible resource descriptions. | No GPU allocation. Reject conflicting writes and byte overflow. |
| `runtime/scene_work_image_pool.hpp` | BasicRenderWorkspace owns the work pool. Acquire and release compatible slots for a frame. | Only the workspace owns allocations. Respect completion and outstanding leases. |
| `runtime/vulkan/vulkan_scene_schedule.cpp` | Encode the bound scene steps with existing Grade, mask and display encoders. | Stop on the first encoding error. Report the pass and resource. |

Use a small dispatch table or functions per operation family for lowering.
Each family declares required reads, outputs, access restrictions and scratch estimates.
A scheduler consumes those facts. It must never switch on portrait tools or blend modes.
The encoder validates the actual resource class. It must never infer a peer from a predecessor.
Keep each method subject to the existing module boundaries. Avoid a class hierarchy per adjustment.

Store operation parameters in their existing models.
Reference compiled Grade details by index or owner ID from the pass.
Keep one authoritative list of dependencies in the pass bindings.
Do not build a second mutable graph, a duplicate parameter list or another schedule on the GPU.
Use frame-local indices for request-dependent reads, bindings and storage assignments.
Discard them after the frame. Keep cached static passes immutable.
A failed compile leaves the previous published plan intact. Never render the failed request with it.

## Document model

Use a directed acyclic graph (DAG) of typed ports.
Keep the existing node, edge, mask and adjustment identities.
The node declares its ports. Each edge binds an output to one input.
Allow many readers per output. Allow one producer per required input and at most one per optional input.
Enforce a single Develop and DRT. Require each connected scene node to lie on a path between them.
Retain fully detached Color Grades for editing. Reject partially connected islands and cycles anywhere.

1. Resolve a node by NodeId. Resolve a connector by PortId within its node.
2. Visit ordered inputs by their declaration. Never infer priority from insertion order, labels or coordinates.
3. Preserve port identity across a reorder. An ordered node owns its order independently of edge storage.
4. Preserve the default Grade ID and name counter. Resolve the named primary Grade first.
   For an unnamed choice, use stable upstream traversal from the DRT and skip detached nodes.
5. Resolve a disabled unary Grade to its incoming value for ordinary serial reads.
   Keep branch participation separate from pixel identity. A visible unchanged layer can still cover a lower layer.
6. Keep a range selection bound to its owning Grade input. Keep coverage separate from color when a consumer requires it.
   Represent a required coverage read with a typed pass input. Apply fractional coverage exactly once.
   Reject a consumer that requests unavailable coverage or a different scene encoding.

Keep [document format 7](../../../../altraw/src/include/edit/history/pipeline_history_format.hpp).
Preserve the current JSON fields and the ordered node and edge arrays.
For example, an existing edge remains `{"from":["grade.primary","image"],"to":["drt","image"]}`.
Never serialize schedule order, physical slots, workspace addresses, cost hints or cache keys.
Maintain existing project, checkpoint and transfer identifiers. Leave old serial files unchanged on read.
A future node with ordered inputs must encode their identities and order in its own model.
Plan 2 must check older readers and approve any new persisted format before it writes new node payloads.
Reject unknown versions, types and missing required fields before mutating live state.

## Compilation and memory rules

### Required work

Validate the whole document before removing unused work.
Start from the display or export request. Include selected histograms, point samples, mask probes and requested thumbnails as extra roots.
Walk input bindings backwards. A root inside a Grade also keeps the required intermediate stage.
Retain incidental writes only when the request requires them.
Use the same bindings for scheduling, content keys and invalidation.
Keep a structural key for topology, ordered ports, source layout and capabilities.
Keep parameter values and viewport changes out of that key.
Recompute the affected frame decisions when a radius, Mix, observable output or cache binding changes.

Compute a result key from the actual input keys, their semantic port identities, the operation and its parameters.
For ordered inputs include the declared priority. A permutation of the edge container changes nothing.
Use the existing HashBoundInputs helper for port associations. Hash declared order separately when necessary.
A scheduler permutation must leave every key unchanged.
A valid key permits reuse only if a compatible result still has storage and a valid lease.
Turn each confirmed cache hit into a bound read. Prune producers only if no other root needs them.
Hold the lease through the last reader. Never assume a previous frame still owns a work slot.

### Scheduling

Use a ready set with one outstanding count per unsatisfied input edge.
Count repeated reads through distinct ports correctly.
Keep semantic ordering as an explicit dependency where the operation requires it.
Use a fixed reduction order for floating-point accumulation.
A scheduler may change when a layer runs. It must preserve which layer covers another.

1. Compute the live bytes before each candidate. Include retained inputs and in-progress accumulators.
2. Estimate its additional output bytes and simultaneous scratch. Do not subtract dying inputs before the read.
3. Prefer the lowest predicted peak including this step. Then prefer the lowest live bytes after the step.
4. Prefer finishing an active branch on a tie. Use stable node ID, port ID and local pass order last.
5. Release the inputs with no remaining reader. Update all newly ready consumers.
6. Fail compilation if required passes remain and no pass is ready.

For independent tree branches, evaluate a Sethi–Ullman ordering as an additional candidate.
Compute peak subtree demand and retained result size. Try larger excess demand first.
Count a shared producer once. Do not sum independent tree estimates across a shared subgraph.
Compare the predicted peaks of legal schedules with the same cost function. Keep ties deterministic.
This heuristic gives no global minimum for a general DAG.
Keep the search bounded. Exhaustive order enumeration belongs only in small tests.
If a scratch estimate is unavailable, report it as unknown. Never rank it as zero.

### Allocation by linear scan

For each materialized value, compute an inclusive interval from its first write through its last read.
A positional read includes diagnostics, mask ranges and export consumers.
Extend the interval for an externally held result. Reserve imported and cached resources outside the writable free list.
Unify actual aliases before counting last uses. When a Grade returns its input, keep all readers of either name.
Represent repeated writes as distinct logical definitions or as private steps inside one encoder.
Never overwrite a value that a later branch can still observe.

1. Partition resources by kind, format, extent, usage, alignment and compatible access requirements.
2. Scan definitions by scheduled position. Expire an interval only if its last read precedes this write.
3. Reuse a compatible free slot in stable index order. Allocate a new slot when none is available.
4. Allow equal endpoints only for a declared in-place input whose last reader runs now.
5. Validate every read and write against the assignments before command recording.
6. Keep a device dependency across reuse. Wait for actual completion before returning memory outside the recording.

For fixed order, identical slots and distinct outputs, peak interval overlap is the minimum slot count.
The scan attains it because it adds a slot only when all compatible slots remain live.
Pinned resources, unequal sizes and destructive writes change these assumptions.
Do not promise the same optimum across those cases.

Report logical live bytes, reserved slot capacity, leases and simultaneous scratch separately.
Compute peak demand over time. Do not add maxima from disjoint stages.
Use checked byte arithmetic and include alignment. Record actual device allocation separately from estimated demand.
A memory shortage follows the existing single out-of-device-memory retry in #1301.
Do not change resolution, precision, algorithm or backend. Propagate a second failure.

### Worked example

```text
      +-- A1 --> A2 --+
X ----+-- B ----------+--> M --> DRT
      +-- C ----------+
```

X is the shared Grade output. A2 is the base. B and C are foregrounds in that order.
This example counts equal full-size scene slots from X through M.
It excludes Develop, display, masks, private scratch and cross-frame leases.
Assume each Grade needs a distinct destination.
The following schedule requires a pointwise join that can replace its last-use accumulator.

| Step | Read | Write | Slot 0 | Slot 1 | Slot 2 |
| --- | --- | --- | --- | --- | --- |
| X | external | 0 | X | free | free |
| A1 | X | 1 | X | A1 | free |
| A2 | A1 | 2 | X | free | A2 |
| B | X | 1 | X | B | A2 |
| M1 | A2, B | 2 | X | free | M1 |
| C | X | 1 | free | C | M1 |
| M2 | M1, C | 2 | free | free | M2 |

The table shows contents after each step. A distinct three-input join needs four simultaneous slots.
Two distinct binary outputs still need four at M1 because C needs X.
A legal in-place accumulator needs three. Fusing each foreground write with composition can also use three.
The proof applies only to this fixture. At 45 million pixels, one RGBA32F slot uses 720,000,000 bytes.
Saving a slot avoids about 687 MiB of working capacity. This is arithmetic, not a device measurement.
The allocator must derive the count for each graph.

## Optimization decisions

Require dependency pruning, alias accounting, deterministic scheduling and linear scan.
Keep existing Grade fusion. Treat the following additional rewrites as hypotheses.
CG6 must record a decision for every row. Ship a rewrite only with a demonstrated legal domain and benefit.
Keep a single compiler and executor. A rejected optimization leaves the original operations in the same plan.

| Candidate | Required proof and transformation | Counterexample or limit | Measure |
| --- | --- | --- | --- |
| Identity removal | Route an unchanged unary result to its source. Preserve observed intermediate reads and all alias users. | A visible identity layer can cover another input. A disabled layer can have zero contribution. | Copies, dispatches, lifetime extension |
| Early accumulation | Require a declared, ordered reduction with an exact initial value and finalization rule. Consume each finished branch at its legal position. | Pairwise averages change weights. A later consumer may still require the individual result. Reserve actual Mixer math for #1736. | Peak live bytes by branch count |
| In-place reuse | Require one writer per pixel, same coordinates, last use of the whole alias set and explicit encoder support. Read before writing. | A neighborhood read, retained lease, probe or later reader forbids reuse. Check Vulkan alias and visibility rules. | Slots and validation messages |
| Cross-Grade fusion | Compose compatible pointwise command ranges in order. Preserve each original input, mask, Mix, encoding and rounding requirement. | Stop at a required intermediate, neighborhood read, incompatible LUT binding or unrepresentable selection. | Dispatches, bytes, GPU time, shader register pressure when available |
| Fuse branch write and join | Feed the pointwise result directly into the specified reduction step. Preserve each coverage application exactly once. | Never discard an independently observed branch. Never approximate a blend to make it associative. | Output writes and read traffic |
| Common subexpressions | Share only pure operations with identical semantic inputs, parameters, grid, encoding and resources. Retain distinct observation identities. | A hash match alone proves nothing. Unstable external resources and coordinate-dependent differences invalidate sharing. | Saved work versus extra lifetime |
| Rematerialization | Model repeating cheap, deterministic pointwise work when it removes a long-lived result. Account for newly retained inputs. | Exclude expensive reconstruction, nonrepeatable reads and side effects. Never use it to hide allocation failure. | Peak reduction versus added GPU time |
| Cache retention | Compare reuse of an expensive unchanged branch with ordinary frame-local reuse. Charge the full lease and eviction cost. | Retaining every Grade defeats the allocation plan. A matching key alone supplies no pixels. | Cold and warm drag latency, hits and resident bytes |

Do not add host spills or GPU queue concurrency to this plan.
Report theoretical image traffic as an estimate. A fused dispatch can increase register pressure and reduce occupancy.
Test candidate schedules on a chain, a wide split, nested splits and a shared expensive ancestor.
A candidate that changes operator semantics fails, regardless of the speed improvement.

## Six commits in one pull request

Estimates count all changed lines, including tests, documentation and build registration.
The implementation estimates total 5,950–8,650 lines. Reserve space for corrections within the 10,000-line PR limit.
Check the cumulative diff before each commit. Keep each commit below 2,000 changed lines.
Keep these six review units together. Do not create per-commit branches or issues.
Reread AGENTS.md, applicable local instructions and implementation skills before starting.
Recheck the source revision, build targets and any changed ownership rules.

| Commit | Result | Boundary | Requires | Lines | Status |
| --- | --- | --- | --- | ---: | --- |
| [CG1](#cg1-document-and-history) | Preserve typed connections through edits, history and transfer | One reversible edit | Audited main | 1,150–1,600 | Complete |
| [CG2](#cg2-pass-compilation) | Compile required outputs from actual ports and validate the resulting passes | Typed plan only | CG1 | 900–1,300 | Complete |
| [CG3](#cg3-frame-dependencies) | Derive cache identity, invalidation and region requests from actual inputs | Per-frame inputs | CG2 | 750–1,150 | Complete |
| [CG4](#cg4-scheduling-and-allocation) | Schedule ready passes and assign compatible slots by live interval | Device-independent planning | CG3 | 1,100–1,550 | Complete |
| [CG5](#cg5-vulkan-execution) | Bind the work pool and execute the schedule on one queue | One resource owner | CG4 | 1,200–1,700 | Complete |
| [CG6](#cg6-optimization-and-evidence) | Evaluate candidate rewrites and verify real render clients | Client evidence | CG5 | 850–1,350 | Complete |

Each commit uses the [verification commands](#verification-commands) with its listed targets.
The next commit requires the previous exit evidence.
Test names below describe proposed cases unless the audit identifies an existing test.

### CG1 Document and history

Preserve typed connections through edits, history and transfer. Estimate 1,150–1,600 lines.

1. Add the typed traversal and diagnostics in the proposed scene topology module.
   Separate basic port and cycle checks from product reachability. Avoid recursion between Validate and TopologicalOrder.
2. Use these checks in pipeline_graph.cpp, pipeline_document.cpp and pipeline_graph_commands.cpp.
   Keep unary commands explicit about the affected edge. Reject ambiguous moves before the first mutation.
3. Use the existing topology delta and MakeEditNodeGraphBatch in app/pipeline_document_history.cpp.
   Restore the original indices, default Grade, connections and selection on failure.
   Keep Freeze and copy-on-write ownership. Check edit/history/pipeline_document_checkpoint.cpp on reload.
4. Audit all uses of ImageBackboneNodeIds and ColorGradesOnImageBackbone.
   Cover app/pipeline_root_state.cpp, sleeve_service.cpp, editor_pipeline_command_service.cpp and editor_node_graph_projection.cpp.
   Also inspect automation/commands/node_commands.cpp under ui/alcedo_main.
   Separate operations on all connected nodes from operations on a specified path.
5. Preserve endpoint mappings in document_transfer_planner.cpp, adjustment_transfer_catalog.cpp and adjustment_transfer_package_builder.cpp under app/.
   Remap IDs once per paste. Reject incomplete branch transfers before writing assets.
   Keep existing serial transfers and preset reads. Do not flatten a branch into a list of edits.

**Success.** Command → validate affected edges → apply one delta → publish history → reopen the same connections.
**Failure.** Inject a failure after each mutation step → invert the applied changes → keep the original history head.

**Tests.** Add `SharedOutputAcceptsDistinctReaders` and `InvalidPortLeavesGraphUnchanged` to GpuDagModelGraphTest.
Test a cycle, a disconnected island, duplicate input, unknown type and detached Grade.
Use a test-only join for topology tests. Exercise the real codec on supported serial and detached documents.
Add `UndoRestoresEndpointOrder` and `IncompleteTransferLeavesDestinationUnchanged` to the history and transfer suites.
Verify redo, frozen reads, checkpoint identity, default Grade and no extra history rows.

**Build and run** with `Test-SceneGraphCommit 1` below.

- [x] Reopen and undo preserve identities, port associations and supported files.

**CG1 completion record — 2026-12-25**

Commit `feat(scene-graph): Preserve typed connections across edits and history`
on `docs/scene-graph-compilation` after `6ce42fcc5`, in [PR #1738](https://github.com/zidage/AltRaw/pull/1738).

- **Document.** Validate endpoints, port types, input counts and cycles independently of
  reachability. Check that each connected node is reachable from Develop and can reach DRT.
  A shared output is valid. A Grade with no edges stays editable.
- **Readers.** Walk upstream from DRT in declared input order. Visit shared producers once.
  The primary Grade lookup, Mask Groups and automation use connected nodes. The Nodes
  projection retains every edge index and rejects unsupported kinds. The compiler still
  requires supported operations and uses the serial path until CG2. The root loader and
  Sleeve duplication already call both graph checks. Format 7 and the checkpoint keys stay unchanged.
- **Edits.** Split the actual DRT input or bridge a unique pair of Grade edges. Save node
  and edge indices in one existing `EditNodeGraph` change. Keep the add or remove presentation
  key. The older unary records still replay. A node-only move requires one destination edge.
- **Transfer.** The current package encodes a serial Grade sequence. Check the path before
  building the catalog, copying a selection or assigning IDs. Remap each Grade once and split
  the destination DRT input. Reject graphs the package cannot represent. No Mixer payload or
  product registration was added. The two-input join exists only in tests.

```text
EditorHistoryMutation -> MakeEditNodeGraphBatch -> ApplyNodeGraphTopologyChange
  -> ApplyTopologyDelta -> publish one edit -> checkpoint reload -> undo / redo
Ambiguous destination -> reject before editing
Interrupted delta -> restore retained nodes and edges at their indices -> restore counter
  -> keep default Grade, frozen reads and history head
Journal failure -> restore the document and panel selection -> keep the prior head
Unsupported transfer -> reject before asset checks, ID assignment or version creation
```

**Verification on Windows, MSVC Debug, Vulkan enabled**

- Configured `win_debug` with tests and Vulkan enabled. Used the MSVC wrapper,
  `--parallel 4`, one link job and `/CGTHREADS:2`. Configuration and final builds exited 0.
- `Test-SceneGraphCommit 1` built all ten targets and ran CTest with one job.
  It discovered 484 tests. 483 passed, 0 failed and 1 skipped. Exit 0.
  `PresetFileTest.SymbolicLinkPresetIsRefused` could not create a symbolic link under
  this Windows account. The directory junction test ran.
- `SharedOutputAcceptsDistinctReaders`, `InvalidPortLeavesGraphUnchanged` and
  `NamedJoinInputSurvivesStoredBatchAndInverse` checked shared reads, port identity,
  edge order and rejection before mutation. `EachRemovalFailureRetainsDefaultIdentityAndFrozenNodes`
  interrupted the forward and inverse operations at each step.
- `UndoRestoresEndpointOrder` reopened a checkpoint with a detached Grade. Undo restored
  the root bytes and default ID. Redo restored the checkpoint and kept one commit.
  `IncompleteTransferLeavesDestinationUnchanged` checked the active version, commit count,
  frozen graph and unused ID source. The reordered serial paste checked the remapped endpoints.

**Direct callers**

Built `EditorSessionHistoryPortTest`, `PipelineEditBatchTest`, `AdjustmentTransferServiceTest`,
`EditorSessionNodeCommandTest`, `PipelineDocumentDefaultNameTest`, `GpuDagRawInputTest` and
`AutomationGuiSessionTest` with the same options. Ran the first five targets in full.
Selected `GpuDagGraphCompiler`, `GradeSchedule` and `GpuDagBranchJoinPlan` in the sixth and
the four `NodeList`, `SetVisibility` and `OtherNodeFields` cases in the seventh.
Used `ctest --test-dir build/debug -N -R $pattern` and
`ctest --test-dir build/debug -j 1 -R $pattern --no-tests=error --output-on-failure`.

- 269 discovered, 268 passed, 1 failed, 0 skipped. CTest exited 8 after 52.43 s.
  All six `NodeGraphTopologyHistory` cases passed, including recovery, checkout and journal
  failure. All four headless Vulkan editor cases passed with the CI RAW input.
- [Existing issue #555](https://github.com/zidage/AltRaw/issues/555) tracks
  `CheckoutAndPasteHashesAreUnchanged`. The paste head `c609b37491b4f7a2af7d146f7d0694c7`
  and chain `6066b2afb0170a803d22c19dca59cfa2` match the
  [recorded unmodified base 205eb7c08](https://github.com/zidage/AltRaw/blob/6ce42fcc5cd5888d10dc02a2b6e149e3c995a33b/docs/roadmap/altraw/edit/brush_mask_architecture_master_plan.md#L661-L665).
  This run did not rebuild that base or change its expected hashes.

**Corrections during verification**

- The first editor link missed the new Grade batch functions. Rebuilding the history
  library and its callers resolved both symbols. MSVC also required an explicit string
  read in the new color wheel assertion.
- A fully detached Grade is valid. The rollback test now leaves one edge attached to
  exercise a real validation failure.
- The first ten-target run failed five cases. Four compatibility tests reconstructed old
  roots with current import saturation or Film Print fields. Recreate saturation 1.30 and
  the historical Film Print values, including retained OpenDRT settings. Keep all stored
  bytes and hash checks. The fifth test now checks the color wheel parameter format
  version separately and continues to reject history versions elsewhere.
  The five focused tests passed before the ten-target rerun. Product defaults did not change.

**Scope and cost**

- The phase changes 35 files (+1,041, −421). The cumulative PR changes 2,008 lines.
- The implementation changes 23 source and build files (+475, −371) and 10 test files
  (+455, −34). The large editor mutation file only routes commands. The app test build
  file registers cases. A separate test file owns the new transfer cases.
- The plan, issue and draft PR track each step on the same branch under the revised
  AGENTS.md rules. CG1 introduces no scheduling or image allocation policy.
- Windows, NVIDIA GeForce RTX 3080 Laptop GPU, driver 610.62. The ten-target run took
  124.67 s. This measures test time only. No branch rendering, performance comparison,
  full suite, QML input simulation, Linux or macOS run was part of this step.

### CG2 Pass compilation

Compile required outputs from actual ports and validate the resulting passes. Estimate 900–1,300 lines.

1. Extract Grade lowering from graph_compiler.cpp. Keep CompileStatic as the entry point.
   Resolve each input through its edge. Memoize each producer by graph value during this compilation.
2. Bind mask ranges and Grade input from the same resolved value.
   Preserve the stage order, parameter slot IDs, existing LUT reads and final Mix.
3. Compile the DRT from its actual edge. Make SceneInputForDrt return that binding.
   Audit FirstGrade, LastGrade and grade_nodes callers. Use Grade indices for lookup only.
4. Validate typed definitions and reads in execution_plan.cpp. Reject duplicate definitions and illegal overwrites.
   Keep private encoder writes separate from logical definitions.
5. Traverse required roots using the procedure above. Keep request-dependent pruning within frame binding.
   Preserve per-owner diagnostics. Register a test-only multi-input node through the same lowering interface.

**Success.** Frozen graph → resolve ports → emit passes → validate → publish a complete static plan.
**Failure.** Missing producer or illegal read → identify owner and port → reject compilation before cache insertion.

**Tests.** Extend graph_compiler_test.cpp and branch_join_plan_test.cpp in GpuDagRawInputTest.
Split GraphCompilerRejectsSceneImageBranch into rejection of an open branch and acceptance of a complete join.
`BothBranchesReadTheSameProducer` checks the mask ranges and both image inputs.
`DrtReadsTheJoinPort` changes container order and checks the exact final producer.
`ProbeKeepsAnOtherwiseUnusedResult` checks root selection and preservation of a sampled stage.

**Build and run** with `Test-SceneGraphCommit 2` below.

- [x] The final producer and all observed inputs follow the actual edges.

**CG2 completion record — 2026-12-25**

**Complete.** Commit 2, `feat(graph-compiler): Compile scene passes from connected ports`,
on `docs/scene-graph-compilation` after `18b25406e`.

**Compilation and frame reads**

```text
PipelineDocument.Freeze -> GraphCompiler::CompileStatic -> SceneOrder
  -> LowerScene -> ResolveInputs -> LowerGrade or join -> CompileDrt
  -> ValidateExecutionPlan -> static cache insert on success
Renderer::RenderImageOnce -> BindFrameReads -> display and observation roots
  -> walk pass inputs backwards -> required pass indices on the frame only
Missing output, unsupported operation or invalid read -> owner and port or type diagnostic
  -> throw before insertion -> retain the previous entry and reject the request
```

- The compiler reuses the validated DRT traversal from CG1. It resolves each output once by
  node and port. A disabled Grade passes its input through. A visible Grade keeps the mask
  ranges on the same input and retains Detail, Basic Tone, Local Tone, Color and final Mix.
  Adjustment slots and LUT bindings keep their existing owners.
- Each Develop step defines a distinct logical result. Only Lens defines `sensor_linear`.
  The encoder keeps its private storage. The validator distinguishes source RGB, ACEScc AP1,
  linear AP1, masks and display values. No pass permits destructive reuse. Unknown scratch
  estimates stay empty.
- `SceneInputForDrt` reads the resolved DRT input. Removed the unused `LastGrade`.
  `FirstGrade` selects a default owner for the two local tone key helpers. Grade records
  supply parameter, mask, thumbnail and encoder details. CG3 owns the remaining serial key
  and region calculations. CG5 owns dispatch and release in the Vulkan executor.
- Frame binding starts with the display value for preview and export. It keeps the Grade
  and read position for Curve and HLS, including a zero Mix. An observed mask can require
  evaluation independently of its Grade. The static plan keeps no request or sink.
  The test supplies the join operation for one call. Product compilation rejects it.

**Windows MSVC Debug, Vulkan enabled**

Used the MSVC wrapper with `--parallel 4`, one link job and `/CGTHREADS:2`.
The GPU was an NVIDIA GeForce RTX 3080 Laptop GPU with driver 610.62.

- The first focused run passed 49 of 54. Five cases constructed a full luminance interval,
  which the model stores as an absent range. The fixture now selects 0.1–0.4 on the left
  and 0.6–0.9 on the right. Added the relation and candidate case. The rerun passed 55/55
  with `ctest --test-dir build/debug -j 1 -R '^GpuDagRawInputTest\.(GpuDagGraphCompiler|GpuDagBranchJoinPlan)\.' --no-tests=error --output-on-failure`.
- The first `Test-SceneGraphCommit 2` run had 598 passes, one skip and one failure (exit 8).
  `FilmPrintResultsFollowANewDrtInput` only cleared the Grade vector. The DRT edge still
  selected the same value. The test now disables the Grade, recompiles and checks both
  endpoint bindings before checking the original invalidation assertions. All 36 passed
  with `ctest --test-dir build/debug -j 1 -R '^GpuDagRawInputTest\.(RuntimeInvalidation)\.' --no-tests=error --output-on-failure`.
- Repeated the build, discovery and test commands of `Test-SceneGraphCommit 2` below.
  All exited 0. Of 600 discovered, 599 passed, 0 failed and 1 skipped in 84.41 s.
  `GpuDagModelGraphTest` passed 285/285. `GpuDagRawInputTest` passed 314/315.
  `FilmGrainPlanLabTest.LabValuesAreConfigured` skipped because the build has no
  `ALCEDO_FILM_PRINT_EXPECTED_DIR`.
- For the direct callers, repeated the same build, discovery and serial test commands
  with `$targets = 'VulkanPrimaryGradeTest VulkanMaskTest VulkanGradeDetailTest VulkanPipelinePointSampleTest VulkanExportTest'.Split(' ')`.
  Build and discovery exited 0. CTest exited 8 in 84.01 s. Of 83 discovered, 82 passed,
  1 failed and none skipped. Grade 12/12, Mask 41/41, Detail 9/9, Point Sample 11/11,
  Export 9/10.
- [Existing issue #1308](https://github.com/zidage/AltRaw/issues/1308) tracks the same
  `FullResolutionExportStaysInTheSubmissionBudget` failure on this GPU in Debug. The
  maximum submission times for the three 5512 × 8272 exports were 13.685, 6.937 and
  12.427 ms against 8 ms. The isolated rerun also failed (exit 8, 1/1 failed, 0 skipped)
  at 9.399, 5.520 and 8.291 ms with
  `ctest --test-dir build/debug -j 1 -R '^VulkanExportTest\.VulkanExportTest\.FullResolutionExportStaysInTheSubmissionBudget$' --no-tests=error -V`.
  This run did not rebuild the prior revision or establish the cause. No changes to
  submission splitting, quality or limits.

| Evidence | What the assertions checked |
| --- | --- |
| `BothBranchesReadTheSameProducer`, `SharedInputSurvivesBothBranchReaders` | Both range reads and both Grade inputs use one shared Grade. A shared Develop survives its first reader. |
| `DrtReadsTheJoinPort`, `DisabledReaderResolvesOnlyItsOwnPorts` | DRT reads `join.result` across storage permutations. Declared input order and repeated reads survive the disabled branch. |
| `ProbeKeepsAnOtherwiseUnusedResult`, `HistogramSampleAndThumbnailKeepSeparateOwners`, `MaskRelationAndCandidateReadTheirOwnBranch` | Rebinding changes only required work. Each observation keeps its owner, stage and source. |
| `GraphCompilerRejectsOpenSceneImageBranch`, `MissingProducerNamesBothEndpoints`, `UnregisteredJoinCannotReplaceACachedPlan` | Reject an incomplete graph and report missing endpoints. A failed compile leaves the prior cache entry usable. |
| `PrivateDevelopWritesCannotRedefineTheirInput`, `MaskAndDrtCannotReadAnotherValidScene` | Reject overwrites for five source layouts, wrong range or display inputs, duplicate ports and source RGB at an ACEScc join. |

**Scope and cost.** The implementation and tests change 15 files (+997, −429).
The new compiler modules take 467 lines. They separate port traversal, Grade compilation
and per-frame reads. The phase exceeds its estimate because the tests now compile a
document in place of the hand-built join and check additional frame observations.
The largest changed source or test file has 956 lines. Branch cases stay in the dedicated
join suite. The Vulkan checks exercise serial product documents. The join tests stop at
typed passes and frame reads. No Vulkan branch dispatch, comparative benchmark, full
suite, QML input simulation, Linux or macOS run was part of this step.

### CG3 Frame dependencies

Derive cache identity, invalidation and region requests from actual inputs. Estimate 750–1,150 lines.

1. Use each pass input in result_content_key.cpp and runtime_invalidation.cpp.
   Include associated auxiliary reads for local tone, diffusion and Film Print.
   Remove any dependency that exists only because two Grades were adjacent in storage.
2. Update static_execution_plan_cache.cpp and MakeStaticPlanKey for topology changes.
   Preserve static reuse on parameter edits. Bind request-specific aliases before resource assignment.
3. Extract region_requirements.cpp from BindFrameGeometry. Walk backwards from each requested rectangle.
   Expand along serial paths. Union rectangles at a shared input. Intersect with the source extent.
   Preserve pyramid alignment and existing margin rounding. Keep output_region relative to the enlarged render.
4. Compute costs from the actual bound extent. Keep display, export and detail request coordinates distinct.

**Success.** Frame request → resolve regions → compute keys → bind held results → select required reads.
**Failure.** Unavailable binding or invalid extent → abort the frame → preserve valid leases and published pixels.

**Tests.** Extend result_content_key_test.cpp, runtime_invalidation_test.cpp and static_execution_plan_cache_test.cpp.
`SiblingKeySurvivesGradeEdit` changes A and checks B, the join and display keys.
`PortPriorityChangesCompositionKey` distinguishes semantic reorder from container reorder.
`SharedRegionTakesTheUnion` checks radii 8 and 32. Expect 32 in parallel and 40 in series before rounding.
Check grid alignment, source borders, a crop, a radius drag and a cache hit with another requested consumer.

**Build and run** with `Test-SceneGraphCommit 3` below.

- [x] Changing one branch preserves sibling keys and correct region boundaries.

**CG3 completion record** — 2026-12-25, `docs/scene-graph-compilation`, on 3bc871557.
One implementation commit for [#1724](https://github.com/zidage/AltRaw/issues/1724)
in [#1738](https://github.com/zidage/AltRaw/pull/1738).

**Frame path.** The static key includes declared port priority and normalizes edge storage
order. A slider change reuses the compiled plan. The renderer supplies the frame observations
when it binds geometry. One reverse pass collects required reads, zero Mix aliases and
neighborhood support. All roots use the same requested rectangle and grid. Symmetric
expansion adds radii in series. The maximum incoming margin gives the exact union at a
shared input. Pad and align once, clip to the source and retain the output offset.

- Runtime invalidation follows the compiled connections. It updates parameter revisions
  in place and rebuilds the reader lists and binding hashes only on a static plan change.
  Local tone reads the Grade image before the mask and Mix. Diffusion and Film Print read
  their connected inputs. An output color override changes the display representation.
- A prepared source identity separates photos. The render loop uses that identity, geometry
  and revisions without scanning pixels. Grade thumbnails reuse the mask revision and frame
  representation. A process-wide revision keeps two workspaces distinct. The separate value
  comparison helpers serialize adjustment parameters once per visit and stay off this path.
- After key resolution, a caller of `BindFrameReads` can confirm a hit by retaining the
  published result. A hit cuts only that dependency. Other observations keep their reads.
  Eviction restores the producer on the next request. A missing input or invalid extent
  throws before the new geometry replaces the previous binding. Existing Vulkan execution
  still binds its own cache reads. CG4 and CG5 own scheduling and dispatch.

**Verification.** Windows MSVC Debug, Vulkan 1.4.341, RTX 3080 Laptop GPU, driver 610.62,
Brush enabled. Used the wrapper, four build jobs, one link at a time and `/CGTHREADS:2`.
Used the commands in `Test-SceneGraphCommit 3` with the final build targets combined.
Discovery used `ctest --test-dir build/debug -N -R $pattern`. Each run used
`ctest --test-dir build/debug -j 1 -R $pattern --no-tests=error --output-on-failure`.
All builds and discovery commands exited 0.

- The first eight focused cases passed. The first planned run exited 8 in 84.00 s.
  Of 371 cases, 368 passed, two failed and one skipped. Two document geometry tests
  supplied empty plans with no producer for display. Both now compile the RGB document
  and keep their rotation and crop assertions.
- Reversing the Grade image and mask inputs exposed a positional lookup in local tone
  and zero Mix. The focused run exited 8 with 10 passes and one failure in 11 cases.
  Select the named image port in the key, alias and invalidation paths.
- After correction the focused subset passed 11/11 in 1.33 s (exit 0). The three
  CG3 targets discovered 372 cases. In 67.37 s, 371 passed, none failed and
  `FilmGrainPlanLabTest.LabValuesAreConfigured` skipped (exit 0). The build lacks
  `ALCEDO_FILM_PRINT_EXPECTED_DIR`. The subset is included in those totals.
- The additional group used the same commands and the following target list.
  Of 235 discovered cases, 233 passed, one failed and none skipped in 181.96 s (exit 8).
  `VulkanFilmPrintTest.CostRecordOfTheEditorFrames` was disabled.
  [#1308](https://github.com/zidage/AltRaw/issues/1308) tracks the same Debug failure
  seen in CG2. `FullResolutionExportStaysInTheSubmissionBudget` measured maximum GPU
  submissions of 5.796, 5.230 and 9.675 ms for three 5512 × 8272 exports against 8 ms.
  The isolated rerun measured 5.725, 5.256 and 9.222 ms (one failed, 7.13 s, exit 8)
  with `ctest --test-dir build/debug -j 1 -R '^VulkanExportTest\.VulkanExportTest\.FullResolutionExportStaysInTheSubmissionBudget$' --no-tests=error -V`.
  This does not establish a cause. No change to submission splitting, quality or limits.

```text
DcpCameraProfileRenderTest VulkanGeometryTest VulkanPrimaryGradeTest VulkanMaskTest
VulkanGradeDetailTest VulkanPipelinePointSampleTest VulkanLocalToneTest VulkanDrtTest
VulkanFilmPrintTest BrushVulkanTest MaskThumbnailCoordinatorTest GpuDagVulkanWorkspaceTest
VulkanExportTest
```

| Evidence | Result |
| --- | --- |
| `PreparedIdentityAndParametersNeedNoPixelAccess` | Clearing the pixel buffer preserves the keys. Changing the prepared source identity separates the results. |
| `SiblingKeySurvivesGradeEdit`, `JoinRebindAndGradeEditReachOnlyTheirReaders` | The sibling and its local tone remain valid. The join, canonical reads and display follow the edited branch. |
| `PortPriorityChangesCompositionKey`, `ZeroMixForwardsSceneAndKeepsLocalToneIndependentOfTheMask` | Declared join priority matters. Edge storage order does not. Zero Mix forwards the image even with the mask first. |
| `SharedRegionTakesTheUnion` | For 256 × 256, supports 8 and 32 give 32 in parallel and 40 in series. Rounded margins give 320 × 320 and 384 × 384. The scene sizes are 1,638,400 and 2,359,296 bytes by calculation. A drag to 29 keeps the grid. Zero Mix leaves 8. |
| `CroppedRegionKeepsPyramidGridAndClipsAtBorders`, `InvalidExtentOrMissingInputKeepsPreviousFrameBinding` | A crop preserves pyramid alignment and clips two edges. Export binds the whole crop. Both invalid requests preserve the prior dimensions. |
| `DisplayHitKeepsObservedGradeInputAndEvictionRestoresWork` | The host cache keeps the published handle during a point sample and a color override miss. Eviction restores the original pass list. |

**Scope.** Code and tests change 24 files (+1,011, −684). Replacing the serial key walk,
extracting region calculation and covering the thumbnail caller exceed the estimate.
The invalidation suite reaches 1,007 lines. Keep its shared fixture here and separate
topology cases from parameter cases before extending it further. Branch tests cover
compilation, cache validity and frame reads. Vulkan tests use serial documents.
No branch dispatch, Release timing comparison, full suite, QML input simulation,
Linux or macOS run. CG6 owns the performance comparison.

### CG4 Scheduling and allocation

Schedule ready passes and assign compatible slots by live interval. Estimate 1,100–1,550 lines.

1. Implement the proposed pass_schedule, value_lifetime and work_slot_allocator modules.
   Keep all three independent of Vulkan. Use the cost and access declarations from CG2 and CG3.
2. Emit indices into the existing pass list. Make traversal repeatable under storage permutations.
   Keep a serial chain on the same scheduling path. Check all roots finish.
3. Compute alias lifetimes and compatible slots. Reserve outstanding cache leases and forbid read-only destinations.
   Validate the plan with a test reader that flags a read after replacement.
4. Add a diagnostic report of step, owner, read values, write value, assigned slot and last use.
   Distinguish scratch, retained storage and peak active bytes.

**Success.** Required reads → ready order → last uses → allocation → verified slot assignments.
**Failure.** Impossible order, incompatible write or integer overflow → reject before acquiring device memory.

**Tests.** Add schedule and slot cases to GpuDagRawInputTest.
`LinearScanMatchesPeakOverlap` enumerates small fixed-order intervals and compares counts with a direct overlap sweep.
`OrderedJoinRespectsLastUse` enumerates all legal orders of the worked example.
Check 12 orders for a three-input join and 15 for the ordered binary expansion.
Check four distinct slots and the three-slot in-place minimum under their stated assumptions.
`AliasKeepsSharedInputAlive` adds a delayed reader, a repeated port and a disabled Grade.
Verify nested joins, equal endpoints, mixed resource kinds, a retained result and a serial two-slot chain.

**Build and run** with `Test-SceneGraphCommit 4` below.

- [x] The interval checker finds no conflicts. The worked example meets its bounds.

**CG4 completion record** — 2026-12-25, `docs/scene-graph-compilation`, after `7733c021f`.
One commit for [#1724](https://github.com/zidage/AltRaw/issues/1724) in
[PR #1738](https://github.com/zidage/AltRaw/pull/1738).

**Frame path.** Bind geometry and required reads. After the caller confirms leases and
aliases, call `ScheduleFrameWork` with the bound plan and reads. This explicit compiler step
avoids scheduling once before cache lookup and again after it. The result contains pass
indices, ordered input bindings, root owners, inclusive intervals and compatible slots.
`DescribeFrameWork` formats the decisions on request. CG5 connects this step to recording.

- The ready set counts each port. Equal costs share a bucket ordered by node, port and
  ordinal. Only the final distinct reader changes its cost when the other readers finish.
  Each comparison includes live inputs, additional writes and simultaneous scratch.
  Unknown scratch has a separate rank. It leaves peak scratch and total demand unknown.
- A chain takes the same path and needs one order. When there is a choice, also try a
  Sethi–Ullman traversal. Stop subtree sums at shared definitions. Visit each producer
  once and score both orders with the same last-use accounting. Keep the ready order on
  ties. Neither search enumerates permutations or changes the order of semantic ports.
- Resolve alias chains before counting readers. A Grade can run for HLS or a histogram
  without consuming a mask or writing a result. Those reads end inside the Grade.
  Other roots remain available after the last step. A lease stays read-only throughout.
  Develop intermediates and the first DRT/Post write stay private to their encoders.
- Scan in write order. Reuse the lowest compatible free index after the last read.
  Only a declared, compatible, single-port last read can supply an in-place destination.
  The allocator checks the current owner of every slot read. A blocked dependency,
  missing observation, invalid binding, conflicting write or overflow throws before any
  device allocation. The caller retains the original plan and leases.

**Verification.** Windows MSVC Debug, Vulkan enabled, RTX 3080 Laptop GPU, driver 610.62.
One link at a time with `/CGTHREADS:2`. Used the commands for `Test-SceneGraphCommit 4`
with the geometry and cache callers added. All builds and discovery runs exited 0.

```powershell
cmd /c scripts\msvc_env.cmd --build --preset win_debug --parallel 4 --target GpuDagRawInputTest GraphImageCacheRetentionTest GpuDagGeometryTest
$pattern = '^(GpuDagRawInputTest|GraphImageCacheRetentionTest|GpuDagGeometryTest)\.'
ctest --test-dir build/debug -N -R $pattern
ctest --test-dir build/debug -j 1 -R $pattern --no-tests=error --output-on-failure
```

All 13 focused cases passed with `^GpuDagRawInputTest\.FrameWorkPlan\.` (exit 0).
The final combined run exited 0 in 69.45 s. Of 385 cases, 384 passed and none failed.
`GpuDagRawInputTest` passed 335 of 336. `FilmGrainPlanLabTest.LabValuesAreConfigured`
skipped because `ALCEDO_FILM_PRINT_EXPECTED_DIR` was unset. `GpuDagGeometryTest`
passed 28 of 28 and `GraphImageCacheRetentionTest` passed 21 of 21.

| Evidence in `FrameWorkPlan` | Result |
| --- | --- |
| `LinearScanMatchesPeakOverlap` | All 720 six-definition interval families match a direct overlap count at every step. A separate reader replays slot contents. |
| `OrderedJoinRespectsLastUse` | All 12 three-input orders and all 15 binary orders need four distinct slots. The declared accumulator reaches the three-slot minimum across the same 15 binary orders. |
| `AliasKeepsSharedInputAlive`, `DelayedAliasReaderPreventsAnOtherwiseLegalOverwrite` | A compiled disabled Grade, repeated ports, zero Mix, HLS, a held display and a delayed read preserve the source. Removing the last reader permits reuse. |
| `PrivateDisplayAndDevelopStepsDoNotReserveExtraImages` | The sensor uses its source extent. The cropped image uses the bound grid. Private writes have no public slot. |
| `SerialStepsAlternateTwoSlotsAndKeepEqualEndpointsDistinct`, `StoragePermutationPreservesNestedJoinPriorityAndAllocation` | 256 steps alternate two slots. Rotating storage and reversing required indices preserve the nested join report. |
| `CostlySubtreeRunsFirstAndScratchPeaksStaySeparate`, `WideSplitCountsEachReaderAndSharedProducerOnce` | The one-pixel example reduces estimated simultaneous demand from 160 to 144 bytes. A 512-way split with two reads per branch schedules one shared producer. |
| `HeldAndObservedResultsCannotBecomeDestinations`, `OnlyCompatibleFreeSlotsAreReusedInIndexOrder` | Leases and retained results stay protected. Storage, format, usage and alignment separate incompatible slots. |
| `MalformedDependenciesAndOrdersFailBeforeAllocation`, `RejectsReadOnlyWritesInvalidLayoutAndByteOverflow` | Cycles, missing values, bad permutations, read-only writes, invalid layouts and overflowing byte counts fail. |

**Limits.** The implementation, registration and tests add 1,297 lines. The three algorithms
occupy 296, 264 and 164 lines. The new suite has 424 lines. No changed file exceeds 1,000 lines.
The numbers above describe host planning. Actual GPU allocation, branch dispatch and frame
timings belong to CG5 and CG6. No full suite, QML input, Linux or macOS run.

### CG5 Vulkan execution

Bind the work pool and execute the schedule on one queue. Estimate 1,200–1,700 lines.

1. Generalize scene_work_image_pair.hpp and frame_scene_binding.hpp to indexed slots.
   Keep allocation in basic_render_workspace.hpp and resolution in vulkan_scene_view.hpp.
   Use the existing lease and completion rules. Allocate on demand for the bound extent.
2. Make grade_executor.hpp accept a destination. Audit neighbor, local tone, diffusion and drt_post_executor.hpp for peer assumptions.
   Keep local scratch private. Only declared pointwise operations may reuse a dying input.
   Resolve the alias decision from BindAndScheduleGrade before final slot assignment.
   Use the same bound Grade schedule for encoding. Preserve reads requested by a histogram or sample.
   If an encoder can decide only during recording, reserve both lifetimes until their last possible use.
   Never change an output binding after its readers have received slots.
3. Replace the single scene loop in plan_executor.hpp with schedule dispatch.
   Keep Develop and display owners. Bind each mask, probe, histogram and point sample to its exact input.
   Retain the existing progress and diagnostic owners. Keep cached and skipped passes consistent with the frame schedule.
4. Release Develop and other images after their actual final use. Cover exact-release and ordinary recordings.
   Apply read-after-write, write-after-read and write-after-write synchronization for the actual buffers and images.
   Do not wait on the CPU after each branch.
5. Run two real Grade encoders from one work input on Vulkan.
   Use a tests-only two-input pointwise operation with a known channel selection to observe both results.
   Register its shader only for tests. Never use this operation as a product Mixer.

**Success.** Workspace → bind inputs → encode the ordered steps → submit → publish the requested result → retire leases.
**Failure.** Inject allocation or recording failure → release unsubmitted resources safely → retain outstanding GPU leases → report the original failure.
Check that no failed result enters the cache.

**Tests.** Extend GpuDagVulkanWorkspaceTest and VulkanPrimaryGradeTest.
`SecondBranchKeepsFirstResult` reads distinct channels from two Grades and verifies the channel relationships.
`DelayedRangeReadsSharedInput` checks that an earlier Grade cannot shift its sibling selection.
`AbortedFrameReleasesOnlySafeSlots` checks failure after partial allocation and after recording.
Exercise a no-op alias, an extra probe, DRT without Grades and an export release path.

**Build and run** with `Test-SceneGraphCommit 5` below.

- [x] The Vulkan branch fixture and existing serial callers pass without lifetime errors.

**CG5 completion record** — 2026-12-25, `docs/scene-graph-compilation`, after `230f18462`.
One commit for [#1724](https://github.com/zidage/AltRaw/issues/1724) in
[PR #1738](https://github.com/zidage/AltRaw/pull/1738).

**Recording.** `PlanExecutor` opens the workspace and prepares revisions. `BoundScene` binds
valid cache reads and the required Grade commands during the reverse walk. It calls
`ScheduleFrameWork` once. The same commands and assigned destinations reach the encoders.

- Develop retains its upload, geometry and color groups. The scene steps read the scheduled
  owners in declared port order. Mask ranges, point samples and the display read those owners.
  A display hit still permits an independent sample, histogram, relation or thumbnail.
- A disabled Grade, zero Mix or an empty command list can forward an input. With diffusion
  off, the first DRT kernel decodes ACEScc directly. The schedule extends the original scene
  through that read. DRT scratch excludes every live slot. Neighbor and local tone keep
  their own intermediate planes.
- The workspace maps buffer slots to lazy RGBA32F allocations. Images keep their texture
  leases. The workspace returns each nonpersistent scene image after its last scheduled read. The existing
  `NoteWrite` and `BeginCommand` sequence orders dispatches and makes writes visible to
  subsequent reads and writes. Exact release waits at the display boundary and on completion.
  No new wait separates the branches. The device submits the commands before it publishes the results.
- A missing join encoder fails before upload. An allocation or recording error goes through
  `CancelRender`. A successful wait permits the workspace to release the work pool. The device
  discards unpublished writes, keeps outstanding display leases and reports the original error. A subsequent request
  can render again. The error policy and render quality are unchanged.

**Verification.** Windows MSVC Debug, RTX 3080 Laptop GPU, driver 610.62, Vulkan validation
enabled in the GPU fixtures. One link at a time and `/CGTHREADS:2`. Used the six targets of
`Test-SceneGraphCommit 5` and eight additional callers. Build and discovery exited 0.

```powershell
$targets = 'GpuDagVulkanWorkspaceTest VulkanPrimaryGradeTest VulkanMaskTest VulkanPipelinePointSampleTest VulkanGradeDetailTest VulkanDrtTest VulkanLocalToneTest VulkanExportTest GpuDagRawInputTest GraphImageCacheRetentionTest GpuDagGeometryTest VulkanNeighborhoodTest VulkanFilmPrintTest VulkanFilmGrainTest'.Split(' ')
cmd /c scripts\msvc_env.cmd --build --preset win_debug --parallel 4 --target @targets
$pattern = '^(' + ($targets -join '|') + ')\.'
ctest --test-dir build/debug -N -R $pattern
ctest --test-dir build/debug -j 1 -R $pattern --no-tests=error --output-on-failure
```

The six planned targets passed 145/145. Workspace passed 38, Primary Grade 18, Mask 41,
Pipeline Point Sample 12, Grade Detail 9 and DRT 27. The 15 focused tests are a subset.
Their separate run took 5.11 s (exit 0). Use the same CTest command with this pattern.

```text
^(VulkanPrimaryGradeTest\.VulkanSceneSchedule\.|GpuDagVulkanWorkspaceTest\..*AbortedFrame|GpuDagRawInputTest\.(FrameSceneBinding|SceneWorkImagePool)\.|VulkanPipelinePointSampleTest\..*(CachedDisplayKeeps|SampleRequestLeaves))
```

The 14 targets discovered 616 cases. In 309.66 s, 612 passed, one failed, two skipped
and one was disabled (exit 8). This count includes the six planned targets.
The two grain comparisons need `grain__expected.bin` from `ALCEDO_FILM_PRINT_EXPECTED_DIR`,
which the build does not set. `VulkanFilmPrintTest.CostRecordOfTheEditorFrames` was disabled.

The failure was `FullResolutionExportStaysInTheSubmissionBudget` on the 5512 × 8272 Z8 file.
The first 165-case run had two failures (exit 8), the sample assertion below and a 15.585 ms
submission. In the final group the three maximum submission times were 6.222, 5.500 and
9.949 ms against 8 ms. An isolated rerun passed with 5.427, 7.889 and 7.058 ms
(1/1, 6.65 s, exit 0).
[Issue #1308](https://github.com/zidage/AltRaw/issues/1308) tracks this Debug failure,
also seen in CG2 and CG3. These results do not establish its cause. No change to the
budget, splitting or quality.

```powershell
ctest --test-dir build/debug -j 1 -R '^VulkanExportTest\.VulkanExportTest\.FullResolutionExportStaysInTheSubmissionBudget$' --no-tests=error -V
```

| Test | Evidence |
| --- | --- |
| `SecondBranchKeepsFirstResult` | Two real Grades read one work buffer. Both declared port orders use three scene buffers at 65 × 48. The isolated Slang kernel selects R and B from the first input and G from the second. The test checks every pixel and the sign of the exposure difference. A display hit plus a sample runs only the shared Grade. |
| `DelayedRangeReadsSharedInput` | The left Grade writes before the right range. Changing left exposure preserves the nonuniform coverage. Changing shared exposure changes it. |
| `ZeroMixKeepsTheSharedInputAndItsHlsObservation`, `DirectDrtAndAnIdentityGradeReadTheSameDevelopImage` | Zero Mix preserves the observation. An empty Grade and direct DRT give equal display pixels. |
| `ExactReleaseKeepsDevelopThroughBothBranchReads` | Both Grades read Develop directly. A missing encoder publishes nothing. An exact render releases Develop and the pool after use. |
| `AbortedFrameReleasesOnlySafeSlots`, `FailedJoinPublishesNothingAndExactReleaseCanRenderAgain` | A memory limit interrupts the second allocation. An upload failure and a throw after dispatch leave no failed write. The earlier display remains readable. A new exact render succeeds. |
| `CachedDisplayKeepsTheUnmixedLocalToneSample`, `SampleRequestLeavesPhotoPixelsAndResultKeysEqual` | A display hit preserves the HLS input within 1e-6 at Mix 0.25. Sampling adds one cache hit and no new miss. |

**Corrections.** Three of 12 initial tests failed (exit 8). They destroyed their readback textures after the device.
Giving the device the longer lifetime cleared the access violations (12/12, exit 0). The old sample test
expected identical lookup counts. It now checks one display hit and exactly one extra input
hit for a sample. A new comparison found a 0.03626 HLS difference on a warm frame
(14/15 passed, exit 8). The last local tone write applied Mix even when sampling stopped
before Mix. That write now uses full strength. All 15 focused checks passed on the final build.

**Limits.** The 32 implementation and test files add 1,099 lines and remove 471. The pool has 112 lines,
the binding owner 163, the executor 601 and the new Vulkan suite 312. No changed source
exceeds 1,000 lines. The channel selector uses a separate test inventory and pipeline cache.
It has no product registration. See CG6 for the measurements and client checks.
No full suite, QML input, Linux or macOS run.

### CG6 Optimization and evidence

Evaluate candidate rewrites and verify real render clients. Estimate 850–1,350 lines.

1. Run the optimization decisions against the same inputs and requested outputs.
   Exercise each candidate in the compiler or in a bounded test experiment.
   Record one result per candidate with applicable graphs, counterexamples, costs and disposition.
   Keep unproved rewrites disabled by construction. Keep all mandatory CG1–CG5 behavior.
2. Verify the editor render port, thumbnails and export through their existing service owners.
   Run a serial product document and a branched test graph through the production schedule and encoders.
   Use the test-only registration for branch integration. Record the boundary between those two results.
3. Capture the measurement matrix below. Investigate any extra serial dispatch or additional full-size serial work slot.
   Check the submitted schedule against the recorded bindings and peak allocations.
4. Review the combined diff against main. Record each commit and the complete verification results in this plan.
   Use one closing line for #1724 in the implementation PR. Leave #1736 and #1737 open.

**Success.** Repeated client requests → stable dependencies → correct pixels and observations → measured resource report.
**Failure.** A changed selection, unsafe reuse or unexplained regression blocks acceptance. Remove the offending rewrite and repeat the affected checks.

**Tests.** Add `FusedGradesKeepObservedInputs`, `BranchCountDoesNotPinEveryResult` and `ChangedRequestRebindsAliasedInput`.
Check observation boundaries, a legal streaming reduction and transitions between zero and nonzero Mix.
Use VulkanExportTest, ThumbnailCommittedRenderTest and ExportServiceTest to check real callers and error propagation.

**Build and run** with `Test-SceneGraphCommit 6` below.

- [x] All mandatory CG6 behavior checks pass. Each optional rewrite has a recorded decision and evidence.

**CG6 completion record** — 2026-12-25, `docs/scene-graph-compilation`, after `642eaf114`.
Commit 6 of [#1724](https://github.com/zidage/AltRaw/issues/1724) in
[PR #1738](https://github.com/zidage/AltRaw/pull/1738). Tests and measurements only.

**Callers and failures.** Editor intent → render coordinator → session scheduler port →
interactive executor → static plan and frame binding → Vulkan recording → target or sample sink.
The thumbnail service reads the committed version. The export service resolves the committed
recipe, renders through the batch executor and writes the destination. A missing version fails
before enqueue. A render failure cancels unpublished work. An image job returns the error
without pixels. Cancellation before encoding leaves no output file.

Product clients use serial documents. The in-memory split uses the same compiler, scheduler,
Grade encoders and display path through `PlanExecutor`. Only the test supplies the channel
selector. It takes R and B from the first port and G and alpha from the second. One dispatch
covers the rows separately, so large images stay within the workgroup count per axis.
No product client accepts this node. Mixer semantics and controls stay with #1736 and #1737.

| Check | Evidence |
| --- | --- |
| `RecordedJoinsUseScheduledInputsAndPeakStorage` | Compare every recorded join input and destination with the scheduled port and slot on cold and warm frames. Check pool peak bytes and actual member count. The four pointwise graphs give the same pixels as selecting only the first and last leaves. |
| `ChangedRequestRebindsAliasedInput` | Reuse the device and plan at Mix 0, 0.5, 1 and 0. Check the exposure offset, sibling and selected channels at each pixel. The Grade count goes 2, 3, 3, 2. |
| `FusedGradesKeepObservedInputs` | On one display and three hits, check the input, the HLS input before Mix, the next Grade input after Mix 0.25 and the sample before saturation. All four displays agree. |
| `BranchCountDoesNotPinEveryResult` | Replay the same ordered operation and fractional weights in two legal orders. Check every storage owner, final channels, live bytes and slot counts. |
| `EditorSessionRenderSchedulerPortTest`, `EditorRenderCoordinatorTest`, `ExecutorSnapshotRenderTest` | Check frame and detail targets, queue completion, real RAW rendering, reuse of source and plan, histogram and point sinks, and failed image jobs. |
| `ThumbnailCommittedRenderTest`, `ExportServiceTest` | Check committed pixels during live edits, disk labels, missing history, readable output, ICC configuration, partial batch failure and cancellation. |
| `VulkanExportTest`, `VulkanGradeDetailTest`, `VulkanFilmPrintTest` | Check full export, memory reuse across Grade counts, full-frame and edge crops, Film Print, and output errors. |
| Earlier checks repeated below | Graph validation, checkpoint, undo, redo, checkout, transfer, eviction, held reads, allocation failure, failed recording and successful recovery. See CG1–CG5 for assertion details. |

**Release measurements.** Windows x64, MSVC, NVIDIA GeForce RTX 3080 Laptop GPU,
driver 610.62, Vulkan 1.4.341, validation on. A source is a full-resolution RGBA32F
camera RGB ramp with a fixed test profile. These costs start after source preparation.
The document uses its default curve and ALDRT. Each drag changes shared exposure from
0.10 to 0.45 EV in 0.01 EV steps. Serial has two additional Grades at +0.25 and −0.25 EV.
The splits add 0.125 EV per leaf index starting at one. Four and eight use a left fold.
Nested combines two pairs. Detail adds Sharpen 65, radius 3 to the first of two leaves.

Each case uses a fresh render device, one static compile, one cold frame, five warm-ups and
30 measured changes. The process can reuse driver and pipeline state. Frame time starts
at geometry binding and ends after the fence. The final readback checks size, finite values,
range and variation outside the timer. No retry. The two source sizes are 6000 × 4000 and
8256 × 5504. Full requests use those extents. Inspection uses the center half of each axis
at 1:1, 3000 × 2000 or 4128 × 2752. The table gives the actual render grid. Only Detail adds
16 pixels per side. The requested output keeps its original size.

Times in ms. Pairs give median / nearest-rank p95, except dispatches which give cold / warm.
Bind covers geometry and frame reads. GPU uses queue timestamps. Hits count warm image lookups
that supplied pixels. The allocator reports bytes. Work is peak scene buffer capacity.
Live is the backend peak including kept memory. Alloc is cumulative Vulkan allocation traffic
during the 36 requests, including staging, with no subtraction for frees. Scratch is peak
transient arena capacity. Lease is the final leased texture capacity. These columns overlap.

| Graph | Input MP | Render | Compile | Cold | Frame | Bind | GPU | Dispatch | Slots | Work | Live | Alloc | Scratch | Lease | Hits |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| main | 24 | 3000x2000 | 0.316 | 2328.1 | 2.78/23.72 | 0.009/0.017 | 2.14/22.46 | 8/4 | 2 | 192000000 | 978455472 | 1814368256 | 0 | 672000000 | 3 |
| main | 24 | 6000x4000 | 0.281 | 248.5 | 8.99/9.67 | 0.003/0.004 | 8.34/8.93 | 7/4 | 2 | 768000000 | 2340887472 | 3109691392 | 0 | 1152000000 | 3 |
| main | 45 | 4128x2752 | 0.269 | 621.6 | 4.60/4.80 | 0.010/0.013 | 3.96/4.02 | 8/4 | 2 | 363528192 | 1834572720 | 3289317376 | 0 | 1272348672 | 3 |
| main | 45 | 8256x5504 | 0.272 | 469.9 | 16.52/17.28 | 0.004/0.006 | 15.84/16.43 | 7/4 | 2 | 1454112768 | 4362361776 | 5817106432 | 0 | 2181169152 | 3 |
| serial | 24 | 3000x2000 | 0.442 | 310.5 | 2.90/3.07 | 0.029/0.043 | 2.14/2.19 | 8/4 | 2 | 192000000 | 978455472 | 1814368256 | 0 | 672000000 | 1 |
| serial | 24 | 6000x4000 | 0.301 | 240.5 | 9.79/10.33 | 0.012/0.015 | 9.28/9.82 | 7/4 | 2 | 768000000 | 2340887472 | 3109691392 | 0 | 1152000000 | 1 |
| serial | 45 | 4128x2752 | 0.277 | 373.0 | 4.73/5.08 | 0.025/0.030 | 3.96/4.22 | 8/4 | 2 | 363528192 | 1834572720 | 3289317376 | 0 | 1272348672 | 1 |
| serial | 45 | 8256x5504 | 0.299 | 374.5 | 16.53/17.05 | 0.011/0.014 | 15.77/16.30 | 7/4 | 2 | 1454112768 | 4362361776 | 5817106432 | 0 | 2181169152 | 1 |
| two | 24 | 3000x2000 | 0.290 | 299.3 | 3.44/3.65 | 0.013/0.019 | 2.80/3.05 | 9/5 | 3 | 288000000 | 1074455472 | 1910368256 | 0 | 672000000 | 1 |
| two | 24 | 6000x4000 | 0.311 | 195.2 | 11.79/12.35 | 0.009/0.015 | 11.13/11.66 | 8/5 | 3 | 1152000000 | 2724887472 | 3493691392 | 0 | 1152000000 | 1 |
| four | 24 | 3000x2000 | 0.489 | 146.9 | 5.87/6.33 | 0.017/0.031 | 5.15/5.40 | 13/9 | 4 | 384000000 | 1170462992 | 1939259392 | 0 | 672000000 | 1 |
| four | 24 | 6000x4000 | 0.465 | 216.0 | 21.30/21.92 | 0.015/0.018 | 20.42/20.96 | 12/9 | 4 | 1536000000 | 3108894992 | 3877691392 | 0 | 1152000000 | 1 |
| eight | 24 | 3000x2000 | 0.827 | 156.5 | 10.78/11.27 | 0.030/0.042 | 9.84/10.34 | 21/17 | 4 | 384000000 | 1170478032 | 1939259392 | 0 | 672000000 | 1 |
| eight | 24 | 6000x4000 | 0.873 | 235.5 | 40.52/40.93 | 0.017/0.019 | 39.49/39.60 | 20/17 | 4 | 1536000000 | 3108910032 | 3877691392 | 0 | 1152000000 | 1 |
| nested | 24 | 3000x2000 | 0.478 | 152.4 | 6.69/7.06 | 0.032/0.041 | 5.90/6.20 | 13/9 | 4 | 384000000 | 1170462992 | 1939259392 | 0 | 672000000 | 1 |
| nested | 24 | 6000x4000 | 0.493 | 218.7 | 21.37/21.89 | 0.013/0.017 | 20.42/20.95 | 12/9 | 4 | 1536000000 | 3108894992 | 3877691392 | 0 | 1152000000 | 1 |
| detail | 24 | 3032x2032 | 0.289 | 153.5 | 5.07/5.53 | 0.014/0.020 | 4.39/4.91 | 11/7 | 3 | 295729152 | 1220596976 | 1989400576 | 134217728 | 679729152 | 1 |
| detail | 24 | 6000x4000 | 0.297 | 214.3 | 18.07/19.77 | 0.014/0.017 | 17.29/18.24 | 10/7 | 3 | 1152000000 | 3060432112 | 3829235712 | 335544320 | 1152000000 | 1 |
| two | 45 | 4128x2752 | 0.291 | 343.2 | 6.01/6.53 | 0.029/0.041 | 5.29/5.86 | 9/5 | 3 | 545292288 | 2016336816 | 3471081472 | 0 | 1272348672 | 1 |
| two | 45 | 8256x5504 | 0.325 | 421.0 | 22.00/22.50 | 0.014/0.018 | 21.22/21.80 | 8/5 | 3 | 2181169152 | 5089418160 | 6544162816 | 0 | 2181169152 | 1 |
| four | 45 | 4128x2752 | 0.483 | 478.9 | 10.38/10.79 | 0.030/0.034 | 9.70/10.22 | 13/9 | 4 | 727056384 | 2198108432 | 3652845568 | 0 | 1272348672 | 1 |
| four | 45 | 8256x5504 | 0.480 | 411.8 | 41.18/45.78 | 0.016/0.019 | 40.30/44.77 | 12/9 | 4 | 2908225536 | 5816482064 | 7271219200 | 0 | 2181169152 | 1 |
| eight | 45 | 4128x2752 | 0.863 | 500.6 | 20.09/20.99 | 0.042/0.055 | 18.92/20.02 | 21/17 | 4 | 727056384 | 2198123472 | 3652845568 | 0 | 1272348672 | 1 |
| eight | 45 | 8256x5504 | 0.923 | 449.2 | 76.15/76.75 | 0.018/0.023 | 75.01/75.60 | 20/17 | 4 | 2908225536 | 5816497104 | 7271219200 | 0 | 2181169152 | 1 |
| nested | 45 | 4128x2752 | 0.483 | 480.6 | 10.55/11.72 | 0.021/0.058 | 9.72/10.29 | 13/9 | 4 | 727056384 | 2198108432 | 3652845568 | 0 | 1272348672 | 1 |
| nested | 45 | 8256x5504 | 0.486 | 407.0 | 40.39/46.20 | 0.015/0.018 | 39.51/45.36 | 12/9 | 4 | 2908225536 | 5816482064 | 7271219200 | 0 | 2181169152 | 1 |
| detail | 45 | 4160x2784 | 0.295 | 473.8 | 9.99/10.73 | 0.027/0.049 | 9.22/10.03 | 11/7 | 3 | 555909120 | 2234047728 | 3688792064 | 201326592 | 1282965504 | 1 |
| detail | 45 | 8256x5504 | 0.316 | 398.7 | 34.85/35.51 | 0.014/0.030 | 34.00/34.58 | 10/7 | 3 | 2181169152 | 5693398256 | 7148142592 | 603979776 | 2181169152 | 1 |

**Serial cost check.** The audited and current plans use identical slot counts, dispatch
counts, peak live bytes and cumulative allocated bytes at each size. The old loop checked
three cached stages. A confirmed Develop hit now stops the upstream walk. The new frame
binding does more CPU work. Full-frame median binding rose by about 0.009 ms at 24 MP and
0.007 ms at 45 MP. The 24 MP frame increase in this run accompanied a 0.94 ms increase
in GPU time. The first 45 MP run also varied (18.36 ms against 16.52 ms on main).

Four interleaved reruns used the same driver, shader set, input and 30 changes each.
The higher GPU times occurred on both revisions. The 24 MP difference did not repeat.
There is no consistent increase in serial GPU work in these runs. They do not identify
the cause of the device timing variation or establish a speedup.

| Order | Revision | 24 MP frame ms | 45 MP frame ms | 45 MP GPU ms |
| --- | --- | --- | --- | --- |
| 1 | main | 8.96 / 9.40 | 16.56 / 17.59 | 15.81 / 16.39 |
| 2 | branch | 9.00 / 9.51 | 16.92 / 17.39 | 15.93 / 16.59 |
| 3 | branch | 8.99 / 9.75 | 18.53 / 19.07 | 17.79 / 18.37 |
| 4 | main | 9.12 / 9.55 | 18.53 / 19.18 | 17.71 / 18.38 |

**Decisions.** Keep the CG1–CG5 behavior. The tests can supply hypotheses that production
does not declare. The one-pixel planning experiments count 16 bytes per RGBA32F value.
The numbers for orders that the GPU did not record are planning results.

| Candidate | Experiment, limit and decision |
| --- | --- |
| Identity removal | Keep unary forwarding. Zero Mix saves one Grade execution and requires no copy. Retain the shared source through the last read. The observed HLS stage still runs when requested. This says nothing about removing a visible layer. |
| Early accumulation | Keep scheduling the declared binary steps. In the 2/4/8/32 split, producing all leaves first needs 3/5/9/33 slots. Scheduling the same ordered selectors needs 3/4/4/4. A pairwise average would change the weights. Do not decompose unknown joins. |
| In-place reuse | Only the host experiment declares that the last-use accumulator can be replaced. It needs three slots at every width. A delayed alias reader prevents replacement. Vulkan uses distinct destinations and reported no validation errors. No in-place encoder was qualified. |
| Cross-Grade fusion | Two full-strength exposures agree exactly in the bounded Vulkan trial below. Keep each product Grade separate. The combined range has no place to supply the intermediate input or apply the first Grade's fractional Mix. No data for other LUTs or register pressure. |
| Fuse branch write and join | `FoldingABranchIntoAJoinCannotDiscardAnObservedWrite` reduces four writes to three with the same three-slot peak. Estimated traffic saving per eliminated write and read is 32 bytes per pixel. The folded plan rejects a request for the removed value. No production encoder combines these operations. |
| Common subexpressions | `SharingAndRecomputationTradeOneWriteForALongerLifetime` models identical point operations on one held source. Sharing saves one of seven writes but extends last use from step 1 to 5 and raises peak demand from 80 to 96 bytes. Keep distinct producers. Parameter, grid or resource differences forbid sharing. |
| Rematerialization | Reversing that change saves 16 bytes at the cost of one more operation. Holding the first result for a probe restores the 96-byte peak. This model has no GPU time measurement for the repeated operation. Do not repeat work on memory pressure. |
| Cache retention | A live texture saved three dispatches on an unchanged sharpened leaf. A copy back to the selector buffer and a 12 MiB lease gave no median drag benefit. Keep the current cache policy. Eviction forces a fresh write. |

`PointCommandsAndRetainedDetailPreserveTheRequestedPixels` isolates the Grade encoders at
1024 × 768. It starts with a published Develop result, changes the second exposure and
compares all final pixels within each pair. Both variants use the same source and commands.
The trial excludes Develop and display. Cold numbers include first-use setup in one process.
The retained trial checks 35 hits including warm-up. Eviction and refill took 1.679 ms and
five dispatches. The image matched the last hit. No trial changes the product registry.

| Trial | Cold ms | Frame ms | GPU ms | Dispatches | Work bytes | Extra lease bytes |
| --- | --- | --- | --- | --- | --- | --- |
| Two exposures | 8.664 | 0.434 / 0.576 | 0.137 / 0.141 | 2 | 25165824 | 0 |
| Combined offsets | 0.875 | 0.353 / 0.486 | 0.066 / 0.068 | 1 | 12582912 | 0 |
| Sharpen and sibling | 8.673 | 0.845 / 0.955 | 0.491 / 0.549 | 5 | 37748736 | 0 |
| Retained Sharpen | 2.679 | 0.848 / 1.136 | 0.482 / 0.485 | 2 | 37748736 | 12582912 |

**Build and checks.** One link job, `/CGTHREADS:2`. For the serial control, extracted
`altraw/src/edit` and `altraw/src/include` with `git archive 61b59ba48`. A temporary
CMake project include selected those sources and headers for EditGeometry, EditGraph,
EditRuntime, EditRuntimeVulkan and EditRuntimeVulkanPasses. The test target compiled only
the serial caller with those headers. Unchanged dependencies and kernels used the same
Release build. The first run passed 1/1. Removed the include and rebuilt the branch.
The initial matrix passed 11/11. The separate retention trial first failed 0/1 with
`Vulkan scene image is missing`. The fixture published a texture without recording its
revision. It now records the revision and representation before publication and checks
the lease for each read. The final Release run passed 12/12 in 38.02 s, including the
two explicitly selected measurements. Each serial rerun passed 1/1. All successful runs
and builds exited 0. The initial missing-image run exited 1.

```powershell
$env:_LINK_ = '/CGTHREADS:2'
cmd /c scripts\msvc_env.cmd --preset win_release -DALCEDO_BUILD_TESTS=ON -DCMAKE_JOB_POOLS=link_one=1 -DCMAKE_JOB_POOL_LINK=link_one -UCMAKE_PROJECT_INCLUDE
cmd /c scripts\msvc_env.cmd --build --preset win_release --parallel 4 --target VulkanPrimaryGradeTest
$exe = 'build/release/altraw/tests/edit/VulkanPrimaryGradeTest_runtime/VulkanPrimaryGradeTest.exe'
& $exe --gtest_also_run_disabled_tests --gtest_filter=SerialSceneCost.*:VulkanSceneSchedule.*
& $exe --gtest_also_run_disabled_tests --gtest_filter=SerialSceneCost.*
```

Debug used the commands below. The first six focused tests passed in 3.25 s.
The first run of all seven passed in 3.61 s. Both runs exited 0. They are included in the larger run.

```powershell
$env:PATH = "$PWD/build/debug/vcpkg_installed/x64-windows/debug/bin;$PWD/vcpkg/installed/x64-windows/debug/bin;$env:PATH"
$targets = @(
  'GpuDagRawInputTest GpuDagVulkanWorkspaceTest VulkanPrimaryGradeTest VulkanGradeDetailTest VulkanExportTest ThumbnailCommittedRenderTest ExportServiceTest'
  'GpuDagModelGraphTest PipelineDocumentCheckpointTest PipelineGraphTopologyDeltaTest PipelineHistoryApplierTest DocumentTransferTest PresetFileTest AdjustmentTransferCatalogTest EditorPipelineCommandServiceTest EditorNodeGraphProjectionTest EditorNodeGraphDraftTest GpuDagGeometryTest GraphImageCacheRetentionTest VulkanMaskTest VulkanPipelinePointSampleTest VulkanDrtTest'
  'EditorSessionRenderSchedulerPortTest EditorRenderCoordinatorTest ExecutorSnapshotRenderTest EditorSessionHistoryPortTest VulkanFilmPrintTest VulkanLocalToneTest'
) -join ' ' -split ' '
cmd /c scripts\msvc_env.cmd --build --preset win_debug --parallel 4 --target @targets
$pattern = '^(GpuDagRawInputTest\.FrameWorkPlan\.(BranchCount|SharingAnd|FoldingA)|VulkanPrimaryGradeTest\.VulkanSceneSchedule\.(ChangedRequest|FusedGrades|RecordedJoins|PointCommands))'
ctest --test-dir build/debug -N -R $pattern
ctest --test-dir build/debug -j 1 -R $pattern --no-tests=error --output-on-failure
$pattern = '^(' + ($targets -join '|') + ')\.'
ctest --test-dir build/debug -N -R $pattern
ctest --test-dir build/debug -j 1 -R $pattern --no-tests=error --output-on-failure
```

The 28 targets built and discovery exited 0. CTest found 1,327 cases. In 540.38 s,
1,316 passed, three failed, two skipped and six were disabled (exit 8). The seven
targets of this phase accounted for 439 passes, two failures, one skip and five
disabled cases out of 447. The editor scheduler port passed 33/33, coordinator 43/43,
executor 9/9 and enabled export service cases 11/11.

- `CheckoutAndPasteHashesAreUnchanged` was the only failure in 150 editor history
  cases. The head `c609b37491b4f7a2af7d146f7d0694c7` and chain
  `6066b2afb0170a803d22c19dca59cfa2` match the pre-PR failure recorded in CG1
  ([#555](https://github.com/zidage/AltRaw/issues/555)). Expected hashes did not change.
- `FullResolutionExportStaysInTheSubmissionBudget` reached 8.921, 5.809 and 9.068 ms
  on the 5512 × 8272 input. The isolated rerun passed 1/1 in 6.95 s (exit 0) with
  6.491, 5.747 and 6.253 ms. The 8 ms budget and image quality are unchanged.
  [#1308](https://github.com/zidage/AltRaw/issues/1308) tracks the variation.
- `DiskCacheEntriesAreLabelledWithTheRenderedCommittedState` had zero disk hits
  instead of two. An isolated run reproduced it (0/1, 5.03 s, exit 8).
  `ReleaseThumbnail` unpins a memory entry. The next request could reuse it after
  publication. The test now sets the service memory limit to zero, verifies eviction
  after release and checks distinct delivered pixels before reading both versions
  back from disk. It keeps the two-hit and JPEG error checks. Product cache policy
  is unchanged.
- The grain lab needs `ALCEDO_FILM_PRINT_EXPECTED_DIR`. The preset link test lacked
  permission to create a symbolic link. Debug excluded the two large measurements,
  Film Print timing and three export service cases (HDR JPEG, batch limit and manual
  output retention). The two large measurements ran in Release.

```powershell
ctest --test-dir build/debug -j 1 -R '^VulkanExportTest\.VulkanExportTest\.FullResolutionExportStaysInTheSubmissionBudget$' --no-tests=error -V
ctest --test-dir build/debug -j 1 -R '^ThumbnailCommittedRenderTest\.ThumbnailCommittedRenderTest\.DiskCacheEntriesAreLabelledWithTheRenderedCommittedState$' --no-tests=error -V
cmd /c scripts\msvc_env.cmd --build --preset win_debug --parallel 4 --target VulkanPrimaryGradeTest ThumbnailCommittedRenderTest
$pattern = '^(ThumbnailCommittedRenderTest\.|GpuDagRawInputTest\.FrameWorkPlan\.(BranchCount|SharingAnd|FoldingA)|VulkanPrimaryGradeTest\.VulkanSceneSchedule\.(ChangedRequest|FusedGrades|RecordedJoins|PointCommands))'
ctest --test-dir build/debug -N -R $pattern
ctest --test-dir build/debug -j 1 -R $pattern --no-tests=error --output-on-failure
```

After the thumbnail correction and an explicit size check before the first readback
pixel, the seven focused cases and all 13 thumbnail cases passed together (20/20,
33.68 s). Release passed 12/12 again in 36.44 s with the readback check.
Both builds and reruns exited 0. All 28 table rows match the measurement logs. No skipped or disabled case counts as a pass.

The final run of the seven targets in `Test-SceneGraphCommit 6` used the first target
group and the build, discovery and serial CTest commands above. All exited 0.
Of 447 cases, 441 passed, none failed, one skipped and five were disabled in 193.40 s.
The full-resolution submission limit passed in this group. All 13 thumbnail cases passed.
The separate history hash failure above remains outside these seven targets.

**Combined review.** Compared with `origin/main` at `61b59ba48`. The plan is `6ce42fcc5`.
The implementation commits are `18b25406e` (document), `3bc871557` (compilation),
`7733c021f` (frame reads), `230f18462` (allocation), `642eaf114` (execution) and
`feat(graph-compiler): Verify scene scheduling costs and render clients` (this commit).
The test operation has no product registration, codec or shader entry. The transfer
path rejects unsupported shapes. The executor rejects a missing encoder before upload.

The full PR changes 100 files (+7182/−1974). This commit changes nine (+933/−16).
The eight CG6 test and build files add 698 lines and remove 11. The Vulkan schedule
suite has 710 lines and the host planning suite has 533. The combined change keeps the
existing editor history file focused on publication. The new topology calculations
live in the app history owner. Transfer and invalidation have their own tests.
No full suite, QML input, Linux or macOS run. The large matrix does not measure RAW
unpacking, UI presentation or a production Mixer.

## Verification commands

Use the repository MSVC wrapper from PowerShell. Configure only when the cache requires it.
Use the normal Windows debug preset with tests and Vulkan enabled.
The test groups come from [edit tests](../../../../altraw/tests/edit/CMakeLists.txt) and [app tests](../../../../altraw/tests/app/CMakeLists.txt).
Check target registration again after changing CMake. Include additional direct callers of changed code.
Do not run the full suite without an explicit user request.

```powershell
cmd /c scripts\msvc_env.cmd --preset win_debug -DALCEDO_BUILD_TESTS=ON -DALCEDO_ENABLE_VULKAN=ON
$env:PATH = "$PWD\build\debug\vcpkg_installed\x64-windows\debug\bin;$env:PATH"
$sceneGraphTargets = @{
    1 = 'GpuDagModelGraphTest PipelineDocumentCheckpointTest PipelineGraphTopologyDeltaTest PipelineHistoryApplierTest DocumentTransferTest PresetFileTest AdjustmentTransferCatalogTest EditorPipelineCommandServiceTest EditorNodeGraphProjectionTest EditorNodeGraphDraftTest'
    2 = 'GpuDagModelGraphTest GpuDagRawInputTest'
    3 = 'GpuDagRawInputTest GpuDagGeometryTest GraphImageCacheRetentionTest'
    4 = 'GpuDagRawInputTest'
    5 = 'GpuDagVulkanWorkspaceTest VulkanPrimaryGradeTest VulkanMaskTest VulkanPipelinePointSampleTest VulkanGradeDetailTest VulkanDrtTest'
    6 = 'GpuDagRawInputTest GpuDagVulkanWorkspaceTest VulkanPrimaryGradeTest VulkanGradeDetailTest VulkanExportTest ThumbnailCommittedRenderTest ExportServiceTest'
}
function Test-SceneGraphCommit([ValidateRange(1,6)][int]$Number) {
    $targets = $sceneGraphTargets[$Number].Split(' ')
    $pattern = '^(' + ($targets -join '|') + ')\.'
    cmd /c scripts\msvc_env.cmd --build --preset win_debug --parallel 4 --target @targets
    if ($LASTEXITCODE) { throw 'Target build failed' }
    ctest --test-dir build/debug -N -R $pattern
    if ($LASTEXITCODE) { throw 'Discovery failed' }
    ctest --test-dir build/debug -j 1 -R $pattern --no-tests=error --output-on-failure
    if ($LASTEXITCODE) { throw 'Targeted tests failed' }
}
```

Confirm each target and new test appears in discovery. Investigate missing tests before recording a pass.
Run the groups affected by the combined change again before submission.
Keep one build active at a time. Run GPU tests serially.
Use win_release for timings. Use the same wrapper and four build jobs.
Record native Windows Vulkan results separately from Linux Vulkan and macOS MoltenVK.
Use the matching platform build instructions in [build and test](../../../dev/build_and_test.md).
Do not report unavailable hardware or skipped tests as successful.

## Acceptance and measurements

| Case | Required evidence |
| --- | --- |
| Serial document, zero Grades, detached node | Existing behavior and direct DRT binding. No allocation per Grade. |
| Shared Develop and shared Grade | Both readers retain the intended input. A branch-local mask cannot affect its sibling. |
| Nested join and reordered ports | Stable association and semantic priority. Document array order and canvas positions have no effect. |
| Disabled Grade, zero Mix, fractional coverage | Observe aliases and independent branch participation. No second attenuation. |
| Reopen, undo, redo, version switch and transfer | Preserve serial data and valid identities. A rejected edit cannot change the active version. |
| Cache hit, eviction and retained read | Validate actual leases. A reused slot cannot supply a previous value. |
| ROI and full frame | Verify requested dimensions, alignment, edge support, finite values and the same-operation crop invariant. |
| Failures | Check invalid graph, missing input, interrupted allocation and device error. No partial history, plan or result. |

Use production Vulkan and full-quality inputs. Check size, finite values, valid ranges and operation invariants.
Do not compare Vulkan with another backend or stored pixel arrays.
Use the existing default document transform and a Film Print case for direct display callers.
Include interactive changes, 100% inspection, thumbnails and full export.
Keep any unimplemented Mixer behavior explicitly assigned to #1736.

Measure 24 MP and 45 MP inputs on the same device and driver.
Include a serial chain, 2, 4 and 8 branches, a nested join and an expensive neighborhood branch.
Use the same source, crop, parameters and output extent for each comparison.
Record a cold request separately. Run five warm-up frames and 30 measured changes per case.
Report median and p95 frame time, compile time, dispatch count, peak slot bytes and total allocated bytes.
Record cache hits, scratch peaks, retained leases and any retry.
List requested and actual extents. Compare serial costs with audited main on the same hardware.
Compare candidate schedules with the same unoptimized operations in the test harness.
Explain measured regressions. Reject unsafe optimizations even if they reduce memory.

## Completion record

Fill the record for each commit in its section. Keep earlier failures and the reason for any design change.
Keep temporary logs in `build/tmp/scene_graph_compilation/`. Remove temporary artifacts after recording the evidence.

```text
Commit, date, revision and branch
Changed owners, actual diff and implemented behavior
Success path and failure recovery
Commands, exit codes and discovered, passed, failed and skipped counts
GPU, driver, platform, measured costs and observation limits
Optimization decisions, deviations and evidence references
Unverified behavior, unavailable platforms and related issues
```
