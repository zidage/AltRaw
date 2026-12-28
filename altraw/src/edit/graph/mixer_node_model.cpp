//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "edit/graph/mixer_node_model.hpp"

#include <array>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>

#include "edit/operators/models/builtin_type_ids.hpp"

namespace altraw {
namespace {

constexpr std::array<std::string_view, 8> kModes{"normal", "color",  "luminosity", "multiply",
                                                 "add",    "screen", "soft_light", "difference"};

}  // namespace

MixerNodeModel::MixerNodeModel(NodeId id, std::vector<PortId> inputs, std::optional<LayerMode> mode)
    : id_(std::move(id)), mode_(mode) {
  if (id_.Empty()) throw std::invalid_argument("Mixer requires a nonempty id");
  const auto prefix = "Mixer " + std::string{id_.Value()} + ": ";
  if (mode && static_cast<std::size_t>(*mode) >= kModes.size()) {
    throw std::invalid_argument(prefix + "unknown mode");
  }
  if (inputs.size() < 2) throw std::invalid_argument(prefix + "requires at least two inputs");
  inputs_.reserve(inputs.size());
  std::set<std::string_view> ids;
  for (auto& port : inputs) {
    if (port.Empty() || port.Value() == "mask" || port.Value() == "image") {
      throw std::invalid_argument(prefix + "invalid inputs[" + std::to_string(inputs_.size()) +
                                  "] '" + std::string{port.Value()} + "'");
    }
    inputs_.push_back({std::move(port), PortDataType::SceneImage, true});
    const auto name = inputs_.back().id.Value();
    if (!ids.insert(name).second) {
      throw std::invalid_argument(prefix + "duplicate input " + std::string{name});
    }
  }
}

auto MixerNodeModel::Type() const -> const OperatorTypeId& {
  return mode_ ? type_ids::LayerMixerNode() : type_ids::ParallelMixerNode();
}

auto MixerNodeModel::DisplayName() const -> std::string_view {
  return mode_ ? "Layer Mixer" : "Parallel Mixer";
}

auto MixerNodeModel::OutputPorts() const -> std::span<const PortDescriptor> {
  static const PortDescriptor output{PortId{"image"}, PortDataType::SceneImage, false};
  return {&output, 1};
}

auto MixerNodeModel::Clone() const -> std::shared_ptr<INodeModel> {
  return std::make_shared<MixerNodeModel>(*this);
}

auto MixerNodeModel::ToJson() const -> nlohmann::json {
  auto inputs = nlohmann::json::array();
  for (const auto& port : inputs_) inputs.push_back(std::string{port.id.Value()});
  nlohmann::json node{{"id", id_.Value()}, {"type", Type().Text()}, {"inputs", std::move(inputs)}};
  if (mode_) node["mode"] = kModes[static_cast<std::size_t>(*mode_)];
  return node;
}

auto MixerNodeModel::IsMixer(std::string_view type) -> bool {
  return type == type_ids::ParallelMixerNode().Text() || type == type_ids::LayerMixerNode().Text();
}

auto MixerNodeModel::FromJson(const nlohmann::json& node) -> std::unique_ptr<MixerNodeModel> {
  if (!node.contains("type") || !node.at("type").is_string() ||
      !IsMixer(node.at("type").get_ref<const std::string&>())) {
    throw std::runtime_error("Expected a Mixer type");
  }
  if (!node.contains("id") || !node.at("id").is_string() || node.at("id") == "") {
    throw std::runtime_error("Mixer requires a nonempty string id");
  }
  const auto& id     = node.at("id").get_ref<const std::string&>();
  const auto  prefix = "Mixer " + id + ": ";
  const bool  layer =
      node.at("type").get_ref<const std::string&>() == type_ids::LayerMixerNode().Text();
  for (const auto& [key, value] : node.items()) {
    if (key != "id" && key != "type" && key != "inputs" && !(layer && key == "mode")) {
      throw std::runtime_error(prefix + "unexpected field " + key);
    }
  }
  std::optional<LayerMode> mode;
  if (layer) {
    if (!node.contains("mode") || !node.at("mode").is_string()) {
      throw std::runtime_error(prefix + "requires a string mode");
    }
    for (std::size_t i = 0; i < kModes.size(); ++i) {
      if (node.at("mode").get_ref<const std::string&>() == kModes[i])
        mode = static_cast<LayerMode>(i);
    }
    if (!mode) throw std::runtime_error(prefix + "unknown mode " + node.at("mode").dump());
  }
  if (!node.contains("inputs") || !node.at("inputs").is_array()) {
    throw std::runtime_error(prefix + "requires an inputs array");
  }
  std::vector<PortId> ports;
  for (const auto& name : node.at("inputs")) {
    if (!name.is_string()) {
      throw std::runtime_error(prefix + "inputs[" + std::to_string(ports.size()) +
                               "] must be a string");
    }
    ports.emplace_back(name.get<std::string>());
  }
  return std::make_unique<MixerNodeModel>(NodeId{id}, std::move(ports), mode);
}

}  // namespace altraw
