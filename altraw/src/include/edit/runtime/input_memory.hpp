//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "edit/geometry/types.hpp"
#include "edit/graph/pipeline_document.hpp"
#include "edit/input/ai_denoise_model_session.hpp"
#include "edit/input/prepared_raw_input.hpp"
#include "edit/runtime/pipeline_apply_request.hpp"

namespace altraw {

enum class InputStorage { Buffer, Rgba32f, Upload, Host, Provider };
enum class InputAction { Acquire, Reuse, Alias, Read, LastUse, Complete, Release, Retain };

/// One allocation request. Images use the resolved extent. Upload bytes include chunk padding.
struct InputAllocation {
  InputStorage  storage;
  std::uint64_t bytes;
  Extent2D      extent{};
};

/// Requirements before allocator placement. Preserve type choices and alignment for the planner.
struct InputRequirements {
  std::uint64_t bytes;
  std::uint64_t alignment;
  std::uint32_t memory_types;
  bool          dedicated = false;
};
using InputRequirementQuery = std::function<InputRequirements(const InputAllocation&)>;

/// Query the active Vulkan 1.3 device without creating a resource. Throws for missing evidence.
[[nodiscard]] auto VulkanInputRequirements(const InputAllocation& allocation) -> InputRequirements;

/// A new binding can take an earlier range. Count the same backing index only once.
struct InputRange {
  std::string_view  owner;
  InputAllocation   allocation;
  InputRequirements requirements;
  std::uint64_t     capacity;
  std::size_t       backing;
  std::uint64_t     count = 1;  ///< Upper bound on chunks for a timed upload.
};

struct InputBytes {
  std::uint64_t device   = 0;
  std::uint64_t host     = 0;
  std::uint64_t staging  = 0;
  std::uint64_t provider = 0;
  std::uint64_t retained = 0;  ///< Idle device capacity available for reuse by the queue.
};

struct InputMemoryEvent {
  std::string_view           stage;
  InputAction                action;
  std::optional<std::size_t> range;
  InputBytes                 held;
};

/// Ordered input requirements for one bound request. The event indices identify peak contributors.
/// Staging is included in host. Provider bytes stay separate until adapter placement.
struct InputMemoryPlan {
  Extent2D                             sensor{}, decoded{}, render{}, output{};
  std::vector<InputRange>              ranges;
  std::vector<InputMemoryEvent>        events;
  std::size_t                          device_peak = 0;
  std::size_t                          host_peak   = 0;
  std::optional<DenoiseMemoryEstimate> denoise;
  bool                                 banded_upload_bound = false;
  std::size_t                          ap1                 = 0;
};

/// No partial plan escapes an unsupported allocation or a missing provider measurement.
struct InputMemoryResult {
  std::optional<InputMemoryPlan> plan;
  std::string_view               stage;
  std::string_view               owner;
  std::string                    reason;
};

/// Inspect a cold frame on the render thread. Borrow the unpacked plane and the active provider.
/// A prepared denoised plane skips inference. Pass the installed version for a new run.
[[nodiscard]] auto DescribeInputMemory(const PipelineDocument&      document,
                                       const PreparedRawInput&      input,
                                       const PipelineApplyRequest&  request,
                                       const InputRequirementQuery& query,
                                       const DenoiseModelSession*   denoise = nullptr,
                                       std::string_view version = {}, std::uint64_t kept_bytes = 0,
                                       bool weights_loaded = false) -> InputMemoryResult;

}  // namespace altraw
