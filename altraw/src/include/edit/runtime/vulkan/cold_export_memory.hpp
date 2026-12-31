//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>

#include "edit/runtime/input_memory.hpp"
#include "edit/runtime/vulkan/vulkan_memory_transfer.hpp"

namespace altraw {

/// Apply the batch selector to an empty queue. Only the modeled provider lifetime changes.
/// Inspect must include inference on every pass and keep the trace of the last call.
/// No live resource is returned, even when the selected placement refuses the export.
template <class Inspect>
[[nodiscard]] auto SelectColdExportMemory(bool denoise, Inspect inspect) -> RenderMemoryPlan {
  struct ColdQueue {
    bool holds_session;
    auto KeptMemoryBytes() const -> std::uint64_t { return 0; }
    auto KeepsMemoryOutsideTheDevice() const -> bool { return holds_session; }
    void ReleaseKeptMemory() { holds_session = false; }
  } queue{denoise};
  return SelectExportMemory(queue, [&](RenderAllocationMode mode) {
    return inspect(ExportMemoryOptions{mode, denoise && !queue.holds_session});
  });
}

}  // namespace altraw
