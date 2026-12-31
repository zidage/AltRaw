//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

#include "color/color_encoding_catalog.hpp"
#include "edit/graph/pipeline_document.hpp"
#include "edit/graph/repair_operation.hpp"
#include "edit/history/edit_commit.hpp"
#include "edit/history/pipeline_document_checkpoint.hpp"
#include "image/raster_color_description.hpp"
#include "json.hpp"

namespace altraw {
namespace {
using Json = nlohmann::json;

auto Photo(bool raster) -> PipelineDocument {
  if (!raster) return CreateDefaultPipelineDocument();
  RasterColorDescription color_description;
  color_description.primaries_xy_ = color::GamutPrimariesXy(color::ColorGamutId::P3D65);
  return CreateDefaultRasterPipelineDocument(color_description);
}

auto OrderedRepairs() -> Json {
  return Json::array({{{"id", "z"},
                       {"target", {{24.5f, 16.5f}, {25.0f, 16.75f}, {30.0f, 17.5f}}},
                       {"source", {186.25f, 73.125f}},
                       {"radius", 3.25f},
                       {"mode", "clone"},
                       {"enabled", false}},
                      {{"id", "a"},
                       {"target", {{81.0f, 31.5f}}},
                       {"source", {36.0f, 14.5f}},
                       {"radius", 6.0f},
                       {"mode", "heal"},
                       {"enabled", true}}});
}

auto Checkpoint(const PipelineDocument& document) -> Json {
  const auto root = ComputeRootId(42, document, std::nullopt);
  return EncodePipelineDocumentCheckpoint(root, std::nullopt, ComputeRootChainHash(root), document);
}

TEST(RepairCheckpoint, AbsentRepairsKeepRootIdentity) {
  const std::filesystem::path dir{PIPELINE_HISTORY_FORMAT_EXPECTED_SERIALIZED_DIR};
  std::ifstream saved_root(dir / "raw_root_before_raster_input.json", std::ios::binary);
  std::ifstream saved_checkpoint(dir / "raw_checkpoint_before_raster_input.json", std::ios::binary);
  ASSERT_TRUE(saved_root && saved_checkpoint);
  std::string bytes;
  std::getline(saved_root, bytes);
  const auto root       = DecodePipelineRootState(Json::parse(bytes));
  const auto checkpoint = DecodePipelineDocumentCheckpoint(Json::parse(saved_checkpoint));
  EXPECT_TRUE(root.document.Repairs().empty());
  EXPECT_EQ(EncodePipelineRootState(root.element_id, root.document, root.raw_color_context).dump(),
            bytes);
  EXPECT_EQ(ComputeRootId(root.element_id, root.document, root.raw_color_context),
            checkpoint.root_id);

  for (const bool raster : {false, true}) {
    SCOPED_TRACE(raster);
    const auto original = Photo(raster);
    auto       input    = original.ToJson();
    ASSERT_FALSE(input.contains("repairs"));
    const auto absent = PipelineDocument::FromJson(input);
    input["repairs"]  = Json::array();
    const auto empty  = PipelineDocument::FromJson(input);
    for (const auto* doc : {&absent, &empty}) {
      EXPECT_TRUE(doc->Repairs().empty());
      EXPECT_EQ(doc->ToJson().dump(), original.ToJson().dump());
      EXPECT_EQ(ComputeRootId(42, *doc, std::nullopt), ComputeRootId(42, original, std::nullopt));
    }
  }
}

TEST(RepairCheckpoint, StrokeOrderAndSourceSurviveCheckpoint) {
  for (const bool raster : {false, true}) {
    SCOPED_TRACE(raster);
    auto input          = Photo(raster).ToJson();
    input["repairs"]    = OrderedRepairs();
    const auto document = PipelineDocument::FromJson(Json::parse(input.dump()));
    ASSERT_EQ(document.ToJson().dump(), input.dump());
    const auto stored   = Checkpoint(document);
    const auto reopened = DecodePipelineDocumentCheckpoint(Json::parse(stored.dump()));
    EXPECT_EQ(Checkpoint(reopened.document).dump(), stored.dump());
    EXPECT_EQ(reopened.document.ToJson().dump(), input.dump());
    const auto repairs = reopened.document.Repairs();
    ASSERT_EQ(repairs.size(), 2u);
    EXPECT_EQ(repairs[0].Id(), "z");
    EXPECT_FALSE(repairs[0].Enabled());
    EXPECT_EQ(repairs[0].Mode(), RepairMode::Clone);
    EXPECT_EQ(repairs[0].Radius(), 3.25f);
    EXPECT_EQ(repairs[0].Source(), (Vector2{186.25f, 73.125f}));
    ASSERT_EQ(repairs[0].Target().size(), 3u);
    EXPECT_EQ(repairs[0].Target()[1], (Vector2{25, 16.75f}));
    EXPECT_EQ(repairs[1].Id(), "a");
    EXPECT_TRUE(repairs[1].Enabled());
    EXPECT_EQ(repairs[1].Mode(), RepairMode::Heal);
    EXPECT_EQ(repairs[1].Source(), (Vector2{36, 14.5f}));
    EXPECT_EQ(repairs[1].Target().size(), 1u);
    std::swap(input["repairs"][0], input["repairs"][1]);
    EXPECT_NE(ComputeRootId(42, PipelineDocument::FromJson(input), std::nullopt), reopened.root_id);
  }
}

TEST(RepairCheckpoint, GeometryChangesPreserveFrozenAndClonedPaths) {
  for (const bool raster : {false, true}) {
    auto input          = Photo(raster).ToJson();
    input["repairs"]    = OrderedRepairs();
    auto       document = PipelineDocument::FromJson(input);
    const auto frozen   = document.Freeze();
    EXPECT_EQ(document.Repairs().data(), frozen->Repairs().data());
    document.Geometry().SetCropRect({0.3f, 0.4f, 0.2f, 0.1f});
    document.Geometry().SetRotationDegrees(13);
    const auto clone = ClonePipelineDocument(document);
    EXPECT_EQ(frozen->ToJson(), input);
    EXPECT_NE(clone.Geometry().ToJson(), frozen->Geometry().ToJson());
    EXPECT_EQ(clone.ToJson(), document.ToJson());
    EXPECT_EQ(clone.ToJson().at("repairs"), OrderedRepairs());
    document = Photo(raster);
    EXPECT_TRUE(document.Repairs().empty());
    EXPECT_EQ(frozen->ToJson(), input);
  }
}

TEST(RepairCheckpoint, InvalidSourceDuplicateIdAndNoncanonicalEmptyListRejectCheckpoint) {
  for (const bool raster : {false, true}) {
    auto  stored         = Checkpoint(Photo(raster));
    auto& repairs        = stored["pipeline_document"]["repairs"];
    repairs              = OrderedRepairs();
    repairs[1]["source"] = {-1.0f, 20.0f};
    EXPECT_THROW((void)DecodePipelineDocumentCheckpoint(stored), std::runtime_error);
    repairs          = OrderedRepairs();
    repairs[1]["id"] = "z";
    EXPECT_THROW((void)DecodePipelineDocumentCheckpoint(stored), std::runtime_error);
    repairs = Json::array();
    EXPECT_THROW((void)DecodePipelineDocumentCheckpoint(stored), std::runtime_error);
  }
}

}  // namespace
}  // namespace altraw
