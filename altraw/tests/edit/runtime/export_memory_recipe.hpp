//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <string>
#include <string_view>
#include <utility>

#include "../graph/grade_owned_mask_support.hpp"
#include "edit/graph/develop_node_model.hpp"
#include "edit/graph/drt_node_model.hpp"
#include "edit/graph/pipeline_document.hpp"
#include "edit/operators/models/grade_skin_retouch_model.hpp"
#include "edit/operators/models/scalar_operator_model.hpp"
#include "edit/operators/models/sharpen_model.hpp"
#include "export_serial_recipe.hpp"
#include "mixer_test_support.hpp"

namespace altraw::export_test {
enum class Branching { None, ParallelPair, NestedMixers };

struct Recipe {
  std::string_view name;
  int              tile           = 0;
  int              serial         = 0;
  Branching        branches       = Branching::None;
  bool             film           = false;
  bool             output_sharpen = false;
  bool             retouch        = false;
};

constexpr auto FilmMixer(int tile) -> Recipe {
  return {.name           = "FilmMixer",
          .tile           = tile,
          .branches       = Branching::NestedMixers,
          .film           = true,
          .output_sharpen = true};
}

/// Build the same graph for synthetic sensor placement and camera RAW exports.
/// The caller supplies the camera profile and the installed model version.
inline auto Document(const Recipe& recipe, const std::string& version) -> PipelineDocument {
  const auto exposure = [](PipelineDocument& graph, const char* id) -> ExposureModel& {
    auto& grade = dynamic_cast<ColorGradeNodeModel&>(*graph.Graph().FindNode(NodeId{id}));
    return dynamic_cast<ExposureModel&>(*grade.FindAdjustmentByType(type_ids::Exposure()));
  };
  PipelineDocument doc;
  if (recipe.branches == Branching::ParallelPair) {
    doc = mixer_test::Pair({}, false);
    exposure(doc, "a").SetValue(0.5f);
    exposure(doc, "b").SetValue(-0.25f);
  } else if (recipe.branches == Branching::NestedMixers) {
    mixer_test::Branches b;
    b.Grade("light").SetMix(0.6f);
    auto& detail = b.Grade("detail");
    exposure(b.doc, "light").SetValue(0.5f);
    dynamic_cast<GradeSharpenModel&>(*detail.FindAdjustmentByType(type_ids::GradeSharpen()))
        .ApplyUpdate({.amount = 45.f, .radius = 2.f});
    grade_mask_test::AddMask(detail, grade_mask_test::MakeRadialMask(MaskId{"subject"}));
    b.Mixer("inner", {{"base", "grade.primary"}, {"adjusted", "light"}});
    b.Mixer("outer", {{"first", "inner"}, {"second", "detail"}}, LayerMode::Normal);
    b.Connect("outer", "drt");
    doc = std::move(b.doc);
  } else {
    doc = CreateDefaultPipelineDocument();
    export_test::AddSerialExposures(doc, recipe.serial);
  }
  doc.Develop()->Params().ApplyRawDecodeUpdate({.demosaic_method = "lmmse"});
  if (!version.empty()) doc.Develop()->Params().ApplyAiDenoiseUpdate(DevelopAiDenoise{version});
  if (recipe.film) {
    DrtParameterUpdate film;
    film.method              = DrtMethod::FilmPrint;
    film.film_negative       = "kodak_5207";
    film.film_print_material = "kodak_2383";
    film.film_scene_light    = "reference";
    doc.Drt()->Params().ApplyUpdate(film);
  }
  if (recipe.retouch) {
    auto& grade = *doc.PrimaryGrade();
    dynamic_cast<GradeSkinRetouchModel&>(*grade.FindAdjustmentByType(type_ids::GradeSkinRetouch()))
        .ApplyUpdate({.smoothing = 60, .texture = 75, .radius = 10});
    auto source              = grade_mask_test::MakeAiSegmentationSource();
    source.recipe.components = {
        {AiMaskComponentOperation::Add, AiMaskTaskComponent{AiMaskTaskKind::Skin}}};
    source.model_set_id      = "alcedo-ai-mask-v2";
    source.descriptor.extent = {768, 1536};
    grade_mask_test::AddMask(
        grade, grade_mask_test::MakeAiSegmentationMask(MaskId{"skin"}, std::move(source)));
    doc.MarkTopologyChanged();
  }
  if (recipe.output_sharpen) export_test::SetOutputSharpen(doc);
  return doc;
}

}  // namespace altraw::export_test
