//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <initializer_list>
#include <iterator>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "edit/graph/color_grade_node_model.hpp"
#include "edit/graph/mixer_node_model.hpp"
#include "edit/graph/pipeline_document.hpp"
#include "edit/runtime/execution_plan.hpp"
#include "edit/runtime/graph_compiler.hpp"

namespace altraw::mixer_test {
using Pass = GpuPassKind;
using Kind = CompiledValueKind;
inline constexpr DevelopCompileSource kSource{DevelopInputKind::DirectRgb, {8, 8}, {8, 8}, {8, 8}};

inline auto Image(const char* id) -> GraphValueId { return {NodeId{id}, PortId{"image"}}; }

/// Construct the exact edges used by each test. Connect Mixer inputs in reverse storage order.
struct Branches {
  PipelineDocument doc = CreateDefaultPipelineDocument();

  Branches() {
    doc.Graph().Disconnect(NodeId{"grade.primary"}, PortId{"image"}, NodeId{"drt"},
                           PortId{"image"});
  }

  void Connect(const char* source, const char* target, const char* port = "image") {
    doc.Graph().Connect(NodeId{source}, PortId{"image"}, NodeId{target}, PortId{port});
  }

  auto Grade(const char* id, const char* source = "grade.primary") -> ColorGradeNodeModel& {
    doc.Graph().AddNode(CreateCleanColorGradeNode(NodeId{id}));
    Connect(source, id);
    return dynamic_cast<ColorGradeNodeModel&>(*doc.Graph().FindNode(id));
  }

  using Inputs = std::initializer_list<std::pair<const char*, const char*>>;
  void Mixer(const char* id, Inputs ports, std::optional<LayerMode> mode = {}) {
    std::vector<PortId> ids;
    for (const auto& port : ports) ids.emplace_back(port.first);
    doc.Graph().AddNode(std::make_unique<MixerNodeModel>(NodeId{id}, std::move(ids), mode));
    for (auto it = std::rbegin(ports); it != std::rend(ports); ++it)
      Connect(it->second, id, it->first);
  }

  auto Compile(const char* result) -> ExecutionPlan {
    Connect(result, "drt");
    return GraphCompiler::CompileStatic(*doc.Freeze(), kSource);
  }
};

inline auto Find(const ExecutionPlan& plan, Pass kind, const char* owner) -> const GpuPassDesc& {
  for (const auto& pass : plan.passes) {
    if (pass.kind == kind && pass.owner.Value() == owner) return pass;
  }
  throw std::runtime_error(std::string{GpuPassKindName(kind)} + " missing on " + owner);
}

inline auto Pair(std::optional<LayerMode> mode, bool reverse = false) -> PipelineDocument {
  Branches b;
  b.Grade("a");
  b.Grade("b");
  if (reverse)
    b.Mixer("group", {{"y", "b"}, {"x", "a"}}, mode);
  else
    b.Mixer("group", {{"x", "a"}, {"y", "b"}}, mode);
  b.Connect("group", "drt");
  return std::move(b.doc);
}

}  // namespace altraw::mixer_test
