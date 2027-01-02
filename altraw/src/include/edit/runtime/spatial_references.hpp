//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <functional>
#include <map>

#include "edit/graph/pipeline_document.hpp"
#include "edit/runtime/clarity_pyramid_plan.hpp"
#include "edit/runtime/execution_plan.hpp"
#include "edit/runtime/local_tone_plan.hpp"
#include "edit/runtime/skin_retouch_cache.hpp"

namespace altraw {

/// One recording's read and write decisions. The image cache owns the actual planes.
/// The render thread resolves these once before admission and uses them through submission.
struct SpatialReferences {
  std::map<NodeId, ClarityReference>  clarity;
  std::map<NodeId, LocalToneDecision> tone;
  std::map<NodeId, SkinCache>         skin;

  [[nodiscard]] auto                  Skin(const NodeId& owner) const -> SkinCache {
    const auto it = skin.find(owner);
    return it == skin.end() ? SkinCache{} : it->second;
  }

  bool               needs_full_input = false;
  bool               reference_only   = false;

  [[nodiscard]] auto Builds(const NodeId& owner) const -> bool {
    const auto* ref = FindClarity(owner);
    const auto  it  = tone.find(owner);
    return (ref && ref->build) ||
           (it != tone.end() && it->second.action != LocalToneAction::SampleCanonical);
  }

  [[nodiscard]] auto FindClarity(const NodeId& owner) const -> const ClarityReference* {
    const auto it = clarity.find(owner);
    return it == clarity.end() ? nullptr : &it->second;
  }

  /// Only a full recording on the reference grid may write a missing guide.
  void Resolve(const ExecutionPlan& plan, const PipelineDocument& document,
               const std::function<bool(const GraphValueId&, ImageExtent, unsigned)>& resident);
};

}  // namespace altraw
