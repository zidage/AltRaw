//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "edit/graph/i_node_model.hpp"

namespace altraw {

enum class LayerMode { Normal, Color, Luminosity, Multiply, Add, Screen, SoftLight, Difference };

/// An immutable scene join. Only a Layer Mixer has a mode. Ports live as long as the node.
class MixerNodeModel final : public INodeModel {
 public:
  /// Reject empty IDs, duplicate or reserved input IDs, fewer than two inputs and unknown modes.
  MixerNodeModel(NodeId id, std::vector<PortId> inputs, std::optional<LayerMode> mode);

  [[nodiscard]] auto Id() const -> const NodeId& override { return id_; }
  [[nodiscard]] auto Type() const -> const OperatorTypeId& override;
  [[nodiscard]] auto DisplayName() const -> std::string_view override;
  [[nodiscard]] auto InputPorts() const -> std::span<const PortDescriptor> override {
    return inputs_;
  }
  [[nodiscard]] auto        OutputPorts() const -> std::span<const PortDescriptor> override;
  [[nodiscard]] auto        Clone() const -> std::shared_ptr<INodeModel> override;
  [[nodiscard]] auto        ToJson() const -> nlohmann::json override;
  /// Empty for Parallel. The last input has foreground priority for every Layer mode.
  [[nodiscard]] auto        Mode() const -> std::optional<LayerMode> { return mode_; }

  /// Recognize either persisted Mixer type without interpreting its parameters.
  [[nodiscard]] static auto IsMixer(std::string_view type) -> bool;
  /// Read only a complete Mixer. Unknown fields and invalid modes raise a diagnostic.
  [[nodiscard]] static auto FromJson(const nlohmann::json& node) -> std::unique_ptr<MixerNodeModel>;

 private:
  NodeId                      id_;
  std::vector<PortDescriptor> inputs_;
  std::optional<LayerMode>    mode_;
};

}  // namespace altraw
