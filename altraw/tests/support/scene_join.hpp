//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <array>
#include <memory>
#include <span>
#include <stdexcept>
#include <string_view>
#include <utility>

#include "edit/graph/color_grade_node_model.hpp"
#include "edit/graph/i_node_model.hpp"
#include "edit/graph/pipeline_document.hpp"
#include "edit/graph/port.hpp"
#include "edit/operators/models/operator_type_id.hpp"

namespace altraw::test {

/// In-memory topology fixture. Its inputs have a defined priority and its output has a distinct ID.
class SceneJoin final : public INodeModel {
 public:
  explicit SceneJoin(bool reverse, NodeId id = NodeId{"join"}) : id_(std::move(id)) {
    if (reverse) std::swap(inputs_[0], inputs_[1]);
  }

  auto Id() const -> const NodeId& override { return id_; }
  auto Type() const -> const OperatorTypeId& override { return type_; }
  auto DisplayName() const -> std::string_view override { return "Join"; }
  auto InputPorts() const -> std::span<const PortDescriptor> override { return inputs_; }
  auto OutputPorts() const -> std::span<const PortDescriptor> override { return outputs_; }
  auto ToJson() const -> nlohmann::json override {
    throw std::logic_error("A test join cannot be serialized");
  }
  auto Clone() const -> std::shared_ptr<INodeModel> override {
    return std::make_shared<SceneJoin>(*this);
  }

 private:
  NodeId                        id_;
  OperatorTypeId                type_{"test.join"};
  std::array<PortDescriptor, 3> inputs_{
      {{PortId{"base"}}, {PortId{"layer"}}, {PortId{"extra"}, PortDataType::SceneImage, false}}};
  std::array<PortDescriptor, 1> outputs_{{{PortId{"result"}}}};
};

/// Store the second reader first so that edge storage cannot determine port priority.
inline auto JoinedDocument(bool reverse = false) -> PipelineDocument {
  auto         document = CreateDefaultPipelineDocument();
  auto&        graph    = document.Graph();
  const PortId image{"image"};
  const NodeId shared{"grade.primary"}, left{"left"}, right{"right"}, join{"join"}, drt{"drt"};
  graph.Disconnect(shared, image, drt, image);
  graph.AddNode(CreateCleanColorGradeNode(right));
  graph.AddNode(CreateCleanColorGradeNode(left));
  graph.AddNode(std::make_unique<SceneJoin>(reverse));
  graph.Connect(join, PortId{"result"}, drt, image);
  graph.Connect(shared, image, right, image);
  graph.Connect(right, image, join, PortId{"layer"});
  graph.Connect(shared, image, left, image);
  graph.Connect(left, image, join, PortId{"base"});
  return document;
}

}  // namespace altraw::test
