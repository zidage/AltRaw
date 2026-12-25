//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <stdexcept>

#include "edit/runtime/bound_scene.hpp"
#include "edit/runtime/pass_encoder.hpp"

namespace altraw {

/// One set of typed Mixer encoders for the plan executor and the direct Grade entry.
template <class Backend>
class MixerDispatch {
 public:
  /// Append one contribution, reduction or final scene write to the current render.
  template <class Device>
  void Encode(Device& device, const ExecutionPlan& plan, const PipelineDocument& document,
              const BoundScene& bound, const WorkStep& step) {
    switch (plan.passes.at(step.pass).kind) {
      case GpuPassKind::EmptyContribution:
        return PassEncoder<Backend, GpuPassKind::EmptyContribution>::Encode(
            submission_, device, plan, document, bound, step);
      case GpuPassKind::DirectContribution:
        return PassEncoder<Backend, GpuPassKind::DirectContribution>::Encode(
            submission_, device, plan, document, bound, step);
      case GpuPassKind::GradeMix:
        return PassEncoder<Backend, GpuPassKind::GradeMix>::Encode(submission_, device, plan,
                                                                   document, bound, step);
      case GpuPassKind::GradeContribution:
        return PassEncoder<Backend, GpuPassKind::GradeContribution>::Encode(
            submission_, device, plan, document, bound, step);
      case GpuPassKind::ParallelMix:
        return PassEncoder<Backend, GpuPassKind::ParallelMix>::Encode(submission_, device, plan,
                                                                      document, bound, step);
      case GpuPassKind::LayerMix:
        return PassEncoder<Backend, GpuPassKind::LayerMix>::Encode(submission_, device, plan,
                                                                   document, bound, step);
      case GpuPassKind::RebaseContribution:
        return PassEncoder<Backend, GpuPassKind::RebaseContribution>::Encode(
            submission_, device, plan, document, bound, step);
      case GpuPassKind::MixerScene:
        return PassEncoder<Backend, GpuPassKind::MixerScene>::Encode(submission_, device, plan,
                                                                     document, bound, step);
      default:
        throw std::runtime_error("Expected a Mixer operation");
    }
  }

  /// Check pending results before display or publication. A completed batch needs no second wait.
  template <class Device>
  auto Complete(Device& device, const ExecutionPlan& plan) -> bool {
    return submission_.Complete(device, plan);
  }

 private:
  typename PassEncoder<Backend, GpuPassKind::MixerScene>::Submission submission_;
};

}  // namespace altraw
