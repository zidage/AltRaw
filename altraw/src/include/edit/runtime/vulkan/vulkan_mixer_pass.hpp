//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#ifdef HAVE_VULKAN

#include <stdexcept>

#include "edit/runtime/bound_scene.hpp"
#include "edit/runtime/pass_encoder.hpp"
#include "edit/runtime/vulkan/vulkan_render_device.hpp"

namespace altraw {

/// One recording's arithmetic status. The workspace owns the four bytes through completion.
class VulkanMixerSubmission {
 public:
  /// Validate the bound reads and writes and append one operation to the open command context.
  void Record(VulkanRenderDevice& device, const ExecutionPlan& plan,
              const PipelineDocument& document, const BoundScene& bound, const WorkStep& step);

  /// Complete pending work at the frame boundary. Report the first failed pass before publication.
  /// Returns false if there were no Mixer commands to submit.
  auto Complete(VulkanRenderDevice& device, const ExecutionPlan& plan) -> bool;

 private:
  bool pending_ = false;
};

/// All contribution operations use the same error word. GradeAdjust uses the Grade encoder.
template <GpuPassKind Kind>
  requires(IsMixerPass(Kind) && Kind != GpuPassKind::GradeAdjust)
struct PassEncoder<VulkanBackend, Kind> {
  using Submission = VulkanMixerSubmission;

  static void Encode(Submission& submission, VulkanRenderDevice& device, const ExecutionPlan& plan,
                     const PipelineDocument& document, const BoundScene& bound,
                     const WorkStep& step) {
    if (plan.passes.at(step.pass).kind != Kind) throw std::runtime_error("Wrong Mixer operation");
    submission.Record(device, plan, document, bound, step);
  }
};

}  // namespace altraw

#endif
