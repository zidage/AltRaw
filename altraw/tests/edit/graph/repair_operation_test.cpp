//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "edit/graph/repair_operation.hpp"

#include <gtest/gtest.h>

#include <limits>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

#include "edit/graph/pipeline_document.hpp"
#include "edit/mask/brush_canonical_sampler.hpp"
#include "edit/mask/brush_raster_encoding.hpp"
#include "json.hpp"

namespace altraw {
namespace {
using Json = nlohmann::json;

auto Disc() -> Json {
  return {{"id", "spot"},   {"target", {{0.5f, 0.5f}}},
          {"radius", 4.0f}, {"source", {45.25f, 62.5f}},
          {"mode", "heal"}, {"enabled", true}};
}

TEST(RepairDocument, ClickStoresOneDiscAndTheChosenAnchor) {
  BrushCanonicalSampler sampler;
  sampler.BeginStroke(BrushStrokeMode::Paint, {0.5f, 0.5f}, {}, 4, 1, 1);
  const auto repair = RepairOperation::FromSamples("spot", sampler.FinishStroke(), {45.25f, 62.5f},
                                                   RepairMode::Heal);
  ASSERT_EQ(repair.Target().size(), 1u);
  EXPECT_EQ(repair.ToJson().dump(), Disc().dump());
}

TEST(RepairDocument, ResumedStrokeKeepsRadiusAndBothSegmentEnds) {
  BrushCanonicalSampler sampler;
  sampler.BeginStroke(BrushStrokeMode::Paint, {4, 6}, {}, 8, 1, 1);
  sampler.AppendReference({7, 6});
  sampler.ResumeReference({24, 18});
  sampler.AppendReference({24, 21});
  const auto repair =
      RepairOperation::FromSamples("line", sampler.FinishStroke(), {80, 70}, RepairMode::Clone);
  const std::vector<Vector2> expected{{4, 6}, {6, 6}, {7, 6}, {24, 18}, {24, 20}, {24, 21}};
  ASSERT_EQ(repair.Target().size(), expected.size());
  for (std::size_t i = 0; i < expected.size(); ++i) {
    EXPECT_EQ(repair.Target()[i], expected[i]);
  }
  EXPECT_EQ(repair.Radius(), 8);
  EXPECT_EQ(repair.Source(), (Vector2{80, 70}));
  EXPECT_EQ(repair.Mode(), RepairMode::Clone);
  EXPECT_TRUE(repair.Enabled());
}

TEST(RepairDocument, RejectsInconsistentOrExcessiveSamples) {
  const auto make = [](std::span<const BrushCanonicalSample> samples) {
    return RepairOperation::FromSamples("line", samples, {12, 20}, RepairMode::Heal);
  };
  EXPECT_THROW((void)make({}), std::runtime_error);
  std::vector<BrushCanonicalSample> samples(2);
  samples.back().radius = 2;
  EXPECT_THROW((void)make(samples), std::runtime_error);
  samples.back() = {2, 2, 1, 0.5f, 1};
  EXPECT_THROW((void)make(samples), std::runtime_error);
  samples.back() = {2, 2, 1, 1, 0.5f};
  EXPECT_THROW((void)make(samples), std::runtime_error);
  samples.back() = {};
  samples.resize(kMaxRepairPoints + 1);
  EXPECT_THROW((void)make(samples), std::runtime_error);
}

TEST(RepairDocument, DuplicateRepairIdRejectsDocument) {
  auto input                    = CreateDefaultPipelineDocument().ToJson();
  input["repairs"]              = Json::array({Disc()});
  auto       open               = PipelineDocument::FromJson(input);
  const auto before             = open.ToJson().dump();
  input["repairs"][0]["radius"] = 9;
  input["repairs"].push_back(Disc());
  input["repairs"][1]["enabled"] = false;
  EXPECT_THROW(open = PipelineDocument::FromJson(input), std::runtime_error);
  EXPECT_EQ(open.ToJson().dump(), before);
}

TEST(RepairDocument, MalformedSecondRepairLeavesOpenPhotoUnchanged) {
  auto input                = CreateDefaultPipelineDocument().ToJson();
  input["repairs"]          = Json::array({Disc()});
  auto       open           = PipelineDocument::FromJson(input);
  const auto before         = open.ToJson().dump();
  input["repairs"][0]["id"] = "first";
  input["repairs"].push_back(Disc());
  auto&      second = input["repairs"][1];
  const auto reject = [&] {
    EXPECT_THROW(open = PipelineDocument::FromJson(input), std::runtime_error);
    EXPECT_EQ(open.ToJson().dump(), before);
  };
  const auto valid = Disc();
  for (const auto& [name, value] : valid.items()) {
    second = Disc();
    second.erase(name);
    reject();
  }
  for (const auto& [key, bad] : std::vector<std::pair<const char*, Json>>{
           {"id", ""},
           {"id", 7},
           {"mode", "auto"},
           {"enabled", 1},
           {"radius", 0},
           {"radius", -1},
           {"radius", true},
           {"radius", 1e-90},
           {"radius", 1e100},
           {"radius", 1e9},
           {"source", nullptr},
           {"source", {-1, 2}},
           {"source", {false, 1}},
           {"source", {1, 2, 3}},
           {"source", {1, std::numeric_limits<double>::infinity()}},
           {"source", {1e100, 2}},
           {"target", Json::array()},
           {"target", {1, 2}},
           {"target", {{1, 2}, {3}}},
           {"target", {{1, 2}, {3, std::numeric_limits<double>::quiet_NaN()}}},
           {"target", {{1, 2}, {3, 3e9}}},
           {"extra", true}}) {
    SCOPED_TRACE(key);
    second      = Disc();
    second[key] = bad;
    reject();
  }
  for (const auto& value : {Json(nullptr), Json(false), Disc(), Json::array({nullptr})}) {
    input["repairs"] = value;
    reject();
  }
}

TEST(RepairDocument, ChecksListAndCombinedPointCountsBeforeReadingElements) {
  const Json too_many = Json::array_t(kMaxRepairOperations + 1, nullptr);
  try {
    (void)ReadRepairs(too_many);
    FAIL() << "Accepted too many operations";
  } catch (const std::runtime_error& error) {
    EXPECT_STREQ(error.what(), "Expected a bounded array of repairs");
  }

  auto repairs         = Json::array({Disc(), Disc()});
  repairs[1]["id"]     = "second";
  repairs[1]["target"] = Json::array_t(kMaxRepairPoints, nullptr);
  try {
    (void)ReadRepairs(repairs);
    FAIL() << "Ignored the first point in the document";
  } catch (const std::runtime_error& error) {
    EXPECT_STREQ(error.what(), "Invalid repair target point count");
  }
}

TEST(RepairDocument, RejectsTranslatedExtentOverflow) {
  auto item      = Disc();
  item["source"] = {2e9, 2};
  item["target"] = {{1, 2}, {2e8, 3}};
  EXPECT_THROW((void)ReadRepairs(Json::array({item})), std::runtime_error);
}

}  // namespace
}  // namespace altraw
