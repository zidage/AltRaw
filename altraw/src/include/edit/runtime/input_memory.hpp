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
#include "edit/graph/graph_ids.hpp"
#include "edit/graph/pipeline_document.hpp"
#include "edit/input/ai_denoise_model_session.hpp"
#include "edit/input/prepared_raw_input.hpp"
#include "edit/runtime/lut_resource_resolver.hpp"
#include "edit/runtime/mask_asset_reader.hpp"
#include "edit/runtime/pipeline_apply_request.hpp"

namespace altraw {

/// Only full-resolution batch exports choose between queue storage and independent blocks.
enum class RenderAllocationMode { Default, QueueReuse, Independent };

/// The provider can finish before device storage is selected. Keep its inference costs in both
/// modes.
struct ExportMemoryOptions {
  RenderAllocationMode mode                      = RenderAllocationMode::QueueReuse;
  bool                 release_completed_session = false;
};

enum class InputStorage { Buffer, Rgba32f, Rgba16f, R32f, R8, Upload, Download, Host, Provider };
enum class InputAction {
  Acquire,
  Reuse,
  Alias,
  Read,
  LastUse,
  Complete,
  Release,
  Retain,
  Bind,
  DisplayEntry,
  Write
};

/// One allocation request. Images use the resolved extent. Upload bytes include chunk padding.
struct InputAllocation {
  InputStorage  storage;
  std::uint64_t bytes;
  Extent2D      extent{};
  bool cache_priority = false;  ///< A kept range must match the Vulkan allocation priority.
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

/// Logical plane within a transient slab. Allocation bytes belong to the slab alone.
struct TransientPlane {
  std::string_view owner;
  Extent2D         extent;
  std::uint64_t    offset;
  std::uint64_t    bytes;
};

struct InputMemoryEvent {
  std::string_view           stage;
  InputAction                action;
  std::optional<std::size_t> range;
  InputBytes                 held;
  std::optional<std::size_t> step;    ///< FrameWork position, including the final observations.
  std::optional<std::size_t> value;   ///< Resolved storage owner in FrameWork.
  std::optional<std::size_t> member;  ///< Physical scene member on a buffer binding.
  std::size_t                scene_members = 0;
  std::uint64_t              scene_bytes = 0;  ///< Pool capacity, already included in held.device.
  std::optional<TransientPlane> plane;
  /// A scene producer permits a split after this operation. Aliases keep the owner's location.
  bool                          movable     = false;
  /// The allocator can return this idle range after completion, even if it normally keeps it.
  bool                          discardable = false;
};

/// Positions immediately after owner releases and before the next group starts.
/// A fused operation can have the same entry as the following group.
struct ExportMemoryBoundaries {
  std::optional<std::size_t> geometry, color, scene, readback;
};

/// Ordered input requirements for one bound request. The event indices identify peak contributors.
/// Staging is included in host. Provider bytes stay separate until adapter placement.
struct InputMemoryPlan {
  Extent2D                             sensor{}, decoded{}, render{}, output{};
  std::vector<InputRange>              ranges;
  std::vector<InputMemoryEvent>        events;
  /// Packed slabs in arena order. A plane can use a slab even after an earlier pass rewinds it.
  std::vector<bool>                    retained_slab_used;
  /// The cold report outlives the compiler plan. Index its node IDs by FrameWork step.
  std::vector<NodeId>                  step_nodes;
  ExportMemoryBoundaries               boundaries;
  std::size_t                          device_peak = 0;
  std::size_t                          host_peak   = 0;
  std::optional<DenoiseMemoryEstimate> denoise;
  bool banded_download_bound = false;  ///< Band widths depend on submission times.
  bool                                 banded_upload_bound = false;
  std::size_t                          ap1                 = 0;
  RenderAllocationMode                 mode                = RenderAllocationMode::Default;
};

/// No partial plan escapes an unsupported allocation or a missing provider measurement.
struct InputMemoryResult {
  std::optional<InputMemoryPlan> plan;
  std::string_view               stage;
  std::string_view               owner;
  std::string                    reason;
};

/// Unpublished brush source on the editor worker. The cold simulation must upload it.
struct DraftRasterExtent {
  std::string_view key;
  Extent2D         extent;
};

/// Inspect a cold frame on the render thread. Borrow the unpacked plane and the active provider.
/// Supply the LUT resolver to continue through scene, display and requested host output.
/// A prepared denoised plane skips inference. Pass the installed version for a new run.
[[nodiscard]] auto DescribeInputMemory(
    const PipelineDocument& document, const PreparedRawInput& input,
    const PipelineApplyRequest& request, const InputRequirementQuery& query,
    const DenoiseModelSession* denoise = nullptr, std::string_view version = {},
    std::uint64_t kept_bytes = 0, bool weights_loaded = false,
    const LutResourceResolver* through_scene = nullptr, const MaskAssetReader* masks = nullptr,
    std::optional<DraftRasterExtent> draft = {}, ExportMemoryOptions options = {})
    -> InputMemoryResult;

}  // namespace altraw
