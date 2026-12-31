//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>

#include "edit/graph/graph_ids.hpp"
#include "edit/runtime/adjustment_runtime.hpp"
#include "edit/runtime/frame_scene_binding.hpp"

namespace altraw {

/**
 * @brief One separable neighborhood launch: packed kernel parameters plus command identity.
 *
 * The Vulkan kernels use @ref params and the bound adjustment slot.
 */
struct NeighborWork {
  GradeNeighborParams params{};
  NodeId              owner;
  std::uint32_t       fused_offset  = 0;
  std::uint32_t       command_index = 0;
};

/**
 * @brief Shared horizontal-scratch, blur, apply, and scratch-release order.
 *
 * @tparam Ops Backend horizontal scratch, kernel starts, and native error reporting.
 *         Shared code owns the two-start sequence and scratch lifetime.
 */
template <class Ops>
class NeighborExecutor {
 public:
  using Device     = typename Ops::Device;
  using LutBinding = typename Ops::LutBinding;

  /// Run a Grade operation. Skin Retouch always leaves the mask and Mix to the Grade.
  static void ExecuteGrade(Device& device, const FrameSceneBinding& src,
                           const FrameSceneBinding& dst, const FrameSceneBinding& original,
                           const LutBinding& lut, const NeighborWork& work, float mix,
                           const GraphValueId* mask_id, std::uint32_t width, std::uint32_t height) {
    if (static_cast<AdjustmentBehavior>(work.params.behavior) == AdjustmentBehavior::SkinRetouch) {
      Ops::ExecuteSkinRetouch(device, src, dst, work, width, height);
      return;
    }
    Execute(device, src, dst, original, lut, work, mix, mask_id, width, height);
  }

  /**
   * @brief Start the horizontal kernel, then the vertical apply kernel, then release scratch.
   *
   * Horizontal writes independent scratch. Vertical reads @p src same-pixel and scratch
   * neighborhood, then writes @p dst. @p dst may alias @p src when both are the same work
   * member. When @p mix is not 1 or @p mask_id is set, vertical apply also reads @p original
   * and fuses Mix. Scratch is acquired before source lookup so a TexturePool growth cannot
   * invalidate pool textures.
   */
  static void Execute(Device& device, const FrameSceneBinding& src, const FrameSceneBinding& dst,
                      const FrameSceneBinding& original, const LutBinding& lut,
                      const NeighborWork& work, float mix, const GraphValueId* mask_id,
                      std::uint32_t width, std::uint32_t height) {
    // Sharpen has kernels of its own (#1492): Ops::ExecuteSharpen keeps the same source,
    // destination, and mix rules.
    if (static_cast<AdjustmentBehavior>(work.params.behavior) == AdjustmentBehavior::Sharpen) {
      Ops::ExecuteSharpen(device, src, dst, original, work, mix, mask_id, width, height);
      return;
    }
    // Clarity evaluates pyramids (#1493): Ops::ExecuteClarity keeps the same rules.
    if (static_cast<AdjustmentBehavior>(work.params.behavior) == AdjustmentBehavior::Clarity) {
      Ops::ExecuteClarity(device, src, dst, original, work, mix, mask_id, width, height);
      return;
    }
    auto scratch = Ops::AcquireHorizontalScratch(device, width, height);
    Ops::DispatchHorizontal(device, src, scratch, work, width, height);
    Ops::DispatchVerticalApply(device, src, scratch, dst, original, lut, work, mix, mask_id, width,
                               height);
  }
};

}  // namespace altraw
