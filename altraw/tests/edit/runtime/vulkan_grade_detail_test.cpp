//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

// Skin Retouch, Clarity and Sharpen on Vulkan. The Detail stage at the head of its Color
// Grade, the mix and the mask applied once, consecutive masked Grades, the curve input histogram
// after the stage, and region renders against the full render.

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "../graph/grade_owned_mask_support.hpp"
#include "../graph/test_camera_profile.hpp"
#include "../input/prepared_raw_test_support.hpp"
#include "curve_input_histogram_test_support.hpp"
#include "edit/graph/color_grade_node_model.hpp"
#include "edit/graph/pipeline_document.hpp"
#include "edit/graph/pipeline_graph_commands.hpp"
#include "edit/graph/pipeline_graph_snapshot.hpp"
#include "edit/input/raw_input_loader.hpp"
#include "edit/mask/mask_model.hpp"
#include "edit/operators/models/clarity_model.hpp"
#include "edit/operators/models/grade_skin_retouch_model.hpp"
#include "edit/operators/models/scalar_operator_model.hpp"
#include "edit/operators/models/sharpen_model.hpp"
#include "edit/runtime/curve_input_histogram.hpp"
#include "edit/runtime/graph_compiler.hpp"
#include "edit/runtime/local_tone_cache_ids.hpp"
#include "edit/runtime/pipeline_point_sample.hpp"
#include "edit/runtime/render_cancelled.hpp"
#include "edit/runtime/scene_memory.hpp"
#include "edit/runtime/skin_retouch_cache.hpp"
#include "edit/runtime/texture_format.hpp"
#include "edit/runtime/vulkan/vulkan_develop_pass.hpp"
#include "edit/runtime/vulkan/vulkan_geometry_camera_pass.hpp"
#include "edit/runtime/vulkan/vulkan_primary_grade_pass.hpp"
#include "edit/runtime/vulkan/vulkan_renderer.hpp"
#include "gpu/transient_buffer_arena.hpp"
#include "image/image_buffer.hpp"
#include "multi_grade_runtime_test_support.hpp"
#include "utils/diagnostics/error_record.hpp"
#include "vulkan/vulkan_test_fault.hpp"
#include "vulkan_pass_test_support.hpp"
#include "vulkan_workspace_test_support.hpp"

