<!-- Copyright 2026 Yurun Zi -->
<!-- SPDX-License-Identifier: Apache-2.0 -->

# Plan GPU memory and bounded RAM swap for rendering

2026-12-25 · [#1741](https://github.com/zidage/AltRaw/issues/1741) · 9 of 9 steps complete.

Schedule this work after [#1736](https://github.com/zidage/AltRaw/issues/1736) and before [#1737](https://github.com/zidage/AltRaw/issues/1737).
The [Mixer plan](scene_mixer_plan.md) records MX1–MX6. Audit revision `7442c4e6c` on `feature/scene-mixers`.

## Product decisions

Photographers assess the cost of their edits while they edit. Give the editor two results for the same live edit.
Report the current interactive GPU usage and the estimated peak for a full-resolution export.
Include the swap demand, permitted RAM, main contributors and any limit failure.
The estimate is advisory. It neither reserves resources nor authorizes a later render.

The pipeline makes a best effort within hard device and RAM limits. It reuses storage, releases idle resources
and transfers eligible results automatically. If no legal execution fits, the pipeline returns the reason.
Keep the last complete frame. Allow the user to correct the edit.
Export submits the usual render request and forwards a pipeline error to its caller.
Export has no memory estimate, admission rule, warning, confirmation or batch precheck.
Keep all presentation work in #1737. This plan adds no UI.

Use one memory manager for the physical adapter. Include renderers, exports, AI Mask and other GPU clients.
Release completed export work as soon as its last reader finishes. Keep useful interactive resources across frames when space permits.
Keep the same pixel operations, order, precision, resolution, model, backend and output format.
Exclude disk swap, implicit driver paging as a strategy, extra renders, replay of discarded work and quality changes.

### Execution rules

- Validate the graph **for a specific request**. The request includes the device, actual geometry, mode, outputs and memory limits.
  Reject an invalid candidate before submission. Never publish a partial frame.
  A valid preview can have an invalid export. Report both outcomes independently to the editor.
  Keep the document portable. Preserve load, save, Undo, Redo and edits that reduce demand.
  Do not put a device limit or a validity bit in document data, history or a static compilation key.
- A shortage that ends when another active job finishes means **busy**. Identify the holder.
  Check the same request without that temporary claim before declaring a limit failure.
  Never assume that memory outside AltRaw will return.
- Swap means a bounded, lossless copy of a live result in system RAM.
  The user limit covers all simultaneous swap allocations, including transfer staging and padding.
  The limit does not cover normal application RAM, the OS page file or cumulative traffic.
  Count normal host demand separately. Include it in the check of available RAM.
- Proposed initial setting on discrete GPUs is Auto, capped at the smaller of 4 GiB and one eighth of physical RAM.
  Accept a policy limit in bytes, including zero. Leave settings and their presentation to #1737.
  Reserve 512 MiB of available RAM for other work on all platforms.
  With shared physical memory, charge both sides to the shared limit. Allow a transfer only if it frees constrained capacity.
  Report zero effective swap for a copy that cannot relieve pressure. Identify unified memory in the report.
- Use the existing 512 MiB device reserve once. Retain stricter application limits.
  Treat a missing budget or an unknown required allocation as an incomplete estimate.
  Name its owner and withhold execution until the owner supplies a bound. Never interpret missing data as zero.

## Source audit

Paths below start at `altraw/src/` unless specified. Tests start at `altraw/tests/`.
Read [scene compilation](scene_graph_compilation_plan.md), [Vulkan memory rules](vulkan_compute_backend_plan.md),
[Film Print](film_print_drt_plan.md) and [AI Mask D25](ai_segmentation_mask_master_plan.md).
Use the current source for allocation decisions.

| Owner at MX6 | Verified behavior | Change |
| --- | --- | --- |
| [FrameWork](../../../../altraw/src/include/edit/runtime/frame_work.hpp), [allocator](../../../../altraw/src/edit/runtime/compiler/work_slot_allocator.cpp) | Reads, aliases, inclusive last use, leases and work slots exist. A missing scratch size clears both optional peaks. | Extend the same order with physical allocation and completion events. |
| [BoundScene](../../../../altraw/src/include/edit/runtime/bound_scene.hpp), [pool](../../../../altraw/src/include/edit/runtime/scene_work_image_pool.hpp) | The pool allocates on first use. A released member requires another Ensure. Compatible capacity can outlive the value. | Separate the value from its current location. Support safe release and reacquisition of one member. |
| [Executor](../../../../altraw/src/include/edit/runtime/plan_executor.hpp), [renderer](../../../../altraw/src/include/edit/runtime/detail/renderer.inl.hpp) | ExactRelease already waits at several boundaries. Before DRT it frees idle textures and resets transients. It releases the whole scene pool later. | At the existing completion, retire every unneeded member. Keep the DRT input, requested later reads and any active lease. |
| [DRT/Post](../../../../altraw/src/include/edit/runtime/drt_post_executor.hpp), [schedule](../../../../altraw/src/include/edit/runtime/drt_post_schedule.hpp) | The write sequence alternates display and a free work member. Parity selects the first destination. Film Print handles grain internally and skips Post Halation. | Follow the enabled schedule and the actual first write of each target. |
| [Film Print](../../../../altraw/src/edit/runtime/vulkan/vulkan_film_print_pass.cpp) | The pass acquires tables, full and reduced planes and temporary images. It can release a work destination until FP6. | Share these decisions with estimation. Count each plane at its declared stride and extent. |
| [Backend](../../../../altraw/src/edit/runtime/vulkan/vulkan_backend.cpp), [context](../../../../altraw/src/vulkan/vulkan_context.cpp) | VMA reads the heap budget. MakeRoomForAllocation can free kept memory. CheckMemoryLimit logs a cumulative excess and proceeds. | Replace that last behavior for managed work. Refuse unplanned growth before allocation. Preserve actual device errors. |
| [Export](../../../../altraw/src/app/export_service.cpp), [service header](../../../../altraw/src/include/app/export_service.hpp) | One GPU executor consumes committed snapshots. Even a resized export requests FULL_RES_EXPORT. A queue can keep memory between photos. | The pipeline owns the allocation decisions. Preserve the existing request and error path. |
| [Editor release](../../../../altraw/src/include/ui/alcedo_main/album_backend/editor_gpu_resource_release.hpp), [AI Mask service](../../../../altraw/src/app/ai_mask_segmentation_service.cpp) | Export and semantic generation hold editor releases. AI Mask requests models lazily through a sidecar. EndImage and Close have different effects. | Share admission across these owners. Account for the sidecar on its actual adapter. Preserve the existing release callbacks. |

MX6 measured 8256 × 5504 on the Mac. One RGBA32F work image uses 727,056,384 payload bytes.
The flat eight-input case reported 5,089,394,688 warm live bytes and a backend peak of 7,270,609,004 bytes.
The nested two-input case reported the same warm live count and a peak of 7,997,642,900 bytes.
The pool retained the seventh cold allocation. The texture counts overlap the backend counts.
These are render measurements. They do not predict a particular export, physical residency or paging.

## Ownership and data flow

All new names below are proposals. Keep hardware accounting below edit and application code.

| Owner and proposed API | Input, result and lifetime |
| --- | --- |
| `vulkan/render_memory_manager.hpp` under `include/` and `vulkan/render_memory_manager.cpp` | The Vulkan context exposes one manager per physical adapter to all clients. `Inspect(heap)` reads usage, limits and outstanding claims. `TryReserve(demand)` checks and reserves all affected heaps and RAM together. It returns a scoped reservation or a reason. Coordinate the host cap across adapters. |
| `edit/runtime/compiler/render_memory_plan.cpp` | `PlanRenderMemory(plan, reads, geometry, mode, limits)` visits existing owners. It returns the ordered allocation, release and transfer actions or the first blocking operation. Keep actions with the bound request until completion. Use existing value indices. Never copy the graph or the cache. |
| `edit/runtime/vulkan/vulkan_memory_transfer.cpp` | Execute only approved actions on the owning command context. Own staging and host ranges until transfer completion or failure cleanup. The workspace keeps the bindings. |
| `app/render_memory_service.cpp` and `include/app/render_memory_service.hpp` | `InspectEditorMemory(edit, geometry)` returns the interactive and full-resolution reports together. `InspectOperation(operation)` describes other clients. Read limits from the manager. Neither query changes allocation state. |
| `app/editor_session_render_controller.cpp` | Supply the live edit through the existing session and render owner. Use the existing request completion path for the pair of results. |
| `app/export_service.cpp` | Continue to submit the full-resolution request. Pass the pipeline error through the existing result and progress paths. Keep normal file and queue operations here. Never query the manager or plan memory. |

The editor needs a consistent pair of scalar results after the worker releases its read of the edit.
Return only the active image identity, request context, measurements, estimates and stage rows.
Use existing owner lifetimes. Drop the result on image close or replacement. Never write it back into the document.
Use the following proposed fields. Return byte counts as unsigned integers in C++.
Keep byte arithmetic in C++. Format localized values only at the UI boundary.

| Report fields | Meaning |
| --- | --- |
| `currentDeviceBytes`, `retainedBytes`, `currentSwapBytes`, `lastFramePeak` | Identify the interactive allocations that the owner still holds, the retained subset, current RAM swap and the last completed peak. |
| `status`, `reason`, `mode`, `extent`, `photo`, `stage`, `owner` | Identify the operation, its result and the limiting item. Use existing node IDs when available. |
| `heapSize`, `budget`, `usage`, `reserve`, `pending`, `reclaimable` | Report the measured budget inputs per heap. Keep projected releases distinct from confirmed releases. |
| `withoutSwapPeak`, `plannedPeak`, `mandatoryPeak`, `additionalPeak`, `capacityForRequest` | Separate the original demand, planned demand, lower bound, new backing and available request capacity. |
| `configuredSwap`, `effectiveSwap`, `heldSwap`, `requestSwapPeak`, `stagingPeak`, `bytesOut`, `bytesIn` | Distinguish the user cap, effective cap, other claims, new swap demand and traffic. Staging contributes to the peak. |
| `stages`, `deficit`, `boundKind`, `unknownOwners` | Give each stage its peak event and contributors. Mark unknown quantities unavailable. Distinguish measured, estimated and proven values. |

Read the active edit through the editor session owner. Include unapplied preview changes that affect the current render.
Use the same effective operations for both reports. Obtain the full image geometry through the existing resolver.
Use the active document output transform and the full-resolution render path. Report these assumptions explicitly.
Do not apply the viewport crop, zoom or proxy resolution to the export estimate. Preserve the document crop.
An export recipe can change the actual output. A later render uses its own inputs and current budget.
Do not open an export dialog, create an export task or acquire a committed export snapshot to answer an editor query.
Recompute on the worker when effective inputs change. Use the current request completion and selection checks.
A query must not evict a cache entry, allocate a work image, load a model, submit GPU work or write a file.

### Accounting rules

1. Visit the real stage order. Emit acquire, bind, read, last use, completion, reuse and release events.
   Count each physical allocation once across aliases, leases, views and imported handles.
   Track each heap, pool block, suballocation and host allocation separately.
   A free range may serve compatible work inside a block. It gives no credit to another heap.
2. Use checked 64-bit sizes. Include row pitch, alignment, required usage, allocator growth, dedicated blocks and overlapping submissions.
   Use the Vulkan [buffer requirements](https://docs.vulkan.org/refpages/latest/refpages/source/vkGetDeviceBufferMemoryRequirements.html)
   and corresponding image requirements with the actual creation flags. Verify the feature before using the query.
   Resolve placement through the same allocator policy. Reserve a conservative upper bound where the exact block choice is unknown.
3. At each event count the physical bytes still held. Add only new backing storage.
   A completed read permits reuse under the existing dependencies. It does not prove that the allocator returned a block.
   Require [device completion](https://docs.vulkan.org/refpages/latest/refpages/source/vkFreeMemory.html) before releasing submitted storage.
   Include outputs that overlap their inputs. Keep the event and contributors at each peak.
4. Use the current [per-heap process budget and usage](https://docs.vulkan.org/refpages/latest/refpages/source/VkPhysicalDeviceMemoryBudgetPropertiesEXT.html).
   Compare **incremental** growth with headroom. Never add live backend bytes to usage that already includes them.
   At one accounting boundary, reconcile observed allocations with the manager's committed blocks.
   Count the larger of reported usage and known covered commitments. Protect newly committed bytes until reconciliation.
   Charge outstanding allocations only for the part outside this amount. Avoid double charging imported display images.
5. Track sidecar work separately from process usage. Reserve future growth on the correct adapter before dispatch.
   Reconcile completed growth with a fresh budget and provider measurements. Keep a separate ceiling for all AltRaw clients on that adapter.
   Do not subtract the same external usage from an already reduced process budget.
   For opaque providers require a workload estimate with measured margin or a provider limit.
   Mark estimates as estimates. Missing evidence blocks only the affected request.
6. Serialize admission and changes to commitments. Convert a claim to an allocation exactly once.
   Do not hold the manager lock across a GPU wait, callback, sidecar call or editor release.
   Ask the resource owner to release idle capacity. Recheck after completion. Do not credit a pending release.
   Recheck before each new block and at stage boundaries. If the budget shrinks, plan the remaining work from its actual locations.
   Stop before excess growth if the remaining work cannot fit. Never start an extra render.

```text
heap limit          = max(0, min(heap size, process budget) - reserve)
new heap headroom   = max(0, heap limit - reconciled usage - outstanding process claims)
host ceiling        = min(user cap, held swap + max(0, available RAM - host reserve - pending normal RAM))
new swap headroom   = max(0, host ceiling - held swap - outstanding swap claims)
request peak        = max over events of unique physical bytes held for this request
process peak        = max over events of process base plus net growth after actual releases
```

Apply any stricter backend limit in its own accounting domain. Use saturating subtraction and checked addition.
Check the shared physical limit and every affected heap independently. Include host-visible device-local staging in both relevant checks.
Do not sum the two domains to infer physical use. Show a separate no-swap peak and a planned peak.
Report a byte bound, its basis and unknown components. The driver can change the budget after admission.

### Execution policy

1. Resolve the actual output, cache decisions and legal order through the existing compiler.
   Use a cold full-resolution estimate for the live edit. On actual runs, account for compatible blocks already held.
   Simulate the editor release that the operation requires. Keep its projected savings separate until the owner confirms release.
2. For export, release dead work at the earliest safe boundary. Prefer direct reuse before another allocation.
   Return unused blocks under pressure, including retained export memory. Keep queue reuse only within the remaining limit.
   For interaction, preserve warm capacity and published images. Reclaim idle, unreferenced capacity first.
   Never discard a required cached input or the displayed result. Avoid a wait or a transfer on an unchanged warm frame.
3. Compute the simultaneous mandatory set for each indivisible operation.
   Include all input bindings, distinct outputs, private scratch, pinned resources, pending uses and minimal transfer workspace where needed.
   If this set exceeds the limit even after legal releases, return `DeviceLimit` with the operation and deficit.
4. For a remaining excess, consider only completed, immutable live values with a gap before their next read.
   Include transferable scene buffers, contributions and mask images. Respect the owner of each alias.
   Exclude active reads, active writes, presentation leases, imported resources, opaque model memory and any non-transferable binding.
   A dead value needs no copy. Moving a value must make compatible capacity reusable or actually free a block.
5. Try longer gaps first. Break ties by useful bytes released, transfer cost and stable value index.
   Simulate the full timeline including return copies, simultaneous staging and later peaks.
   Reassign compatible slots for split lifetimes. Preserve semantic ports, reduction order and all observation reads.
   If the first choice fails, explore other legal placements for this order. Prune equivalent and dominated states.
   Prefer no transfer, then fewer bytes moved, then fewer waits. Use a deterministic search allowance.
   Distinguish an inconclusive search from a proven shortage. Do not claim a global minimum from one schedule.
6. Reserve both budgets before execution. Copy out in bounded chunks. Wait for completion before reusing the source.
   Restore the exact bytes before the next read. Rebind the new address and image layout before recording that consumer.
   Keep the RAM range until the last upload completes. Release it promptly.
   Preserve format, pitch, channels, synchronization and non-coherent flush or invalidate requirements.
   Use one host allocation per value when direct transfer into its final range is possible.
   Charge additional staging only when the transfer actually needs it.
7. If no legal placement fits the RAM limit, return `SwapLimit` before execution.
   Report a proven deficit or the cost of a known feasible plan with a larger limit. Label these differently.
   If no transfer can help, report the device constraint. If the search cannot decide, return `Unresolved`.
   Do not convert admission errors to Vulkan allocation failures. Keep the one actual out-of-device-memory retry of #1301.
   Clean up first. Recheck the identical request before that retry. Propagate a second failure.

### Example for the simulator

Assume 6 GiB for the request after other commitments. A later reader needs a 1 GiB branch.
During the gap another operation needs 5.75 GiB. The no-swap peak is 6.75 GiB.
Assume the copy uses 64 MiB of host staging outside that heap. Both transfer boundaries have room on the GPU.
The planner can move the whole branch. Swap peaks at 1,088 MiB. Traffic totals 2 GiB.
A 1,024 MiB cap fails despite a device deficit of only 768 MiB.
If the operation itself reads that branch, all 6.75 GiB must coexist. No RAM limit can solve this case.
These numbers describe a synthetic schedule only.

## Editor information and pipeline errors

The interactive report measures current allocations. It distinguishes retained capacity from active use.
Keep the most recent completed frame peak separate from the current allocation count.
Identify any pending frame. Never present usage from the previous photo as a measurement of a new photo.
The full-resolution report simulates the same edit with the export release policy. Keep both numbers independent.
They describe different execution modes. Never add them together or reserve capacity for the estimate.

| Result | Meaning for the caller |
| --- | --- |
| `Fits` | The request fits without a transfer to RAM. |
| `UsesSwap` | The pipeline can perform the transfers automatically. Return the swap peak and transfer bytes. |
| `Busy` | A temporary claim prevents placement. Identify the holder. Preserve the existing task scheduling rules. |
| `DeviceLimit` | The mandatory working set exceeds available device capacity. Identify the operation and deficit. |
| `SwapLimit` | The allowed RAM cannot hold the required copies. Include the effective limit and evidence for the required amount. |
| `Unresolved` | A required bound is missing or the search could not decide. Identify the cause. |

A forecast cannot prevent editing, saving, queueing or starting an export.
A user can export without ever requesting the report. An earlier forecast can differ from the actual result in either direction.
The pipeline plans each real request when it executes. Reject only that execution if it cannot satisfy the limits.
Do not request confirmation before swapping. Do not add an export warning or a separate memory check for a batch.

### Request paths

- Editor inspection follows the live session, the interactive counters and the full-resolution simulation.
  Return both results to the caller. A missing estimate leaves the interactive measurement available.
- Export follows `RunExportRenderTask`, the existing scheduler, the pipeline and the download.
  On success, the writer receives the pixels. Preserve ordinary file validation and cleanup.
- On failure the pipeline creates the diagnostic. The render future passes it to `ExportResult` and the existing progress path.
  Preserve the category, stage, cause and any byte details through `ExportErrorRecord`.
  Use shared diagnostics for classification. Never parse a budget, recommend a change or retry memory planning inside export.
  Keep existing batch behavior and completed outputs. Release the failed request's resources.

### UI scope for #1737

Provide both reports during editing. #1737 owns the normally hidden menu that opens on hover.
It also owns yellow and red icon feedback for warnings and errors.
The user will specify the interaction, severity mapping and visual design in #1737.
This plan supplies the facts and error reasons only. Do not add controls, settings, icons or export reminders here.

## Implementation sequence

Read AGENTS.md, applicable skills and current development rules before implementation.
Use #1742 for RM1–RM6. Stack the remaining work above it to keep each PR below 10,000 additions.
Keep #1741 for both PRs and commit each completed step to the active branch.
Keep the original Mixer records and #1737 separate. Record implementation evidence here and progress in #1741.
Estimates include code, tests, build files and documentation. Split a step before it risks 2,000 changed lines.
Check cumulative additions against the 10,000-line PR limit after each step. Reuse existing owners and test fixtures.

| Step | Deliverable and reason for separation | Requires | Changed lines | Status |
| --- | --- | --- | ---: | --- |
| RM1 | Shared accounting and simulated heaps, independent of rendering | MX6 | 900–1,350 | Complete |
| RM2 | Input and Develop requirements, including RAW workspaces | RM1 | 900–1,450 | Complete |
| RM3 | Scene lifetimes and early export release before DRT | RM2 | 950–1,500 | Complete |
| RM4 | Film Print, DRT, Post and output substeps with private storage | RM3 | 1,150–1,700 | Complete |
| RM5 | Offline placement and refusal proofs before device transfers | RM4 | 1,050–1,600 | Complete |
| RM6 | Vulkan transfers, binding repair and cleanup | RM5 | 1,150–1,750 | Complete |
| RM7 | Cross-client reservations, model lifetimes and pipeline errors | RM6 | 1,150–1,750 | Complete |
| RM8 | Current interactive usage and full-resolution estimates for the editor | RM7 | 1,100–1,650 | Complete |
| RM9 | Stress simulations and measured resource checks across clients | RM8 | 850–1,350 | Complete |

Use the matching command in [Verification](#verification) for each step.
Run the named cases below in addition to existing owner and direct caller tests.
The cases, files marked new and APIs above are proposed. Register the cases in the listed targets.
Each empty record uses the [completion format](#completion-format).

### RM1 — Share accounting across one adapter

1. Add the manager to `vulkan/vulkan_context.cpp` and `vulkan/CMakeLists.txt`.
   Move budget sampling and reserve arithmetic out of `edit/runtime/vulkan/vulkan_backend.cpp` into this owner.
   Keep allocation and destruction with the backend. Preserve current reporting until all managed paths can use the new decisions.
2. Add a deterministic heap and host provider in the new `tests/edit/runtime/render_memory_test_support.hpp` under `altraw/`.
   Accept allocation, block growth, reuse, free, pending completion, reserve and external budget events.
3. Add a new host target `RenderMemoryPlanTest` in `altraw/tests/edit/CMakeLists.txt`.
   Allow a no-device run. Check ledger invariants after each event.

Success flows from two clients through one reservation check to allocation and release.
Failure returns a reason to the second client and preserves the first reservation.
Run `Test-RenderMemory 1`.

- `TwoClientsCannotReserveTheSameLastBlock` interleaves two checks and admits only one.
- `AllocationReplacesItsClaimOnce` exercises delayed usage updates and a retained block.
- `SharedHeapCountsImportedStorageOnce` checks aliases and distinct adapters.
- `ReserveAboveBudgetLeavesZeroHeadroom` checks underflow, exact fit and one byte over.
- `UnknownBudgetAndOverflowPreventReservation` checks empty evidence and multiplication overflow.

- [x] Final commitments equal the initial commitments after success, refusal and failed acquisition.

##### RM1 completion record (2026-12-25)

**Complete** on `feature/render-memory-planning` above `7e81b9493`. The context owns one
`RenderMemoryManager` for the selected physical device. The host lock covers the whole request
across heaps, ordinary RAM and swap. Live contexts share the process RAM policy.
The manager reads raw `VK_EXT_memory_budget` for reservations because VMA can estimate a missing budget.
Existing backend reports still use VMA. The backend keeps allocation, destruction, application limits,
cumulative warnings and the device error path.

- Success follows `VulkanContext::RenderMemory` → `TryReserve` → `Reservation::Commit` →
  shared block references → last reference after completion → returned capacity.
  A block represents one acquisition or a group with one physical lifetime. Reuse keeps the reference.
- Failure follows the same check → busy with the holder, a limit with its deficit, or missing evidence →
  no partial reservation. Failed acquisition drops the uncommitted reservation.
- Integrated GPUs share RAM. Count their backing once in each applicable limit and allow zero swap.
  The default discrete cap is the smaller of 4 GiB and one eighth of RAM.
  RM1 used a 2 GiB RAM reserve. RM9 changed the default to 512 MiB.
  A manager can also take an explicit cap, including zero.
- A reverse-order simulation initially reported zero free bytes instead of 16. The older claim
  restored a base of 40 after an unrelated release reduced it to 8. Commit now accounts for
  the lower observation while protecting growth that the driver has yet to report.

**Windows Debug verification.** Run `Test-RenderMemory 1` from [Verification](#verification).
Set `$env:LINK='/CGTHREADS:2'` and add `$PWD/vcpkg/installed/x64-windows/debug/bin` to PATH
for this cache. All four builds, discovery and serial CTest exited 0. The test DLLs matched the build.
CTest discovered 62 cases. Execution took 24.39 s. 61 passed, none failed, one skipped and none disabled.

| Target | Passed / discovered | Evidence |
| --- | ---: | --- |
| `RenderMemoryPlanTest` | 10/10 | All five named cases above, rollback across heaps and RAM, shared swap, budget changes, policy limits and reverse commit order |
| `VulkanContextTest` | 7/8 | Device selection, shared manager and validation. Windows skipped the macOS display case. |
| `GpuDagVulkanWorkspaceTest` | 38/38 | Existing allocation limits, diagnostic values, reuse, submission lifetime and readback |
| `VulkanBackendErrorTest` | 6/6 | Existing failure records, cache release and one retry on device memory failure |

**Simulation.** Set `VK_DRIVER_FILES` and `VK_ICD_FILENAMES` to a nonexistent manifest.
Run `build/debug/altraw/tests/edit/RenderMemoryPlanTest_runtime/RenderMemoryPlanTest.exe` (10/10)
and repeat with `--gtest_filter=RenderMemory.TwoClientsCannotReserveTheSameLastBlock --gtest_repeat=500 --gtest_fail_fast`
(500/500). Both exited 0. Two clients competed for the last 100 bytes. Only one held them.
A separate exact fit used 128 host bytes including 64 bytes of staging. Failed acquisition returned both heaps and RAM.

**Live sampling.** Set `ALCEDO_VULKAN_DEVICE` to `RTX` and then `Iris`.
Run `ctest --test-dir build/debug -j 1 -R '^VulkanContextTest\..*ClientsShareReservationsOnTheSelectedDevice$' --no-tests=error -V`.
Both runs passed with validation on and exit 0. Each used heap 0 and a single 536,870,912-byte reserve.

| Adapter | Driver | Heap bytes | Budget bytes | Usage bytes |
| --- | --- | ---: | ---: | ---: |
| NVIDIA GeForce RTX 3080 Laptop GPU | 610.62.0.0 | 8,405,385,216 | 7,600,078,848 | 3,125,248 |
| Intel Iris Xe Graphics | 101.7092 | 17,024,516,096 | 16,219,209,728 | 221,184 |

**Scope.** The manager implementation has 416 lines. The existing backend (1,460 lines) gives up
budget sampling. The context (1,068 lines) manages its lifetime. The new test and provider have 275 and 90 lines.
The live checks sample limits and exercise reservations. They do not measure render peaks or physical residency.
RM6 and RM7 cover enforcement and client integration. No manual UI, full suite, Linux or macOS run.

**RM1 test inventory.** The following checks ran in the Windows Debug group above.

<details><summary>RenderMemoryPlanTest · 10 passed</summary>

```text
TwoClientsCannotReserveTheSameLastBlock  Only one client reserves the last 100 bytes.
AllocationReplacesItsClaimOnce  The allocation replaces the claim once and stays charged through its last reader.
SharedHeapCountsImportedStorageOnce  Imported views share one charge while distinct adapters keep separate heaps.
ReserveAboveBudgetLeavesZeroHeadroom  A large reserve leaves zero capacity and exact fits succeed.
UnknownBudgetAndOverflowPreventReservation  Missing measurements and size overflow prevent admission.
FailureOnAnotherHeapOrHostReturnsEveryClaim  A failed acquisition returns all claims together.
AdaptersShareSwapAndAccountForPendingNormalRam  Swap and ordinary RAM share one physical limit across adapters.
ExternalPressureCannotSpendPendingOrSubmittedStorage  A budget reduction preserves unfinished work and blocks excess growth.
AutomaticAndZeroSwapCapsPreserveTheHostReserve  Automatic and zero caps keep the host reserve intact.
ReverseCommitOrderUsesTheLowerObservedBase  Reverse commits preserve a confirmed reduction in unrelated usage.
```
</details>

<details><summary>GpuDagVulkanWorkspaceTest · 38 passed</summary>

```text
RenderDeviceTemplatesInstantiateForVulkan  The Vulkan device supports the render templates.
UploadedRgba32fImageDownloadsWithEqualValues  RGBA32F values survive upload and download.
R32fAndR8ImagesDownloadWithEqualValues  R32F and R8 values survive readback.
R8DirtyRectangleUploadChangesOnlyTheRectangle  A partial R8 upload preserves adjacent texels.
BufferRangeUploadsAndDownloadsAtItsOffset  The buffer transfer respects its offset.
QueuedBufferDownloadArrivesWithTheNextWait  The next wait completes a queued download.
BufferFillWritesTheValueOnlyInItsRange  The fill stays inside its byte range.
TextureRegionCopyKeepsTheTexelsOfTheRectangle  The copy preserves the selected rectangle.
ImageCopiedThroughABufferAndAnImageKeepsEveryTexel  Both copy operations preserve every texel.
HostUploadKeepsItsBytesAfterTheCallerReusesTheStorage  The transfer retains the original host data.
ParameterArenaUploadsTheBoundSlotOnce  The arena uploads the bound slot once.
TransientArenaRewindsToTheSameDeviceAddress  The arena reuses its previous address after rewind.
BufferAboveTheMaxSlabSizeIsRejectedWithTheLimit  The error reports the maximum slab size.
SecondRenderOfOnePlanAllocatesNoImageAndNoBuffer  A repeated render reuses the images and buffers.
TextureInAnUnfinishedSubmissionIsNotReleased  An unfinished submission retains its texture.
ReleasedTextureStaysAliveUntilItsBatchIsComplete  The batch keeps released textures until completion.
KeptMemoryHoldsTheNextResourceThatFitsIt  The next compatible resource reuses retained memory.
KeptMemoryIsReleasedWhenTheKeepEnds  The backend returns retained memory when retention ends.
KeptMemoryThatTheNextUseDoesNotTakeIsReleasedAtTheUseAfter  The backend releases unused capacity after one further use.
AllocationAboveTheApplicationLimitReleasesTheKeptMemoryFirst  The backend reclaims retained bytes before enforcing the application limit.
AllocationAboveTheLimitReleasesOnlyTheKeptMemoryItNeeds  Reclamation stops when the request fits.
MemoryKeptOutsideTheDeviceIsReleasedWithTheKeptMemory  The backend also releases externally retained memory.
BandedDownloadOfTheExportSplitKeepsEveryRow  Banded readback preserves all export rows.
AllocationAboveTheBudgetReportsSizeAndBudget  The error reports the allocation size and heap budget.
AbortedFrameReleasesOnlySafeSlots  An aborted frame keeps slots that still have readers.
FailedEncodeDoesNotAdvanceTheCompletedSubmission  An encode error preserves the completion point.
FailedParameterUploadKeepsTheBytesQueuedForTheNextUpload  The failed upload retains its pending bytes.
SecondCommandContextCannotRecordWhileTheFirstRecords  Only one command context can record at a time.
AiMaskEdgeWithoutWorkFailsAndRecordsNothing  Missing mask work prevents command recording.
DispatchWritesEachTexelAndCountsOneDispatch  One dispatch writes every texel.
CopyAfterADispatchReadsTheWrittenTexels  The copy sees the preceding dispatch results.
DispatchWithAnImageForAnotherBindingIsRejected  The backend rejects an incompatible image binding.
DispatchWithAnotherPushConstantSizeIsRejected  The backend rejects an incompatible push constant size.
DispatchOfZeroWorkgroupsRecordsNoCommand  Empty dispatches produce no commands.
SecondDispatchOfOneKernelCreatesNoPipeline  A repeated dispatch reuses the pipeline.
FreedMemoryStaysUntilEachEarlierSubmissionOfTheQueueIsComplete  Release waits for all earlier submissions.
FreedMemoryGoesAtOnceWhenTheDriverNeedsNoWait  The backend frees memory immediately when the driver permits it.
MemoryThatAnotherBackendFreesStaysUntilARunningDispatchCompletes  A running dispatch protects memory across backend instances.
```
</details>

<details><summary>VulkanBackendErrorTest · 6 passed</summary>

```text
PipelineThatDoesNotCompileGivesItsBackendRecord  A compile failure reports the backend error.
LostDeviceGivesItsBackendRecord  Device loss retains its error category.
OutOfDeviceMemoryOnceRendersAfterTheCacheRelease  One memory failure permits a retry after cache release.
FullSizeRenderOutOfDeviceMemoryTwiceGivesAFunctionRecordWithRetry  A second full-size failure reports the retry.
SmallestPreviewOutOfDeviceMemoryTwiceGivesABackendRecord  A second failure at the smallest preview reports a backend error.
RenderGivesTheKernelMissingBackendRecord  A missing kernel retains its diagnostic.
```
</details>

<details><summary>VulkanContextTest · 7 passed</summary>

```text
CreateOnLocalGpuReportsVulkan13AndAComputeQueue  The selected device supports Vulkan 1.3 and compute.
ClientsShareReservationsOnTheSelectedDevice  Two clients see the same pending bytes and release.
DeviceNameFilterSelectsTheMatchingDevice  The name filter selects the requested device.
SingleQueueDeviceGivesThePipelineQueueZeroOfItsGraphicsFamily  The pipeline selects queue zero on a single-queue device.
FilterThatMatchesNoDeviceThrowsAndLeavesNoContext  A failed selection leaves no context.
InvalidApiUseIsCountedAsAValidationError  Validation counts invalid API use.
SecondCreateThrowsAndKeepsTheFirstContext  A duplicate creation preserves the original context.
```
</details>

### RM2 — Describe input, RAW and Develop work

1. Extend the request planning path in `include/edit/runtime/detail/renderer.inl.hpp`.
   Use the resolved sensor, crop, geometry and output extents. Distinguish raster input and RAW input.
2. Share allocation descriptions with `edit/input/raw_input_loader.cpp`, the selected RAW operators,
   `edit/runtime/vulkan/vulkan_develop_pass.cpp` and `edit/input/ai_denoise_model_session.cpp`.
   Include upload staging, mosaic planes, demosaic scratch, neural tiles, model workspace, resampling and AP1 destinations.
   Preserve the current algorithm and tile decisions. Count the actual neural session lifetime.
3. Emit release events at existing completion points. Carry only required outputs and retained capacity into the next stage.
   Check model bounds against the active provider. Mark missing data explicitly.

Source correction at `f5649fe2b`. The tree has no `raw_processor.cpp`. RawInputLoader prepares the host plane.
ExecuteVulkanDevelop selects the GPU operators. The denoise provider supplies measured tile estimates.
Report unavailable provider data explicitly. Use the existing command boundaries and keep driver allocation
requirements separate from later placement and process budget checks.

Success goes from resolved geometry through the selected input operators to the Develop output.
A missing bound returns the owner and stage before GPU allocation. Keep the existing image.
Run `Test-RenderMemory 2`.

- `CroppedExportStillCountsSensorStorage` keeps the full sensor extent where the input requires it.
- `RasterInputOmitsRawScratch` checks that the chosen path alone contributes bytes.
- `NeuralTileOverlapsItsSessionOnce` checks cold, held and released sessions.
- `GeometryReleaseWaitsForTheLastReader` delays completion across the camera conversion.

- [x] Each input path explains its peak and the exact bytes carried into the scene.

##### RM2 completion record (2026-12-25)

**Complete** on `feature/render-memory-planning` above `f5649fe2b`. The renderer inspects a cold
frame from the prepared pixel layout. This step describes requirements. It leaves render settings,
resource creation, submission, placement and admission with their existing owners.

- Success follows `Renderer::InspectInputMemory` → `DescribeInputMemory` → optional UtNet2 run
  description → static graph and frame geometry → selected sensor, lens and geometry work →
  camera or display conversion → AP1 and the storage still held at scene entry.
  Each event identifies the stage, action, range and live byte totals. A range refers to its backing
  index across reuse. Last use alone cannot make a pending range available.
- Failure follows the same query → missing provider or tile bound, unsupported layout, overflow
  or missing Vulkan maintenance4 data → stage, owner and reason with no partial plan. The query
  leaves the current image untouched. Missing model data stops the query before Vulkan inspection.
- Share pixel layouts, packed weight sizes, tile selection, Develop work sizes, command boundaries
  and Vulkan create information with execution. Query driver sizes, alignment, type bits and dedicated
  requirements without creating resources. Track the larger of resident and selected session bytes
  once. Keep provider bytes separate until adapter placement. Staging is part of host memory.
- Timed export uploads depend on future completion times. Mark their conservative bound explicitly
  with `banded_upload_bound`. Charge one 4 MiB minimum chunk per started 1 MiB unit. Actual chunk
  reuse can reduce that total. Ordinary uploads trace chunk use and reuse at completion.
- The first raster check found 11,532 extra bytes. Replacement now retires the old parameter arena
  immediately when no recorded command can read it. The X-Trans test now uses the training pattern
  for success and checks rejection of an incompatible pattern separately.

**Windows Debug verification.** Run `Test-RenderMemory 2` from [Verification](#verification).
Set `$env:LINK='/CGTHREADS:2'` and prepend `$PWD/vcpkg/installed/x64-windows/debug/bin` to PATH.
The six builds, discovery and serial CTest exited 0. The first run took 192.76 s. Of 434 cases,
432 passed, two skipped, none failed and none were disabled. One skipped case passed on rerun.

| Target | Passed / discovered after rerun | Evidence |
| --- | ---: | --- |
| `RenderMemoryPlanTest` | 20/20 | All four named cases above, release order, reuse, unsupported inputs, overflow and RM1 |
| `GpuDagRawInputTest` | 354/355 | Source selection, scratch, cache and binding. Film Grain lab data was unconfigured. |
| `GpuDagGeometryTest` | 28/28 | Crop, region, render scale and reference mappings |
| `VulkanDevelopTest` | 18/18 | Selected kernels, transient use and driver allocation checks |
| `VulkanNeuralDevelopTest` | 8/8 | Tile geometry, model loading, failures and output |
| `AiDenoiseRenderTest` | 5/5 | Model output, errors and progress, including the FP16 rerun |

Set `$env:ALCEDO_AI_DENOISE_TEST_ASSETS="$PWD/build/tmp/dn6/assets"` for the real model.
Run `ctest --test-dir build/debug -j 1 -R '^AiDenoiseRenderTest\..*RawPhotoRendersWithTheFp16GraphOfThePlatform$' -V --no-tests=error`.
It passed in 22.79 s (exit 0). DirectML processed 7,952 × 5,304 pixels in six tiles of size 1,536.
The first session took 0.369 s to prepare. This verifies inference and reuse. Provider residency remains unmeasured.
`FilmGrainPlanLabTest.LabValuesAreConfigured` requires `ALCEDO_FILM_PRINT_EXPECTED_DIR` at configure time.

**Direct callers.** Keep the same assets and repeat the build, discovery and CTest commands in
`Test-RenderMemory` with `$targets = 'UtNet2TileLoopTest AiDenoiseLoaderTest VulkanGeometryColorTest'.Split(' ')`
and `$targets += 'VulkanContextTest GpuDagVulkanWorkspaceTest UtNet2DirectMlTest'.Split(' ')`.
All six builds, discovery and CTest exited 0. Of 109 cases in 55.50 s, 108 passed and the macOS
display test skipped on Windows. None failed or were disabled.

**Simulation.** Set both `VK_DRIVER_FILES` and `VK_ICD_FILENAMES` to an absent manifest and run
`build/debug/altraw/tests/edit/RenderMemoryPlanTest_runtime/RenderMemoryPlanTest.exe`.
All 20 passed in 930 ms (exit 0). A synthetic 12,000 × 8,000 layout passed the 256 MiB LMMSE
threshold without allocating pixels. The wait retires codes and differences while RGB planes remain.
A simulated 1,536 tile held 2,704 MiB including its session. Tests cover cold, reused and released storage.

**Live Vulkan measurements.** Set `ALCEDO_VULKAN_DEVICE` to `RTX` and then `Iris`. Run
`ctest --test-dir build/debug -j 1 -R '^VulkanDevelopTest\..*InputInspection' -V --no-tests=error`.
Both passed with validation on (1.20 s and 1.49 s, exit 0). For 1,024 × 768 Bayer LMMSE the isolated sensor pass
excludes the scene parameter arena. Compare its recorded allocation bytes before the first wait.
The query created no GPU buffers or images, allocated no device memory and issued no commands or waits.

| Adapter and Windows driver | Highlights | Sensor predicted / recorded (bytes) | Estimated input peak | Estimated scene entry |
| --- | --- | ---: | ---: | ---: |
| RTX 3080 Laptop 32.0.16.1062 | Off | 14,844,272 / 14,844,272 | 24,973,328 | 24,973,328 |
| RTX 3080 Laptop 32.0.16.1062 | On | 30,465,968 / 30,465,968 | 30,469,952 | 24,973,328 |
| Iris Xe 32.0.101.7092 | Off | 14,942,592 / 14,942,592 | 25,169,984 | 25,169,984 |
| Iris Xe 32.0.101.7092 | On | 30,564,288 / 30,564,288 | 30,568,320 | 25,169,984 |

All four differences were zero. Highlights add RGB planes and reconstruction scratch. Without
highlights the retained sensor and AP1 drive the peak. Upload staging adds 4,194,304 host bytes.
The last two columns describe device ranges. They exclude allocator block growth and process residency.

**Scope.** The inspection implementation has 612 lines and its host tests have 314. The existing
backend (1,440 lines) shares allocation descriptions. The context (1,069 lines) enables maintenance4
when available. The additional live test and shared layouts take this step above its original estimate
and below 2,000 changed lines. RM5–RM7 cover placement and enforcement. No full suite, manual UI,
Linux, macOS or Core ML run.

### RM3 — Release completed scene work

1. Extend `edit/runtime/compiler/frame_reads.cpp`, `work_slot_allocator.cpp` in the same directory and
   `include/edit/runtime/bound_scene.hpp`. Share the read decisions without mutating live bindings during inspection.
2. Describe Grade scratch, mask coverage, R8 unions, probes, LUTs, parameters, contributions, Mixer status and reduction storage.
   Keep the root reads after recording. Include pending device readers and retained pool capacity.
3. In `include/edit/runtime/plan_executor.hpp` retire completed export members before DRT.
   Use the existing synchronization and Mixer status check. Keep only actual later inputs and required leases.
   In `include/edit/runtime/scene_work_image_pool.hpp` separate safe member reacquisition from whole-pool reset.
   Leave warm interactive members reusable. Confirm actual block reuse or release through RM1.

Success goes from bound reads through last use and completion to a smaller DRT entry set.
A failed Mixer status stops before DRT. Keep previous published leases and release unpublished work safely.
Run `Test-RenderMemory 3`.

- `FlatMixersReuseSlotsAtTwoFourAndEightInputs` checks legal ordered reduction and stable capacity.
- `ColdNestedMemberStaysWarmOnlyWhenAffordable` distinguishes allocation capacity from logical demand.
- `ExportRetiresDeadMembersBeforeFilmPrint` checks the entry set and physical blocks.
- `ProbeAndMaskAliasesKeepTheirLastReader` checks an aliased input, partial cache hit and delayed observation.
- `FailedMixerCannotPublishOrReleaseAReferencedImage` checks cleanup after status failure.

- [x] The simulated trace matches the actual owner transitions for interactive, region and export requests.

##### RM3 completion record (2026-12-25)

**Complete** on `feature/render-memory-planning` above `579e3211a`. Moving the shared mask
and allocation logic made the diff larger than the estimate. Split the work into two commits
on the same branch. The first changes execution and the pool. The second adds inspection
and compares the predictions with execution.

- Execution follows `BoundScene` → `BindFrameReads` → `ScheduleFrameWork` → `PlanExecutor`.
  The scheduler records each owner's last read once. The executor checks Mixer status at the
  existing completion before DRT. Without pending Mixer work it uses the existing queue wait.
  `DisplayInputs` protects the DRT source and later readers. `ReleaseExcept` retires the other
  members. `PrepareWrite` permits allocation on the next write to one destination.
  After the probes, completion permits the final release and successful publication.
- A nonfinite Mixer result stops at `MixerDispatch::Complete`. `CancelRender` discards
  unpublished work. The error reaches the reporter and caller before DRT. An outstanding
  lease on the previous display keeps its pixels. The next valid render publishes normally.
- `Renderer::InspectInputMemory` can continue from AP1 into `TraceScene`. For an isolated
  scene, `DescribeSceneMemory` accepts validated handles and existing pool capacities.
  Both paths use the same read decisions, Grade schedule and mask expression as execution.
  Inspection has its own parameter arena. It does not bind workspace images or bake a LUT.
  Missing requirements return the stage, owner and reason without a partial result.
- The trace separates retained capacity, ordered reuse, the last reader and device completion.
  It counts a shared handle once. Kept ranges must match the Vulkan allocation priority.
  A smaller view can reuse a larger buffer. Interactive execution can keep one spare if the
  application limit and the shared heap leave room for another scene image.
- The first run exposed two errors in inspection. The cache owns a reference independently
  of an R8 union. The geometry port supplies the mask grid. Only the range port reads pixels.
  The Film Print case now runs in the target that installs the schema 11 resources.

**Windows Debug verification.** Use the environment from RM2. Run `Test-RenderMemory 3` with
`$targets += 'VulkanDrtTest VulkanGradeDetailTest VulkanContextTest VulkanExportTest'.Split(' ')`
before the build loop. The group now includes `VulkanFilmPrintTest` for the real print resources.
The 12 builds and discovery exited 0. Serial CTest took 266.40 s (exit 8).
Of 606 cases, 599 passed, one failed, three skipped and three were disabled.
After one isolated rerun, 600 passed and no failures remained.

- The 5512 × 8272 export exceeded 8 ms on RTX in runs 0 and 2. Submission 5 took 11.319 ms
  and submission 3 took 8.756 ms. The log did not identify the kernels. See
  [#1308](https://github.com/zidage/AltRaw/issues/1308). The timing limit and split code are unchanged.
  With `ALCEDO_VULKAN_DEVICE=RTX`, rerun
  `ctest --test-dir build/debug -j 1 -R '^VulkanExportTest\.VulkanExportTest\.FullResolutionExportStaysInTheSubmissionBudget$' -V --no-tests=error`.
  It passed in 7.38 s (exit 0). Maxima were 7.190, 5.844 and 6.543 ms. Timing remains variable.
- The Mixer sensor benchmark requires Release. The Film Grain lab requires configured reference
  data. The macOS display test requires macOS. CTest disabled two Grade cost and region cases
  and the Film Print cost case. All five named RM3 checks passed in the first group run.

**Simulation.** Set `VK_DRIVER_FILES` and `VK_ICD_FILENAMES` to an absent manifest. Run
`build/debug/altraw/tests/edit/RenderMemoryPlanTest_runtime/RenderMemoryPlanTest.exe`.
All 25 cases passed in 388 ms (exit 0). Two, four and eight inputs used the same number of
members. A constrained nested request gave back one spare. A delayed probe kept two members
through DRT. An unsupported R8 requirement stopped inspection at the responsible binding.

**Live Vulkan measurements.** Use the default heap reserve of 512 MiB. Run the command below
with `ALCEDO_VULKAN_DEVICE` set to `RTX` and then `Iris`. Validation was active on both.
All 15 cases passed on each adapter (6.33 s and 10.60 s, exit 0). No cases skipped or disabled.

```powershell
$pattern = '^(VulkanFilmPrintTest\.VulkanFilmPrintTest\.ExportRetires|RenderMemoryPlanTest\.SceneMemory\.|VulkanPrimaryGradeTest\.VulkanMixer\.(NestedMixersKeep|RegionAndInteractive|FailedMixerCannot)|GpuDagRawInputTest\.SceneWorkImagePool\.)'
ctest --test-dir build/debug -j 1 -R $pattern --no-tests=error -V
```

| Windows adapter and driver | Full view, predicted / actual | Warm region, predicted / actual | Export at DRT, predicted / actual |
| --- | ---: | ---: | ---: |
| RTX 3080 Laptop 32.0.16.1062 | 299,520 / 299,520 | 299,520 / 299,520 | 49,920 / 49,920 |
| Iris Xe 32.0.101.7092 | 299,520 / 299,520 | 299,520 / 299,520 | 49,920 / 49,920 |

The table measures scene pool capacity in bytes. The 33 × 48 region reused six 65 × 48
buffers. Inspection changed no allocations, submissions or waits. At the application limit
the backend declined a spare. Film Print kept one of six members and acquired a new destination
on demand. The nested export kept two members for the display and the delayed Grade sample.
The delayed sample agreed with interactive execution within 0.00001 per channel.

A new scene buffer reused kept memory with no growth in allocator bytes or block bytes.
Releasing all kept allocations returned 475,392 bytes to VMA on each adapter. This includes
other resources. VMA kept its blocks at 32 MiB on RTX and 96 MiB on Iris. The pool reduction
of 249,600 bytes does not measure a reduction in process residency.

**Scope.** The comparison covers scene owners at the handoff. Grade and mask scratch sizes
are simulated. RM4 covers private DRT, Film Print, Post and download storage. No full suite,
Release benchmarks, manual UI, Linux or macOS run.

### RM4 — Include Film Print, DRT, Post and export output

1. Use `MakeDrtPostSchedule`, `DrtWriteSequence` and `DrtPostExecutor` to emit actual destinations.
   Cover ALDRT, ACES, Film Print, enabled Post operations, LUTs, diffusion, blur, sharpening, grain and their private scratch.
2. Extract shared plane decisions from `edit/runtime/vulkan/vulkan_film_print_pass.cpp`.
   Use the same decisions for counting and recording. Include FP1–FP6, scan, tables, optional blur, grain and reduced extents.
   Use `ALCEDO_VK_FP_TEXEL_BYTES` for its planes. Include retained tables only once.
3. Trace the output through `VulkanBackend::DownloadTexture2DInBands` until the pipeline returns host pixels.
   Include the pipeline staging and host output in their respective domains. Account for the last GPU reader.
   Keep file encoding and writer resize outside the pipeline estimate. Query the full render extent independently.

Success visits each enabled substep and returns the peak with its location.
A missing private size stops the estimate at that operator. Do not issue a download or create output.
Run `Test-RenderMemory 4`.

- `OddAndEvenPostCountsEndOnDisplay` checks zero through four enabled operations.
- `FilmPlanesOverlapOnlyAtTheirActualExtents` checks full and reduced blur paths and late FP6 output.
- `FilmGrainAndHalationAreNotChargedTwice` checks the method-specific schedule.
- `DisjointStagePeaksUseTheLargerPeak` keeps only the true handoff overlap.
- `ResizeDoesNotShrinkTheRenderEstimate` checks banded readback and two writer sizes.

- [x] Every enabled owner declares a bound. No measured managed allocation lacks an event.

##### RM4 completion record (2026-12-25)

**Complete** on `feature/render-memory-planning` above `2179f66b5`.

- `Renderer::InspectInputMemory` with scene inspection enabled calls `DescribeInputMemory`.
  `TraceScene` passes the existing parameter arena, input and free work member to `TraceDisplay`.
  `DrtPostExecutor` uses `MakeDrtPostSchedule` and `DrtWriteSequence` to choose each destination.
  `NeighborExecutor` selects the private work for the active Post operations. The peak event
  identifies the stage and held bytes. Each packed plane names its backing range and offset.
- `VulkanFilmPlanes` and the shared device layouts supply the same blur, reduction and scan
  requirements to inspection and recording. The grain plan controls the negative grain upload.
  FP1–FP6 use `ALCEDO_VK_FP_TEXEL_BYTES`.
  The auto scan reads the prescan pixels before the final parameter upload. FP6 reads scene
  alpha. The trace counts the print LUT and film tables once without composing a LUT.
- For host output, `SceneStorage::Output` follows the optional region copy and the last read
  in `VulkanBackend::DownloadTexture2DInBands`. The GPU can fill a chunk while the host copies
  the previous one. The cold bound uses the initial 16 rows, the growth and host-copy limits,
  the remaining payload and at most two chunks per rounded size. Retained chunks stay charged.
  The final event writes RGBA32F pixels to the host. File encoding and writer resize are outside
  the request. An unknown FP1 or download requirement returns stage, owner and reason.
  Inspection returns no partial plan, records no Vulkan work and creates no output.

**Windows Debug verification.** Use the RM2 environment and `ALCEDO_VULKAN_DEVICE=RTX`.
Run `Test-RenderMemory 4` with
`$targets += 'GpuDagRawInputTest VulkanNeighborhoodTest'.Split(' ')` before the build loop.
All nine builds and discovery exited 0. Serial CTest took 329.06 s (exit 0).
Of 517 cases, 511 passed, none failed, two skipped and four were disabled. The two grain
checks lacked lab data. CTest disabled the Film Print timing report and the HDR JPEG,
limited batch and manual file retention checks in ExportServiceTest. The 8 ms submission
check passed on the first run.

**Simulation.** Set `VK_DRIVER_FILES` and `VK_ICD_FILENAMES` to an absent manifest.
Run each executable under `build/debug/altraw/tests/edit/<target>_runtime/` with these filters.

```powershell
RenderMemoryPlanTest.exe --gtest_filter=*
VulkanFilmPrintTest.exe --gtest_filter=DisplayMemory.*:DisplayReadback.*
VulkanExportTest.exe --gtest_filter=ExportOutputMemory.*
```

All 35 passed (25, 9 and 1 in 503, 1134 and 40 ms, exit 0). No skips or disabled cases.
The five named RM4 checks passed. ALDRT and ACES ended on display with zero through four
Post writes. Film grain and halation ran once. Frames of 640 × 301 and 4200 × 301 exercised
full and reduced inhibitor storage, late FP6 output and separate Film Print and Post peaks.
A region returned only the requested pixels. The 8256 × 5504 output held 727,056,384 host
bytes. Writer edges of 80 and 320 both required the 640 × 481 render, 4,925,440 host pixel
bytes and two 4 MiB download chunks. The failure cases stopped at FP1 or download staging.

The first focused run failed three checks. Sharpen reuses a Clarity slab, so the trace now
records the plane offset. The handoff assertion now follows display through Clarity to the
Post work member. Applying the measured-band growth limit tightened the small download
bound from 13 to 8 MiB. Both adapters passed the corrected 14 cases before the final three
cases for soft amounts, region output and large readback.

**Live measurements.** Set `ALCEDO_VULKAN_DEVICE` to `RTX` and then `Iris`. Run
`ctest --test-dir build/debug -j 1 -R $pattern --no-tests=error -V` with this expression.

```powershell
$pattern='^(VulkanFilmPrintTest\.(DisplayMemory\.|DisplayReadback\.|VulkanFilmPrintTest\.(ColdOutput|ExportRetires))|VulkanExportTest\.ExportOutputMemory\.|RenderMemoryPlanTest\.SceneMemory\.)'
```

All 17 passed on each adapter (15.89 s and 15.84 s, exit 0). No skips or disabled cases.
`ColdOutputAllocationsMatchTheDisplayTrace` used 256 × 192 Direct RGB, Export quality,
exact release, kept allocations, Vulkan validation and the default 512 MiB reserve.
The requirements came from Vulkan on RTX 3080 Laptop (32.0.16.1062) and Iris Xe
(32.0.101.7092). Inspection created no buffers or textures and issued no submissions or
downloads. The device predictions equalled `PeakLiveBytes()` on each cold render.
Buffer and image counts and table upload bytes also matched on both devices.

| Work | RTX bytes | Iris bytes | Buffers / images | Table bytes |
| --- | ---: | ---: | ---: | ---: |
| ALDRT | 2,903,520 | 2,390,656 | 7 / 5 | 0 |
| ACES 2.0, diffusion and four Post operations | 6,169,424 | 5,139,968 | 23 / 17 | 0 |
| Film Print and Sharpen | 11,523,344 | 11,010,560 | 20 / 7 | 4,854,020 |
| Negative Scan, auto colour and Post | 11,949,648 | 11,387,776 | 31 / 7 | 4,855,364 |

**Limits.** The staging estimate covered three created chunks in all four runs. The bound
was three for ALDRT and ACES and eight for both film cases because RM2 bounds upload bands
separately. These measurements cover managed allocations. Driver residency, exact host RAM
and timing-dependent band sizes were outside the comparison. The shared storage
header has 239 lines. Display inspection has 414 lines and the film layouts have 74.
Scene inspection now has 602 lines. The two new test sources have 377 and 77 lines.
No full suite, manual UI, Release, Linux or macOS run. RM5 covers placement.

### RM5 — Find a valid placement or explain the limit

1. Add the proposed planner to `edit/CMakeLists.txt`. Consume RM2–RM4 events and the RM1 limits.
   Produce no-swap, mandatory and planned peaks, copy actions, per-stage totals and a limiting operation.
2. Apply the execution policy above. Check every placement with a separate replay of reads, locations and simultaneous limits.
   Never use capacity from a future release. Keep the no-pressure path linear in event count after scheduling.
3. Add an exhaustive test oracle for small fixed orders. Enumerate which eligible values stay on the device between reads.
   Compare feasibility with the planner. Distinguish proof, a feasible witness and search exhaustion.

Success returns an executable placement that passes replay.
Failure returns the first unsupported operation, a proven limit or an unresolved search. Alter no resource.
Run `Test-RenderMemory 5`.

- `WholeBranchNeedsMoreSwapThanTheDeviceDeficit` checks the example above and its exact cap.
- `RequiredInputsCannotMoveDuringTheirRead` rejects the same sizes with a different read set.
- `RestorePeakCanInvalidateAnEarlierChoice` forces a different eviction to fit a later consumer.
- `RepeatedCopiesReuseHostCapacity` distinguishes peak storage and total traffic.
- `SharedMemoryCopyCannotCreateHeadroom` rejects a copy on the same exhausted physical pool.
- `SearchLimitCannotProveAnInvalidGraph` checks the unresolved reason.

- [x] Every accepted placement survives independent replay. Every proven refusal agrees with the small-case oracle.

##### RM5 completion record (2026-12-25)

**Complete** on `feature/render-memory-planning` above `73ae78bde`.

- Success follows `DescribeInputMemory` or `DescribeSceneMemory` → `PlanRenderMemory` with
  manager observations and allocator bounds → original order, idle returns or bounded search →
  independent replay of bindings, copies and heap and RAM peaks → actions before trace events.
  The original fit requires no search or extra waits. A split finishes prior uses and the copy
  before the source returns. All aliases follow the same backing. A new binding can reuse it.
- Failure follows the same order → missing evidence, mandatory excess, exhausted allowance or
  complete search → stage, owner and cause without actions. A larger RAM witness gives one
  feasible cost for the specified order. It makes no claim about other orders. The default
  allowance covers 50,000 search states. A temporary shortage requires a successful replay
  without pending claims. Replay against the original claims then identifies the holder.
- The allocator supplies a heap, incremental block growth, release eligibility and optional
  transfer layout per range. A kept block stays charged. Existing leases add no growth.
  Host padding and simultaneous staging count toward swap. Copy traffic counts payload bytes.
  The planner makes no reservations. RM6 owns Vulkan transfers and RM7 owns live admission.

**Evidence.** All six named cases passed. With 6 GiB available, 5,888 MiB of scratch and
a 1,024 MiB branch, the original peak was 6,912 MiB. The planned peak was 5,888 MiB.
The 64 MiB staging range raised the swap peak to 1,088 MiB. One byte less failed.
Reading the branch during the operation gave a mandatory deficit of 768 MiB.
All 2,048 combinations of two read sets, three unequal values, four device limits and
eight swap limits agreed with exhaustive enumeration. Each success passed replay.

Two regression tests exposed errors. A temporary claim on the transfer heap gave an empty
holder and a five-byte deficit. Replaying the feasible path now reports `readback` and one byte.
A later pool retention decision hid an earlier last read. The planner now returns that member
after completion and reacquires it on reuse. This also corrected the original 411,497-byte
lower bound in the nested Mixer simulation. Both 65 × 48 export simulations below used the real compiler,
simulated requirements, two 1 GiB heaps and a 16 MiB swap cap. At one byte below the no-swap
peak both used swap. At one byte below the mandatory peak both refused with a one-byte deficit.

| Nested Mixer (bytes) | No swap | Mandatory | Planned | Swap peak |
| --- | ---: | ---: | ---: | ---: |
| No probe | 411,497 | 311,657 | 361,577 | 49,920 |
| Delayed mask read | 364,697 | 314,773 | 361,577 | 3,120 |

**Windows Debug.** Use the RM2 environment and `ALCEDO_VULKAN_DEVICE=RTX`. Run
`Test-RenderMemory 5` with `$targets += 'VulkanContextTest GpuDagVulkanWorkspaceTest VulkanBackendErrorTest'.Split(' ')`
before the build loop. The six builds, discovery and serial CTest exited 0 (110.16 s).
Of 478 cases, 476 passed, none failed, two skipped and none were disabled. Windows skipped
the macOS display test. The Film Grain test lacked lab data. The Vulkan tests used RTX 3080
Laptop (610.62). Set both driver variables as in RM4 and run `RenderMemoryPlanTest.exe --gtest_filter=*`.
All 42 host tests passed (782 ms, exit 0). No live transfers, full suite, UI, Release, Linux or
macOS run. The planner, replay and placement tests contain 438, 252 and 445 lines respectively.

### RM6 — Execute lossless moves on Vulkan

1. Add the proposed transfer owner to `edit/CMakeLists.txt`. Use `vulkan_command_context.cpp` and
   `vulkan_backend.cpp` under `edit/runtime/vulkan/`. Check buffer and image copy usage before approval.
2. Split recordings at planned transfers. Preserve dependencies, queue ownership, status reads and submission limits.
   Retire old addresses only after completion. Resolve all consumers through the restored location.
3. Enforce both limits at allocation time. Remove the cumulative warn-and-proceed behavior for these paths.
   Make cleanup safe for partial downloads, uploads, cancellation, lost devices and the existing retry.

Success moves the value out, reuses capacity, restores it and then records the next consumer.
Failure drains submitted work under the existing device error rules. Release the claim and unpublished results.
Keep the prior published image. Run `Test-RenderMemory 6`.

- `RestoredBufferUsesItsNewDeviceAddress` forces a different slot and verifies all consumers.
- `R8RowsSurvivePaddedChunkBoundaries` checks lossless round trips for odd widths and tail rows.
- `PendingDownloadPreventsEarlyReuse` delays completion and checks the original binding.
- `TransferFailureReturnsBothReservations` injects failure at each transfer boundary.
- `PlanRefusalDoesNotConsumeTheDeviceRetry` also exercises the existing one- and two-failure Vulkan tests.

- [x] No submitted command reads released storage. A no-pressure warm frame adds no copy or synchronization.

##### RM6 completion record (2026-12-25)

**Complete** on `feature/render-memory-planning` above `c372e87ef`.

- Success follows `Renderer::RenderImageOnce` → `PlanExecutor` → cache-bound scene inspection →
  `PlanVulkanScene` and replay → Mixer status read and completion at each split →
  `VulkanMemoryTransfer::Advance` → copy to RAM → release → acquire and upload →
  install the new scene address or R8 texture → record the consumer. Idle returns need no copy.
  Observations can require a restore after the display pass. A complete cache hit needs no move.
- The workspace keeps logical indices and texture handles. Only unpublished writes can move.
  All mask aliases see the same replacement. New blocks on a path with releases use dedicated
  memory so the allocator can return their capacity. These paths release idle queue memory first.
  Check cumulative limits before growth. The manager reserves each new block on its heap.
  The command buffer and submitted batch hold the swap allocation through the fence.
- Both transfer directions use the pipeline queue and the existing export timing and submission
  limits. Each chunk covers at most 4 MiB on the tested devices. The buffer occupies the final
  host-visible, nonlocal range. Only the GPU reads and writes it. There is no CPU mapping, flush,
  invalidate or second staging allocation. Charge the heap and swap for the full padded capacity.
  A unified adapter cannot gain local capacity from this copy.
- Refusal follows the planner or an allocation check → diagnostic without a Vulkan error code →
  no device retry. A later claim can still stop a transfer before allocation. Cancellation or an
  exception → hold submitted ranges until the wait → discard unpublished results → retain the
  last display lease. A failed submit drops its recording. A failed wait keeps its batch for
  device cleanup. A Vulkan out-of-device-memory error still releases caches and retries once.

**Observed failures and corrections.** Cancelling the first R8 upload band exposed an incomplete
replacement and retained 20,480 bytes. The pool now installs either replacement only after the
final fence. The same test now finds no binding or charge after cancellation. A retry assertion
counted only plan cache hits across two different bindings. It now checks total attempts and
the injected driver fault. A previous display test initially kept warm scene resources and never
forced a copy. It now keeps the display lease across session release and interrupts a submitted copy.

**Windows Debug with Vulkan validation.** NVIDIA RTX 3080 Laptop (610.62), 257 × 35 Direct RGB.
Both nested Mixer cases used the same full-resolution operations with an application limit one
byte below the respective no-swap peak. All values are bytes.

| Later read | Application limit | Planned scene | Backend peak | Swap peak | Payload each way |
| --- | ---: | ---: | ---: | ---: | ---: |
| Contribution | 1,286,735 | 1,142,816 | 1,142,944 | 143,920 | 143,920 |
| Delayed R8 mask | 1,163,295 | 1,142,816 | 1,142,944 | 9,104 | 8,995 |

The backend also held the 128-byte DNG table from Develop. The contribution test checks this
difference against the input trace. An odd R8 width uses a 260-byte pitch plus allocation padding.
The round trip preserved all rows including the final three rows. Counts describe application
allocations. They do not measure physical residency or page traffic.

| Executed check | Evidence |
| --- | --- |
| `RestoredBufferUsesItsNewDeviceAddress` | Other work occupies released space. Two reads use the new address and preserve all values. |
| `R8RowsSurvivePaddedChunkBoundaries` | Two leases share one restored image. Every byte matches the generated input. |
| `PendingDownloadPreventsEarlyReuse` | The source stays bound after submission and before the fence wait. |
| `TransferFailureReturnsBothReservations` | Eight interruptions across both directions leave no extra claim, write or pending batch. |
| `PlanRefusalDoesNotConsumeTheDeviceRetry` | The 2 MiB limit stops the render before submission. The next request succeeds after one injected device failure. |
| Other transfer and renderer checks | Partial mask upload, external lease, late reservation, lost device at submit, smaller restore limit, prior display, warm frame, delayed probe and Mixer. |

**Commands and results.** Set the RM2 PATH and linker options and `ALCEDO_VULKAN_DEVICE=RTX`.
Run `Test-RenderMemory 6` with `$targets += 'GraphImageCacheRetentionTest BrushVulkanTest'.Split(' ')`
before the build loop. The first four named tests run in `VulkanPrimaryGradeTest` and the
retry test runs in `VulkanBackendErrorTest`.
The first group without `BrushVulkanTest` found 243 cases in 183.66 s. Of these, 237 passed,
two failed, one skipped and three were disabled. The live inspection read an unpublished Brush
key from the project store. It now gets the matching draft extent from the workspace, skips
the existing raw upload and includes Feather work. Stored keys still require the project reader.
The 5512 × 8272 export exceeded 8 ms in runs 0 and 2 (15.552 and 10.003 ms). Run 1 reached
5.558 ms. See [#1308](https://github.com/zidage/AltRaw/issues/1308). The timing limit and export
split policy did not change.

After correction all nine builds, discovery and serial CTest exited 0 (200.18 s for CTest).
Of 261 cases, 257 passed, none failed, one skipped and three were disabled. All 14 transfer
cases, 18 Brush cases and the RAW preview passed. The export maxima were 5.885, 6.029 and
5.368 ms. Timing remains variable. The Mixer benchmark requires Release. CTest disabled the
two Grade cost and region cases and the Film Print cost case.

Set `ALCEDO_VULKAN_DEVICE=Iris` and run
`ctest --test-dir build/debug -j 1 -R 'VulkanMoves[.](UnifiedMemoryNeverCopiesToCreateDeviceHeadroom|UnchangedFrameAddsNoCopyOrWait)$|VulkanBackendErrorTest[.].*PlanRefusalDoesNotConsumeTheDeviceRetry$' --no-tests=error -V`.
All three passed on Intel Iris Xe (101.7092) with validation (8.52 s, exit 0). The shared
heap gets no headroom from copying. The cache hit adds no wait. The injected failure gets
one retry after a separate admission refusal. The tests used controlled application limits.
No physical memory exhaustion was required.

**Scope.** The live placement here covers the bound scene and its output. RM7 owns admission
across the complete request and other clients. RM8 owns editor reports. RM9 owns stress and
Release measurements. No full suite, manual UI, Linux or macOS run. The transfer owner has
298 lines, the swap allocator 117 and the new tests 552. The existing 1,494-line backend keeps
allocation and retirement together. The separate transfer owner holds the action cursor and
saved ranges. The command context owns batch completion.

### RM7 — Share limits across clients and forward pipeline errors

1. Route interactive, export, thumbnail and headless render requests through the same pipeline memory owner.
   Use `include/edit/runtime/detail/renderer.inl.hpp` for the render path.
   Coordinate AI Mask through `app/ai_mask_segmentation_service.cpp`. Include denoise and semantic work on the same adapter.
   Preserve existing editor release and resume callbacks. Never assume an unconfirmed release has freed memory.
2. Reserve the incremental model set before Decode or RunTask.
   Distinguish Subject, click, Sky and People. Include the image embedding, session, task workspace and coverage texture.
   Count already resident models once. EndImage returns only resources that it actually releases.
   Confirm unload or process exit before returning the model charge. Reconcile a partial load after failure.
   A saved mask that only reads coverage must request no inference memory.
3. Use measured bounds by adapter, provider, model set and input shape.
   Check the provider device identity and process boundary. Extend the sidecar client and its provider reporting if required.
   Keep a separate measurement of non-Vulkan use. Do not infer a bound from a model file size.
4. Check the real render inside the pipeline. Account for kept blocks until reuse or queue teardown.
   Verify error propagation through `app/export_service.cpp` and `include/app/export_service.hpp`.
   Reuse the existing error path. If it loses detail, preserve the original diagnostic without adding memory policy to export.

Success follows a normal render request through placement, dispatch and download to host pixels.
Failure returns the pipeline diagnostic and releases each holder exactly once. Keep the AI edit session where valid.
Run `Test-RenderMemory 7`.

- `SubjectThenPeopleChargesOnlyNewModels` checks first use, repeated requests and Close.
- `SavedCoverageDoesNotStartSegmentation` checks an export with a stored AI Mask.
- `TwoHoldersResumeOnlyAfterTheLastRelease` checks both release orders and a failed callback.
- `ExportAndMaskCannotSpendTheSameHeadroom` checks busy versus a persistent shortage.
- `DifferentAdaptersShareOnlyTheHostLimit` checks distinct devices and an unknown device identity.
- `QueueReusesCompatibleBlocksAndReturnsThemAtEnd` checks same size, changed size, cancellation and writer failure.
- `ExportForwardsPipelineFailureWithoutMemoryInspection` injects a pipeline error. Verify one request, the original reason and no writer call.
- `BatchStartsWithoutAResourceForecast` checks the existing queue order and error behavior after an item fails.

- [x] No export path requires a forecast. Every GPU client uses the shared manager through its execution owner.

##### RM7 completion record (2026-12-25)

Revision under test was the working tree on `feature/render-client-memory` above `c00d16482`.
[PR #1742](https://github.com/zidage/AltRaw/pull/1742) already added 9,072 lines. At the
maintainer's request RM7 starts the next PR in the stack. Both use #1741.

**Execution paths**

- Interactive, thumbnail, headless and export requests go through `Renderer::RenderImageOnce`.
  The executor supplies the bound geometry, actual input, brush raster and leases. A cold frame
  starts at sensor upload after unpack and any denoise. A warm frame uses the bound scene.
  Placement matches kept allocations by size, alignment, type and priority. Under pressure it
  releases idle blocks and measures again. Dispatch and host download use the normal render.
- The frame holds its growth claim through readback. VMA draws physical blocks from this claim
  under the shared host lock. A suballocation of an existing block adds no physical charge.
  Physical release, including release after a submitted command completes, returns the charge.
  Queue teardown returns the reusable ranges. VMA can still own an empty block.
- A refusal carries the operation, reason, deficit and competing holder where applicable.
  VMA cleanup restores the original diagnostic. Only driver out-of-device-memory errors use
  the existing retry. Export forwards the render failure to progress and the result without
  invoking the writer. The queue continues with the next item.
- AI Mask checks the provider report and reserves the missing roles and workspace together
  before `Decode` or `RunTask`. Refusal keeps the active edit session. A failed load uses the
  sidecar's role list. No reply keeps possible allocations charged. `EndImage` can release
  unkeyed data. A successful unload or process exit ends the model lifetime. Stored coverage
  goes directly to the render pipeline.
- The runtime owns child-process charges separately from Vulkan process usage. Use the smaller
  of the driver limit and the physical ceiling after external charges. The host is common to
  all adapters. The semantic encoder keeps its largest admitted size until confirmed idle
  unload or exit. Serialize the status read with loading before accepting an idle report.
  The in-process denoiser reserves growth from its provider tile table and commits it on the
  first completed tile. Session destruction precedes release of that charge.

**Provider measurements**

Windows, NVIDIA GeForce RTX 3080 Laptop GPU, 8 GiB, driver 610.62. DirectML adapter 0
reported LUID `0x000000000001CC6B` in the child process counters. Resolve the ordinal through
DXGI and match the Vulkan LUID. The default Windows vision request names ordinal 0 explicitly.
An unmatched adapter or missing GPU workload estimate refuses that request. Denoise uses its
own adapter LUID or the Apple unified memory device.

Ran the release `alcedo_mind` locally with installed models and downloads off. Sampled the
Windows GPU Process Memory dedicated and shared counters for its PID every 25 ms and read
residency 180 ms after each RPC. Values below are sampled MiB, rounded down. These estimates
include margins for the measured shapes. They do not establish hard driver maxima or measure
all CPU allocations. No model file size enters the calculation.

| Work on DirectML | Observed dedicated peak / retained | Observed shared peak | Admission estimate in MiB |
| --- | --- | --- | --- |
| AI Mask v1, 4096 × 4096 RGB8, Subject | 1324 / 326 | 273 | Subject 400 device, 352 host |
| Then People | 1168 / 521 | 471 | Encoder 240 / 240, head 64 / 64 |
| Then Sky | 1126 / 576 | 545 | Sky head 96 / 112 |
| Then 1, 2, 4, 8, 64 prompt points | 668, 762, 857, 949, 966 / 966 | 721 | Decoder sessions together 544 / 256 |
| Four more image keys, same models | 1988 / 966 Subject, 1654 / 966 People, 1516 / 966 Sky | 723 | Add 1152 device for tasks using Subject, 832 otherwise, 256 host for either |
| EndSession then UnloadModels | 966 then 0 retained | 723 then 0 retained | Keep up to four keyed images, 48 RGB and 96 features and task data each |
| MobileCLIP2 S2, 256², image batch 1, 8, 32, 64 | 246, 517, 1423, 2671 | 112 | 320 + 48 per item, 512 host |
| SigLIP2 B32, 256², image batch 1, 8, 32 | 443 | 397 | 640 device, 512 host |
| Jina CLIP v2 int8, 512², image batch 1, 4 and text batch 1, 8 | 1294, 2462 and 1295, 3901 | 302 | 1152 + 480 per item, 512 host |

Stopped exploratory Jina runs at 32 images and 64 texts near device capacity. These are not
completed measurements. The 8 GiB test rejects the large text batch before dispatch.
Repeated Subject on the same image stayed at
966 MiB. A different image required another 1,022 MiB of scratch with the same models resident.
This is why a warm model still needs workspace.

Intel Iris Xe, driver 32.0.101.7092, DirectML adapter 1, LUID `0x000000000001C803`.
The child used shared memory. Dedicated usage stayed at zero. The same mask sequence held
508, 865, 970 then 1,497 MiB after Subject, People, Sky and prompts. Subject on a second
image peaked at 2,327 MiB. EndSession retained 1,497 MiB and unload returned to zero.
Use 608, 352, 96, 144 and 640 MiB for Subject, encoder, head, sky head and decoder.
The heap already contributes these bytes to host usage. Never add the discrete host charge again.

MobileCLIP2 image batches of 1, 8 and 32 peaked at 202, 475 and 1,405 MiB. SigLIP2 peaked
at 742 MiB. Jina images at 1 and 4 reached 1,281 and 2,468 MiB. The first Jina probe exceeded
the 90 s measurement timeout. A fresh run with a 240 s timeout returned 512 components per image.
On shared memory place both parts of the semantic estimate on the same heap and charge RAM once.
Estimates use provider, model, memory architecture and input shape. Only these two adapters were
measured. Core ML sidecar estimates are unavailable. Core ML denoise has its own tile table.

**Regression checks**

The first focused run passed 27 of 29 (exit 8). Two Mixer tests compared a new continuous frame
against a scene-only limit. The code also assumed every export kept released blocks. Separate
banded transfer from retention and use the backend's actual retention policy. The direct-device
tests now measure the full frame, including the profile, at one byte below the no-swap peak.
All 14 transfer and seven sidecar tests then passed (7.76 s, exit 0). The final run includes
the additional shared-memory and lost-status cases.

**Verification on Windows Debug**

Built each target separately with `cmd /c scripts\msvc_env.cmd --build --preset win_debug --parallel 4 --target $target`
and `$env:LINK='/CGTHREADS:2'` (exit 0). Used the `Test-RenderMemory 7` selection plus direct
callers in the same serial run. Additional targets cover VMA, transfers, export, input, the live
runtime and the release callback. The raw input and activation targets use the filters below.

~~~powershell
$env:PATH="$PWD/build/debug/vcpkg_installed/x64-windows/debug/bin;$env:PATH"
$env:ALCEDO_AI_DENOISE_TEST_ASSETS="$PWD/build/tmp/dn6/assets"
$env:ALCEDO_SEMANTIC_LIVE_RUNTIME_PATH="$PWD/rust/puerh_mind/target/release/alcedo_mind.exe"
$env:ALCEDO_SEMANTIC_LIVE_MODEL_ROOT='D:/Download/alcedo_models/mobileclip2-s2-en'
$env:ALCEDO_VULKAN_DEVICE='RTX'
$pattern = '^(RenderMemoryPlanTest|AiMaskSegmentationServiceTest|VulkanContextTest|VulkanPrimaryGradeTest|VulkanBackendErrorTest|VulkanMaskTest|VulkanExportTest|ExportServiceTest|AiDenoiseRenderTest|SemanticGenerationServiceTest|SegmentationClientTest|AiMaskEditSessionTest|EditorSessionRenderSchedulerPortTest|ThumbnailCommittedRenderTest|AiSidecarRuntimeServiceTest|GpuDagVulkanWorkspaceTest|GpuDagGeometryTest)\.|^GpuDagRawInputTest\.(DevelopAiDenoiseInputTest|DevelopTransientFailure|DevelopTransientSizing|FrameSceneBinding|GpuDagRawInput|SceneWorkImagePool)\.|^ClipModelInstallActivationTest\..*ReleaseFailureEndsTheGenerationWithTheError$'
ctest --test-dir build/debug -N -R $pattern
ctest --test-dir build/debug -j 1 -R $pattern --no-tests=error --output-on-failure
ctest --test-dir build/debug -j 1 -R '^VulkanExportTest\..*FullResolutionExportStaysInTheSubmissionBudget$' --no-tests=error -V
$env:ALCEDO_VULKAN_DEVICE='Iris'
$pattern = '^(VulkanContextTest\..*(DirectMlResolvesThePhysicalDeviceAndSharesHostReservations|FrameClaimPaysForVmaGrowthUntilThePhysicalBlockIsFreed)|VulkanPrimaryGradeTest\.VulkanMoves\.(UnifiedMemoryNeverCopiesToCreateDeviceHeadroom|UnchangedFrameAddsNoCopyOrWait)|VulkanMaskTest\..*SavedCoverageDoesNotStartSegmentation|ExportServiceTest\..*ExportForwardsPipelineFailureWithoutMemoryInspection)$'
ctest --test-dir build/debug -N -R $pattern
ctest --test-dir build/debug -j 1 -R $pattern --no-tests=error --output-on-failure
~~~

| RM7 evidence | Executed checks |
| --- | --- |
| Incremental model sets | `AiMaskSegmentationServiceTest` — `SubjectThenPeopleChargesOnlyNewModels`, new-image scratch, duplicate key, partial load, missing status, failed unload and unified memory |
| Stored AI Mask | `VulkanMaskTest` — `SavedCoverageDoesNotStartSegmentation` renders from the asset with only 256 MiB available |
| Editor holders | `EditorSessionRenderSchedulerPortTest` — `TwoHoldersResumeOnlyAfterTheLastRelease` in both orders. `ClipModelInstallActivationTest` — `ReleaseFailureEndsTheGenerationWithTheError` returns one failure and resumes once |
| Admission | `RenderMemoryPlanTest` — `ExportAndMaskCannotSpendTheSameHeadroom` and `DifferentAdaptersShareOnlyTheHostLimit` distinguish contention, a lasting shortage and unknown identity |
| Physical blocks | `VulkanContextTest` — `FrameClaimPaysForVmaGrowthUntilThePhysicalBlockIsFreed` and `DirectMlResolvesThePhysicalDeviceAndSharesHostReservations` |
| Kept export memory | `VulkanExportTest` — `QueueReusesCompatibleBlocksAndReturnsThemAtEnd` covers matching and changed dimensions and binding release. `ExportServiceTest` covers cancellation and a blocked output path |
| Error and queue | `ExportServiceTest` — `ExportForwardsPipelineFailureWithoutMemoryInspection` reserves all but 8 MiB after enqueue. One render, identical error, no download or file. `BatchStartsWithoutAResourceForecast` preserves the results of a failed commit, a missing source and a successful TIFF in order |

**Results.** All eight RM7 cases passed. The nine RM7 targets had 186 passes, zero failures
and three disabled cases. Across the 19 targets above, discovery found 452 cases (exit 0).
The RTX run had 444 passes, one failure, two skips (Release measurement and macOS display)
and five disabled cases in 290.42 s (exit 8). The real FP16 RAW render took 21.19 s.

The existing 8 ms submission test [#1308](https://github.com/zidage/AltRaw/issues/1308)
reported 9.540 and 8.827 ms. The isolated repeat reached 8.693 ms (exit 8).
On Iris Xe four of five checks passed on the first run (2.60 s, exit 8). The saved-mask test
attempted to reserve more than the available host RAM before the render. Both pressure tests
now use the smaller headroom on unified devices. Rebuilt both targets. All six Iris Xe checks
passed (8.79 s, exit 0). The final RTX check used the same serial CTest command with
`-V -R '^(VulkanMaskTest\..*SavedCoverageDoesNotStartSegmentation|ExportServiceTest\..*ExportForwardsPipelineFailureWithoutMemoryInspection|VulkanExportTest\..*FullResolutionExportStaysInTheSubmissionBudget)$'`. All three passed (9.17 s, exit 0). The largest submissions
were 6.360, 5.664 and 5.750 ms. The limit and production scheduling did not change.
No full suite, manual UI, Linux, macOS or Release application run. RM8 and RM9 remain open.

**Code review and size**

48 files, 1,582 additions and 223 deletions including this record. The two memory architectures
and the tests of physical allocation took the change 55 lines above the estimate.

The existing runtime service owns process exit. The generation service owns request IDs and
completion. `SidecarMemory` holds estimates and charges outside those services. The editor tool
only passes the process owner. The backend retains matching and release because both use the
same list. The context owns VMA callbacks. Adapter lookup has a separate translation unit.
The three large test files reuse the existing export project, live mask and scheduler fixtures.
The plan retains earlier records and adds only this phase and its progress.

<details><summary>Changed code and tests by path under altraw, with total lines and additions/deletions</summary>

~~~text
src/app/CMakeLists.txt                                       902  +7 -2
src/app/ai_mask_segmentation_service.cpp                     255  +59 -3
src/app/ai_sidecar_runtime_service.cpp                      1047  +12 -1
src/app/project_service.cpp                                  679  +3 -0
src/app/semantic_generation_service.cpp                     1271  +45 -12
src/app/sidecar_memory.cpp                                   176  +176 -0
src/edit/CMakeLists.txt                                      332  +1 -1
src/edit/input/ai_denoise_coreml_platform.cpp                 44  +4 -0
src/edit/input/ai_denoise_directml_platform.cpp               43  +4 -0
src/edit/input/ai_denoise_model_session.cpp                  287  +29 -6
src/edit/runtime/compiler/input_memory.cpp                   450  +40 -10
src/edit/runtime/compiler/memory_trace.hpp                   240  +6 -4
src/edit/runtime/compiler/render_memory_plan.cpp             439  +2 -1
src/edit/runtime/vulkan/vulkan_backend.cpp                  1487  +30 -37
src/edit/runtime/vulkan/vulkan_memory_transfer.cpp           354  +71 -15
src/edit/runtime/vulkan/vulkan_staging_buffers.cpp           137  +4 -2
src/edit/runtime/vulkan/vulkan_swap_range.cpp                 89  +2 -30
src/edit/scope/vulkan_scope_analyzer.cpp                     848  +10 -6
src/include/app/ai_mask_segmentation_service.hpp             150  +6 -2
src/include/app/ai_sidecar_runtime_service.hpp               233  +3 -0
src/include/app/sidecar_memory.hpp                            56  +56 -0
src/include/edit/input/ai_denoise_model_session.hpp          192  +6 -0
src/include/edit/input/ai_denoise_platform.hpp                70  +3 -0
src/include/edit/runtime/detail/renderer.inl.hpp             696  +7 -0
src/include/edit/runtime/plan_executor.hpp                   655  +2 -2
src/include/edit/runtime/scene_memory.hpp                     48  +10 -0
src/include/edit/runtime/vulkan/vulkan_backend.hpp           789  +8 -2
src/include/edit/runtime/vulkan/vulkan_memory_transfer.hpp    67  +3 -2
src/include/edit/runtime/vulkan/vulkan_swap_range.hpp         49  +0 -6
src/include/vulkan/render_memory_manager.hpp                 159  +18 -2
src/include/vulkan/vulkan_context.hpp                        399  +34 -0
src/include/vulkan/vulkan_shared_frame_image.hpp              99  +1 -0
src/ui/alcedo_main/album_backend/editor_ai_mask_tool.cpp    1241  +9 -3
src/utils/diagnostics/error_record.cpp                       343  +3 -0
src/vulkan/CMakeLists.txt                                    334  +2 -0
src/vulkan/provider_memory.cpp                                73  +73 -0
src/vulkan/render_memory_manager.cpp                         507  +84 -8
src/vulkan/vulkan_context.cpp                               1139  +72 -2
src/vulkan/vulkan_shared_frame_image.cpp                     325  +4 -0
tests/app/ai_mask_segmentation_service_test.cpp              555  +198 -4
tests/app/export_service_test.cpp                           1202  +78 -0
tests/edit/runtime/render_memory_plan_test.cpp               316  +41 -0
tests/edit/runtime/vulkan_export_test.cpp                    565  +11 -1
tests/edit/runtime/vulkan_mask_test.cpp                     1028  +31 -0
tests/edit/runtime/vulkan_memory_transfer_test.cpp           550  +7 -9
tests/ui/editor_session_render_scheduler_port_test.cpp      1332  +51 -45
tests/vulkan/vulkan_context_test.cpp                         461  +50 -0
~~~

</details>

### RM8 — Report both memory costs while editing

1. Register the proposed service in `app/CMakeLists.txt`. Use the session and geometry owners from the API table.
   Read the current interactive allocations and retained capacity. Keep the active frame peak separate.
2. Simulate full resolution for the same live edits on the render worker. Use the export release policy.
   Include the output transform, Film Print and Post. Do not submit GPU work or build an export task.
   Keep the query off the frame submission path. Use existing request routing for refreshes and image changes.
3. Return both results with their extents, assumptions, pressure states, limits and contributors.
   Report an unavailable measurement independently. Preserve the edit and the last successful frame on query failure.
   Leave all presentation to #1737.

Success returns a matching pair for one live edit. A failed forecast leaves interactive usage available.
Run `Test-RenderMemory 8`. Register the new `RenderMemoryServiceTest` in `altraw/tests/app/CMakeLists.txt`.

- `QueryDoesNotAllocateEvictOrSubmit` checks unchanged owner counters, document, queue and model calls.
- `UncommittedGradeChangesBothReports` checks a live edit before saving and after Undo and Redo.
- `ZoomChangesOnlyInteractiveGeometry` distinguishes the viewport from the document crop.
- `MeasuredUsageDiffersFromPeakAndRetainedBytes` checks a cold frame and a smaller warm frame.
- `FailedForecastLeavesInteractiveUsageAvailable` checks one missing owner and no false zero.
- `ForecastDoesNotAuthorizeOrPreventExport` changes the budget in both directions before a real request.
- `SwitchingPhotosDoesNotReuseThePreviousReport` exercises the existing image selection and completion path.

- [x] A caller can query both values without an export. Export success and failure never depend on that query.

##### RM8 completion record (2026-12-25)

Tested the working tree above `e869ea4df` on `feature/render-client-memory` for
[draft #1743](https://github.com/zidage/AltRaw/pull/1743). All seven required checks passed.

**Execution paths**

- `EditorSessionRenderSchedulerPort::ScheduleMemoryInspection` reads the held preview and
  schedules work on the editor worker. The port owns the executor, image context and pending
  request. Use it directly for the callback, in place of a second route through the controller.
  Keep the prepared Brush graph with its source preview in the session. A new preview, image
  replacement or close invalidates a queued result. Shutdown waits for accepted callbacks.
- `InspectEditorMemory` reads the renderer under the render lock. The result owns only IDs,
  measurements, labels and estimates. Frame completion records peak bytes separately from
  the session high water mark. One-shot images do not replace viewport measurements.
  Report idle textures, scene buffers, transient slabs and kept blocks as retained capacity.
  Completed transfers hold no current swap. Projected pool release gives no extra headroom
  until the allocator returns the memory.
- Borrow the original prepared source without a lease or a cache touch. `DescribeInputMemory`
  compiles the live preview for a cold batch with full decode, document crop, rotation and
  output transform. Include Film Print, Post and host download. Ignore viewport and recipe
  overrides. Resolve inference on its own adapter and share the host limit.
  `PlanVulkanSceneAtLimits` replays against the reported heaps. Collect per-stage contributors
  only for inspection. Use the operation's node ID when the compiler supplies it.
- A missing source gives `Unresolved` with no peak. Keep the last successful measurement.
  A proven refusal includes the limiting owner, reason, deficit and no-swap contributors.
  Do not publish planned bytes for a failed placement. A later full-size request uses current
  claims and the normal pipeline. No forecast creates a task, admits work or changes export.

**Verification**

Windows Debug, Brush enabled, Vulkan validation on. Ran `Test-RenderMemory 8` from the
verification section with `ALCEDO_VULKAN_DEVICE=RTX`. Built each target with four jobs and
limited the linker to two threads. Ran GPU cases one at a time.

| Test in `RenderMemoryServiceTest` | Assertion | Result |
| --- | --- | --- |
| `QueryDoesNotAllocateEvictOrSubmit` | Device counters, cache, document, model and queue identity stay unchanged. Contributors sum to each peak. | Pass |
| `UncommittedGradeChangesBothReports` | A live mask changes both costs. Undo and Redo restore the corresponding forecasts. | Pass |
| `ZoomChangesOnlyInteractiveGeometry` | Zoom leaves the 320 × 240 crop of a 640 × 480 input unchanged. | Pass |
| `MeasuredUsageDiffersFromPeakAndRetainedBytes` | A smaller warm frame separates retained, current and peak bytes. | Pass |
| `FailedForecastLeavesInteractiveUsageAvailable` | Removing the source before inspection preserves the measurement. A new frame restores the estimate. | Pass |
| `ForecastDoesNotAuthorizeOrPreventExport` | A claim leaves 1 MiB. A real request returns Busy. After release it returns finite, in-range 640 × 480 pixels. | Pass |
| `SwitchingPhotosDoesNotReuseThePreviousReport` | Identify a pending request, discard a queued result and wait for the new photo's first frame. | Pass |
| `LiveFilmPrintAndPostUseTheDocumentOutputWithoutAnotherFrame` | Identify the older frame and forecast FP1, FP6, Sharpen and download for the changed preview. | Pass |
| `DenoiseUsesItsOwnAdapterBudget` | Simulated provider placement distinguishes a one-byte shortage, a fit and a missing adapter. | Pass |

`RenderMemoryPlanTest` checks ownership during transfer and on refusal.
`DownloadStillHoldsTheSourceAtStageEntry` counts the 1,024 MiB source through the copy.
`WholeBranchNeedsMoreSwapThanTheDeviceDeficit` identifies the scratch and the original branch
at the no-swap peak. These are simulations.

The five targets discovered 128 cases. All 125 enabled cases passed in 53.43 s.
No failures or skips. Export had three disabled tests for HDR JPEG, limited batch count
and keeping exported files. Build, discovery and CTest exited 0.

- `RenderMemoryPlanTest` passed 45 cases. `RenderMemoryServiceTest` passed nine.
  `EditorSessionRenderSchedulerPortTest` passed 33. `EditorPipelineCommandServiceTest`
  passed 25. `ExportServiceTest` passed 13, including error forwarding without inspection.
- Ran `ctest --test-dir build/debug -j 1 -V -R '^RenderMemoryServiceTest\.' --no-tests=error --output-on-failure`
  with `ALCEDO_VULKAN_DEVICE=Iris`. All nine passed in 13.01 s. Repeated the RTX measurement
  with `-R '^RenderMemoryServiceTest\..*MeasuredUsageDiffersFromPeakAndRetainedBytes$'`.
  One pass in 1.27 s. Both exited 0 with no skips, failures or disabled cases.

**Live device observations**

A 640 × 480 image followed by a frame with a 128-pixel long edge. All counts are bytes.
The full-size column estimates cold demand at ACES. The other peaks measure interactive
allocator usage. Retained capacity is a subset of live bytes. Headroom varies with other clients.

| Windows adapter and driver | Cold peak | Smaller frame peak | Live | Retained | Full-size estimate | Local headroom | Effective swap |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| RTX 3080 Laptop 32.0.16.1062 | 15,436,064 | 15,424,528 | 10,181,648 | 4,915,200 | 16,669,008 | 7,026,003,968 | 4,256,129,024 |
| Iris Xe 32.0.101.7092 | 14,792,128 | 14,780,544 | 9,865,344 | 4,915,200 | 16,025,152 | 15,579,918,336 | 0 |

**Review and limits**

The first fixture could not encode PNG with the installed OpenCV build. Qt now encodes
the same in-memory input. Qt headers follow Vulkan to avoid a macro collision. The first
Film Print assertion expected a generic Post label. The compiler names the operation.
The test now checks Sharpen and its DRT node. Review also found that the source remains
resident during a download. Record contributors before applying its release.

No manual UI, full suite, Release, Linux or macOS run. The service tests used raster input
and simulated the separate provider heap. They did not run physical cross-adapter inference.
#1737 owns presentation. RM9 covers the stress runs and comparisons with measured exports.

**Direct callers and build portability**

Before changing dependency visibility, built `GpuDagVulkanWorkspaceTest`, `VulkanPrimaryGradeTest`,
`VulkanBackendErrorTest` and `VulkanFilmPrintTest` one at a time with
`cmd /c scripts\msvc_env.cmd --build --preset win_debug --parallel 4 --target <target>`.
Used `ctest --test-dir build/debug -N -R $pattern` followed by
`ctest --test-dir build/debug -j 1 -R $pattern --no-tests=error --output-on-failure` with
`$pattern = '^(GpuDagVulkanWorkspaceTest|VulkanPrimaryGradeTest|VulkanBackendErrorTest|VulkanFilmPrintTest)\.'`.
All commands exited 0 on RTX. Of 127 discovered cases, 123 passed, none failed,
one Mixer measurement required Release and three timing cases were disabled (123.67 s).

The [macOS build of the RM7 revision](https://github.com/zidage/AltRaw/actions/runs/51888419098/job/160423905678)
could not find `vma/vk_mem_alloc.h` when compiling `PipelineScheduler`. The public executor
header exposes denoise session types from `EditInput`. Make that dependency public so its
Vulkan headers reach callers. Repeated `Test-RenderMemory 8` on Windows after this change.
All builds, discovery and tests exited 0. The same 125 passed in 51.88 s with no failures,
no skips and the same three disabled cases. The macOS result needs a new runner.

**Code review and size**

27 files, 1192 additions and 35 deletions. The existing backend updates one frame
counter alongside its session counters. The scheduler owns selection, the worker and shutdown.
Keep measurement and simulation in the new app service. The two large CMake files only
register the service dependency and the test. This plan retains the earlier records
(1423 lines, +148 -4).

<details><summary>Changed code and tests under altraw, with total lines and additions/deletions</summary>

~~~text
src/app/CMakeLists.txt                                                              910  +8 -0
src/app/render_memory_service.cpp                                                   202  +202 -0
src/edit/CMakeLists.txt                                                             333  +2 -1
src/edit/runtime/compiler/input_memory.cpp                                          463  +20 -7
src/edit/runtime/compiler/render_memory_replay.cpp                                  272  +28 -8
src/edit/runtime/compiler/scene_memory.cpp                                          613  +1 -1
src/edit/runtime/vulkan/vulkan_backend.cpp                                         1488  +1 -0
src/edit/runtime/vulkan/vulkan_memory_transfer.cpp                                  369  +18 -3
src/include/app/render_memory_service.hpp                                            93  +93 -0
src/include/edit/input/prepared_source_cache.hpp                                    179  +9 -0
src/include/edit/pipeline/pipeline_executor.hpp                                     254  +4 -0
src/include/edit/runtime/basic_render_workspace.hpp                                 613  +4 -0
src/include/edit/runtime/detail/renderer.inl.hpp                                    717  +21 -0
src/include/edit/runtime/input_memory.hpp                                           144  +16 -9
src/include/edit/runtime/render_memory_plan.hpp                                     105  +3 -0
src/include/edit/runtime/renderer.hpp                                               449  +14 -0
src/include/edit/runtime/vulkan/vulkan_backend.hpp                                  800  +11 -0
src/include/edit/runtime/vulkan/vulkan_memory_transfer.hpp                           76  +9 -0
src/include/ui/alcedo_main/album_backend/editor_session_render_scheduler_port.hpp   364  +13 -0
src/include/vulkan/render_memory_manager.hpp                                        162  +3 -0
src/ui/alcedo_main/CMakeLists.txt                                                  1651  +1 -0
src/ui/alcedo_main/album_backend/editor_session_render_scheduler_port.cpp          1368  +81 -2
src/vulkan/render_memory_manager.cpp                                                509  +2 -0
tests/app/CMakeLists.txt                                                           1307  +17 -0
tests/app/render_memory_service_test.cpp                                            442  +442 -0
tests/edit/runtime/render_memory_placement_test.cpp                                 466  +21 -0
~~~

</details>

### RM9 — Test the limits and measure the difference

1. Add deterministic simulations in the RM1 target. Generate at least 10,000 reproducible schedules with 2–12 operations.
   Include chains, diamonds, nested joins, aliases, partial hits, multiple sinks and unequal sizes.
   Compare small cases of up to six movable values with the exhaustive oracle.
   Save a failing case as its smallest event sequence and input limits.
2. Replay real compiler output in the simulator. Cross the dimensions below with focused pairs.
   Exercise every refusal reason and every resource owner. Do not allocate full-size pixels in the simulator.
3. Extend `edit/runtime/mixer_cost_test.cpp` and `edit/runtime/vulkan_export_test.cpp` under `altraw/tests/`.
   Use small real images and injected limits to force real transfers. Keep full-size Release runs separate.
   Compare measured allocations with the estimate at each event. Identify the first unexplained byte or missed release.
   Record estimator cost, warm allocations, waits, transfer traffic, peak RAM, peak GPU bytes and elapsed render time.
4. Check a discrete Windows GPU and a shared-memory device. Record MoltenVK and Linux evidence separately.
   Use validation layers where available. Do not claim that successful admission proves physical residency.

Success produces repeatable traces and reconciled peaks. A mismatch fails the case with the operation and contributing allocations.
Run `Test-RenderMemory 9` and the Release commands below.

| Simulation series | Required assertion |
| --- | --- |
| `ResolutionAndLimitSweepPreservesAllBounds` | Use 6, 24, 45 and 100 MP, odd ROI, 2/4/6/8/12/16 GiB heaps and zero through 8 GiB swap. Check exact boundaries and ±1 byte. |
| `GeneratedPlacementsRespectEveryRead` | Every read sees its original value. No incompatible reuse or unapproved write occurs. Check the oracle and deterministic replay. |
| `BudgetDropDuringEachStageStopsBeforeGrowth` | Inject pressure before allocation, while copying and before restore. Never credit an incomplete free or exceed a new claim. |
| `CancellationAtEveryBoundaryReturnsToIdle` | Account for every outstanding command, queue holder, host range, lease and temporary file. Preserve completed outputs. |
| `InteractiveEditsDoNotAccumulateCopies` | Alternate region, zoom, branch selection and repeated edits for 1,000 frames. Bound retained capacity. Avoid repeated transfers when capacity is sufficient. |
| `ReopeningOnAnotherDeviceRecomputesValidity` | Preserve serial data, node order and history. Recompute limits for the new adapter. |
| `ManagedPeakStaysWithinTheEstimate` | Bound actual managed peaks on cold, warm, swap and release paths. Record external usage variance separately. |
| `TransferredRenderPreservesMixerAndFilmInvariants` | Check dimensions, finite values, range, coverage, alpha and equivalent live Vulkan runs. Check byte identity at the transfer boundary. |

- [x] No false proven refusal on oracle cases. No unexplained managed overrun. Report inconclusive cases separately.
- [x] Record both successes and failures. Keep the existing submission time tests and MX6 no-pressure measurements.

##### RM9 completion record (2026-12-25)

**Complete** on `feature/render-client-memory` above `6f78b6942`. The planner, allocator limits,
render quality and submission time tests keep their existing behavior. A scoped recorder on the
render thread writes into fixed storage supplied by the test. It observes the existing backend,
staging buffers and completed transfer bands. Overflow fails the measurement. No recorder owns
a Vulkan resource or requests synchronization.

**Simulation and failure paths**

| Case | Evidence |
| --- | --- |
| `GeneratedPlacementsRespectEveryRead` | MT19937 with 1741 generated 10,000 orders of 2–12 producers. 5,941 had at most six movable values. All 10,000 agreed with exhaustive subset enumeration. 3,666 fit directly, 1,773 used swap, 3,869 hit the device limit and 692 hit the swap limit. No inconclusive result or false refusal. |
| `ResolutionAndLimitSweepPreservesAllBounds` | Compile geometry without full-size planes. Cross five extents, six heaps and nine swap caps. Of 270 cases, 198 fit directly, 7 used swap, 63 hit the device limit and 2 hit the swap limit. None were inconclusive. Replay each admission and check the boundaries separately. |
| `BudgetDropDuringEachStageStopsBeforeGrowth` | Withdraw one byte from a pending claim before each acquisition in the masked Mixer with ALDRT and Film Print. All 18 stages refused growth with the correct deficit and returned the claim. |
| `BudgetDropsDuringCopyAndRestoreKeepBothSourcesCharged` | Keep the submitted source until completion. A failed restore keeps the RAM source. Restore after budget recovery and release both charges. |
| `ReopeningOnAnotherDeviceRecomputesValidity` | A checkpoint with a committed mix edit kept the same serialized bytes, ordered nodes, root, head and history hash. A second simulated adapter one byte below the no-swap limit required swap on discrete memory and refused on shared memory. |

The generated schedules include chains, diamonds, nested joins, aliases, cache hits and multiple
sinks. Final readers need all outputs together. This makes it possible to restore all producers
between operations when the final set fits. The oracle enumerates eligible subsets for each
scratch peak. Independent replay checks producer identities, allowed movement, traffic and
capacity. On failure the test searches operation subsequences by increasing length and emits
the shortest failing input with remapped reads and original limits.

| Source or ROI | Mandatory bytes | Without swap | Cold bytes |
| --- | ---: | ---: | ---: |
| 3000 × 2000 | 585,117,417 | 780,152,553 | 780,174,757 |
| 6000 × 4000 | 2,340,433,641 | 3,120,574,185 | 3,120,596,389 |
| 8256 × 5504 | 4,435,488,489 | 5,913,980,649 | 5,914,002,853 |
| 12500 × 8000 | 9,751,768,809 | 13,002,354,409 | 13,002,376,613 |
| 1025 × 769 ROI | 76,469,834 | 89,081,434 | 101,715,238 |

Use 2, 4, 6, 8, 12 and 16 GiB heaps and integer swap caps from 0 through 8 GiB. Test the
three device boundaries at −1, 0 and +1 byte. Repeat around the necessary swap capacity for
each full image. These are compiler traces with simulated requirements.

**Live Vulkan checks**

- `CancellationAtEveryBoundaryReturnsToIdle` stops before each move, before recording,
  after submit and after completion in both directions. Cancellation releases commands,
  retired resources, leases, writes, scene storage, reservations and swap.
- `SinglePhotoReturnsGpuBeforeEncodingAndCancellationLeavesNoOutput` commits a TIFF first.
  Cancellation in the queue, after download and after encoding leaves only the readable TIFF.
- `ManagedPeakStaysWithinTheEstimate` checks cold growth, reuse and final release. For the
  masked Mixer, match changes by direction and capacity within each run of allocations or
  releases. Compare every live total with the plan. Report the event, owner and bytes on a
  mismatch. Equal-sized allocations in one run are interchangeable for this byte check.
- `TransferredRenderPreservesMixerAndFilmInvariants` checks dimensions, finite values, range,
  coverage and alpha. Compare the two live renders on the same device. Mask coverage must
  match exactly and Film Print may differ by at most 0.00001. The dedicated buffer and R8
  transfer tests check the bytes directly.

**Reproduction and corrections**

Use Windows MSVC with tests and Vulkan enabled. Use `$env:LINK='/CGTHREADS:2'` and the
[verification commands](#verification). Add `vcpkg/installed/x64-windows/debug/bin` and
`build/debug/vcpkg_installed/x64-windows/debug/bin` to PATH for Debug. Remove the
`debug/` component before `bin` and use `build/release` for Release. Set
`ALCEDO_VULKAN_DEVICE=RTX` unless stated otherwise. Both adapters used Vulkan validation.

- In a separate shell, set `VK_DRIVER_FILES` and `VK_ICD_FILENAMES` to an absent manifest.
  Run `build/debug/altraw/tests/edit/RenderMemoryPlanTest_runtime/RenderMemoryPlanTest.exe`.
  All 50 tests passed in 37.05 s without a Vulkan driver (exit 0).
- The first generated run failed on trial 715. The reduced example used an absent heap for
  zero headroom. The simulator now occupies one byte in a one-byte heap. The first GPU run
  counted normal staging as a transfer and charged a producer before planning it. Check only
  completed transfer bands and fill the producer after placement.
- The first group build stopped at `ExecutorSnapshotRenderTest` (exit 1). The Qt `slots`
  macro changed a Vulkan declaration. Include the Vulkan renderer before Qt.
- The first Windows Release run skipped MX6 because MSVC did not define `NDEBUG`.
  Select the case by CMake configuration. The next run failed on the full 8256 × 5504
  nested pair (CTest exit 8). The cold schedule had seven members and the warm schedule
  had six. The peak remained 5,089,394,688 bytes after the pool returned a spare.
  Compare the peak with the largest frame and the current bytes with the retained members.
  Sample spare capacity outside the timed interval and check the allocation count separately.
- `Test-RenderMemory 9` built all eight targets and discovered 192 cases. The run took
  337.33 s. 183 passed, two failed, one skipped (Release MX6) and six were disabled (three
  timing and three export cases). CTest exited 8 and the function threw (PowerShell exit 1).
  The existing `FullResolutionExportStaysInTheSubmissionBudget` exceeded 8 ms once, at
  9.536 ms. `ReopenedMixerReachesThumbnailAndExport` received an empty matrix from OpenCV
  after successful export. Use the fixture's OpenImageIO reader for the TIFF. Verify the
  native 16-bit type, dimensions and RGB data for both port orders. Decode the committed
  file after cancellation too.
- Build each affected caller again with the Debug build command below. Repeat discovery
  and serial CTest with `$pattern='^(ExecutorSnapshotRenderTest|ExportServiceTest)\.'`.
  Of 29 discovered, 26 passed and three were disabled (105.90 s, exit 0). No failures or skips.
- Run `ctest --test-dir build/debug -j 1 -V --no-tests=error -R '^VulkanExportTest\..*FullResolutionExportStaysInTheSubmissionBudget$'`
  alone, then repeat with `build/release`. The Debug rerun failed (one case, 7.15 s, exit 8).
  Its three maxima were 6.819, 5.585 and 8.136 ms. Release passed (one case, 3.13 s, exit 0)
  at 7.587, 7.837 and 6.443 ms. Neither run skipped or disabled a case. The Debug failure
  remains open under [#1308](https://github.com/zidage/AltRaw/issues/1308). The 8 ms limit
  and the split implementation did not change.
- Repeat the same Debug build, discovery and serial CTest for `^GpuDagVulkanWorkspaceTest\.`.
  All 38 discovered cases passed in 11.37 s (exit 0).
- Use `ALCEDO_VULKAN_DEVICE=Iris` with
  `ctest --test-dir build/debug -j 1 -V --no-tests=error -R '(ManagedPeakStaysWithinTheEstimate|TransferredRenderPreservesMixerAndFilmInvariants|InteractiveEditsDoNotAccumulateCopies|UnifiedMemoryNeverCopiesToCreateDeviceHeadroom)$'`.
  All four matched and passed in 11.03 s (exit 0).
- Run the Release export commands in [Verification](#verification) after MX6. Both cases
  discovered and passed in 2.50 s (exit 0). No skips or disabled cases in these focused
  Vulkan runs.

**Release MX6 on RTX**

Run the [original MX6 Release commands](scene_mixer_plan.md#verification) in a fresh shell.
Build and discovery exited 0. One case discovered and passed, no failures, skips or disabled
cases (220.25 s, exit 0). Keep the two full sensor inputs, 13 graphs and two views. Each
workload includes a cold frame, five warm-ups and 30 measured edits. Across 1,560 measured
edits, Vulkan reported zero new memory allocations, buffers or images. No injected limit.
The table gives the range of workload medians and the largest workload p95 through the fence.

| Render extent | Workloads | Median range (ms) | Largest p95 (ms) | Largest backend peak (bytes) |
| --- | ---: | ---: | ---: | ---: |
| 3000 × 2000 | 13 | 3.01–27.57 | 31.48 | 1,362,478,048 |
| 6000 × 4000 | 13 | 9.76–91.45 | 100.11 | 4,260,887,488 |
| 4128 × 2752 | 13 | 5.44–44.45 | 45.64 | 2,561,651,680 |
| 8256 × 5504 | 13 | 17.22–355.52 | 569.46 | 7,270,609,888 |

Full-frame parallel eight-branch median times were 85.68 and 355.52 ms. The larger nested
pair peaked at seven work buffers and finished with six. MX6 measures the existing direct
device workload. Its backend total spans allocations and does not measure local heap residency.
The managed export checks below use the actual request and a separate estimate.

**Measured exports and interaction**

Use the Vulkan memory budget extension on Windows. The RTX 3080 Laptop (32.0.16.1062,
Vulkan 1.4.341) reported a 7,600,078,848-byte budget. The Iris Xe (32.0.101.7092,
Vulkan 1.4.323) reported 16,219,209,728. These runs used 512 MiB for the device reserve and 2 GiB for RAM.
For the 769 × 385 masked Mixer, set the tight limit one byte below the no-swap requirement.
The following peaks matched the plan exactly. Times are single observations in ms. The first
Film Print run includes cold setup. These pairs do not isolate the cost of a transfer.

| Adapter and path | Device bytes | Staging peak | Host bound | Changes | Waits | Estimate / render (ms) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| RTX Release GradeMix | 35,185,632 | 12,582,912 | 38,313,724 | 32 | 32 | 0.83 / 28.44 |
| RTX Release GradeMix tight | 34,759,648 | 12,582,912 | 38,313,724 | 44 | 45 | 0.62 / 28.41 |
| RTX Release FP6 | 36,923,184 | 17,825,792 | 59,274,944 | 51 | 47 | 233.50 / 927.92 |
| RTX Release FP6 tight | 36,497,200 | 17,825,792 | 59,274,944 | 63 | 59 | 0.79 / 40.30 |
| Iris Debug GradeMix | 34,038,272 | 12,582,912 | 63,410,352 | 32 | 32 | 3.14 / 51.81 |
| Iris Debug FP6 | 34,677,952 | 17,825,792 | 85,021,552 | 51 | 47 | 1,018.30 / 1,625.33 |

GradeMix holds AP1 (6,324,224 bytes on RTX) and six scene, adjusted Grade and contribution
ranges of 4,737,040 each. FP6 holds display and halation (6,324,224 each), the print LUT
(4,394,000) and working planes. Each test sums all peak contributors. Each tight RTX render
removed 425,984 device bytes, held 297,232 bytes of padded swap and copied 296,065 bytes each
way. Staging and swap peaks are separate. The sampled increase in physical host charges at
cancellation checks was 297,232 bytes with swap and zero otherwise. Existing blocks can supply
staging. These samples do not measure process RSS. Iris refused both tight requests with
`DeviceLimit` before submission and held zero swap.

The driver's before/after heap usage on RTX varied from 3,125,248 to 106,606,592 bytes
across the four runs. On Iris the range was 221,184 to 102,440,960. Keep those readings
separate from the managed changes. No unexplained byte or missed release in these traces.

- A 257 × 129 export queue reached 4,817,568 bytes on RTX and 4,091,968 on Iris.
  Second-frame bounds were 4,818,608 and 4,104,320 respectively. Both went from 15 allocations
  and 25 waits to zero allocations, 14 reuses and five waits. Final device bytes returned to zero.
- `InteractiveEditsDoNotAccumulateCopies` alternated masks, branch edits, zoom and region for
  1,000 Debug frames per device. After 40 warm-ups both stayed within seven work members,
  with 2,520 buffer or image creations, 960 waits and zero transfers. RTX reached 2,825,776
  bytes in 6,232 ms and Iris reached 2,976,896 bytes in 5,789 ms.

**Review and scope**

The compiler supplies ranges and last reads to the planner. The executor binds the selected
placement. A completed transfer band records payload bytes after its fence. A failed claim
returns no placement actions. Export cleanup keeps the last committed file. The recorder is
thread-local and covers the observed render thread only. Samples of driver usage include
activity outside the measured allocations. Admission and successful rendering cannot establish
physical residency. No full suite, manual UI, Linux, MoltenVK or physical cross-adapter
inference run. #1737 owns UI work.

The two existing C++ files above 1,000 lines retain their current responsibilities.
The backend adds only observations at its two accounting sites. The service test extends
the existing single-photo fixture so all cancellations share the same completed output.
The generator and diagnostic storage have separate files. This plan keeps one record per step.

The plan has 1,623 lines (+205, −5). RM9 changed 1,327 lines across 16 files.
The stacked branch adds 4,065 lines relative to its base.

<details><summary>RM9 line counts under altraw/ (total, added, removed)</summary>

~~~text
src/edit/runtime/vulkan/vulkan_backend.cpp                       1491 +3 -0
src/edit/runtime/vulkan/vulkan_memory_transfer.cpp                373 +4 -0
src/edit/runtime/vulkan/vulkan_staging_buffers.cpp                140 +3 -0
src/include/edit/runtime/vulkan/vulkan_memory_events.hpp           51 +51 -0
tests/app/executor_snapshot_render_test.cpp                       751 +5 -3
tests/app/export_service_test.cpp                                1226 +30 -6
tests/app/mixer_clients_test.cpp                                  495 +11 -4
tests/edit/CMakeLists.txt                                         917 +11 -1
tests/edit/runtime/mixer_cost_test.cpp                            192 +74 -5
tests/edit/runtime/render_memory_plan_test.cpp                    355 +39 -0
tests/edit/runtime/render_schedule_test.cpp                       231 +231 -0
tests/edit/runtime/scene_cost_support.hpp                         157 +9 -3
tests/edit/runtime/scene_memory_test.cpp                          545 +231 -0
tests/edit/runtime/vulkan_export_test.cpp                         905 +343 -3
tests/edit/runtime/vulkan_memory_transfer_test.cpp                595 +46 -1
~~~

</details>

##### RM9 CI follow-up (2026-12-25)

The [RM8 macOS job](https://github.com/zidage/AltRaw/actions/runs/51893066792/job/160438779020)
failed 34 tests before cancellation. 31 reported `HostLimit`, including refusals at 4,096
bytes. Two thumbnail tests reported missing output without the underlying error. The last
failure was a kernel inventory mismatch. The [RM6 job](https://github.com/zidage/AltRaw/actions/runs/51882449325/job/160404893747)
also reported RAM refusals and the same catalog failure.

- Estimate available macOS RAM from free pages plus file cache capped by the inactive page
  count. Subtract speculative pages from the file count because [XNU includes them in free
  pages](https://github.com/apple-oss-distributions/xnu/blob/main/osfmk/kern/host.c)
  and [counts them in file-backed pages](https://github.com/apple-oss-distributions/xnu/blob/main/osfmk/vm/vm_resident.c).
  These counters bound an estimate. They do not identify the exact set of clean inactive pages.
  This revision kept the 2 GiB reserve and checked both limits on unified devices. Invalid samples remain unknown.
- Share the four Mixer descriptors and their push constants between dispatch and the kernel
  catalog. `EachCatalogKernelHasAPipeline` failed locally before registration and passed after it.
- On Windows Debug, build each target with the command in [Verification](#verification).
  Discover and run `ctest --test-dir build/debug -j 1 --no-tests=error --output-on-failure`
  with `-R '^(VulkanComputePipelineCacheTest|RenderMemoryPlanTest|VulkanContextTest|VulkanBackendErrorTest|VulkanPrimaryGradeTest|CiRawWorkflowTest)\.'`.
  RTX 3080 Laptop discovered 139 cases. 135 passed, none failed, two skipped (Release MX6 and
  macOS display) and two were disabled (101.24 s, exit 0).
- Move the page arithmetic checks into the CI context target. Rebuild the context and
  planner tests and repeat with `-R '^(VulkanContextTest\.|RenderMemoryPlanTest\.RenderMemory\.)'`.
  24 passed and the macOS display case skipped (4.60 s, exit 0). The tests cover overlap,
  unavailable measurements, an exact fit, a one-byte excess and refusal at the RAM reserve.
- Build `alcedo_gpu_check` and run `build/debug/altraw/src/alcedo-gpu-check.exe --vulkan` with
  `ALCEDO_VULKAN_DEVICE` set to RTX and then Iris. Both created all 119 pipelines including
  the four Mixer entries and completed Bayer Develop (exit 0). No local macOS, automation
  end-to-end or full suite run. The next macOS job must verify actual memory availability.

##### RM9 macOS host memory (2026-12-26)

The [macOS job at a341f90](https://github.com/zidage/AltRaw/actions/runs/51898828539/job/160457241764)
passed the Mixer inventory. Two RAW workflows and 12 automation cases reported `HostLimit`.
The [same code with the Mixer editor plan](https://github.com/zidage/AltRaw/actions/runs/51903572949/job/160472430902)
failed eight of those cases. The Display shortfall varied from 122,283,180 to 177,906,860 bytes.
The texture allocation shortfall varied from 35,061,760 to 38,371,328 bytes. Each number
describes the first refused request. Neither run recorded the host sample.

- Replace the inactive page cap from the previous revision. XNU tracks file-backed pages on
  [both queues](https://github.com/apple-oss-distributions/xnu/blob/main/osfmk/vm/vm_resident.c)
  and can [move active pages to the inactive queue](https://github.com/apple-oss-distributions/xnu/blob/main/osfmk/vm/vm_pageout.c).
  Estimate available pages as free minus speculative plus pageable external plus
  [purgeable](https://github.com/apple-oss-distributions/xnu/blob/main/osfmk/vm/vm_object.c).
  The estimate includes file pages that may need writeback. This measurement change kept the
  original RAM reserve, device limit, full-size inputs and output checks.
- Report demand and headroom at the failed plan event and at a refused Vulkan block.
  Enable `ALCEDO_TRACE_HOST_MEMORY=1` for the macOS test step. Record the same sample that
  the manager used, including page counts, reserve, reconciled usage and outstanding claims.
  Write the log after releasing the manager lock.
- Build the five targets separately with the Windows Debug command below. Set
  `ALCEDO_TRACE_HOST_MEMORY=1`. Discover with `ctest --test-dir build/debug -N -R` and run
  with `ctest --test-dir build/debug -j 1 --no-tests=error --output-on-failure -R`.
  Use these filters with `ALCEDO_VULKAN_DEVICE` set to RTX and then Iris.
  - RTX 3080 Laptop used
    `^((VulkanContextTest|RenderMemoryPlanTest|VulkanBackendErrorTest|CiRawWorkflowTest)\.|VulkanExportTest\..*(ManagedPeakStaysWithinTheEstimate|TransferredRenderPreservesMixerAndFilmInvariants))`.
    74 passed and the macOS display test skipped (55.79 s, exit 0).
  - Iris Xe used
    `^(VulkanContextTest\..*(MacHostMemory|ClientsShareReservations|FrameClaimPays)|CiRawWorkflowTest\..*(DefaultPipeline|SchedulerProduces)|VulkanExportTest\..*(ManagedPeakStaysWithinTheEstimate|TransferredRenderPreservesMixerAndFilmInvariants))`.
    All eight passed (14.17 s, exit 0). Verbose output confirmed the 2,147,483,648-byte
    reserve and the current charges for both RAW workflows.
- The console output and thread checks passed. No local macOS, Linux, automation end-to-end
  or full suite run. The hosted macOS job must confirm whether the new estimate is sufficient.

##### RM9 default RAM reserve (2026-12-26)

Reserve 512 MiB of system RAM on all platforms. The previous 2 GiB reserve left too little
room for some RAW and Film Print requests on the macOS runner. The device reserve remains
512 MiB. Keep the swap limits and full-resolution rendering unchanged.

- With 3 GiB available, a unified allocation of 2.5 GiB fits. One extra byte fails.
  With 512 MiB available, a 4 KiB request fails. With 4 KiB more, it fits.
  With 8 GiB available on a 64 GiB discrete system, normal capacity is 7.5 GiB.
  The automatic swap limit remains 4 GiB.
- Repeat the preceding Windows Debug commands with tracing. Add `RenderMemoryServiceTest`
  to the RTX build and test filter. RTX passed 83 of 84 cases. Windows skipped the
  macOS display test (71.85 s, exit 0). All eight Iris Xe cases passed (10.69 s, exit 0).
  The Iris trace reported `reserve=536870912`. Both devices passed both RAW workflows.
- No local macOS, Linux, automation end-to-end or full suite run. Use macOS CI to verify
  the new reserve under runner memory pressure.

## Verification

Run from the repository root. Use the [Mixer build prerequisites](scene_mixer_plan.md#verification).
Use `win_debug` and `win_release` with tests and Vulkan enabled. Configure through
`cmd /c scripts\msvc_env.cmd --preset win_debug -DALCEDO_BUILD_TESTS=ON -DALCEDO_ENABLE_VULKAN=ON` when needed.
Substitute `win_release` for measurements. Build one target at a time.
Use the existing test prefix convention for both proposed targets. Check discovery for each expected case.

```powershell
function Test-RenderMemory([ValidateRange(1,9)][int]$Step) {
    $groups = @{
        1 = 'VulkanContextTest GpuDagVulkanWorkspaceTest VulkanBackendErrorTest'
        2 = 'GpuDagRawInputTest GpuDagGeometryTest VulkanDevelopTest VulkanNeuralDevelopTest AiDenoiseRenderTest'
        3 = 'GpuDagRawInputTest GraphImageCacheRetentionTest GpuDagVulkanWorkspaceTest VulkanPrimaryGradeTest VulkanMaskTest VulkanPipelinePointSampleTest VulkanFilmPrintTest'
        4 = 'VulkanDrtTest VulkanFilmPrintTest VulkanFilmGrainTest VulkanGradeDetailTest VulkanExportTest ExportServiceTest'
        5 = 'GpuDagRawInputTest GpuDagGeometryTest'
        6 = 'VulkanBackendErrorTest GpuDagVulkanWorkspaceTest VulkanPrimaryGradeTest VulkanMaskTest VulkanFilmPrintTest VulkanExportTest'
        7 = 'ExportServiceTest SegmentationClientTest AiMaskSegmentationServiceTest AiMaskEditSessionTest AiDenoiseRenderTest SemanticGenerationServiceTest EditorSessionRenderSchedulerPortTest ThumbnailCommittedRenderTest'
        8 = 'RenderMemoryServiceTest ExportServiceTest EditorSessionRenderSchedulerPortTest EditorPipelineCommandServiceTest'
        9 = 'RenderMemoryServiceTest VulkanPrimaryGradeTest VulkanBackendErrorTest VulkanFilmPrintTest VulkanExportTest ExecutorSnapshotRenderTest ExportServiceTest'
    }
    $targets = @('RenderMemoryPlanTest') + $groups[$Step].Split(' ')
    foreach ($target in $targets) {
        cmd /c scripts\msvc_env.cmd --build --preset win_debug --parallel 4 --target $target
        if ($LASTEXITCODE) { throw "Build failed for $target" }
    }
    $env:PATH = "$PWD/build/debug/vcpkg_installed/x64-windows/debug/bin;$env:PATH"
    $pattern = '^(' + ($targets -join '|') + ')\.'
    ctest --test-dir build/debug -N -R $pattern
    if ($LASTEXITCODE) { throw 'Discovery failed' }
    ctest --test-dir build/debug -j 1 -R $pattern --no-tests=error --output-on-failure
    if ($LASTEXITCODE) { throw 'Memory tests failed' }
}
```

Use C++ service tests for both reports and the export error path. Leave UI tests to #1737.
For RM9 run the MX6 Release command in a fresh shell. Then run the instrumented export cases.

```powershell
cmd /c scripts\msvc_env.cmd --build --preset win_release --parallel 4 --target VulkanExportTest
if ($LASTEXITCODE) { throw 'Release build failed' }
$env:PATH = "$PWD/build/release/vcpkg_installed/x64-windows/bin;$env:PATH"
$pattern = '^VulkanExportTest\..*(ManagedPeakStaysWithinTheEstimate|TransferredRenderPreservesMixerAndFilmInvariants)$'
ctest --test-dir build/release -N -R $pattern
if ($LASTEXITCODE) { throw 'Release discovery failed' }
ctest --test-dir build/release -j 1 -R $pattern --no-tests=error -V
if ($LASTEXITCODE) { throw 'Export measurement failed' }
```

Do not start the full suite. Stop if an owner changes, a bound lacks evidence or an operation needs a different algorithm.
Update the affected section before continuing. Keep evidence in `build/tmp/render_memory/` until the record is complete.

## Completion format

Replace each pending record with the date, revision, branch, changed owners, decisions and remaining gaps.
Record success and failure paths, commands, exit codes, discovery and pass, fail, skip and disabled counts.
Separate simulations, live device measurements and manual verification. Record the device, driver, provider and limits.
Include peak contributors, timing, differences, unavailable platforms and unresolved failures.
Summarize results here before removing temporary evidence.
