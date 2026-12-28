//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <stdexcept>
#include <string>
#include <vector>

#include "app/mixer_edit.hpp"
#include "app/pipeline_history_applier.hpp"

namespace altraw::test {

inline auto ImageEdge(const char* from, const char* to) -> PipelineSceneEdge {
  return {NodeId{from}, PortId{"image"}, NodeId{to}, PortId{"image"}};
}

/// Split at Develop. The primary Grade and its unmodified input both feed the Mixer.
inline auto CreateGroup(MixerKind kind = MixerKind::Parallel) -> MixerEdit {
  return {NodeId{"mix"},
          CreateMixer{kind, {NodeId{"grade.primary"}, NodeId{"develop"}}},
          {ImageEdge("grade.primary", "drt")},
          {ImageEdge("mix", "drt")}};
}

inline auto MixerPorts(const PipelineDocument& document) -> std::vector<PortId> {
  std::vector<PortId> ports;
  for (const auto& port : document.Graph().FindNode("mix")->InputPorts()) ports.push_back(port.id);
  return ports;
}

inline void EditGroup(PipelineDocument& document, const MixerEdit& edit) {
  std::string error;
  if (!ApplyPipelineEditBatch(document, MakeMixerEdit(document, edit),
                              PipelineEditApplyDirection::Forward, &error))
    throw std::runtime_error(error);
}

}  // namespace altraw::test