namespace altraw {
namespace {

using namespace vulkan_pass_test;

constexpr std::uint32_t kWidth  = 96;
constexpr std::uint32_t kHeight = 64;

/// Scene-linear camera RGB with texture: a vertical step of two stops at the middle column, a
/// sine pattern of period 12 pixels, and a checker of +-4 % on every other pixel. Slightly warm.
auto MakeTexturePlane(std::uint32_t width, std::uint32_t height) -> HostImagePlane {
  HostImagePlane plane;
  plane.extent       = {width, height};
  plane.stride_bytes = width * 16U;
  plane.format       = HostPixelFormat::F32Rgba;
  auto  storage      = std::shared_ptr<std::byte>(new std::byte[plane.ByteCount()],
                                                  [](std::byte* pointer) { delete[] pointer; });
  auto* pixels       = reinterpret_cast<float*>(storage.get());
  for (std::uint32_t y = 0; y < height; ++y) {
    for (std::uint32_t x = 0; x < width; ++x) {
      const float step = x < width / 2 ? 0.09F : 0.36F;
      const float wave =
          1.0F + 0.25F * std::sin(6.2831853F * static_cast<float>(x + 2 * y) / 12.0F);
      const float checker = (x + y) % 2 == 0 ? 1.04F : 0.96F;
      const float level   = step * wave * checker;
      const auto  index   = (static_cast<std::size_t>(y) * width + x) * 4;
      pixels[index + 0]   = level * 1.1F;
      pixels[index + 1]   = level;
      pixels[index + 2]   = level * 0.85F;
      pixels[index + 3]   = 1.0F;
    }
  }
  plane.bytes = std::const_pointer_cast<const std::byte>(storage);
  return plane;
}

auto MakeInput(std::uint32_t width = kWidth, std::uint32_t height = kHeight) -> PreparedRawInput {
  return RawInputLoader::FromDirectRgb(MakeTexturePlane(width, height),
                                       gpu_dag_test::FullSensor(width, height));
}

auto GradeSharpen(PipelineDocument& document) -> GradeSharpenModel& {
  return multi_grade_test::GradeAdjustment<GradeSharpenModel>(
      document, document.PrimaryGrade()->Id(), type_ids::GradeSharpen());
}

auto GradeClarity(PipelineDocument& document, const NodeId& grade_id) -> GradeClarityModel& {
  return multi_grade_test::GradeAdjustment<GradeClarityModel>(document, grade_id,
                                                              type_ids::GradeClarity());
}

auto Compile(const PipelineDocument& document, const PreparedRawInput& input) -> ExecutionPlan {
  return GraphCompiler::Compile(document, input.CompileSource(), RenderRequest{});
}

/// An R8 mask: rows above a quarter of the height 0, rows below three quarters 1, and between them
/// a ramp along x.
auto MakeMaskBytes(std::uint32_t width, std::uint32_t height) -> std::vector<std::byte> {
  std::vector<std::byte> bytes(static_cast<std::size_t>(width) * height);
  for (std::uint32_t y = 0; y < height; ++y) {
    for (std::uint32_t x = 0; x < width; ++x) {
      const auto ramp = static_cast<std::uint32_t>(255U * x / (width - 1));
      bytes[static_cast<std::size_t>(y) * width + x] =
          static_cast<std::byte>(y < height / 4 ? 0U : (y >= 3 * height / 4 ? 255U : ramp));
    }
  }
  return bytes;
}

struct GradeImages {
  std::vector<float>       input;
  std::vector<float>       output;
  VulkanPrimaryGradeResult result;
};

/// Develop, GeometryResample, CameraToAp1, then the Color Grades on @p device. Mask @p index of
/// @p masks, when not null, is the R8 mask output of compiled Grade @p index.
auto RenderMaskedGrades(VulkanRenderDevice& device, const PipelineDocument& document,
                        const PreparedRawInput&                           input,
                        const std::vector<const std::vector<std::byte>*>& masks,
                        CurveInputHistogramRecord*                        histogram = nullptr,
                        PipelinePointSampleRecord* sample = nullptr) -> GradeImages {
  const auto plan = Compile(document, input);
  device.BeginRender();
  GradeImages images;
  try {
    ExecuteVulkanDevelop(device, plan, input, document);
    ExecuteVulkanGeometryResample(device, plan);
    ExecuteVulkanCameraColor(device, plan, document);
    for (std::size_t index = 0; index < masks.size() && index < plan.grade_nodes.size(); ++index) {
      if (masks[index] == nullptr) {
        continue;
      }
      const auto& extent = plan.geometry.render_extent;
      auto&       lease  = device.Workspace().AcquireImageForWrite(
          plan.grade_nodes[index].mask_output, {extent.width, extent.height, TextureFormat::R8});
      device.Workspace().Device().UploadTexture2D(lease.Texture(), *masks[index],
                                                  device.CommandContext());
    }
    images.result = ExecuteVulkanPrimaryGrade(device, plan, input, document, histogram, sample);
    device.EndRender();
    device.WaitIdle();
  } catch (...) {
    device.CancelRender();
    throw;
  }
  images.input  = DownloadImage(device, plan.develop_output);
  images.output = DownloadScene(device, images.result.output_binding);
  device.PublishResults();
  return images;
}

/// RenderMaskedGrades with @p mask, when not null, as the mask output of the first Grade.
auto RenderGrades(VulkanRenderDevice& device, const PipelineDocument& document,
                  const PreparedRawInput& input, const std::vector<std::byte>* mask = nullptr,
                  CurveInputHistogramRecord* histogram = nullptr) -> GradeImages {
  return RenderMaskedGrades(device, document, input, {mask}, histogram);
}

auto MaxDifference(std::span<const float> a, std::span<const float> b) -> float {
  float largest = 0.0F;
  for (std::size_t i = 0; i < std::min(a.size(), b.size()); ++i) {
    largest = std::max(largest, std::fabs(a[i] - b[i]));
  }
  return largest;
}

class VulkanGradeDetailTest : public vulkan_workspace_test::VulkanWorkspaceFixture {};

TEST_F(VulkanGradeDetailTest, InactiveRetouchPreservesLegacyPixelsAndBrightnessAddsOnePass) {
  const auto  input    = MakeInput();
  auto        legacy   = multi_grade_test::MakeIdentityGradeDocument();
  const auto& type     = type_ids::GradeSkinRetouch();
  const auto  id       = legacy.PrimaryGrade()->Id();
  const auto  instance = *legacy.PrimaryGrade()->FindAdjustmentIdByType(type);
  legacy.PrimaryGrade()->RemoveAdjustment(instance);
  legacy.MarkTopologyChanged();
  GradeSharpen(legacy).SetAmount(48);
  auto               restored = PipelineDocument::FromJson(legacy.ToJson());
  VulkanRenderDevice device;
  const auto         original = RenderGrades(device, legacy, input);
  ExpectFiniteImage("legacy", original.output, kWidth, kHeight);
  ASSERT_EQ(original.result.detail_pass_count, 1U);
  ASSERT_GT(MaxDifference(original.input, original.output), 1.0e-4f);
  auto& retouch = multi_grade_test::GradeAdjustment<GradeSkinRetouchModel>(restored, id, type);
  for (const auto& settings :
       {SkinRetouchPayload{}, SkinRetouchPayload{SkinRetouchMode::FrequencySeparation, 0, 0, 64}}) {
    retouch.ApplyUpdate(settings);
    const auto image = RenderGrades(device, restored, input);
    EXPECT_EQ(image.result.detail_pass_count, 1U);
    EXPECT_EQ(image.output, original.output);
  }
  retouch.ApplyUpdate({.brightness = -1});
  const auto active = RenderGrades(device, restored, input);
  ExpectFiniteImage("brightness", active.output, kWidth, kHeight);
  EXPECT_EQ(active.result.detail_pass_count, 2U);
  EXPECT_GT(MaxDifference(active.output, original.output), 1.0e-5F);
  restored.PrimaryGrade()->SetMix(0);
  const auto bypass = RenderGrades(device, restored, input);
  EXPECT_EQ(bypass.result.detail_pass_count, 0U);
  EXPECT_EQ(bypass.output, bypass.input);
  restored.PrimaryGrade()->SetMix(1);
  restored.PrimaryGrade()->SetEnabled(false);
  const auto hidden = Compile(restored, input);
  EXPECT_EQ(hidden.FirstGrade(), nullptr);
}

auto Retouch(PipelineDocument& doc) -> GradeSkinRetouchModel& {
  return multi_grade_test::GradeAdjustment<GradeSkinRetouchModel>(doc, doc.PrimaryGrade()->Id(),
                                                                  type_ids::GradeSkinRetouch());
}

TEST_F(VulkanGradeDetailTest, RetouchReusesOnlyMatchingFiltersAcrossEditsAndViews) {
  auto       doc   = multi_grade_test::MakeIdentityGradeDocument();
  const auto input = MakeInput(769, 513);
  const auto id    = doc.PrimaryGrade()->Id();
  auto&      skin  = Retouch(doc);
  auto& exposure = multi_grade_test::GradeAdjustment<ExposureModel>(doc, id, type_ids::Exposure());
  VulkanRenderDevice device;
  auto&              ws     = device.Workspace();
  const auto         render = [&](SkinReuse expected, bool inspect = false) {
    PipelineApplyRequest request;
    const auto           role = inspect ? FrameRole::DetailPatch : FrameRole::InteractivePrimary;
    request.submission.metadata.frame_role = role;
    if (inspect) request.geometry.view.visible_rect_in_edit_space = {.25f, .25f, .5f, .5f};
    request.geometry.resolution.max_edge = 320;
    ws.SetResultView(inspect ? 1 : 0);
    const auto plan = GraphCompiler::Compile(doc, input.CompileSource(), request.geometry);
    const auto output = device.Execute(
        plan, input, doc, true, TransientAllocationPolicy::SessionPacked,
        ResultPersistenceScopeForRole(role), nullptr, nullptr, nullptr, nullptr, &request);
    device.WaitIdle();
    EXPECT_EQ(ws.References().Skin(id).action, expected);
    const auto pixels = DownloadImage(device, output);
    ExpectFiniteImage("retouch", pixels, plan.geometry.render_extent.width,
                              plan.geometry.render_extent.height);
    ExpectInRange("retouch", pixels, -0.1f, 1.1f);
    return pixels;
  };
  skin.ApplyUpdate({.smoothing = 60});
  const auto original = render(SkinReuse::Build);
  const auto region   = render(SkinReuse::Build, true);
  skin.ApplyUpdate({.smoothing = 20});
  EXPECT_GT(MaxDifference(original, render(SkinReuse::Apply)), 1.e-5f);
  EXPECT_GT(MaxDifference(region, render(SkinReuse::Apply, true)), 1.e-5f);
  skin.ApplyUpdate({.smoothing = 60});
  EXPECT_EQ(original, render(SkinReuse::Apply));
  exposure.SetValue(.5f);
  EXPECT_GT(MaxDifference(original, render(SkinReuse::Read)), 1.e-3f);
  exposure.SetValue(0);
  EXPECT_EQ(original, render(SkinReuse::Read));
  skin.ApplyUpdate({.smoothing = 60, .radius = 32});
  EXPECT_GT(MaxDifference(original, render(SkinReuse::Build)), 1.e-5f);
  skin.ApplyUpdate({.smoothing = 60});
  EXPECT_EQ(original, render(SkinReuse::Build));
  doc.Geometry().SetRotationDegrees(4);
  render(SkinReuse::Build);
  doc.PrimaryGrade()->SetMix(.4f);
  render(SkinReuse::Read);
  skin.ApplyUpdate({.mode           = SkinRetouchMode::FrequencySeparation,
                    .smoothing      = 70,
                    .hue_uniformity = 30,
                    .brightness     = 20});
  const auto           hot = render(SkinReuse::Apply);
  VulkanRenderDevice   fresh;
  PipelineApplyRequest request;
  request.geometry.resolution.max_edge = 320;
  const auto plan   = GraphCompiler::Compile(doc, input.CompileSource(), request.geometry);
  const auto output = fresh.Execute(plan, input, doc, true);
  fresh.WaitIdle();
  EXPECT_EQ(hot, DownloadImage(fresh, output));
}

TEST_F(VulkanGradeDetailTest, RetouchRebuildsDownstreamFiltersAndSharesTheClarityGrid) {
  auto         doc   = multi_grade_test::MakeIdentityGradeDocument();
  const auto   input = MakeInput(769, 513);
  const auto   first = doc.PrimaryGrade()->Id();
  const NodeId second{"second"};
  multi_grade_test::AddCleanGradesBeforeDrt(doc, {"second"});
  auto& a = Retouch(doc);
  auto& b = multi_grade_test::GradeAdjustment<GradeSkinRetouchModel>(doc, second,
                                                                     type_ids::GradeSkinRetouch());
  GradeClarity(doc, second).SetValue(-24);
  a.ApplyUpdate({.smoothing = 40});
  b.ApplyUpdate({.smoothing = 21, .texture = 27});
  VulkanRenderDevice device;
  auto&              ws     = device.Workspace();
  const auto         render = [&](SkinReuse upstream, SkinReuse downstream) {
    PipelineApplyRequest request;
    request.submission.metadata.frame_role = FrameRole::InteractivePrimary;
    request.geometry.resolution.max_edge   = 320;
    const auto plan = GraphCompiler::Compile(doc, input.CompileSource(), request.geometry);
    const auto output = device.Execute(
        plan, input, doc, true, TransientAllocationPolicy::SessionPacked,
        ResultPersistenceScope::AllCurrentResults, nullptr, nullptr, nullptr, nullptr, &request);
    device.WaitIdle();
    EXPECT_EQ(ws.References().Skin(first).action, upstream);
    EXPECT_EQ(ws.References().Skin(second).action, downstream);
    const auto pixels = DownloadImage(device, output);
    ExpectFiniteImage("retouch with clarity", pixels, plan.geometry.render_extent.width,
                              plan.geometry.render_extent.height);
    ExpectInRange("retouch with clarity", pixels, -0.1f, 1.1f);
    return pixels;
  };
  const auto original = render(SkinReuse::Build, SkinReuse::Build);
  const auto grid     = SkinCache{.grid = true}.Id(second, 0);
  ASSERT_NE(ws.Images().Find(grid), nullptr);
  const auto low = ws.Images().Find(grid)->Handle();
  b.ApplyUpdate({.smoothing = 75, .texture = 27});
  EXPECT_GT(MaxDifference(original, render(SkinReuse::Read, SkinReuse::Apply)), 1.e-5f);
  ASSERT_NE(ws.Images().Find(grid), nullptr);
  EXPECT_EQ(ws.Images().Find(grid)->Handle(), low);
  b.ApplyUpdate({.smoothing = 21, .texture = 27});
  EXPECT_EQ(original, render(SkinReuse::Read, SkinReuse::Apply));
  a.ApplyUpdate({.smoothing = 90});
  EXPECT_GT(MaxDifference(original, render(SkinReuse::Apply, SkinReuse::Build)), 1.e-5f);
  a.ApplyUpdate({.smoothing = 40});
  EXPECT_EQ(original, render(SkinReuse::Apply, SkinReuse::Build));
  EXPECT_EQ(device.PassStats().clarity_builds, 5);
}

TEST_F(VulkanGradeDetailTest, RetouchMaskAndMixApplyOnce) {
  const auto input = MakeInput();
  const auto mask  = MakeMaskBytes(kWidth, kHeight);
  for (const bool expose : {false, true}) {
    auto       doc = multi_grade_test::MakeIdentityGradeDocument();
    const auto id  = doc.PrimaryGrade()->Id();
    Retouch(doc).ApplyUpdate({.smoothing = 80, .brightness = 35});
    if (expose) {
      multi_grade_test::GradeAdjustment<ExposureModel>(doc, id, type_ids::Exposure())
          .SetValue(0.75F);
    }
    VulkanRenderDevice device;
    const auto         full = RenderGrades(device, doc, input);
    ASSERT_GT(MaxDifference(full.output, full.input), 0.001F);
    MaskModel radial;
    radial.id     = MaskId{"mask.radial"};
    radial.source = RadialMaskSource{};
    (void)grade_mask_test::AddMask(*doc.PrimaryGrade(), std::move(radial));
    doc.MarkTopologyChanged();
    doc.PrimaryGrade()->SetMix(0.4F);
    CurveInputHistogramRecord histogram{id};
    PipelinePointSampleRecord sample{PipelineSampleStage::GradeHlsInput, id, 0.25F, 0.5F};
    const auto part = RenderMaskedGrades(device, doc, input, {&mask}, &histogram, &sample);
    EXPECT_EQ(part.result.detail_pass_count, 1U);
    EXPECT_EQ(part.result.pointwise_dispatch_count, 1U);
    ExpectFiniteImage("partial", part.output, kWidth, kHeight);
    ASSERT_TRUE(histogram.recorded);
    ASSERT_TRUE(sample.recorded);
    const auto point = PipelinePointSampleFromSums(sample, ReadPipelinePointSampleSums(device));
    ASSERT_TRUE(point);
    ASSERT_EQ(point->pixel_count, 25U);
    for (unsigned c = 0; c < 3; ++c) {
      double sum = 0;
      for (unsigned y = kHeight / 2 - 2; y <= kHeight / 2 + 2; ++y)
        for (unsigned x = kWidth / 4 - 2; x <= kWidth / 4 + 2; ++x)
          sum += full.output[(y * kWidth + x) * 4 + c];
      EXPECT_NEAR(point->rgb[c], sum / 25, 1e-5);
    }
    struct Rgb {
      float r, g, b;
    };
    std::vector<Rgb> pixels(mask.size());
    float            error = 0;
    for (std::size_t i = 0; i < mask.size(); ++i) {
      const auto j         = 4 * i;
      pixels[i]            = {full.output[j], full.output[j + 1], full.output[j + 2]};
      const float coverage = 0.4F * static_cast<float>(mask[i]) / 255;
      for (unsigned c = 0; c < 4; ++c) {
        const auto expected = std::lerp(full.input[j + c], full.output[j + c], coverage);
        error               = std::max(error, std::abs(part.output[j + c] - expected));
        if (coverage == 0) ASSERT_EQ(part.output[j + c], full.input[j + c]);
      }
    }
    EXPECT_LT(error, 2.0e-6F);
    EXPECT_EQ(ReadCurveInputHistogramCounts(device, id),
              curve_histogram_test::ReferenceCounts(pixels, kWidth, kHeight));
    const auto without_observations = RenderGrades(device, doc, input, &mask);
    EXPECT_EQ(without_observations.output, part.output);
  }
}

TEST_F(VulkanGradeDetailTest, RetouchScratchMatchesPlacement) {
  constexpr unsigned    width = 97, height = 65;
  constexpr std::size_t bytes   = width * height * 3 * sizeof(float);
  constexpr auto        aligned = (bytes + 255U) & ~std::size_t{255};
  const auto            input   = MakeInput(width, height);
  for (const bool exact : {false, true}) {
    auto               doc     = multi_grade_test::MakeIdentityGradeDocument();
    auto&              retouch = Retouch(doc);
    VulkanRenderDevice device;
    auto&              arena = device.Workspace().TransientBuffers();
    arena.SetAllocationPolicy(exact ? TransientAllocationPolicy::ExactRelease
                                    : TransientAllocationPolicy::SessionPacked);
    PipelineApplyRequest request;
    request.role = exact ? ExecutorRole::Batch : ExecutorRole::Interactive;
    if (exact) request.geometry.resolution.quality = RenderQuality::Export;
    const auto forecast = [&] {
      const auto plan = GraphCompiler::Compile(doc, input.CompileSource(), request.geometry);
      return DescribeSceneMemory(plan, doc, request, VulkanInputRequirements);
    };
    retouch.ApplyUpdate({.radius = 64});
    for (const float mix : {1.0F, 0.0F}) {
      if (mix == 0) retouch.ApplyUpdate({.smoothing = 85});
      doc.PrimaryGrade()->SetMix(mix);
      const auto idle = forecast();
      ASSERT_TRUE(idle.plan) << idle.reason;
      for (const auto& event : idle.plan->events)
        EXPECT_FALSE(event.plane && event.plane->owner.starts_with("Skin "));
      const auto bypass = RenderGrades(device, doc, input);
      EXPECT_EQ(bypass.output, bypass.input);
      EXPECT_EQ(arena.Snapshot().requested_bytes, 0U);
      EXPECT_EQ(arena.capacity_bytes(), 0U);
    }
    doc.PrimaryGrade()->SetMix(1);
    const auto active = forecast();
    ASSERT_TRUE(active.plan) << active.reason;
    std::vector<std::size_t> ranges;
    std::vector<std::size_t> releases;
    const auto&              plan = *active.plan;
    for (const auto& event : plan.events) {
      if (event.plane && event.plane->owner.starts_with("Skin ")) {
        ASSERT_TRUE(event.range);
        EXPECT_EQ(event.plane->bytes, bytes);
        EXPECT_EQ(event.plane->offset, exact ? 0 : ranges.size() * aligned);
        const auto& range = plan.ranges[*event.range];
        EXPECT_EQ(range.allocation.bytes, exact ? aligned : 16U << 20);
        ranges.push_back(*event.range);
      }
      if (event.action == InputAction::LastUse && event.range &&
          std::ranges::find(ranges, *event.range) != ranges.end()) {
        EXPECT_EQ(ranges.size(), 4U);
        releases.push_back(*event.range);
      }
    }
    ASSERT_EQ(ranges.size(), 4U);
    if (exact) {
      ASSERT_EQ(releases.size(), 4U);
      EXPECT_EQ(releases, (std::vector<std::size_t>{ranges[2], ranges[3], ranges[0], ranges[1]}));
      for (unsigned i = 0; i < 4; ++i)
        for (unsigned j = 0; j < i; ++j)
          EXPECT_NE(plan.ranges[ranges[i]].backing, plan.ranges[ranges[j]].backing);
    } else {
      EXPECT_EQ(std::ranges::count(ranges, ranges.front()), 4);
    }
    const auto image = RenderGrades(device, doc, input);
    ExpectFiniteImage("retouch", image.output, width, height);
    EXPECT_GT(MaxDifference(image.output, image.input), 0.0001F);
    const auto stats = arena.Snapshot();
    EXPECT_EQ(stats.requested_bytes, 4 * bytes);
    EXPECT_EQ(stats.padding_bytes, exact ? 0 : 3 * (aligned - bytes));
    EXPECT_EQ(stats.used_bytes, 0U);
    EXPECT_EQ(stats.slab_count, exact ? 0U : 1U);
    EXPECT_EQ(arena.peak_capacity_bytes(), exact ? 4 * aligned : 16U << 20);
    std::printf("Retouch exact %d requested %zu padding %zu peak %zu remaining %zu\n", exact,
                stats.requested_bytes, stats.padding_bytes, arena.peak_capacity_bytes(),
                stats.used_bytes);
  }
}

TEST_F(VulkanGradeDetailTest, RetouchFeedsClarityThenSharpenAcrossGradeBoundaries) {
  const auto input = MakeInput();
  auto       doc   = multi_grade_test::MakeIdentityGradeDocument();
  const auto first = doc.PrimaryGrade()->Id();
  Retouch(doc).ApplyUpdate({.smoothing = 100, .radius = 6.5F, .rosiness = 60});
  GradeClarity(doc, first).SetValue(70);
  GradeSharpen(doc).SetAmount(60);
  VulkanRenderDevice device;
  const auto         combined = RenderGrades(device, doc, input);
  EXPECT_EQ(combined.result.detail_pass_count, 3U);
  ExpectFiniteImage("combined", combined.output, kWidth, kHeight);
  GradeClarity(doc, first).SetValue(0);
  GradeSharpen(doc).SetAmount(0);
  multi_grade_test::AddCleanGradesBeforeDrt(doc, {"clarity", "sharpen"});
  GradeClarity(doc, NodeId{"clarity"}).SetValue(70);
  multi_grade_test::GradeAdjustment<GradeSharpenModel>(doc, NodeId{"sharpen"},
                                                       type_ids::GradeSharpen())
      .SetAmount(60);
  const auto split = RenderGrades(device, doc, input);
  EXPECT_EQ(split.output, combined.output);
  auto& second = multi_grade_test::GradeAdjustment<GradeSkinRetouchModel>(
      doc, NodeId{"clarity"}, type_ids::GradeSkinRetouch());
  second.ApplyUpdate({.smoothing = 80, .brightness = -40});
  const auto both = RenderGrades(device, doc, input);
  ExpectFiniteImage("consecutive", both.output, kWidth, kHeight);
  EXPECT_GT(MaxDifference(both.output, split.output), 0.001F);
  EXPECT_EQ(RenderGrades(device, doc, input).output, both.output);
}

TEST_F(VulkanGradeDetailTest, GradeSharpenRunsFirstInItsGrade) {
  const auto input    = MakeInput();
  auto       document = multi_grade_test::MakeIdentityGradeDocument();
  multi_grade_test::GradeAdjustment<ExposureModel>(document, document.PrimaryGrade()->Id(),
                                                   type_ids::Exposure())
      .SetValue(0.5F);
  VulkanRenderDevice device;
  const auto         flat = RenderGrades(device, document, input);
  EXPECT_EQ(flat.result.detail_pass_count, 0U);
  EXPECT_EQ(flat.result.pointwise_dispatch_count, 1U);

  GradeSharpen(document).SetAmount(60.0F);
  GradeSharpen(document).SetRadius(2.0F);
  const auto sharpened = RenderGrades(device, document, input);
  EXPECT_EQ(sharpened.result.detail_pass_count, 1U);
  EXPECT_EQ(sharpened.result.pointwise_dispatch_count, 1U);
  ExpectFiniteImage("sharpened", sharpened.output, kWidth, kHeight);
  EXPECT_GT(MaxDifference(sharpened.output, flat.output), 1.0e-3F);
}

TEST_F(VulkanGradeDetailTest, ZeroMixAndHiddenGradesRunNoDetailPass) {
  const auto input    = MakeInput();
  auto       document = multi_grade_test::MakeIdentityGradeDocument();
  GradeSharpen(document).SetAmount(60.0F);
  document.PrimaryGrade()->SetMix(0.0F);
  VulkanRenderDevice device;
  const auto         zero_mix = RenderGrades(device, document, input);
  EXPECT_EQ(zero_mix.result.detail_pass_count, 0U);
  EXPECT_EQ(zero_mix.result.pointwise_dispatch_count, 0U);
  EXPECT_EQ(MaxDifference(zero_mix.output, zero_mix.input), 0.0F);

  document.PrimaryGrade()->SetMix(1.0F);
  document.PrimaryGrade()->SetEnabled(false);
  const auto plan = Compile(document, input);
  EXPECT_EQ(plan.FirstGrade(), nullptr);
}

// A Grade with only Grade Sharpen: outside the mask the output is the Grade input; at partial
// coverage the change scales with the coverage, and the mix multiplies it once more.
TEST_F(VulkanGradeDetailTest, MaskAndMixApplyTheChangeOnce) {
  const auto input    = MakeInput();
  auto       document = multi_grade_test::MakeIdentityGradeDocument();
  GradeSharpen(document).SetAmount(80.0F);
  GradeSharpen(document).SetRadius(2.0F);
  const auto         mask = MakeMaskBytes(kWidth, kHeight);
  VulkanRenderDevice device;
  const auto         full = RenderGrades(device, document, input);
  // A Mask in the document compiles the mask output; the test writes its R8 image.
  MaskModel          radial;
  radial.id     = MaskId{"mask.radial"};
  radial.source = RadialMaskSource{};
  (void)grade_mask_test::AddMask(*document.PrimaryGrade(), std::move(radial));
  document.MarkTopologyChanged();
  const auto masked = RenderGrades(device, document, input, &mask);
  document.PrimaryGrade()->SetMix(0.5F);
  const auto half_mix = RenderGrades(device, document, input, &mask);

  const auto at       = [](std::uint32_t x, std::uint32_t y, std::uint32_t c) {
    return (static_cast<std::size_t>(y) * kWidth + x) * 4 + c;
  };
  float uncovered = 0.0F;
  float covered   = 0.0F;
  for (std::uint32_t y = 0; y < kHeight; ++y) {
    for (std::uint32_t x = 0; x < kWidth; ++x) {
      for (std::uint32_t c = 0; c < 3; ++c) {
        if (y < kHeight / 4) {
          uncovered = std::max(uncovered,
                               std::fabs(masked.output[at(x, y, c)] - masked.input[at(x, y, c)]));
        } else if (y >= 3 * kHeight / 4) {
          covered =
              std::max(covered, std::fabs(masked.output[at(x, y, c)] - full.output[at(x, y, c)]));
        }
      }
    }
  }
  EXPECT_EQ(uncovered, 0.0F) << "the Grade changes pixels outside its mask";
  EXPECT_LT(covered, 1.0e-6F) << "full coverage differs from the unmasked Grade";

  // Partial coverage: the change is the coverage times the full change, and the mix halves it.
  double compared = 0.0;
  for (std::uint32_t y = kHeight / 4; y < 3 * kHeight / 4; ++y) {
    for (std::uint32_t x = 0; x < kWidth; ++x) {
      const float coverage = static_cast<float>(255U * x / (kWidth - 1)) / 255.0F;
      for (std::uint32_t c = 0; c < 3; ++c) {
        const float change = full.output[at(x, y, c)] - full.input[at(x, y, c)];
        EXPECT_NEAR(masked.output[at(x, y, c)] - masked.input[at(x, y, c)], coverage * change,
                    2.0e-6F)
            << x << "," << y;
        EXPECT_NEAR(half_mix.output[at(x, y, c)] - half_mix.input[at(x, y, c)],
                    0.5F * coverage * change, 2.0e-6F)
            << x << "," << y;
        compared += std::fabs(change);
      }
    }
  }
  EXPECT_GT(compared, 1.0e-2) << "Grade Sharpen does not change the partially covered rows";
}

// Without the Local Laplacian stage the curve input is the Grade Sharpen output before the mix.
TEST_F(VulkanGradeDetailTest, CurveInputHistogramCountsTheSharpenedImage) {
  const auto input    = MakeInput(320, 240);
  auto       document = multi_grade_test::MakeIdentityGradeDocument();
  GradeSharpen(document).SetAmount(100.0F);
  GradeSharpen(document).SetRadius(3.0F);
  document.PrimaryGrade()->SetMix(0.6F);
  VulkanRenderDevice        device;
  CurveInputHistogramRecord record{document.PrimaryGrade()->Id()};
  const auto                images = RenderGrades(device, document, input, nullptr, &record);
  ASSERT_TRUE(record.recorded);
  const auto counts = ReadCurveInputHistogramCounts(device, record.grade_id);

  document.PrimaryGrade()->SetMix(1.0F);
  const auto unmixed = RenderGrades(device, document, input);
  struct Rgb {
    float r = 0.0F;
    float g = 0.0F;
    float b = 0.0F;
  };
  const auto pixels_of = [](const std::vector<float>& image) {
    std::vector<Rgb> pixels(image.size() / 4);
    for (std::size_t i = 0; i < pixels.size(); ++i) {
      pixels[i] = {image[i * 4], image[i * 4 + 1], image[i * 4 + 2]};
    }
    return pixels;
  };
  EXPECT_EQ(counts, curve_histogram_test::ReferenceCounts(pixels_of(unmixed.output), 320, 240));
  EXPECT_NE(counts, curve_histogram_test::ReferenceCounts(pixels_of(images.input), 320, 240));
}

/// One render through the Vulkan renderer: host display pixels and the geometry it returns.
struct HostRender {
  std::vector<float>     pixels;
  ResolvedRenderGeometry geometry;
};

auto RenderDisplay(VulkanRenderer& renderer, const PipelineDocument& document,
                   const std::shared_ptr<const PreparedRawInput>& input,
                   const RenderRequest&                           geometry) -> HostRender {
  PipelineApplyRequest request;
  request.role                = ExecutorRole::Batch;
  request.decode_res          = DecodeRes::FULL;
  request.geometry            = geometry;
  request.require_host_output = true;
  request.prepared_input      = input;
  const auto snapshot         = PipelineGraphSnapshot::Preview(
      document.Freeze(), 1, PipelineLineageId::Next(), transaction_chain_hash_t{});
  auto       rendered = renderer.RenderImage(*snapshot, nullptr, request);
  HostRender result;
  result.geometry = rendered.geometry;
  const auto& mat = rendered.pixels->GetCPUData();
  result.pixels.assign(reinterpret_cast<const float*>(mat.data),
                       reinterpret_cast<const float*>(mat.data) + mat.total() * 4);
  return result;
}

TEST_F(VulkanGradeDetailTest, RetouchRenderRetriesOnceAndKeepsThePreviousHostFrameOnFailure) {
  struct ClearFault {
    ~ClearFault() { vulkan::ClearVulkanTestFault(); }
  } clear_fault;
  auto doc = multi_grade_test::MakeIdentityGradeDocument();
  Retouch(doc).ApplyUpdate({.smoothing = 75, .rosiness = 20});
  PipelineApplyRequest request;
  request.role                = ExecutorRole::Batch;
  request.decode_res          = DecodeRes::FULL;
  request.require_host_output = true;
  request.prepared_input      = std::make_shared<const PreparedRawInput>(MakeInput());
  VulkanRenderer renderer(request.role);
  const auto     render = [&] {
    const auto snapshot = PipelineGraphSnapshot::Preview(doc.Freeze(), 1, PipelineLineageId::Next(),
                                                             transaction_chain_hash_t{});
    return renderer.RenderImage(*snapshot, nullptr, request).pixels;
  };
  const auto pixels = [](const auto& frame) {
    const auto& mat = frame->GetCPUData();
    return std::span(reinterpret_cast<const float*>(mat.data), mat.total() * 4);
  };
  vulkan::SetVulkanTestFault(ErrorCategory::OutOfDeviceMemory, 1);
  const auto previous = render();
  ASSERT_TRUE(previous);
  EXPECT_FALSE(vulkan::ConsumeVulkanTestFault(ErrorCategory::OutOfDeviceMemory));
  ExpectFiniteImage("recovered", pixels(previous), kWidth, kHeight);
  const std::vector<float> saved(pixels(previous).begin(), pixels(previous).end());
  Retouch(doc).ApplyUpdate({.brightness = 65});
  renderer.ReleaseDeviceResources();
  // A third attempt would succeed. Both injected failures must reach the allocator.
  vulkan::SetVulkanTestFault(ErrorCategory::OutOfDeviceMemory, 2);
  try {
    (void)render();
    FAIL() << "The second device failure must reach the caller";
  } catch (const std::exception& error) {
    EXPECT_EQ(ErrorRecordFromException(error).category, ErrorCategory::OutOfDeviceMemory)
        << error.what();
  }
  EXPECT_FALSE(vulkan::ConsumeVulkanTestFault(ErrorCategory::OutOfDeviceMemory));
  EXPECT_TRUE(std::ranges::equal(saved, pixels(previous)));
  const auto next = render();
  ASSERT_TRUE(next);
  ExpectFiniteImage("next", pixels(next), kWidth, kHeight);
  EXPECT_GT(MaxDifference(saved, pixels(next)), 0.001F);
}

TEST_F(VulkanGradeDetailTest, RetouchRegionMatchesFullFrame) {
  constexpr unsigned w = 1024, h = 768;
  const auto         input = std::make_shared<const PreparedRawInput>(MakeInput(w, h));
  auto               doc   = multi_grade_test::MakeIdentityGradeDocument();
  VulkanRenderer     renderer(ExecutorRole::Batch);
  const auto         neutral = RenderDisplay(renderer, doc, input, {});
  struct Region {
    unsigned x, y, width, height;
  };
  for (auto mode : {SkinRetouchMode::NeutralGray, SkinRetouchMode::FrequencySeparation}) {
    Retouch(doc).ApplyUpdate({mode, 100, 25, 64, 80, 70, 20, 15, 5});
    const auto full = RenderDisplay(renderer, doc, input, {});
    ExpectFiniteImage("full", full.pixels, w, h);
    EXPECT_GT(MaxDifference(neutral.pixels, full.pixels), 0.001F);
    float error = 0;
    for (const Region region :
         {Region{0, 0, 51, 37}, Region{w - 51, 0, 51, 37}, Region{0, h - 37, 51, 37},
          Region{w - 51, h - 37, 51, 37}, Region{425, 347, 87, 73}, Region{512, 347, 93, 73},
          Region{425, 420, 87, 49}}) {
      RenderRequest request;
      request.view.visible_rect_in_edit_space =
          NormalizedRect{float(region.x) / w, float(region.y) / h, float(region.width) / w,
                         float(region.height) / h};
      request.view.viewport_extent = Extent2D{region.width, region.height};
      const auto plan              = GraphCompiler::Compile(doc, input->CompileSource(), request);
      EXPECT_LT(plan.geometry.render_extent.width, w);
      EXPECT_GE(plan.geometry.render_extent.width, region.width + 140U);
      const auto part = RenderDisplay(renderer, doc, input, request);
      ASSERT_EQ(part.geometry.render_extent, (Extent2D{region.width, region.height}));
      ExpectFiniteImage("region", part.pixels, region.width, region.height);
      for (unsigned y = 0; y < region.height; ++y) {
        const auto a = std::span(part.pixels).subspan(y * region.width * 4, region.width * 4);
        const auto b =
            std::span(full.pixels).subspan(((region.y + y) * w + region.x) * 4, region.width * 4);
        error = std::max(error, MaxDifference(a, b));
      }
    }
    std::printf("Retouch region max error %.9g\n", error);
    EXPECT_LT(error, 1.0e-5F);
  }
}

// A region render reads the pixels around its region that the neighborhood operations need, so it
// equals the same pixels of the full render, also at its borders and at an odd origin.
TEST_F(VulkanGradeDetailTest, RegionRenderEqualsTheFullRenderAtItsBorders) {
  constexpr std::uint32_t kFullWidth  = 192;
  constexpr std::uint32_t kFullHeight = 128;
  const auto input = std::make_shared<const PreparedRawInput>(MakeInput(kFullWidth, kFullHeight));
  auto       document = multi_grade_test::MakeIdentityGradeDocument();
  GradeSharpen(document).SetAmount(80.0F);
  GradeSharpen(document).SetRadius(4.0F);
  auto* post =
      dynamic_cast<SharpenModel*>(document.Drt()->FindAdjustmentByType(type_ids::Sharpen()));
  ASSERT_NE(post, nullptr);
  post->SetAmount(50.0F);
  post->SetRadius(2.0F);

  VulkanRenderer renderer(ExecutorRole::Batch);
  const auto     full = RenderDisplay(renderer, document, input, RenderRequest{});
  ASSERT_EQ(full.pixels.size(), static_cast<std::size_t>(kFullWidth) * kFullHeight * 4);

  constexpr std::uint32_t kX = 61;
  constexpr std::uint32_t kY = 47;
  constexpr std::uint32_t kW = 50;
  constexpr std::uint32_t kH = 34;
  RenderRequest           region;
  region.view.visible_rect_in_edit_space =
      NormalizedRect{static_cast<float>(kX) / kFullWidth, static_cast<float>(kY) / kFullHeight,
                     static_cast<float>(kW) / kFullWidth, static_cast<float>(kH) / kFullHeight};
  region.view.viewport_extent = Extent2D{kW, kH};
  const auto part             = RenderDisplay(renderer, document, input, region);
  ASSERT_EQ(part.geometry.render_extent, (Extent2D{kW, kH}));
  ASSERT_EQ(part.pixels.size(), static_cast<std::size_t>(kW) * kH * 4);

  float border   = 0.0F;
  float interior = 0.0F;
  for (std::uint32_t y = 0; y < kH; ++y) {
    for (std::uint32_t x = 0; x < kW; ++x) {
      const bool at_border = x < 12 || y < 12 || x + 12 >= kW || y + 12 >= kH;
      for (std::uint32_t c = 0; c < 4; ++c) {
        const float a = part.pixels[(static_cast<std::size_t>(y) * kW + x) * 4 + c];
        const float b =
            full.pixels[(static_cast<std::size_t>(y + kY) * kFullWidth + x + kX) * 4 + c];
        (at_border ? border : interior) = std::max(at_border ? border : interior, std::fabs(a - b));
      }
    }
  }
  EXPECT_LT(interior, 1.0e-5F);
  EXPECT_LT(border, 1.0e-5F) << "the region render clamps its neighborhood at its border";
}

// Grade Clarity and Grade Sharpen are two Detail passes at the head of the Grade, before its tone.
TEST_F(VulkanGradeDetailTest, GradeClarityAndGradeSharpenRunAsTwoDetailPasses) {
  const auto input    = MakeInput();
  auto       document = multi_grade_test::MakeIdentityGradeDocument();
  const auto grade_id = document.PrimaryGrade()->Id();
  multi_grade_test::GradeAdjustment<ExposureModel>(document, grade_id, type_ids::Exposure())
      .SetValue(0.5F);
  VulkanRenderDevice device;
  const auto         flat = RenderGrades(device, document, input);
  GradeClarity(document, grade_id).ApplyUpdate(ClarityUpdate{70.0F, 6.0F, 100.0F, 75.0F});
  const auto clarity = RenderGrades(device, document, input);
  EXPECT_EQ(clarity.result.detail_pass_count, 1U);
  EXPECT_EQ(clarity.result.pointwise_dispatch_count, 1U);
  GradeSharpen(document).SetAmount(60.0F);
  GradeSharpen(document).SetRadius(2.0F);
  const auto both = RenderGrades(device, document, input);
  EXPECT_EQ(both.result.detail_pass_count, 2U);
  EXPECT_EQ(both.result.pointwise_dispatch_count, 1U);
  ExpectFiniteImage("clarity", clarity.output, kWidth, kHeight);
  ExpectFiniteImage("clarity and sharpen", both.output, kWidth, kHeight);
  EXPECT_GT(MaxDifference(clarity.output, flat.output), 1.0e-3F);
  EXPECT_GT(MaxDifference(both.output, clarity.output), 1.0e-3F);
}

// A Grade with only Grade Clarity: outside the mask the output is the Grade input; at partial
// coverage the change scales with the coverage, and the mix multiplies it once more.
TEST_F(VulkanGradeDetailTest, MaskAndMixApplyTheClarityChangeOnce) {
  const auto input    = MakeInput();
  auto       document = multi_grade_test::MakeIdentityGradeDocument();
  GradeClarity(document, document.PrimaryGrade()->Id())
      .ApplyUpdate(ClarityUpdate{-80.0F, 6.0F, 0.0F, 75.0F});
  const auto         mask = MakeMaskBytes(kWidth, kHeight);
  VulkanRenderDevice device;
  const auto         full = RenderGrades(device, document, input);
  MaskModel          radial;
  radial.id     = MaskId{"mask.radial"};
  radial.source = RadialMaskSource{};
  (void)grade_mask_test::AddMask(*document.PrimaryGrade(), std::move(radial));
  document.MarkTopologyChanged();
  const auto masked = RenderGrades(device, document, input, &mask);
  document.PrimaryGrade()->SetMix(0.5F);
  const auto half_mix = RenderGrades(device, document, input, &mask);

  const auto at       = [](std::uint32_t x, std::uint32_t y, std::uint32_t c) {
    return (static_cast<std::size_t>(y) * kWidth + x) * 4 + c;
  };
  double compared = 0.0;
  for (std::uint32_t y = 0; y < kHeight; ++y) {
    for (std::uint32_t x = 0; x < kWidth; ++x) {
      const float coverage =
          y < kHeight / 4
              ? 0.0F
              : (y >= 3 * kHeight / 4 ? 1.0F
                                      : static_cast<float>(255U * x / (kWidth - 1)) / 255.0F);
      for (std::uint32_t c = 0; c < 3; ++c) {
        const float change = full.output[at(x, y, c)] - full.input[at(x, y, c)];
        EXPECT_NEAR(masked.output[at(x, y, c)] - masked.input[at(x, y, c)], coverage * change,
                    2.0e-6F)
            << x << "," << y;
        EXPECT_NEAR(half_mix.output[at(x, y, c)] - half_mix.input[at(x, y, c)],
                    0.5F * coverage * change, 2.0e-6F)
            << x << "," << y;
        compared += std::fabs(change);
      }
    }
  }
  EXPECT_GT(compared, 1.0e-2) << "Grade Clarity does not change the image";
}

// Two masked Grades with Clarity: where neither mask covers, the output is the input; where only
// the first covers, it is the first Grade alone; the second Grade reads the output of the first.
TEST_F(VulkanGradeDetailTest, ConsecutiveMaskedGradesApplyClarityInOrder) {
  const auto input    = MakeInput();
  auto       document = multi_grade_test::MakeIdentityGradeDocument();
  multi_grade_test::AddCleanGradesBeforeDrt(document, {"grade.b"});
  const NodeId first = document.PrimaryGrade()->Id();
  const NodeId second{"grade.b"};
  for (const auto& id : {first, second}) {
    MaskModel radial;
    radial.id     = MaskId{"mask.radial"};
    radial.source = RadialMaskSource{};
    (void)grade_mask_test::AddMask(*multi_grade_test::GradeNode(document, id.Value()),
                                   std::move(radial));
  }
  document.MarkTopologyChanged();
  // The first Grade covers the top half, the second the left half.
  std::vector<std::byte> top(static_cast<std::size_t>(kWidth) * kHeight);
  std::vector<std::byte> left(top.size());
  for (std::uint32_t y = 0; y < kHeight; ++y) {
    for (std::uint32_t x = 0; x < kWidth; ++x) {
      top[static_cast<std::size_t>(y) * kWidth + x] =
          static_cast<std::byte>(y < kHeight / 2 ? 255U : 0U);
      left[static_cast<std::size_t>(y) * kWidth + x] =
          static_cast<std::byte>(x < kWidth / 2 ? 255U : 0U);
    }
  }
  const std::vector<const std::vector<std::byte>*> masks = {&top, &left};
  VulkanRenderDevice                               device;
  GradeClarity(document, first).ApplyUpdate(ClarityUpdate{80.0F, 6.0F, 0.0F, 50.0F});
  const auto first_only = RenderMaskedGrades(device, document, input, masks);
  GradeClarity(document, second).ApplyUpdate(ClarityUpdate{-80.0F, 6.0F, 0.0F, 50.0F});
  const auto both = RenderMaskedGrades(device, document, input, masks);
  GradeClarity(document, first).SetValue(0.0F);
  const auto second_only = RenderMaskedGrades(device, document, input, masks);

  const auto at          = [](std::uint32_t x, std::uint32_t y, std::uint32_t c) {
    return (static_cast<std::size_t>(y) * kWidth + x) * 4 + c;
  };
  float  uncovered = 0.0F, first_part = 0.0F, first_change = 0.0F;
  double order = 0.0;
  for (std::uint32_t y = 0; y < kHeight; ++y) {
    for (std::uint32_t x = 0; x < kWidth; ++x) {
      for (std::uint32_t c = 0; c < 3; ++c) {
        const auto index = at(x, y, c);
        if (y >= kHeight / 2 && x >= kWidth / 2) {
          uncovered = std::max(uncovered, std::fabs(both.output[index] - both.input[index]));
        } else if (y < kHeight / 2 && x >= kWidth / 2) {
          first_part =
              std::max(first_part, std::fabs(both.output[index] - first_only.output[index]));
          first_change =
              std::max(first_change, std::fabs(first_only.output[index] - first_only.input[index]));
        } else if (y >= kHeight / 2 && x < kWidth / 2) {
          // Only the second mask covers, but the second Grade reads the first Grade output
          // across the top edge of its region.
          order = std::max(order, static_cast<double>(
                                      std::fabs(both.output[index] - second_only.output[index])));
        }
      }
    }
  }
  EXPECT_EQ(uncovered, 0.0F);
  EXPECT_EQ(first_part, 0.0F);
  EXPECT_GT(first_change, 1.0e-3F);
  EXPECT_GT(order, 1.0e-4) << "the second Grade does not read the first Grade output";
}

TEST_F(VulkanGradeDetailTest, ColdDetailAndResizedViewsShareOnlyCurrentSpatialReferences) {
  auto       doc     = multi_grade_test::MakeIdentityGradeDocument();
  const auto input   = MakeInput(769, 513);
  const auto id      = doc.PrimaryGrade()->Id();
  auto&      clarity = GradeClarity(doc, id);
  auto& shadows = multi_grade_test::GradeAdjustment<ShadowsModel>(doc, id, type_ids::Shadows());
  auto& post = dynamic_cast<ClarityModel&>(*doc.Drt()->FindAdjustmentByType(type_ids::Clarity()));
  clarity.SetValue(45);
  post.SetValue(-30);
  shadows.SetValue(50);
  VulkanRenderDevice   device;
  const auto&          stats = device.PassStats();
  auto&                ws    = device.Workspace();
  PipelineApplyRequest request;
  auto                 render = [&](FrameRole role, unsigned edge, NormalizedRect rect = {}) {
    request.geometry.view.visible_rect_in_edit_space = rect;
    request.geometry.resolution.max_edge             = edge;
    request.submission.metadata.frame_role           = role;
    const auto plan = GraphCompiler::Compile(doc, input.CompileSource(), request.geometry);
    const auto output = device.Execute(
        plan, input, doc, true, TransientAllocationPolicy::SessionPacked,
        ResultPersistenceScopeForRole(role), nullptr, nullptr, nullptr, nullptr, &request);
    device.WaitIdle();
    auto pixels = DownloadImage(device, output);
    ExpectFiniteImage("spatial references", pixels, plan.geometry.render_extent.width,
                                      plan.geometry.render_extent.height);
    ExpectInRange("spatial references", pixels, -0.1f, 1.1f);
    return pixels;
  };
  const NormalizedRect center{.25f, .25f, .5f, .5f};
  using enum FrameRole;
  const auto cold = render(DetailPatch, 0, center);
  EXPECT_EQ(stats.clarity_builds, 2);
  EXPECT_EQ(stats.tone_source_builds, 1);
  EXPECT_EQ(stats.tone_result_builds, 1);
  EXPECT_EQ(stats.clarity_samples, 2);
  render(InteractivePrimary, 320);
  render(QualityBase, 640);
  for (float x : {0.f, .5f})
    for (float y : {0.f, .5f}) render(DetailPatch, 240, {x, y, .5f, .5f});
  EXPECT_EQ(render(DetailPatch, 0, center), cold);
  EXPECT_EQ(stats.clarity_builds, 2);
  EXPECT_EQ(stats.tone_result_builds, 1);
  EXPECT_GE(stats.tone_samples, 8);
  shadows.SetValue(70);
  render(QualityBase, 480);
  EXPECT_EQ(stats.tone_source_builds, 1);
  EXPECT_EQ(stats.tone_result_builds, 2);
  EXPECT_EQ(stats.clarity_builds, 3);
  EXPECT_GT(MaxDifference(render(DetailPatch, 0, center), cold), 1.e-4f);
  doc.PrimaryGrade()->SetMix(.5f);
  render(DetailPatch, 0, center);
  EXPECT_EQ(stats.clarity_builds, 4);
  EXPECT_EQ(stats.tone_result_builds, 2);
  clarity.SetValue(-30);
  render(QualityBase, 480);
  render(DetailPatch, 0, center);
  EXPECT_EQ(stats.clarity_builds, 6);
  EXPECT_EQ(stats.tone_source_builds, 2);
  doc.Geometry().SetRotationDegrees(4);
  render(DetailPatch, 0, center);
  EXPECT_EQ(stats.clarity_builds, 8);
  EXPECT_EQ(stats.tone_source_builds, 3);
  doc.Geometry().SetCropRect({.1f, .1f, .8f, .8f});
  render(DetailPatch, 0, center);
  EXPECT_EQ(stats.clarity_builds, 10);
  EXPECT_EQ(stats.tone_source_builds, 4);

  auto& exposure = multi_grade_test::GradeAdjustment<ExposureModel>(doc, id, type_ids::Exposure());
  const auto prior = render(DetailPatch, 120, center);
  const auto edit  = [&](float value) {
    exposure.SetValue(value);
    render(QualityBase, 480);
    return render(DetailPatch, 120, center);
  };
  const auto changed = edit(.5f);
  EXPECT_GT(MaxDifference(changed, prior), .001f);
  EXPECT_EQ(edit(0.f), prior);
  EXPECT_EQ(edit(.5f), changed);
  // Exposure follows Grade Clarity and precedes Shadows and Post Clarity.
  EXPECT_EQ(stats.clarity_builds, 13);
  EXPECT_EQ(stats.tone_source_builds, 7);
  Retouch(doc).ApplyUpdate({.smoothing = 20, .brightness = 10});
  render(QualityBase, 480);
  render(DetailPatch, 120, center);
  EXPECT_EQ(stats.clarity_builds, 15);
  EXPECT_EQ(stats.tone_source_builds, 8);

  const auto reference = ClarityReferenceId(id);
  ws.Images().DropPublished(reference);
  request.cancel_requested = [] { return true; };
  EXPECT_THROW(render(DetailPatch, 120, center), RenderCancelled);
  EXPECT_EQ(ws.Images().PublishedRevision(reference), 0);
  EXPECT_FALSE(ws.IsRendering());
  request.cancel_requested = {};
  ws.Device().SetMemoryLimitBytes(1);
  try {
    render(DetailPatch, 120, center);
    FAIL() << "A single byte cannot admit the missing reference";
  } catch (const std::runtime_error& e) {
    EXPECT_NE(std::string(e.what()).find("DeviceLimit"), std::string::npos) << e.what();
  }
  EXPECT_EQ(ws.Images().PublishedRevision(reference), 0);
  for (const bool grid : {false, true}) {
    const SkinCache cache{.grid = grid};
    for (unsigned plane = 0; plane < 3; ++plane)
      EXPECT_EQ(ws.Images().PublishedRevision(cache.Id(id, plane)), 0);
  }
  ws.Device().SetMemoryLimitBytes(512U << 20);
  render(DetailPatch, 120, center);
  EXPECT_NE(ws.Images().PublishedRevision(reference), 0);
}

TEST_F(VulkanGradeDetailTest, ReducedClarityMatchesAdjacentNativeRegionsAndImageEdges) {
  constexpr unsigned   width = 4609, height = 513;
  const auto           input   = MakeInput(width, height);
  auto                 doc     = multi_grade_test::MakeIdentityGradeDocument();
  auto&                clarity = GradeClarity(doc, doc.PrimaryGrade()->Id());
  VulkanRenderDevice   device;
  PipelineApplyRequest request;
  auto                 render = [&](unsigned x, unsigned y, unsigned w, unsigned h) {
    request.geometry.view.visible_rect_in_edit_space = {float(x) / width, float(y) / height,
                                                        float(w) / width, float(h) / height};
    const auto plan = GraphCompiler::Compile(doc, input.CompileSource(), request.geometry);
    const auto out = device.Execute(
        plan, input, doc, true, TransientAllocationPolicy::SessionPacked,
        ResultPersistenceScope::AllCurrentResults, nullptr, nullptr, nullptr, nullptr, &request);
    device.WaitIdle();
    const auto pixels = DownloadImage(device, out);
    const auto size   = plan.geometry.render_extent;
    ExpectFiniteImage("Clarity grid", pixels, size.width, size.height);
    ExpectInRange("Clarity grid", pixels, -.1f, 1.1f);
    if (w < width) EXPECT_LT(size.width, width / 2);
    std::vector<float> crop;
    for (unsigned row = 0; row < h; ++row) {
      const auto start = 4 * ((row + plan.output_region.y) * size.width + plan.output_region.x);
      crop.insert(crop.end(), pixels.begin() + start, pixels.begin() + start + w * 4);
    }
    return crop;
  };
  for (float scale : {0.f, 50.f, 100.f}) {
    for (float amount : {-55.f, 65.f}) {
      clarity.ApplyUpdate({amount, scale, 65.f, 60.f});
      const auto         full = render(0, 0, width, height);
      // Independent full-resolution path. At 60% protection the maximum correction
      // is 0.13 stops at +65. Allow less than a quarter of the corresponding
      // 9.4% luminance change at an edge and less than one 8-bit code on average.
      VulkanRenderDevice native;
      const auto         output = native.Execute(Compile(doc, input), input, doc, true,
                                                 TransientAllocationPolicy::ExactRelease);
      native.WaitIdle();
      const auto original = DownloadImage(native, output);
      ASSERT_EQ(original.size(), full.size());
      ExpectFiniteImage("Native Clarity", original, width, height);
      ExpectInRange("Native Clarity", original, -.1f, 1.1f);
      double sum = 0;
      for (std::size_t i = 0; i < full.size(); ++i)
        if (i % 4 != 3) sum += std::abs(original[i] - full[i]);
      const auto native_mean = sum / (3 * width * height);
      const auto delta       = MaxDifference(original, full);
      std::printf("Native %.0f %.0f max %.9g mean %.9g\n", scale, amount, delta, native_mean);
      EXPECT_LT(delta, .02f);
      EXPECT_LT(native_mean, .003);
      const auto         builds  = device.PassStats().clarity_builds;
      double             total   = 0;
      float              largest = 0, seam = 0;
      constexpr unsigned w = 192, h = 121;
      for (const auto [x, y] :
           {std::pair{0u, 0u}, {width / 2 - w, 128u}, {width / 2, 128u}, {width - w, height - h}}) {
        const auto roi = render(x, y, w, h);
        for (unsigned i = 0; i < roi.size(); ++i) {
          if (i % 4 == 3) continue;
          const auto  dx = i / 4 % w, dy = i / (4 * w);
          const float error = std::abs(roi[i] - full[((y + dy) * width + x + dx) * 4 + i % 4]);
          total += error;
          largest = std::max(largest, error);
          if (dx == 0 || dx + 1 == w) seam = std::max(seam, error);
        }
      }
      EXPECT_EQ(device.PassStats().clarity_builds, builds);
      // Both renders sample the same reference. Allow 1/384 of an 8-bit step for
      // rounding of the inverse affine transform and the five-tap expansions.
      const auto mean = total / (4 * w * h * 3);
      std::printf("Scale %.0f amount %.0f max %.9g mean %.9g seam %.9g\n", scale, amount, largest,
                  mean, seam);
      EXPECT_LT(largest, 1.e-5f);
      EXPECT_LT(seam, 1.e-5f);
      EXPECT_LT(mean, 1.e-6);
    }
  }
}

// A region render with Grade Clarity, Grade Sharpen, and the DRT/Post Clarity reads the pixels
// around it and starts on the pyramid grid of the full render, so it equals the same pixels of the
// full render at an odd origin and at the edge of the image. Scale follows the long edge of the
// frame, not of the region (#1530); Grade Clarity at Scale 25 has an edge snap at level 0.
TEST_F(VulkanGradeDetailTest, RegionRenderWithClarityEqualsTheFullRender) {
  constexpr std::uint32_t kFullWidth  = 1024;
  constexpr std::uint32_t kFullHeight = 640;
  const auto input = std::make_shared<const PreparedRawInput>(MakeInput(kFullWidth, kFullHeight));
  auto       document = multi_grade_test::MakeIdentityGradeDocument();
  GradeClarity(document, document.PrimaryGrade()->Id())
      .ApplyUpdate(ClarityUpdate{80.0F, 25.0F, 50.0F, 75.0F});
  GradeSharpen(document).SetAmount(60.0F);
  GradeSharpen(document).SetRadius(2.0F);
  auto* post =
      dynamic_cast<ClarityModel*>(document.Drt()->FindAdjustmentByType(type_ids::Clarity()));
  ASSERT_NE(post, nullptr);
  post->SetValue(50.0F);
  post->SetScale(0.0F);

  VulkanRenderer renderer(ExecutorRole::Batch);
  const auto     full = RenderDisplay(renderer, document, input, RenderRequest{});
  ASSERT_EQ(full.pixels.size(), static_cast<std::size_t>(kFullWidth) * kFullHeight * 4);

  struct Region {
    std::uint32_t x, y, w, h;
  };
  for (const Region region : {Region{401, 300, 50, 34}, Region{3, 597, 40, 43}}) {
    RenderRequest request;
    request.view.visible_rect_in_edit_space = NormalizedRect{
        static_cast<float>(region.x) / kFullWidth, static_cast<float>(region.y) / kFullHeight,
        static_cast<float>(region.w) / kFullWidth, static_cast<float>(region.h) / kFullHeight};
    request.view.viewport_extent = Extent2D{region.w, region.h};
    const auto part              = RenderDisplay(renderer, document, input, request);
    ASSERT_EQ(part.geometry.render_extent, (Extent2D{region.w, region.h}));
    ASSERT_EQ(part.pixels.size(), static_cast<std::size_t>(region.w) * region.h * 4);
    float largest = 0.0F;
    for (std::uint32_t y = 0; y < region.h; ++y) {
      for (std::uint32_t x = 0; x < region.w; ++x) {
        for (std::uint32_t c = 0; c < 4; ++c) {
          const float a = part.pixels[(static_cast<std::size_t>(y) * region.w + x) * 4 + c];
          const float b =
              full.pixels[(static_cast<std::size_t>(y + region.y) * kFullWidth + x + region.x) * 4 +
                          c];
          largest = std::max(largest, std::fabs(a - b));
        }
      }
    }
    EXPECT_LT(largest, 1.0e-5F) << "region at " << region.x << "," << region.y;
  }
}

}  // namespace
}  // namespace altraw
