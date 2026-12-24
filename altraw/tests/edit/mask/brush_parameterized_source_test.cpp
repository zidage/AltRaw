//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "edit/graph/color_grade_node_model.hpp"
#include "edit/graph/pipeline_document.hpp"
#include "edit/mask/brush_mask_commands.hpp"
#include "edit/mask/brush_raster_encoding.hpp"
#include "edit/mask/brush_stroke.hpp"
#include "edit/mask/mask_model.hpp"
#include "grade_owned_mask_support.hpp"
#include "json.hpp"

#include <gtest/gtest.h>

#include <limits>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace altraw {
namespace {

TEST(BrushParameterizedSource, OnlyFixedSourceFieldsRoundTrip) {
  const BrushMaskSource source{std::string(32, 'a'), {-3.5f, 7}, 2.25f};
  const auto            json = MaskSourceToJson(source);
  EXPECT_EQ(json.size(), 5u);
  EXPECT_EQ(json.at("state_key"), source.state_key);
  EXPECT_EQ(std::get<BrushMaskSource>(MaskSourceFromJson(json)), source);
  for (const auto* key : {"strokes", "asset_key", "raster_algorithm_version", "tiles"}) {
    auto bad = json;
    bad[key] = nlohmann::json::array();
    EXPECT_THROW((void)MaskSourceFromJson(bad), std::runtime_error);
  }
  for (auto bad : {std::string{}, std::string(32, 'G'), std::string(33, 'a')}) {
    auto invalid         = json;
    invalid["state_key"] = bad;
    EXPECT_THROW((void)MaskSourceFromJson(invalid), std::runtime_error);
  }
  auto old                     = json;
  old["source_format_version"] = 1;
  EXPECT_THROW((void)MaskSourceFromJson(old), std::runtime_error);
  auto malformed                     = json;
  malformed["placement_translation"] = {1, 2, 3};
  EXPECT_THROW((void)MaskSourceFromJson(malformed), std::runtime_error);
}

TEST(BrushParameterizedSource, FeatherAcceptsTheSharedGaussianSigmaRange) {
  const BrushMaskSource source{std::string(32, 'f'), {}, 50};
  auto                  fields = MaskSourceToJson(source);
  EXPECT_EQ(std::get<BrushMaskSource>(MaskSourceFromJson(fields)), source);
  fields["feather_radius"] = 50.01f;
  EXPECT_THROW((void)MaskSourceFromJson(fields), std::runtime_error);
}

TEST(BrushParameterizedSource, TranslationKeepsKeyAndRejectsStaleRevision) {
  auto              document = CreateDefaultPipelineDocument();
  auto*             grade    = document.PrimaryGrade();
  const MaskId      id{"brush"};
  const std::string key(32, 'f');
  grade_mask_test::AddBrushMask(document, id, key);
  const auto revision = grade->MaskContentRevision(id);
  grade->SetBrushTranslation({grade->Id(), id, {}, {4, 8}, revision});
  EXPECT_EQ(grade->BrushPlacementTranslation(id), (Vector2{4, 8}));
  EXPECT_THROW(grade->SetBrushTranslation({grade->Id(), id, {4, 8}, {}, revision}),
               std::runtime_error);
  EXPECT_EQ(std::get<BrushMaskSource>(grade->FindMask(id)->source).state_key, key);
  EXPECT_EQ(grade->BrushPlacementTranslation(id), (Vector2{4, 8}));
}
}  // namespace
}  // namespace altraw
