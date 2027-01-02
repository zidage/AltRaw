//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <iostream>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "../graph/test_camera_profile.hpp"
#include "../input/prepared_raw_test_support.hpp"
#include "edit/graph/develop_node_model.hpp"
#include "edit/graph/repair_operation.hpp"
#include "edit/input/raw_input_loader.hpp"
#include "edit/operators/models/clarity_model.hpp"
#include "edit/operators/models/grade_skin_retouch_model.hpp"
#include "edit/operators/models/scalar_operator_model.hpp"
#include "edit/operators/models/sharpen_model.hpp"
#include "edit/runtime/pipeline_apply_request.hpp"
#include "edit/runtime/pipeline_point_sample.hpp"
#include "edit/runtime/result_content_key.hpp"
#include "edit/runtime/scene_memory.hpp"
#include "edit/runtime/static_execution_plan_cache.hpp"
#include "edit/runtime/vulkan/vulkan_develop_pass.hpp"
#include "edit/runtime/vulkan/vulkan_memory_transfer.hpp"
#include "edit/runtime/vulkan/vulkan_pass_encoder.hpp"
#include "edit/runtime/vulkan/vulkan_repair_index.hpp"
#include "edit/runtime/vulkan/vulkan_repair_pass.hpp"
#include "mask_range_test_support.hpp"
#include "mixer_test_support.hpp"
#include "multi_grade_runtime_test_support.hpp"
#include "raster_render_test_support.hpp"
#include "vulkan_pass_test_support.hpp"
#include "vulkan_workspace_test_support.hpp"

