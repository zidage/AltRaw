//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <functional>
#include <optional>
#include <stdexcept>
#include <string>

#include "edit/graph/mixer_node_model.hpp"
#include "edit/history/pipeline_history_format.hpp"
#include "json.hpp"

namespace altraw {

/// Inspect a canonical node list, or the indexed nodes of a topology change. Only the
/// node type determines compatibility. A Grade name or parameter can contain the same text.
inline void ProtectMixerNodes(const nlohmann::json& nodes, bool indexed,
                              const std::function<void(ProjectFeature)>& require_version) {
  for (const auto& entry : nodes) {
    const auto& node = indexed ? entry.at("node") : entry;
    if (!MixerNodeModel::IsMixer(node.at("type").get_ref<const std::string&>())) continue;
    if (!require_version) throw std::runtime_error("Mixer requires project metadata");
    require_version(ProjectFeature::Mixer);
    return;
  }
}

/// A root always includes a checkpoint of that same document. Check it before inserting rows.
inline void ProtectProjectCheckpoint(const std::optional<nlohmann::json>&       checkpoint,
                                     const std::function<void(ProjectFeature)>& require_version) {
  if (!checkpoint || !checkpoint->contains("pipeline_document")) return;
  const auto& doc = checkpoint->at("pipeline_document");
  if (doc.contains("repairs") && !doc.at("repairs").empty()) {
    if (!require_version) throw std::runtime_error("Repairs require project metadata");
    require_version(ProjectFeature::Repairs);
  }
  if (doc.contains("nodes")) ProtectMixerNodes(doc.at("nodes"), false, require_version);
}

/// Check both replay directions, including commits outside the current Version.
inline void ProtectProjectEdit(const nlohmann::json&                      payload,
                               const std::function<void(ProjectFeature)>& require_version) {
  if (!payload.contains("changes")) return;
  for (const auto& change : payload.at("changes")) {
    if (change.value("kind", "") == "repair") {
      if (!require_version) throw std::runtime_error("Repairs require project metadata");
      require_version(ProjectFeature::Repairs);
      return;
    }
    if (!change.contains("inserted_nodes")) continue;
    ProtectMixerNodes(change.at("inserted_nodes"), true, require_version);
    ProtectMixerNodes(change.at("removed_nodes"), true, require_version);
  }
}

}  // namespace altraw
