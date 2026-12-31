//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "edit/runtime/input_memory.hpp"
#include "vulkan/render_memory_manager.hpp"

namespace altraw {

/// Host storage includes row padding. A direct copy needs no extra staging.
/// Each mapped range also consumes its Vulkan heap when applicable.
struct RenderCopyLayout {
  std::uint64_t                host_bytes;
  std::uint64_t                staging = 0;
  std::optional<std::uint32_t> host_heap, staging_heap;
};

/// Allocator decision for one backing. Use zero growth for a proven fit in an existing block.
/// Set releasable only for independently returnable or directly reusable capacity.
/// Omit copy for pinned resources or bindings without both transfer directions.
struct RenderBacking {
  std::optional<std::uint32_t>    heap;
  std::optional<std::uint64_t>    growth;
  bool                            releasable = false;
  std::optional<RenderCopyLayout> copy;
  bool retain_block = false;  ///< Logical release leaves this heap block charged.
};

/// Borrows one ordered trace and manager observations indexed by heap. Entry zero also
/// supplies the adapter's RAM measurements. The resolver must be deterministic and read-only.
/// Existing ranges (first event Reuse) already count against the observed limits.
struct RenderMemoryRequest {
  const InputMemoryPlan&                          trace;
  std::span<const vulkan::RenderMemoryUsage>      heaps;
  std::function<RenderBacking(const InputRange&)> resolve;
  std::size_t                                     search_limit = 50000;
  std::optional<std::uint64_t>                    device_growth_limit;
  bool collect_stage_ranges = false;  ///< Only for reports, never needed to execute a frame.
};

enum class RenderMove { Download, Restore, ReleaseIdle, Reacquire };

/// Execute before this event. Complete earlier uses and the copy before returning the source.
/// The range selects the original layout and the value identifies the FrameWork binding.
struct RenderMemoryAction {
  std::size_t                before, range;
  RenderMove                 move;
  std::optional<std::size_t> value;
  bool                       operator==(const RenderMemoryAction&) const = default;
};

enum class RenderPlacement { Fits, UsesSwap, Busy, DeviceLimit, HostLimit, SwapLimit, Unresolved };

enum class PlacementEvidence { None, Replayed, MandatorySet, ExhaustiveSearch, LargerSwap };

struct RenderMemoryPeak {
  std::uint64_t bytes = 0;
  std::size_t   event = 0;
};

/// Peaks are simultaneous totals, including other stages' still-live resources.
struct RenderStageMemory {
  std::string_view stage;
  RenderMemoryPeak without_swap, mandatory, planned, additional, host, swap, staging;
  std::uint64_t    bytes_out = 0, bytes_in = 0;
  /// Physical ranges at the planned peak, or the no-swap peak when placement fails.
  std::vector<std::size_t> peak_ranges;
  /// Device and swap held at the same maximum of their sum, for inspection only.
  RenderMemoryPeak         combined;
  std::uint64_t            device_at_combined = 0;
};

enum class ExportBoundary { Geometry, Color, Scene, Transfer, Released, Display, Readback };

/// Growth above the bindings still resident at this point of the selected replay.
/// Transfer entries follow the order of the Download and Restore actions.
struct RemainingRenderMemory {
  ExportBoundary boundary;
  std::uint64_t  device, host, swap;
};

struct RenderMemoryPlan {
  RenderAllocationMode            mode     = RenderAllocationMode::Default;
  PlacementEvidence               evidence = PlacementEvidence::None;
  RenderPlacement                 status   = RenderPlacement::Unresolved;
  RenderStageMemory               peak;
  std::vector<RenderStageMemory>  stages;
  std::vector<RenderMemoryAction> actions;
  std::vector<RemainingRenderMemory> remaining;
  std::vector<std::size_t>        peak_ranges;
  std::size_t                     event = 0;
  std::string_view                stage, owner;
  std::string                     reason, holder;
  std::uint64_t                   deficit = 0;   ///< Excess at the reported event only.
  std::optional<std::uint64_t>    swap_witness;  ///< Feasible with more RAM, no minimum claim.
  std::size_t                     explored = 0;
};

/// Synchronous inspection. No reservations or submissions. Results borrow the trace labels.
/// Only Fits and UsesSwap authorize the returned sequence for this input and these limits.
[[nodiscard]] auto PlanRenderMemory(const RenderMemoryRequest& request) -> RenderMemoryPlan;

/// Validate a caller-supplied sequence from the initial bindings. Reject incomplete restores,
/// unavailable reads, incompatible reuse and transient excess. Does not start a search.
[[nodiscard]] auto ReplayRenderMemory(const RenderMemoryRequest&          request,
                                      std::span<const RenderMemoryAction> actions)
    -> RenderMemoryPlan;

}  // namespace altraw