namespace altraw {
namespace {
using namespace vulkan_pass_test;
using RepairScene         = vulkan_workspace_test::VulkanWorkspaceFixture;

constexpr unsigned kWidth = 192, kHeight = 96;
constexpr auto     At(unsigned x, unsigned y = 48) -> unsigned { return (y * kWidth + x) * 4; }

/// A five-pixel-wide dark defect straddles the tile boundary. A brighter square supplies
/// texture for a source edit. The next two targets can read either square.
auto               Input(bool clean = false) -> PreparedRawInput {
  HostImagePlane plane{
                    .extent = {kWidth, kHeight}, .stride_bytes = kWidth * 16, .format = HostPixelFormat::F32Rgba};
  auto data = std::make_shared<float[]>(kWidth * kHeight * 4);
  for (int y = 0; y < int(kHeight); ++y) {
    for (int x = 0; x < int(kWidth); ++x) {
      float value = 0.32f;
      if (std::abs(y - 48) <= 2) {
        if (!clean && std::abs(x - 64) <= 2) value = 0.002f;
        if (std::abs(x - 144) <= 2) value = 0.72f;
      }
      for (int c = 0; c < 3; ++c) data[At(x, y) + c] = value;
      data[At(x, y) + 3] = 1;
    }
  }
  plane.bytes =
      std::shared_ptr<const std::byte>(data, reinterpret_cast<const std::byte*>(data.get()));
  return RawInputLoader::FromDirectRgb(plane, gpu_dag_test::FullSensor(kWidth, kHeight));
}

auto Spot(std::string id = "dust", float x = 64.5f, float source = 104.5f,
          RepairMode mode = RepairMode::Heal, bool enabled = true) -> RepairOperation {
  return {std::move(id), {{x, 48.5f}}, 6, {source, 48.5f}, mode, enabled};
}

void Install(PipelineDocument& doc, std::initializer_list<RepairOperation> operations) {
  std::vector<const RepairOperation*> order;
  for (const auto& op : operations) order.push_back(&op);
  doc.SetRepairs(order);
}

struct Photo {
  PipelineDocument         doc   = multi_grade_test::MakeIdentityGradeDocument();
  PreparedRawInput         input = Input();
  StaticExecutionPlanCache cache{VulkanBackend::kCapabilityVersion};
  VulkanRenderDevice       device;
  ExecutionPlan            plan;
  RenderRequest            view;
  auto Render(PipelinePointSampleRecord* point = nullptr) -> std::vector<float> {
    plan = cache.GetOrCompile(doc, input.CompileSource());
    GraphCompiler::BindFrameGeometry(plan, doc, view);
    PipelineApplyRequest request;
    request.geometry = view;
    if (point)
      request.pipeline_point_sample =
          PipelinePointSampleRequest{point->stage, point->grade_id, point->u, point->v};
    const auto display = device.Execute(
        plan, input, doc, true, TransientAllocationPolicy::SessionPacked,
        ResultPersistenceScope::AllCurrentResults, nullptr, nullptr, nullptr, point, &request);
    device.WaitIdle();
    auto       pixels = DownloadImage(device, display);
    const auto size   = plan.geometry.render_extent;
    ExpectFiniteImage("display", pixels, size.width, size.height);
    ExpectInRange("display", pixels, -0.1f, 1.1f);
    return pixels;
  }
  auto Geometry() -> std::vector<float> { return DownloadImage(device, plan.geometry_output); }
};

TEST_F(RepairScene, CachedSensorBudgetsOnlySeparateGeometryAndOriginalCameraSamples) {
  Photo p;
  for (bool repair : {false, true}) {
    if (repair) Install(p.doc, {Spot()});
    for (bool resize : {false, true}) {
      for (bool base : {false, true}) {
        for (bool sample : {false, true}) {
          SCOPED_TRACE(::testing::Message() << repair << resize << base << sample);
          PipelineApplyRequest request;
          request.submission.metadata.frame_role =
              base ? FrameRole::QualityBase : FrameRole::DetailPatch;
          if (resize) request.geometry.resolution.max_edge = kWidth / 2;
          if (sample)
            request.pipeline_point_sample =
                PipelinePointSampleRequest{PipelineSampleStage::DevelopCameraRgb, {}, 0.5f, 0.5f};
          const auto plan =
              GraphCompiler::Compile(p.doc, p.input.CompileSource(), request.geometry);
          const auto prepared =
              DescribePreparedFrame(plan, p.doc, p.input, request, VulkanInputRequirements, false,
                                    false, *DefaultLutResourceResolver(), {});
          ASSERT_TRUE(prepared.plan) << prepared.reason;
          const bool separate = (repair || resize) && (!base || sample);
          const auto count    = [&](const InputMemoryPlan& trace, std::string_view name) {
            return std::ranges::count(trace.ranges, name, &InputRange::owner);
          };
          EXPECT_EQ(count(*prepared.plan, "Geometry"), separate);
          for (bool cached : {false, true}) {
            if (cached && base) continue;
            SceneMemoryBindings bindings;
            bindings.lease = [&](const auto& output) -> std::optional<std::uint64_t> {
              if (output.value == plan.sensor_linear_output) return 1;
              if (cached && output.value == plan.geometry_output) return 2;
              return {};
            };
            const auto warm =
                DescribeSceneMemory(plan, p.doc, request, VulkanInputRequirements, bindings);
            ASSERT_TRUE(warm.plan) << warm.reason;
            EXPECT_EQ(count(*warm.plan, "Geometry"), separate && !cached);
            EXPECT_EQ(count(*warm.plan, "Repair tile index"), repair && !cached);
            EXPECT_EQ(count(*warm.plan, "Original camera sample"), repair && resize && sample);
            for (const auto name : {"Sample order", "Sample sums", "Original camera sample", "AP1"})
              EXPECT_EQ(count(*warm.plan, name), count(*prepared.plan, name)) << name;
            if (separate && !cached) {
              const auto image =
                  std::ranges::find(warm.plan->ranges, "Geometry", &InputRange::owner);
              ASSERT_NE(image, warm.plan->ranges.end());
              EXPECT_EQ(image->allocation.storage, InputStorage::Rgba32f);
              EXPECT_EQ(image->allocation.extent, plan.geometry.render_extent);
              EXPECT_EQ(image->allocation.bytes, plan.scene_bytes);
              EXPECT_EQ(PlanVulkanScene(*warm.plan, image->capacity - 1).status,
                        RenderPlacement::DeviceLimit);
            }
          }
        }
      }
    }
  }
}

TEST_F(RepairScene, DetailResizesAndSensorRewritesRecoverAtTheSameDeviceLimit) {
  Photo p;
  multi_grade_test::AddCleanGradesBeforeDrt(p.doc, {"finish"});
  const auto   primary = p.doc.PrimaryGrade()->Id();
  const NodeId finish{"finish"};
  for (const auto& id : {primary, finish}) {
    multi_grade_test::GradeAdjustment<GradeSkinRetouchModel>(p.doc, id,
                                                             type_ids::GradeSkinRetouch())
        .ApplyUpdate({.smoothing = 60, .brightness = 15});
    multi_grade_test::GradeAdjustment<GradeClarityModel>(p.doc, id, type_ids::GradeClarity())
        .SetValue(id == primary ? -24.f : 15.f);
  }
  auto& exposure =
      multi_grade_test::GradeAdjustment<ExposureModel>(p.doc, finish, type_ids::Exposure());
  auto&                 ws      = p.device.Workspace();
  auto&                 backend = ws.Device();
  // One 16 MiB slab fits with the images. A second charge for that slab cannot fit.
  constexpr std::size_t limit   = 24u << 20;
  backend.SetMemoryLimitBytes(limit);
  std::string reason;
  p.device.SetErrorReporter([&](std::string_view error) { reason = error; });
  p.view.resolution.max_edge = 144;
  const auto original        = p.Render();
  const auto capacity        = ws.TransientBuffers().capacity_bytes();
  ASSERT_EQ(capacity, 16u << 20);
  const auto run = [&](unsigned edge, float ev) {
    p.view.resolution.max_edge = edge;
    exposure.SetValue(ev);
    // ResetPeakBytes includes the previous frame, even when the new limit is lower.
    const auto before = backend.AllocationTotals().live_bytes;
    backend.ResetPeakBytes();
    auto pixels = p.Render();
    EXPECT_LE(backend.PeakLiveBytes(), std::max(before, limit));
    EXPECT_LE(backend.AllocationTotals().live_bytes, limit);
    EXPECT_EQ(ws.TransientBuffers().capacity_bytes(), capacity);
    return pixels;
  };
  // A larger earlier frame left an extra slab. The current grades fit in the first one.
  auto& arena = ws.TransientBuffers();
  backend.SetMemoryLimitBytes(0);
  arena.Reset();
  (void)arena.Allocate(capacity);
  (void)arena.Allocate(1);
  ASSERT_EQ(arena.slab_count(), 2u);
  backend.SetMemoryLimitBytes(limit);
  EXPECT_NE(run(144, 0.25f), original);
  for (auto edge : {172u, 112u, 172u, 144u}) {
    const auto pixels = run(edge, 0);
    EXPECT_EQ(pixels.size(), edge * edge / 2 * 4);
    if (edge == 144) EXPECT_EQ(pixels, original);
  }
  EXPECT_EQ(p.device.PassStats().sensor_develop_execute, 1u);
  for (bool rewrite : {false, true}) {
    if (rewrite) p.input = Input(true);
    const auto submitted = backend.SubmitCount();
    backend.SetMemoryLimitBytes(1);
    p.view.resolution.max_edge = 180;
    EXPECT_THROW((void)p.Render(), std::runtime_error);
    EXPECT_NE(reason.find("DeviceLimit"), std::string::npos) << reason;
    EXPECT_EQ(backend.SubmitCount(), submitted);
    EXPECT_EQ(ws.SceneWork().CurrentBytes(), 0u);
    EXPECT_EQ(ws.TransientBuffers().capacity_bytes(), rewrite ? 0u : capacity);
    backend.SetMemoryLimitBytes(limit);
    const auto recovered = run(144, 0);
    EXPECT_EQ(recovered == original, !rewrite);
    EXPECT_EQ(p.device.PassStats().sensor_develop_execute, rewrite ? 2u : 1u);
  }
}

TEST_F(RepairScene, EmptyListKeepsPassesAndAllocations) {
  Photo a, b;
  Install(b.doc, {Spot("off", 64.5f, 0, RepairMode::Heal, false)});
  EXPECT_EQ(a.Render(), b.Render());
  EXPECT_EQ(a.plan.static_key, b.plan.static_key);
  EXPECT_EQ(a.plan.frame_reads.required_passes, b.plan.frame_reads.required_passes);
  EXPECT_EQ(a.plan.RepairIndexWords(), 0u);
  EXPECT_EQ(b.plan.RepairIndexWords(), 0u);
  auto& first  = a.device.Workspace().Device();
  auto& second = b.device.Workspace().Device();
  EXPECT_EQ(first.BufferCreateCount(), second.BufferCreateCount());
  EXPECT_EQ(first.TextureCreateCount(), second.TextureCreateCount());
  for (auto* photo : {&a, &b}) {
    EXPECT_FALSE(photo->plan.encode_geometry_resample);
    EXPECT_EQ(photo->plan.frame_reads.aliases.at(photo->plan.geometry_output),
              photo->plan.sensor_linear_output);
    const auto& stats = photo->device.PassStats();
    EXPECT_EQ(stats.repair_allocations + stats.repair_hits + stats.repair_searches +
                  stats.repair_solves + stats.repair_clones,
              0u);
  }
}

TEST_F(RepairScene, IdentitySamplingIncludesRepairs) {
  Photo      photo;
  auto       before = photo.Render();
  const auto keys   = BuildFrameResultContentKeys(photo.plan, photo.input, photo.doc);
  Install(photo.doc, {Spot()});
  auto       after    = photo.Render();
  const auto repaired = BuildFrameResultContentKeys(photo.plan, photo.input, photo.doc);
  EXPECT_EQ(keys.sensor_linear, repaired.sensor_linear);
  EXPECT_NE(keys.geometry_scene_source, repaired.geometry_scene_source);
  EXPECT_NE(keys.drt_display, repaired.drt_display);
  EXPECT_TRUE(IsIdentityResample(photo.plan.geometry));
  EXPECT_FALSE(photo.plan.frame_reads.aliases.contains(photo.plan.geometry_output));
  const auto geometry = photo.Geometry();
  const auto sensor   = DownloadImage(photo.device, photo.plan.sensor_linear_output);
  ExpectFiniteImage("repaired", geometry, kWidth, kHeight);
  EXPECT_LT(sensor.at(At(64)), 0.01f);
  for (int x = 62; x <= 66; ++x) EXPECT_NEAR(geometry.at(At(x)), sensor.at(At(104)), 1e-5);
  EXPECT_GT(after.at(At(64)), before.at(At(64)) + 0.1f);
  Install(photo.doc, {});
  EXPECT_EQ(photo.Render(), before);
  EXPECT_EQ(photo.Geometry(), sensor);
  EXPECT_EQ(photo.cache.GetStats().compiles, 1u);
  EXPECT_EQ(photo.device.PassStats().sensor_develop_execute, 1u);
  EXPECT_EQ(photo.device.PassStats().repair_solves, 1u);
  EXPECT_EQ(photo.device.Workspace().Values().Find({NodeId{"geometry"}, PortId{"repair.dust"}}),
            nullptr);
}

TEST_F(RepairScene, WhiteBalanceDragReusesRepairs) {
  Photo p;
  Install(p.doc, {Spot()});
  auto prior = p.Render();
  for (bool tint : {false, true}) {
    for (int step = 1; step <= 30; ++step) {
      DevelopColorTemperatureUpdate update;
      update.wb_mode     = "custom";
      update.custom_cct  = tint ? 6000.f : 3000.f + step * 100.f;
      update.custom_tint = tint ? float(step) : 0.f;
      p.doc.Develop()->Params().ApplyColorTemperatureUpdate(update);
      const auto frame = p.Render();
      EXPECT_NE(frame.at(At(64)), prior.at(At(64)));
      EXPECT_NEAR(frame.at(At(64)), frame.at(At(104)), 1e-5);
      prior = frame;
    }
    EXPECT_EQ(p.device.PassStats().repair_searches, 0u);
    EXPECT_EQ(p.device.PassStats().repair_solves, 1u);
    EXPECT_EQ(p.device.PassStats().geometry_execute, 1u);
  }
  EXPECT_EQ(p.device.PassStats().camera_color_execute, 61u);
  EXPECT_EQ(p.device.PassStats().sensor_develop_execute, 1u);
}

TEST_F(RepairScene, RotationReusesResidentPatches) {
  Photo p;
  Install(p.doc, {Spot()});
  p.Render();
  for (int i = 1; i <= 60; ++i) {
    if (i <= 30) {
      float d = float(i) / 512;
      p.doc.Geometry().SetCropRect({d, d, 1 - 2 * d, 1 - 2 * d});
    } else
      p.doc.Geometry().SetRotationDegrees((i - 30) * 0.3f);
    p.Render();
    ASSERT_EQ(p.plan.repair_reads.size(), 1u);
    const auto& stats = p.device.PassStats();
    EXPECT_EQ(stats.repair_searches, 0u);
    EXPECT_EQ(stats.repair_solves, 1u);
    EXPECT_EQ(stats.repair_hits, i);
    EXPECT_EQ(stats.sensor_develop_execute, 1u);
  }
}

TEST_F(RepairScene, ReturningToAnEarlierViewReusesItsPatchAndOmitsSolverMemory) {
  Photo p;
  Install(p.doc, {Spot(), Spot("right", 144.5f, 104.5f)});
  auto& view      = p.view.view.visible_rect_in_edit_space;
  view            = {0, 0, 0.5f, 1};
  const auto left = p.Render();
  ASSERT_EQ(p.plan.repair_reads.size(), 1u);
  EXPECT_EQ(p.plan.repair_reads.front().operation_index, 0u);
  EXPECT_EQ(p.device.PassStats().repair_solves, 1u);
  view.x = 0.5f;
  p.Render();
  ASSERT_EQ(p.plan.repair_reads.size(), 1u);
  EXPECT_EQ(p.plan.repair_reads.front().operation_index, 1u);
  EXPECT_EQ(p.device.PassStats().repair_solves, 2u);
  view.x = 0;
  EXPECT_EQ(p.Render(), left);
  EXPECT_EQ(p.device.PassStats().repair_hits, 1u);
  EXPECT_EQ(p.device.PassStats().repair_solves, 2u);
  EXPECT_EQ(p.device.PassStats().sensor_develop_execute, 1u);

  PipelineApplyRequest request;
  request.geometry = p.view;
  SceneMemoryBindings bindings;
  const auto          key  = HashRepairInput(p.plan, p.input, p.doc);
  bindings.resident_repair = [&](const RepairRead& read) {
    return ResidentRepair(p.device.Workspace(), p.doc.Repairs()[read.operation_index], read, key);
  };
  const auto trace = DescribeSceneMemory(p.plan, p.doc, request, VulkanInputRequirements, bindings);
  ASSERT_TRUE(trace.plan) << trace.reason;
  const auto count = [&](std::string_view owner) {
    return std::ranges::count(trace.plan->ranges, owner, &InputRange::owner);
  };
  EXPECT_EQ(count("Repair tile index"), 1);
  EXPECT_EQ(count("Repair RGB and coverage"), 1);
  EXPECT_EQ(count("Repair source") + count("Repair target") + count("Poisson correction") +
                count("Repair status"),
            0);
}

TEST_F(RepairScene, GradeChangeReusesResidentRepair) {
  Photo p;
  Install(p.doc, {Spot()});
  auto prior = p.Render();
  for (int i = 1; i <= 30; ++i) {
    multi_grade_test::GradeAdjustment<ExposureModel>(p.doc, p.doc.PrimaryGrade()->Id(),
                                                     type_ids::Exposure())
        .SetValue(float(i) / 32);
    const auto frame = p.Render();
    EXPECT_GT(frame.at(At(64)), prior.at(At(64)));
    EXPECT_NEAR(frame.at(At(64)), frame.at(At(104)), 1e-5);
    prior = frame;
  }
  EXPECT_EQ(p.device.PassStats().camera_color_execute, 1u);
  EXPECT_EQ(p.device.PassStats().repair_solves, 1u);
  EXPECT_EQ(p.device.PassStats().repair_searches, 0u);
  p.device.Workspace().ReleaseSessionResources();
  EXPECT_EQ(p.Render(), prior);
  EXPECT_EQ(p.device.PassStats().repair_solves, 2u);
  EXPECT_EQ(p.device.PassStats().repair_searches, 0u);
}

TEST_F(RepairScene, EditedSourceOnlyRecomputesDependentReads) {
  Photo      p;
  const auto edit = [&](float source) {
    Install(p.doc, {Spot("first", 64.5f, source), Spot("second", 32.5f, 64.5f),
                    Spot("other", 170.5f, 104.5f)});
    p.Render();
    auto values = p.Geometry();
    EXPECT_NEAR(values.at(At(32)), values.at(At(64)), 1e-5);
    EXPECT_NEAR(values.at(At(170)), values.at(At(104)), 1e-5);
    return values.at(At(32));
  };
  const auto before = edit(104.5f);
  EXPECT_EQ(p.device.PassStats().repair_solves, 3u);
  EXPECT_GT(edit(144.5f), before + 0.25f);
  EXPECT_EQ(p.device.PassStats().repair_solves, 5u);
  EXPECT_EQ(p.device.PassStats().repair_hits, 1u);
  EXPECT_EQ(p.device.PassStats().sensor_develop_execute, 1u);
  EXPECT_EQ(p.device.PassStats().repair_searches, 0u);
}

TEST_F(RepairScene, LensChangeRefreshesThePatchWithoutMovingItsSource) {
  Photo p;
  auto& context              = p.input.color_context;
  context.valid_             = true;
  context.focal_length_mm_   = 32;
  context.aperture_f_number_ = 1.8f;
  context.focus_distance_m_  = 10;
  context.crop_factor_hint_  = 1.534f;
  auto& params               = p.doc.Develop()->Params();
  params.ApplyLensCalibrationUpdate({.lens_enabled = false});
  Install(p.doc, {Spot("copy", 64.5f, 144.5f, RepairMode::Clone), Spot("other", 32.5f, 104.5f)});
  p.Render();
  auto before = p.Geometry();
  params.ApplyLensCalibrationUpdate({.lens_enabled         = true,
                                     .apply_vignetting     = true,
                                     .apply_distortion     = true,
                                     .apply_tca            = true,
                                     .apply_crop           = false,
                                     .projection_enabled   = false,
                                     .lens_profile_db_path = ALCEDO_LENS_PROFILE_DB_DIR,
                                     .lens_maker           = "Zeiss",
                                     .lens_model           = "Touit 1.8/32"});
  p.Render();
  auto       after  = p.Geometry();
  const auto sensor = DownloadImage(p.device, p.plan.sensor_linear_output);
  EXPECT_EQ(after.at(At(64)), sensor.at(At(144)));
  EXPECT_GT(std::abs(before.at(At(64)) - after.at(At(64))), 1e-3f);
  EXPECT_EQ(p.device.PassStats().sensor_develop_execute, 2u);
  EXPECT_EQ(p.device.PassStats().repair_solves, 2u);
  EXPECT_EQ(p.device.PassStats().repair_clones, 2u);
  EXPECT_EQ(p.device.PassStats().repair_searches, 0u);
  EXPECT_EQ(p.doc.Repairs()[0].Source().x, 144.5f);
}

TEST_F(RepairScene, LatestCoveredTapWinsAcrossGapsOrderAndFractionalReads) {
  Photo           p;
  auto            a = Spot("bright", 64.5f, 144.5f, RepairMode::Clone);
  auto            b = Spot("plain", 64.5f, 104.5f, RepairMode::Clone);
  RepairOperation gap{"gap", {{48.5f, 48.5f}, {80.5f, 48.5f}}, 3, {48.5f, 64.5f}, RepairMode::Clone,
                      true};
  auto            c = Spot("tap", 32.5f, 67.f, RepairMode::Clone);
  Install(p.doc, {b, a, gap, c});
  p.Render();
  auto image = p.Geometry();
  EXPECT_EQ(image.at(At(64)), image.at(At(144)));
  EXPECT_NEAR(image.at(At(32)), (image.at(At(144)) + image.at(At(104))) * 0.5f, 1e-6f);
  Install(p.doc, {a, b, gap, c});
  p.Render();
  image = p.Geometry();
  EXPECT_EQ(image.at(At(64)), image.at(At(104)));
  EXPECT_EQ(image.at(At(32)), image.at(At(104)));
}

TEST_F(RepairScene, ClippedCloneLeavesEarlierPixelsBeyondTheLastSourceTap) {
  Photo      p;
  const auto bright = Spot("bright", 64.5f, 144.5f, RepairMode::Clone);
  const auto edge   = Spot("edge", 64.5f, 191.5f, RepairMode::Clone);
  Install(p.doc, {bright, edge});
  for (int frame = 0; frame < 2; ++frame) {
    p.Render();
    const auto image = p.Geometry();
    EXPECT_NE(image.at(At(144)), image.at(At(191)));
    EXPECT_EQ(image.at(At(64)), image.at(At(191)));
    EXPECT_EQ(image.at(At(65)), image.at(At(145)));
    EXPECT_EQ(p.device.PassStats().repair_clones, 2u);
    EXPECT_EQ(p.device.PassStats().repair_searches, 0u);
  }
}

TEST_F(RepairScene, CameraSampleKeepsOriginalPixelsOnColdAndCachedViews) {
  Photo p;
  for (float scale : {1.f, 0.8f}) {
    p.view.resolution.render_scale = scale;
    Install(p.doc, {});
    const auto sample = [&] {
      PipelinePointSampleRecord point{
          PipelineSampleStage::DevelopCameraRgb, {}, 64.5f / kWidth, 48.5f / kHeight};
      p.Render(&point);
      EXPECT_TRUE(point.recorded);
      return PipelinePointSampleFromSums(point, ReadPipelinePointSampleSums(p.device)).value().rgb;
    };
    const auto original = sample();
    Install(p.doc, {Spot()});
    EXPECT_EQ(sample(), original);
    const auto before = p.device.PassStats().repair_allocations;
    EXPECT_EQ(sample(), original);
    EXPECT_EQ(p.device.PassStats().repair_allocations, before);
    const auto geometry = p.Geometry();
    const auto size     = p.plan.geometry.render_extent;
    const auto center   = 4 * (PipelinePointSamplePixel(48.5f / kHeight, size.height) * size.width +
                             PipelinePointSamplePixel(64.5f / kWidth, size.width));
    EXPECT_GT(geometry.at(center), original[0] + 0.1f);
  }
}

TEST_F(RepairScene, BothBranchesReadOneRepair) {
  for (auto mode : {std::optional<LayerMode>{}, std::optional{LayerMode::Normal}}) {
    Photo p;
    p.doc = mixer_test::Pair(mode);
    gpu_dag_test::EnsureTestCameraProfile(p.doc);
    p.doc.PrimaryGrade()->SetEnabled(false);
    for (auto name : {"a", "b"})
      multi_grade_test::GradeAdjustment<ExposureModel>(p.doc, NodeId{name}, type_ids::Exposure())
          .SetValue(name[0] == 'a' ? 0.7f : -0.4f);
    const auto untreated = p.Render();
    Install(p.doc, {Spot()});
    for (auto name : {"a", "b"}) {
      PipelinePointSampleRecord point{PipelineSampleStage::GradeInput, NodeId{name}, 64.5f / kWidth,
                                      48.5f / kHeight};
      auto                      frame = p.Render(&point);
      ASSERT_TRUE(point.recorded);
      auto mean =
          PipelinePointSampleFromSums(point, ReadPipelinePointSampleSums(p.device)).value().rgb;
      auto ap1 = DownloadImage(p.device, p.plan.develop_output);
      for (unsigned c = 0; c < 3; ++c) EXPECT_NEAR(mean[c], ap1.at(At(104) + c), 1e-5f);
      EXPECT_NEAR(frame.at(At(64)), frame.at(At(104)), 1e-5f);
      EXPECT_GT(frame.at(At(64)), untreated.at(At(64)) + 0.05f);
    }
    EXPECT_EQ(p.device.PassStats().repair_solves, 1u);
  }
}

TEST_F(RepairScene, MaskedSkinMixAndSharpenNeverRevealTheDefect) {
  Photo p;
  p.doc = mixer_test::Pair({});
  gpu_dag_test::EnsureTestCameraProfile(p.doc);
  auto& skin = *multi_grade_test::GradeNode(p.doc, "a");
  multi_grade_test::GradeAdjustment<GradeSkinRetouchModel>(p.doc, skin.Id(),
                                                           type_ids::GradeSkinRetouch())
      .ApplyUpdate({.smoothing = 60, .brightness = 30});
  multi_grade_test::GradeAdjustment<GradeSharpenModel>(p.doc, NodeId{"b"}, type_ids::GradeSharpen())
      .SetAmount(35);
  grade_mask_test::AddMask(skin, mask_range_test::MakeFullCoverageMask("face"));
  p.doc.MarkTopologyChanged();
  const auto untreated = p.Render();
  Install(p.doc, {Spot()});
  float first = 0;
  for (float mix : {0.f, 0.5f, 1.f}) {
    skin.SetMix(mix);
    const auto frame = p.Render();
    if (mix == 0) first = frame.at(At(64));
    if (mix == 1) EXPECT_GT(frame.at(At(64)), first);
    EXPECT_GT(frame.at(At(64)), untreated.at(At(64)) + 0.05f);
    EXPECT_NEAR(frame.at(At(64)), frame.at(At(104)), 1e-4f);
  }
  EXPECT_EQ(p.device.PassStats().repair_solves, 1u);
}

TEST_F(RepairScene, SerialRangeAndDirectDisplayReadTheCorrection) {
  Photo p;
  auto& doc = p.doc;
  multi_grade_test::AddCleanGradesBeforeDrt(doc, {"next"});
  multi_grade_test::GradeAdjustment<ExposureModel>(doc, doc.PrimaryGrade()->Id(),
                                                   type_ids::Exposure())
      .SetValue(0.2f);
  auto& grade = *multi_grade_test::GradeNode(doc, "next");
  multi_grade_test::GradeAdjustment<ExposureModel>(doc, grade.Id(), type_ids::Exposure())
      .SetValue(1.f);
  auto mask            = mask_range_test::MakeFullCoverageMask("range");
  mask.luminance_range = LuminanceRangeModel{0.4f, 1.f, 0.02f};
  grade_mask_test::AddMask(grade, std::move(mask));
  const auto coverage = [&] {
    auto* lease = p.device.Workspace().Images().Find(p.plan.FindGrade(grade.Id())->mask_output);
    if (!lease) throw std::runtime_error("Missing range mask");
    std::vector<std::uint8_t> values(kWidth * kHeight);
    p.device.Workspace().Device().DownloadTexture2D(
        lease->Texture(), std::as_writable_bytes(std::span{values}), p.device.CommandContext());
    return values.at(At(64) / 4);
  };
  p.Render();
  EXPECT_EQ(coverage(), 0);
  Install(doc, {Spot()});
  const auto output = p.Render();
  EXPECT_EQ(coverage(), 255);
  EXPECT_NEAR(output.at(At(64)), output.at(At(104)), 1e-5);
  doc.Graph().RemoveNode(NodeId{"next"});
  doc.Graph().RemoveNode(NodeId{"grade.primary"});
  doc.Graph().Connect(NodeId{"develop"}, PortId{"image"}, NodeId{"drt"}, PortId{"image"});
  const auto direct = p.Render();
  EXPECT_NEAR(direct.at(At(64)), direct.at(At(104)), 1e-5);
  EXPECT_GT(output.at(At(64)), direct.at(At(64)));
  EXPECT_EQ(p.device.PassStats().repair_solves, 1u);
}

TEST_F(RepairScene, RasterConvertsRepairedLinearTexels) {
  auto        raster = raster_render_test::LoadCase("srgb_chunk.png", RasterFileKind::Png);
  auto&       doc    = raster.document;
  const auto& input  = raster.input;
  ASSERT_EQ(input.host_extent, (Extent2D{16, 12}));
  Install(doc, {{"raster", {{3.5f, 5.5f}}, 1.5f, {11.5f, 5.5f}, RepairMode::Clone, true}});
  const auto         plan = GraphCompiler::Compile(doc, input.CompileSource(), {});
  VulkanRenderDevice device;
  (void)device.Execute(plan, input, doc);
  device.WaitIdle();
  const auto sensor   = DownloadImage(device, plan.sensor_linear_output);
  const auto geometry = DownloadImage(device, plan.geometry_output);
  const auto develop  = DownloadImage(device, plan.develop_output);
  ExpectFiniteImage("raster", develop, 16, 12);
  const auto first = (5 * 16 + 3) * 4, last = first + 8 * 4;
  EXPECT_NE(sensor.at(first), sensor.at(last));
  for (int c = 0; c < 3; ++c) {
    EXPECT_EQ(geometry.at(first + c), sensor.at(last + c));
    EXPECT_EQ(develop.at(first + c), develop.at(last + c));
  }
  EXPECT_EQ(device.PassStats().display_to_ap1_execute, 1u);
}

/// Use the same exact-release and placement paths as a thumbnail or export request.
auto Batch(VulkanRenderDevice& device, const PipelineDocument& doc, const PreparedRawInput& input,
           const ExecutionPlan& plan, const PipelineApplyRequest& request) -> std::vector<float> {
  device.CommandContext().SetExportSplit(request.geometry.resolution.quality ==
                                         RenderQuality::Export);
  const auto id = device.Execute(plan, input, doc, false, TransientAllocationPolicy::ExactRelease,
                                 ResultPersistenceScope::AllCurrentResults, nullptr, nullptr,
                                 nullptr, nullptr, &request);
  device.WaitIdle();
  auto       pixels = DownloadImage(device, id);
  const auto size   = plan.geometry.render_extent;
  ExpectFiniteImage("batch", pixels, size.width, size.height);
  ExpectInRange("batch", pixels, -0.1f, 1.1f);
  return pixels;
}

TEST_F(RepairScene, ReplayNeverSearches) {
  Photo      p;
  const auto target = Spot();
  p.device.BeginRender();
  const auto plan = GraphCompiler::Compile(p.doc, p.input.CompileSource(), {});
  ExecuteVulkanDevelop(p.device, plan, p.input, p.doc);
  const auto match =
      FindRepairSource(p.device, p.input, p.doc, 0, target.Target(), target.Radius());
  p.device.EndRender();
  p.device.WaitIdle();
  ASSERT_EQ(p.device.PassStats().repair_searches, 1u);
  Install(p.doc, {RepairOperation{"dust",
                                  {target.Target().front()},
                                  target.Radius(),
                                  match.source,
                                  RepairMode::Heal,
                                  true}});
  Photo reopened;
  reopened.doc = PipelineDocument::FromJson(p.doc.ToJson());
  ASSERT_EQ(reopened.doc.Repairs().size(), 1u);
  EXPECT_EQ(reopened.doc.Repairs()[0].Source(), match.source);
  const auto frame = reopened.Render();
  EXPECT_EQ(frame, reopened.Render());
  EXPECT_NEAR(reopened.Geometry().at(At(64)), 0.32f, 1e-5f);
  EXPECT_EQ(reopened.device.PassStats().repair_searches, 0u);
  PipelineApplyRequest request;
  request.role                        = ExecutorRole::Batch;
  request.require_host_output         = true;
  request.geometry.resolution.quality = RenderQuality::Export;
  VulkanRenderDevice output;
  const auto         export_plan =
      GraphCompiler::Compile(reopened.doc, reopened.input.CompileSource(), request.geometry);
  const auto result = Batch(output, reopened.doc, reopened.input, export_plan, request);
  EXPECT_EQ(Compare(frame, result, Uniform(2e-5)).above, 0u);
  EXPECT_EQ(output.PassStats().repair_solves, 1u);
  EXPECT_EQ(output.PassStats().repair_searches, 0u);
}

TEST_F(RepairScene, PreviewThumbnailAndExportResolveEveryTapBeforeColor) {
  for (auto quality : {RenderQuality::Preview, RenderQuality::Export}) {
    for (float degrees : {0.f, 12.5f}) {
      PipelineApplyRequest request;
      request.role                        = ExecutorRole::Batch;
      request.require_host_output         = true;
      request.geometry.resolution.quality = quality;
      if (quality == RenderQuality::Preview) request.geometry.resolution.max_edge = 79;
      Photo p;
      p.doc.Geometry().SetRotationDegrees(degrees);
      p.view                       = request.geometry;
      const auto         reference = Input(true);
      VulkanRenderDevice clean;
      auto       plan = GraphCompiler::Compile(p.doc, reference.CompileSource(), request.geometry);
      const auto expected  = Batch(clean, p.doc, reference, plan, request);
      const auto untreated = p.Render();
      EXPECT_GT(Compare(expected, untreated, Uniform(1e-3)).above, 0u);
      Install(p.doc, {Spot()});
      const auto separate = p.Render();
      EXPECT_EQ(Compare(expected, separate, Uniform(2e-5)).above, 0u);
      VulkanRenderDevice fused;
      const auto         actual = Batch(fused, p.doc, p.input, p.plan, request);
      EXPECT_EQ(Compare(expected, actual, Uniform(2e-5)).above, 0u);
      EXPECT_EQ(fused.PassStats().repair_solves, 1u);
      EXPECT_EQ(fused.PassStats().geometry_execute, 1u);
      EXPECT_EQ(fused.Workspace().Images().Find(p.plan.geometry_output), nullptr);
    }
  }
}

/// Measure source selection and the isolated batch solve separately from each end-to-end frame.
TEST_F(RepairScene, ExposureReusesUpToOneHundredPatchesWithinThePlannedPeak) {
  using Clock   = std::chrono::steady_clock;
  const auto ms = [](Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
  };
  // Pay process-wide pipeline creation once, before measuring cold per-photo state.
  Photo{}.Render();
  for (unsigned count : {0u, 1u, 25u, 100u}) {
    SCOPED_TRACE(count);
    Photo                               p;
    std::vector<RepairOperation>        spots;
    std::vector<const RepairOperation*> order;
    spots.reserve(count);
    double   search = 0, solve = 0;
    unsigned area = 0;
    if (count) {
      VulkanRenderDevice worker;
      worker.BeginRender();
      const auto base = GraphCompiler::Compile(p.doc, p.input.CompileSource(), {});
      ExecuteVulkanDevelop(worker, base, p.input, p.doc);
      for (unsigned i = 0; i < count; ++i) {
        const Vector2 point{6.5f + 18 * (i % 10), 6.5f + 9 * (i / 10)};
        const auto    start = Clock::now();
        const auto    match = FindRepairSource(worker, p.input, p.doc, 0, std::array{point}, 2);
        search += ms(start);
        spots.emplace_back(std::to_string(i), std::vector{point}, 2.f, match.source,
                           RepairMode::Heal, true);
        order.push_back(&spots.back());
      }
      p.doc.SetRepairs(order);
      const auto plan = GraphCompiler::Compile(p.doc, p.input.CompileSource(), {});
      ASSERT_EQ(plan.repair_reads.size(), count);
      std::vector<VulkanRepairPatches> patches;
      std::vector<VulkanRepairInput>   jobs;
      patches.reserve(count);
      for (const auto& read : plan.repair_reads) {
        area += read.target.width * read.target.height;
        patches.push_back(ReadVulkanRepairPatches(worker, plan, read));
        jobs.push_back({spots.at(read.operation_index), read, patches.back()});
      }
      const auto start   = Clock::now();
      const auto results = SolveVulkanRepairs(worker, plan.geometry, jobs);
      solve              = ms(start);
      ASSERT_EQ(results.size(), count);
      for (const auto& result : results)
        EXPECT_LE(std::ranges::max(result.residual), result.tolerance);
      worker.EndRender();
      worker.WaitIdle();
    }
    const auto start = Clock::now();
    auto       frame = p.Render();
    const auto cold  = ms(start);
    ASSERT_EQ(frame.size(), kWidth * kHeight * 4);
    std::array<double, 30> warm{};
    for (unsigned i = 0; i < warm.size(); ++i) {
      multi_grade_test::GradeAdjustment<ExposureModel>(p.doc, p.doc.PrimaryGrade()->Id(),
                                                       type_ids::Exposure())
          .SetValue((i + 1) / 64.f);
      const auto begin = Clock::now();
      auto       next  = p.Render();
      warm[i]          = ms(begin);
      EXPECT_GT(next.at(At(20)), frame.at(At(20)));
      frame = std::move(next);
    }
    EXPECT_EQ(p.device.PassStats().repair_searches, 0u);
    EXPECT_EQ(p.device.PassStats().repair_solves, count);
    std::ranges::sort(warm);
    PipelineApplyRequest request;
    request.role                        = ExecutorRole::Batch;
    request.require_host_output         = true;
    request.geometry.resolution.quality = RenderQuality::Export;
    const auto plan = GraphCompiler::Compile(p.doc, p.input.CompileSource(), request.geometry);
    VulkanRenderDevice output;
    auto&              backend = output.Workspace().Device();
    const auto         trace =
        DescribePreparedFrame(plan, p.doc, p.input, request, VulkanInputRequirements, false, false,
                              *DefaultLutResourceResolver(), {}, RenderAllocationMode::Independent);
    ASSERT_TRUE(trace.plan) << trace.reason;
    const auto placement = PlanVulkanScene(*trace.plan, {}, &backend);
    ASSERT_EQ(placement.status, RenderPlacement::Fits) << placement.reason;
    const auto exported = Batch(output, p.doc, p.input, plan, request);
    EXPECT_EQ(Compare(frame, exported, Uniform(2e-5)).above, 0u);
    EXPECT_LE(backend.PeakLiveBytes(), placement.peak.planned.bytes);
    std::cout << "spots=" << count << " area=" << area << " search=" << search << " solve=" << solve
              << " cold=" << cold << " median=" << (warm[14] + warm[15]) / 2 << " p95=" << warm[28]
              << " planned=" << placement.peak.planned.bytes
              << " observed=" << backend.PeakLiveBytes() << std::endl;
  }
}

TEST_F(RepairScene, PeakIncludesOffscreenDependencies) {
  auto doc = multi_grade_test::MakeIdentityGradeDocument();
  doc.Geometry().SetCropRect({0.25f, 0.25f, 0.25f, 0.5f});
  Install(doc, {Spot("outside", 104.5f, 144.5f), Spot("visible", 64.5f, 104.5f)});
  const auto           input = Input();
  PipelineApplyRequest request;
  request.role                        = ExecutorRole::Batch;
  request.require_host_output         = true;
  request.geometry.resolution.quality = RenderQuality::Export;
  const auto plan = GraphCompiler::Compile(doc, input.CompileSource(), request.geometry);
  ASSERT_EQ(plan.repair_reads.size(), 2u);
  ASSERT_EQ(plan.repair_reads[1].batch_begin, 1u);
  for (bool keep : {false, true}) {
    VulkanRenderDevice device;
    auto&              backend = device.Workspace().Device();
    backend.SetKeepFreedMemory(keep);
    const auto trace = DescribePreparedFrame(
        plan, doc, input, request, VulkanInputRequirements, false, keep,
        *DefaultLutResourceResolver(), {},
        keep ? RenderAllocationMode::QueueReuse : RenderAllocationMode::Independent);
    ASSERT_TRUE(trace.plan) << trace.reason;
    for (auto name :
         {"Repair target", "Repair source", "Repair RGB and coverage", "Poisson correction",
          "Repair coverage", "Repair status", "Poisson grids", "Repair path", "Repair composite"})
      EXPECT_EQ(std::ranges::count(trace.plan->ranges, std::string_view{name}, &InputRange::owner),
                2)
          << name;
    const auto placement = PlanVulkanScene(*trace.plan, {}, &backend);
    ASSERT_EQ(placement.status, RenderPlacement::Fits) << placement.reason;
    const auto frame = Batch(device, doc, input, plan, request);
    const auto size  = plan.geometry.render_extent;
    ASSERT_EQ(size, (Extent2D{48, 48}));
    EXPECT_GT(frame.at(4 * (24 * 48 + 16)), frame.at(4 * (24 * 48 + 32)) + 0.05f);
    EXPECT_EQ(device.PassStats().repair_solves, 2u);
    std::cout << "Repair peak keep=" << keep << " planned=" << placement.peak.planned.bytes
              << " actual=" << backend.PeakLiveBytes()
              << " allocations=" << device.PassStats().repair_allocations << std::endl;
    EXPECT_LE(backend.PeakLiveBytes(), placement.peak.planned.bytes);
  }
}

TEST_F(RepairScene, RefusedAdmissionSubmitsNothingAndReportsTheLimit) {
  Photo p;
  Install(p.doc, {Spot()});
  PipelineApplyRequest request;
  request.role                        = ExecutorRole::Batch;
  request.geometry.resolution.quality = RenderQuality::Export;
  const auto plan = GraphCompiler::Compile(p.doc, p.input.CompileSource(), request.geometry);
  auto&      ws   = p.device.Workspace();
  ws.Device().SetMemoryLimitBytes(1024);
  std::string reason;
  p.device.SetErrorReporter([&](std::string_view error) { reason = error; });
  EXPECT_THROW((void)Batch(p.device, p.doc, p.input, plan, request), std::runtime_error);
  EXPECT_NE(reason.find("DeviceLimit"), std::string::npos) << reason;
  EXPECT_EQ(ws.Device().SubmitCount(), 0u);
  EXPECT_EQ(ws.Textures().LeasedBytes(), 0u);
  EXPECT_EQ(ws.Images().Find(plan.display_output), nullptr);
  EXPECT_EQ(p.device.PassStats().repair_allocations, 0u);
}

TEST_F(RepairScene, FailedSecondGroupReleasesReadsAndPublishesNoPatch) {
  Photo p;
  Install(p.doc, {Spot(), {"entire", {{96, 48}}, 300, {96, 48}, RepairMode::Heal, true}});
  auto&       ws = p.device.Workspace();
  std::string reason;
  p.device.SetErrorReporter([&](std::string_view error) { reason = error; });
  EXPECT_THROW((void)p.Render(), std::runtime_error);
  EXPECT_NE(reason.find("entire: missing exterior boundary"), std::string::npos) << reason;
  EXPECT_FALSE(ws.IsRendering());
  EXPECT_EQ(ws.Textures().LeasedBytes(), 0u);
  EXPECT_EQ(ws.Images().Find(p.plan.display_output), nullptr);
  EXPECT_EQ(ws.Values().Find({NodeId{"geometry"}, PortId{"repair.dust"}}), nullptr);
  EXPECT_EQ(p.device.PassStats().repair_solves, 1u);
  Install(p.doc, {Spot()});
  const auto frame = p.Render();
  EXPECT_NEAR(frame.at(At(64)), frame.at(At(104)), 1e-5);
  EXPECT_EQ(p.device.PassStats().repair_solves, 2u);
}
}  // namespace
}  // namespace altraw
