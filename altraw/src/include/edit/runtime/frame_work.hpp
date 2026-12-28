//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "edit/geometry/types.hpp"
#include "edit/graph/graph_ids.hpp"
#include "edit/runtime/execution_plan.hpp"

namespace altraw {

enum class WorkStorage { Buffer, Image, EncoderPrivate };
enum class WorkFormat { Rgba32f, R8 };
enum class WorkAccess { ReadOnly, ReadWrite };

/// Only identical descriptions share a slot. Usage contains the caller's required usage bits.
struct WorkResource {
  WorkStorage   storage = WorkStorage::Buffer;
  WorkFormat    format  = WorkFormat::Rgba32f;
  Extent2D      extent{};
  std::uint32_t usage                                                = 0;
  std::size_t   alignment                                            = 1;
  WorkAccess    access                                               = WorkAccess::ReadWrite;

  friend bool   operator==(const WorkResource&, const WorkResource&) = default;
};

/// A materialized output or an external lease. Aliases use the same index into FrameWork::values.
struct WorkValue {
  GraphValueId id;
  WorkResource resource;
  CompiledValueKind          kind;
  std::size_t  bytes    = 0;
  bool         leased   = false;
  bool         retained = false;
  std::size_t  first    = 0;
  std::size_t  last     = 0;  ///< Inclusive. The step count denotes a read after recording.
  std::optional<std::size_t> slot;
};

struct WorkRead {
  std::size_t input;  ///< Index in the original pass, in semantic port order.
  std::size_t value;  ///< Storage owner after alias resolution.
};

struct WorkStep {
  std::size_t                pass;
  std::vector<WorkRead>      reads;
  std::vector<std::size_t>   writes;
  std::optional<std::size_t> replaceable;  ///< Eligible storage owner, subject to last use.
  std::vector<std::size_t>   last_reads;   ///< Unique owners whose last read is in this step.
  std::size_t live_bytes = 0;              ///< Simultaneous materialized storage, including leases.
};

/// Frame-local indices only. The caller keeps the corresponding plan and leases alive.
struct FrameWork {
  std::vector<WorkStep>      steps;
  std::vector<WorkValue>     values;
  std::vector<std::size_t>   root_values;  ///< Owner index for each FrameReads::roots entry.
  std::vector<WorkResource>  work_slots;
  std::size_t                reserved_bytes  = 0;
  std::size_t                lease_bytes     = 0;
  std::size_t                retained_bytes  = 0;  ///< Produced results held beyond the final step.
  std::size_t                peak_live_bytes = 0;
  std::optional<std::size_t> peak_scratch_bytes = 0;
  std::optional<std::size_t> peak_active_bytes  = 0;
};

/// Bind actual resource requirements when an encoder needs more than the default image layout.
using WorkResources = std::map<GraphValueId, WorkResource>;

/// Schedule a geometry-bound frame after cache and alias decisions. Throws on invalid reads,
/// cycles, unsafe writes or byte overflow. Does not mutate the plan or acquire device memory.
[[nodiscard]] auto ScheduleFrameWork(const ExecutionPlan& plan, const FrameReads& reads,
                                     const WorkResources& resources = {}) -> FrameWork;

/// Check and allocate a specified permutation of the required pass indices under the same rules.
[[nodiscard]] auto AllocateFrameWork(const ExecutionPlan& plan, const FrameReads& reads,
                                     std::span<const std::size_t> order,
                                     const WorkResources&         resources = {}) -> FrameWork;

/// Format step bindings and memory demand on request, outside the scheduling path.
[[nodiscard]] auto DescribeFrameWork(const ExecutionPlan& plan, const FrameWork& work)
    -> std::string;

}  // namespace altraw
