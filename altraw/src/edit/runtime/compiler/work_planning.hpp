//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <vector>

#include "edit/runtime/execution_plan.hpp"
#include "edit/runtime/frame_work.hpp"

namespace altraw::compiler {

/// Sum simultaneous storage without wrapping size_t.
inline auto AddBytes(std::size_t a, std::size_t b) -> std::size_t {
  if (b > std::numeric_limits<std::size_t>::max() - a)
    throw std::overflow_error("Frame work exceeds addressable bytes");
  return a + b;
}

/// Indices used only during ordering. Edges include each input port, even for repeated reads.
struct WorkUses {
  std::optional<std::size_t> writer;
  std::vector<std::size_t>   readers;
};

struct BoundWork {
  FrameWork             work;
  std::vector<WorkUses> uses;
};

/// Resolve aliases, leases and observation-only reads before counting dependencies.
auto BindWork(const ExecutionPlan& plan, const FrameReads& reads, const WorkResources& resources)
    -> BoundWork;

/// Return a deterministic permutation of the bound steps or throw for a blocked input.
auto SchedulePasses(const ExecutionPlan& plan, const BoundWork& bound) -> std::vector<std::size_t>;

/// Move the steps into order and compute inclusive intervals. Reject an incomplete order.
auto AnalyzeUses(const ExecutionPlan& plan, BoundWork&& bound, std::span<const std::size_t> order)
    -> FrameWork;

/// Reuse compatible slots and check the active owner of every read before returning.
void AssignSlots(const ExecutionPlan& plan, FrameWork& work);

}  // namespace altraw::compiler
