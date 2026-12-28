//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "edit/runtime/input_memory.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <memory>
#include <ranges>
#include <string>

#include "../../ai_denoise/ai_denoise_test_support.hpp"
#include "../graph/test_camera_profile.hpp"
#include "../input/prepared_raw_test_support.hpp"
#include "decoders/processor/nn/demosaicnet_preprocess_common.hpp"
#include "decoders/processor/operators/gpu/vulkan_lmmse_demosaic.hpp"
#include "edit/runtime/vulkan/vulkan_renderer.hpp"
#include "raster_render_test_support.hpp"

namespace altraw {
namespace {
using namespace gpu_dag_test;

auto Requirements(const InputAllocation& a) -> InputRequirements { return {a.bytes, 1, 1}; }

auto Cfa(RawCfaPattern pattern = MakeRggbPattern()) -> PreparedRawInput {
  return RawInputLoader::FromUnpackedCfa(MakeU16CfaPlane(256, 192, pattern), pattern,
                                         DefaultLinearization(), FullSensor(256, 192),
                                         DecodeRes::FULL);
}

auto Document(std::string method = "lmmse", bool highlights = false) -> PipelineDocument {
  auto doc = CreateDefaultPipelineDocument();
  EnsureTestCameraProfile(doc);
  auto payload                   = doc.Develop()->Params().Params();
  payload.demosaic_method        = method;
  payload.highlights_reconstruct = highlights;
  doc.Develop()->Params().ReplaceParams(std::move(payload));
  return doc;
}

auto ExportRequest() -> PipelineApplyRequest {
  PipelineApplyRequest request;
  request.role                        = ExecutorRole::Batch;
  request.geometry.resolution.quality = RenderQuality::Export;
  return request;
}

auto Find(const InputMemoryPlan& plan, std::string_view name) -> std::size_t {
  return std::ranges::find(plan.ranges, name, &InputRange::owner) - plan.ranges.begin();
}

auto Range(const InputMemoryPlan& plan, std::string_view name) -> const InputRange& {
  return plan.ranges.at(Find(plan, name));
}

auto EventIndex(const InputMemoryPlan& plan, std::string_view stage, InputAction action,
                std::optional<std::size_t> id = {}) -> std::size_t {
  const auto it = std::ranges::find_if(plan.events, [&](const InputMemoryEvent& event) {
    return event.stage == stage && event.action == action && event.range == id;
  });
  EXPECT_NE(it, plan.events.end()) << stage;
  return it - plan.events.begin();
}

TEST(InputMemory, CroppedExportStillCountsSensorStorage) {
  auto doc = Document();
  doc.Geometry().SetCropRect({0.25f, 0.25f, 0.5f, 0.5f});
  const auto     input = Cfa();
  VulkanRenderer renderer(ExecutorRole::Batch);
  const auto result = renderer.InspectInputMemory(doc, input, ExportRequest(), {}, Requirements);
  ASSERT_TRUE(result.plan) << result.reason;
  const auto& p = *result.plan;
  EXPECT_EQ(renderer.DebugDeviceIdentity(), 0u);
  EXPECT_EQ(p.sensor, input.host_extent);
  EXPECT_EQ(p.decoded, input.develop_output_extent);
  EXPECT_LT(p.output.width, p.decoded.width);
  EXPECT_EQ(p.render, p.output);
  EXPECT_EQ(Range(p, "Bayer codes").capacity, vulkan::raw::LmmseCfaCodeBytes(256, 192));
  EXPECT_EQ(Range(p, "LMMSE differences").capacity, vulkan::raw::LmmseDifferenceBytes(256, 192));
  EXPECT_EQ(Range(p, "Sensor").allocation.extent, p.decoded);
  EXPECT_EQ(p.ranges.at(p.ap1).allocation.extent, p.render);
  EXPECT_EQ(Find(p, "Geometry"), p.ranges.size());
  const auto& end = p.events.back().held;
  EXPECT_EQ(end.device - end.retained, Range(p, "AP1").capacity +
                                           Range(p, "Parameter arena").capacity +
                                           Range(p, "DNG profile").capacity);
  EXPECT_GE(end.retained, Range(p, "Sensor").capacity);
  EXPECT_EQ(end.staging, 4u << 20);
}

TEST(InputMemory, RasterInputOmitsRawScratch) {
  const auto raster =
      raster_render_test::LoadCase("cicp_rec2020_pq_16bit.png", RasterFileKind::Png);
  const auto result = DescribeInputMemory(raster.document, raster.input, {}, Requirements);
  ASSERT_TRUE(result.plan) << result.reason;
  const auto& p = *result.plan;
  EXPECT_EQ(Range(p, "Raster samples").capacity, raster.input.pixels.ByteCount());
  EXPECT_EQ(Range(p, "Linear raster").capacity, 16ULL * p.sensor.width * p.sensor.height);
  for (auto owner : {"Bayer codes", "CFA samples", "DNG profile", "LMMSE differences",
                     "Highlight reconstruction", "Activation A"})
    EXPECT_EQ(Find(p, owner), p.ranges.size()) << owner;
  EXPECT_EQ(p.events.at(EventIndex(p, "DisplayToAp1", InputAction::Read, Find(p, "Sensor"))).range,
            Find(p, "Sensor"));
  const auto first = Find(p, "Parameter arena");
  const auto last =
      std::ranges::find(p.ranges | std::views::reverse, "Parameter arena", &InputRange::owner);
  ASSERT_NE(last, p.ranges.rend());
  EXPECT_GT(last->capacity, p.ranges.at(first).capacity);
  EXPECT_LT(EventIndex(p, "DisplayToAp1", InputAction::Release, first),
            EventIndex(p, "DisplayToAp1", InputAction::Read, Find(p, "Sensor")));
  EXPECT_EQ(p.events.back().held.device,
            Range(p, "Sensor").capacity + Range(p, "AP1").capacity + last->capacity);
}

TEST(InputMemory, GeometryReleaseWaitsForTheLastReader) {
  const auto input   = RawInputLoader::FromDirectRgb(MakeF32RgbaPlane(64, 48), FullSensor(64, 48));
  auto       request = ExportRequest();
  request.geometry.resolution.quality  = RenderQuality::Preview;
  request.geometry.resolution.max_edge = 32;
  request.pipeline_point_sample.emplace();
  request.pipeline_point_sample->stage = PipelineSampleStage::DevelopCameraRgb;
  const auto result = DescribeInputMemory(Document(), input, request, Requirements);
  ASSERT_TRUE(result.plan) << result.reason;
  const auto& p        = *result.plan;
  const auto  geometry = Find(p, "Geometry");
  const auto  read     = EventIndex(p, "CameraToAp1", InputAction::Read, geometry);
  const auto  done     = EventIndex(p, "CameraToAp1", InputAction::Complete);
  const auto  release  = EventIndex(p, "CameraToAp1", InputAction::Release, geometry);
  EXPECT_LT(EventIndex(p, "Geometry", InputAction::Read, geometry), read);
  ASSERT_LT(read, done);
  ASSERT_LT(done, release);
  EXPECT_EQ(p.events.at(read).held.device, p.events.at(done).held.device);
  EXPECT_EQ(p.events.at(release - 1).held.device - p.events.at(release).held.device,
            16ULL * p.render.width * p.render.height);
  EXPECT_EQ(p.events.back().held.device,
            Range(p, "AP1").capacity + Range(p, "DNG profile").capacity +
                Range(p, "Parameter arena").capacity + Range(p, "Sample order").capacity +
                Range(p, "Sample sums").capacity);
}

TEST(InputMemory, NeuralTileOverlapsItsSessionOnce) {
  using namespace ai_denoise_test;
  auto                  record = std::make_shared<TestPlatformRecord>();
  const TestModelFolder folder("memory_session");
  DenoiseModelSession   session(std::make_unique<TestPlatform>(record));
  session.SetGraphLocator(folder.Locator());
  const auto version = session.InstalledModelVersion();
  const auto input   = MakeBayerInput(599, 203, BayerPattern("GRBG"));
  auto       doc     = Document();
  auto       payload = doc.Develop()->Params().Params();
  payload.ai_denoise = DevelopAiDenoise{version};
  doc.Develop()->Params().ReplaceParams(std::move(payload));
  const auto inspect = [&](const PipelineApplyRequest& request) {
    return DescribeInputMemory(doc, input, request, Requirements, &session, version);
  };
  const auto cold = inspect(ExportRequest());
  ASSERT_TRUE(cold.plan) << cold.reason;
  const auto& p = *cold.plan;
  ASSERT_TRUE(p.denoise);
  EXPECT_EQ(record->sessions_created, 0);
  EXPECT_FALSE(p.denoise->reuse);
  EXPECT_EQ(p.denoise->tile.tile_size, 1536);
  EXPECT_EQ(p.events.back().held.provider, 2704ULL << 20);
  EXPECT_EQ(Range(p, "Packed Bayer").capacity, 300u * 102 * 16);
  EXPECT_EQ(Range(p, "Tile input").capacity, 304u * 112 * 16);
  EXPECT_EQ(Range(p, "RGB samples").capacity, 599u * 203 * 16);
  const auto output  = session.Denoise(input, version, kTestXyzToCamera);
  const auto runs    = record->tile_runs.load();
  record->held_bytes = 768ULL << 20;
  const auto warm    = inspect(ExportRequest());
  ASSERT_TRUE(warm.plan) << warm.reason;
  ASSERT_TRUE(warm.plan->denoise);
  EXPECT_TRUE(warm.plan->denoise->reuse);
  EXPECT_EQ(warm.plan->denoise->tile.tile_size, 1024);
  EXPECT_EQ(warm.plan->events.back().held.provider, 768ULL << 20);
  EXPECT_EQ(warm.plan->decoded, output.develop_output_extent);
  const auto preview = inspect({});
  ASSERT_TRUE(preview.plan) << preview.reason;
  EXPECT_EQ(preview.plan->events.back().held.provider, 0u);
  EXPECT_TRUE(session.IsSessionLoaded());
  session.Release();
  const auto released = inspect(ExportRequest());
  ASSERT_TRUE(released.plan) << released.reason;
  EXPECT_FALSE(released.plan->denoise->reuse);
  EXPECT_EQ(record->sessions_alive, 0);
  EXPECT_EQ(record->tile_runs, runs);
  const auto cached = DescribeInputMemory(doc, output, {}, Requirements);
  ASSERT_TRUE(cached.plan) << cached.reason;
  EXPECT_FALSE(cached.plan->denoise);
}

TEST(InputMemory, MissingProviderBoundStopsBeforeVulkanInspection) {
  auto              doc     = Document();
  auto              payload = doc.Develop()->Params().Params();
  const std::string version(64, 'b');
  payload.ai_denoise = DevelopAiDenoise{version};
  doc.Develop()->Params().ReplaceParams(std::move(payload));
  const auto          input  = Cfa();
  auto                record = std::make_shared<ai_denoise_test::TestPlatformRecord>();
  DenoiseModelSession session(std::make_unique<ai_denoise_test::TestPlatform>(record),
                              nn::UtNet2TileLoopOptions{.tile_size = 256});
  const auto          result = DescribeInputMemory(
      doc, input, ExportRequest(),
      [](const auto& a) {
        ADD_FAILURE() << "Unexpected allocation request";
        return Requirements(a);
      },
      &session, version);
  EXPECT_FALSE(result.plan);
  EXPECT_EQ(result.stage, "AI Denoise");
  EXPECT_EQ(result.owner, "UtNet2 session");
  EXPECT_NE(result.reason.find("256"), std::string::npos);
  EXPECT_EQ(record->sessions_created, 0);
}

TEST(InputMemory, NeuralWeightsPersistButBothActivationSlotsRetireAfterSensorCompletion) {
  for (const bool xtrans : {false, true}) {
    const auto input =
        Cfa(DemosaicNetTrainingPattern(xtrans ? RawCfaKind::XTrans6x6 : RawCfaKind::Bayer2x2));
    for (const bool highlight : {false, true}) {
      const auto result =
          DescribeInputMemory(Document("neural_engine", highlight), input, {}, Requirements);
      ASSERT_TRUE(result.plan) << result.reason;
      const auto& p = *result.plan;
      EXPECT_EQ(p.decoded, input.neural_output_extent);
      EXPECT_EQ(Find(p, "Neural canvas") != p.ranges.size(), highlight);
      EXPECT_EQ(Range(p, "Activation A").capacity, Range(p, "Activation B").capacity);
      EXPECT_EQ(p.events.back().held.device,
                Range(p, "AP1").capacity + Range(p, "Sensor").capacity +
                    Range(p, "DemosaicNet weights").capacity + Range(p, "DNG profile").capacity +
                    Range(p, "Parameter arena").capacity);
      const auto a = Find(p, "Activation A");
      EXPECT_LT(EventIndex(p, "Lens", InputAction::Complete),
                EventIndex(p, "Lens", InputAction::Release, a));
    }
  }
}

TEST(InputMemory, XTransAndHighlightStorageUseTheirOwnExtents) {
  auto       input       = Cfa(MakeXTransPattern());
  const auto unsupported = DescribeInputMemory(Document("neural_engine"), input, {}, Requirements);
  EXPECT_FALSE(unsupported.plan);
  EXPECT_EQ(unsupported.owner, "DemosaicNet weights");
  EXPECT_NE(unsupported.reason.find("aligned"), std::string::npos);
  const auto result = DescribeInputMemory(Document("legacy", true), input, {}, Requirements);
  ASSERT_TRUE(result.plan) << result.reason;
  const auto& p = *result.plan;
  EXPECT_EQ(Range(p, "X-Trans green").capacity, 256u * 192 * 4);
  EXPECT_EQ(Range(p, "X-Trans RGBA").capacity, 256u * 192 * 16);
  EXPECT_GT(Range(p, "Highlight reconstruction").capacity, 0u);
  EXPECT_EQ(Find(p, "Activation A"), p.ranges.size());
}

TEST(InputMemory, LargeBayerPlanesSurviveTheWaitThatRetiresCodesAndDifferences) {
  auto input        = Cfa();
  input.host_extent = {12000, 8000};
  input.pixels      = {
           .extent = input.host_extent, .stride_bytes = 24000, .format = HostPixelFormat::U16Cfa};
  input.sensor                = FullSensor(12000, 8000);
  input.demosaic_output_crop  = {0, 0, 11984, 7984};
  input.develop_output_extent = input.full_reference_extent = {11984, 7984};
  input.sensor_active_area                                  = {0, 0, 12000, 8000};
  const auto result =
      DescribeInputMemory(Document("lmmse", true), input, ExportRequest(), Requirements);
  ASSERT_TRUE(result.plan) << result.reason;
  const auto& p = *result.plan;
  EXPECT_TRUE(p.banded_upload_bound);
  EXPECT_EQ(Range(p, "Export upload bands").count, 184u);
  EXPECT_GT(Range(p, "Red").capacity, 12000ULL * 8000 * 4);
  const auto wait  = EventIndex(p, "LMMSE", InputAction::Complete);
  const auto reuse = EventIndex(p, "LMMSE", InputAction::Retain, Find(p, "Bayer codes"));
  const auto write =
      EventIndex(p, "Highlight reconstruction", InputAction::Acquire, Find(p, "Sensor"));
  EXPECT_LT(wait, reuse);
  EXPECT_LT(reuse, write);
  EXPECT_GT(EventIndex(p, "Highlight reconstruction", InputAction::LastUse, Find(p, "Red")), write);
  EXPECT_GT(p.events.at(p.device_peak).held.device, Range(p, "Sensor").capacity);
}

TEST(InputMemory, ExportCanReuseReleasedRgbStorageForAp1OnlyAfterCompletion) {
  const auto input  = RawInputLoader::FromDirectRgb(MakeF32RgbaPlane(128, 96), FullSensor(128, 96));
  const auto result = DescribeInputMemory(Document(), input, ExportRequest(), Requirements);
  ASSERT_TRUE(result.plan) << result.reason;
  const auto& p   = *result.plan;
  const auto  src = Find(p, "RGB samples");
  EXPECT_EQ(Range(p, "AP1").backing, src);
  EXPECT_LT(EventIndex(p, "Lens", InputAction::Complete),
            EventIndex(p, "Lens", InputAction::Retain, src));
  EXPECT_LT(EventIndex(p, "Lens", InputAction::Retain, src),
            EventIndex(p, "CameraToAp1", InputAction::Reuse, p.ap1));
  EXPECT_EQ(p.events.back().held.retained, Range(p, "Sensor").capacity);
}

TEST(InputMemory, InvalidRequirementsAndOverflowLeaveNoPartialPlan) {
  const auto input   = Cfa();
  const auto doc     = Document();
  const auto invalid = DescribeInputMemory(doc, input, {}, [](const InputAllocation& a) {
    return a.storage == InputStorage::Rgba32f ? InputRequirements{} : Requirements(a);
  });
  EXPECT_FALSE(invalid.plan);
  EXPECT_EQ(invalid.stage, "LMMSE");
  EXPECT_EQ(invalid.owner, "Sensor");
  const auto overflow = DescribeInputMemory(doc, input, {}, [](const InputAllocation&) {
    return InputRequirements{std::numeric_limits<std::uint64_t>::max(), 256, 1};
  });
  EXPECT_FALSE(overflow.plan);
  EXPECT_NE(overflow.reason.find("overflow"), std::string::npos);
}
}  // namespace
}  // namespace altraw
