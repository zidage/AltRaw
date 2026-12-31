//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <stdexcept>
#include <string>

#include "edit/graph/color_grade_node_model.hpp"
#include "edit/graph/drt_node_model.hpp"
#include "edit/graph/pipeline_document.hpp"
#include "edit/graph/pipeline_graph_commands.hpp"
#include "edit/operators/models/builtin_type_ids.hpp"
#include "edit/operators/models/scalar_operator_model.hpp"
#include "edit/operators/models/sharpen_model.hpp"

namespace altraw::export_test {

/// Apply identical edits to the simulated sensor and to a camera document in the benchmark.
/// Keep the primary grade and insert each additional exposure before the display transform.
inline void AddSerialExposures(PipelineDocument& document, int count) {
  for (int i = 0; i < count; ++i) {
    const NodeId id{"serial" + std::to_string(i)};
    if (!AddCleanColorGrade(document, document.Drt()->Id(), id).empty())
      throw std::runtime_error("Cannot add serial exposure");
    auto& grade = dynamic_cast<ColorGradeNodeModel&>(*document.Graph().FindNode(id));
    dynamic_cast<ExposureModel&>(*grade.FindAdjustmentByType(type_ids::Exposure()))
        .SetValue(i % 2 ? -0.2f : 0.25f);
  }
}

/// Use the same output sharpen amount for both export measurements.
inline void SetOutputSharpen(PipelineDocument& document) {
  dynamic_cast<SharpenModel&>(*document.Drt()->FindAdjustmentByType(type_ids::Sharpen()))
      .SetAmount(60.f);
}
}  // namespace altraw::export_test
