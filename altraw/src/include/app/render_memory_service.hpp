//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "edit/graph/drt_node_model.hpp"
#include "edit/graph/graph_ids.hpp"
#include "edit/graph/pipeline_graph_snapshot.hpp"
#include "edit/pipeline/pipeline_executor.hpp"
#include "edit/runtime/render_memory_plan.hpp"

namespace altraw {

/// Process-wide swap limit in bytes. No value selects the host's automatic policy.
[[nodiscard]] auto RenderSwapLimit() -> std::optional<std::uint64_t>;
/// May run before device creation. Existing work retains its allocations and reservations.
void               SetRenderSwapLimit(std::optional<std::uint64_t> bytes);
/// True when the active adapter cannot relieve memory pressure by moving data to RAM.
[[nodiscard]] auto RenderUsesUnifiedMemory() -> bool;

/// Contributions within one peak. Each physical backing appears once, even for aliases.
struct MemoryContributor {
  std::string   owner;
  std::uint64_t bytes;
};

/// Measured between requests. Retained capacity is a subset of device bytes. All swap ranges
/// belong to a single execution and have been returned by this point.
struct InteractiveMemoryUsage {
  Extent2D           extent;
  std::uint64_t      request_id, device_bytes, retained_bytes, current_swap_bytes;
  std::uint64_t      last_frame_peak, last_frame_swap_peak;
  bool               matches_preview;
  [[nodiscard]] auto LastFramePlacement() const -> RenderPlacement {
    return last_frame_swap_peak ? RenderPlacement::UsesSwap : RenderPlacement::Fits;
  }
  std::vector<MemoryContributor> contributors;
};

/// Only a successful replay gives the planned columns. Each peak carries its trace event.
struct PlannedMemoryPeaks {
  RenderMemoryPeak device, additional, host, swap, staging;
  std::uint64_t    bytes_out, bytes_in;
  RenderMemoryPeak combined;
  std::uint64_t    device_at_combined;
};

struct MemoryStageReport {
  std::string                       stage;
  std::optional<NodeId>             peak_node;
  RenderMemoryPeak                  without_swap, mandatory;
  std::optional<PlannedMemoryPeaks> planned;
  std::vector<MemoryContributor>    contributors;
};

/// Cold full-resolution export of the current preview. Apply document crop, rotation and DRT,
/// no viewport or recipe override. Include Post and host download. No execution authority.
struct FullResolutionMemory {
  std::optional<DrtMethod>         transform;
  std::optional<NodeId>            limiting_node;
  std::string                      provider_device;
  std::optional<std::uint32_t>     provider_heap;
  std::optional<Extent2D>          sensor, extent;
  RenderPlacement                  status   = RenderPlacement::Unresolved;
  PlacementEvidence                evidence = PlacementEvidence::None;
  std::string                      stage, owner, reason, holder;
  std::optional<std::uint64_t>     deficit, swap_witness;
  std::optional<MemoryStageReport> peak;
  std::vector<MemoryStageReport>   stages;
};

/// Owned scalar results for the completion callback after the render lock and trace are gone.
/// Append a distinct provider heap after the Vulkan heaps. Headroom includes no credit for a
/// projected release.
struct EditorMemoryReport {
  sl_element_id_t                        element;
  image_id_t                             image;
  std::uint64_t                          session;
  std::optional<std::uint64_t>           pending_request;
  std::optional<InteractiveMemoryUsage>  interactive;
  std::string                            measurement_error;
  std::uint32_t                          local_heap = 0;
  std::vector<vulkan::RenderMemoryUsage> heaps;
  std::optional<std::uint64_t>           projected_release;
  FullResolutionMemory                   full;
};

using EditorMemoryCompletion = std::function<void(std::optional<EditorMemoryReport>)>;

/// Inspect the held preview on the editor worker under the executor's render lock.
/// An unavailable forecast leaves the live counters intact. Never dispatch or reserve.
[[nodiscard]] auto InspectEditorMemory(const PipelineExecutor&      executor,
                                       const PipelineGraphSnapshot& preview, image_id_t image,
                                       std::uint64_t session) -> EditorMemoryReport;

}  // namespace altraw
