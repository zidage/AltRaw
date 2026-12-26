//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "../graph/grade_owned_mask_support.hpp"
#include "../graph/test_camera_profile.hpp"
#include "../input/prepared_raw_test_support.hpp"
#include "edit/graph/mixer_node_model.hpp"
#include "edit/input/raw_input_loader.hpp"
#include "edit/operators/models/scalar_operator_model.hpp"
#include "edit/operators/models/sharpen_model.hpp"
#include "edit/runtime/curve_input_histogram.hpp"
#include "edit/runtime/grade_thumbnails.hpp"
#include "edit/runtime/graph_compiler.hpp"
#include "edit/runtime/mask_coverage_probe_record.hpp"
#include "edit/runtime/pipeline_point_sample.hpp"
#include "edit/runtime/scene_memory.hpp"
#include "edit/runtime/vulkan/vulkan_mask_pass.hpp"
#include "edit/runtime/vulkan/vulkan_pass_encoder.hpp"
#include "edit/runtime/vulkan/vulkan_primary_grade_pass.hpp"
#include "mixer_test_support.hpp"
#include "multi_grade_runtime_test_support.hpp"
#include "oklab_contrast_reference.hpp"
#include "vulkan_pass_test_support.hpp"
#include "vulkan_workspace_test_support.hpp"

namespace altraw {
namespace {
using namespace vulkan_pass_test;
using namespace mixer_test;
using namespace oklab_contrast_reference;
using multi_grade_test::GradeNode;

class VulkanMixer : public vulkan_workspace_test::VulkanWorkspaceFixture {};
constexpr unsigned kWidth = 65, kHeight = 48;
using Pixels = std::vector<float>;

auto Input() -> PreparedRawInput {
  return RawInputLoader::FromDirectRgb(gpu_dag_test::MakeF32RgbaPlane(kWidth, kHeight),
                                       gpu_dag_test::FullSensor(kWidth, kHeight));
}

void Expose(PipelineDocument& doc, const char* name, float stops) {
  multi_grade_test::GradeAdjustment<ExposureModel>(doc, NodeId{name}, type_ids::Exposure())
      .SetValue(stops);
}

/// A scene at the Develop port with a non-unit alpha, signed values, the transfer toe and HDR.
auto Patches() -> Pixels {
  Pixels pixels;
  for (unsigned i = 0; i < kWidth * kHeight; ++i) {
    const float v = (i % kWidth) / 64.f;
    switch (i % 6) {
      case 0:
        pixels.insert(pixels.end(),
                      {AcesccEncode(-0.12f), AcesccEncode(0.f), AcesccEncode(0.00002f), 0.375f});
        break;
      case 1:
        pixels.insert(pixels.end(),
                      {AcesccEncode(2.f), AcesccEncode(1.f), AcesccEncode(0.5f), 0.625f});
        break;
      case 2:
        pixels.insert(pixels.end(), {0.5f, 0.5f, 0.5f, 0.25f});
        break;
      case 3:
        pixels.insert(pixels.end(), {0.16f, 0.3f, 1.25f, 0.75f});
        break;
      default:
        pixels.insert(pixels.end(), {0.41f + v * 0.12f, 0.5f - v * 0.12f, 0.35f, v});
    }
  }
  return pixels;
}

/// Drive the direct Grade entry with an uploaded scene and optional R8 coverage.
auto Render(PipelineDocument& doc, const Pixels& pixels, std::span<const std::byte> mask = {},
            PipelinePointSampleRecord*  sample = nullptr,
            std::vector<std::uint32_t>* counts = nullptr, Rgb* sampled = nullptr) -> Pixels {
  gpu_dag_test::EnsureTestCameraProfile(doc);
  doc.PrimaryGrade()->SetEnabled(false);
  const auto         input = Input();
  const auto         plan  = GraphCompiler::Compile(doc, input.CompileSource(), {});
  VulkanRenderDevice device;
  device.BeginRender();
  auto&      workspace = device.Workspace();
  const auto upload    = [&](const GraphValueId& id, TextureFormat format,
                          std::span<const std::byte> data) {
    auto& lease = workspace.AcquireImageForWrite(id, {kWidth, kHeight, format});
    workspace.Device().UploadTexture2D(lease.Texture(), data, device.CommandContext());
  };
  upload(plan.develop_output, TextureFormat::Rgba32f, std::as_bytes(std::span{pixels}));
  for (const auto& grade : plan.grade_nodes)
    if (grade.mask_stack) upload(grade.mask_output, TextureFormat::R8, mask);
  CurveInputHistogramRecord histogram{NodeId{"a"}};
  const auto                result =
      ExecuteVulkanPrimaryGrade(device, plan, input, doc, counts ? &histogram : nullptr, sample);
  device.EndRender();
  device.WaitIdle();
  if (counts) {
    EXPECT_TRUE(histogram.recorded);
    *counts = ReadCurveInputHistogramCounts(device, histogram.grade_id);
  }
  if (sampled) {
    EXPECT_TRUE(sample->recorded);
    *sampled =
        PipelinePointSampleFromSums(*sample, ReadPipelinePointSampleSums(device)).value().rgb;
  }
  auto output = DownloadScene(device, result.output_binding);
  ExpectFiniteImage("Mixer scene", output, kWidth, kHeight);
  // Signed ACEScc is linear below black. A blue code of 1.25 can drive red and green
  // far below zero after a lightness change. Check those texels against the mode equation.
  ExpectInRange("Mixer scene", output, -AcesccDecode(1.25f), 4.f);
  for (std::size_t i = 3; i < output.size(); i += 4) EXPECT_EQ(output[i], pixels[i]);
  return output;
}

/// Bound the largest absolute error and the absolute plus relative tolerance separately.
void Check(const Pixels& actual, const Pixels& expected, float tolerance = 1e-5f) {
  ASSERT_EQ(actual.size(), expected.size());
  float       largest = 0, relative = 0;
  std::size_t at = 0;
  for (std::size_t i = 0; i < actual.size(); ++i) {
    ASSERT_TRUE(std::isfinite(expected[i]));
    const float error  = std::abs(actual[i] - expected[i]);
    largest            = std::max(largest, error);
    const float scaled = error / (1.f + std::abs(expected[i]));
    if (scaled > relative) {
      relative = scaled;
      at       = i;
    }
  }
  EXPECT_LE(relative, tolerance) << "channel " << at << " actual " << actual[at] << " expected "
                                 << expected[at];
  std::printf("Mixer tolerance %.1g maximum absolute %.9g scaled %.9g\n", tolerance, largest,
              relative);
}

TEST_F(VulkanMixer, HalfCoverageRestoresHalfTheBalancedFace) {
  auto doc = Pair(LayerMode::Normal);
  Expose(doc, "a", 1.f);
  const auto r   = Patches();
  auto&      top = *GradeNode(doc, "b");
  Check(Render(doc, r), r);
  top.SetMix(0);
  auto look = Render(doc, r);
  EXPECT_GT(look[0] - r[0], 0.05f);
  top.SetMix(0.5f);
  auto half = look;
  for (std::size_t i = 0; i < r.size(); ++i) half[i] = (look[i] + r[i]) * 0.5f;
  Check(Render(doc, r), half);
  top.SetEnabled(false);
  Check(Render(doc, r), look);
  auto reversed = Pair(LayerMode::Normal, true);
  Expose(reversed, "a", 1.f);
  Check(Render(reversed, r), look);
}

/// A real shader status failure with finite input parameters.
auto OverflowMixer() -> PipelineDocument {
  // Each branch has finite code values. Multiplying their linear values exceeds FP32.
  Branches bright;
  for (const auto* name : {"left", "right"}) {
    std::string previous = "grade.primary";
    for (int i = 0; i < 5; ++i) {
      const auto id = std::string{name} + std::to_string(i);
      bright.Grade(id.c_str(), previous.c_str());
      Expose(bright.doc, id.c_str(), 16.f);
      previous = id;
    }
  }
  bright.Mixer("overlap", {{"x", "left4"}, {"y", "right4"}}, LayerMode::Multiply);
  bright.Connect("overlap", "drt");
  gpu_dag_test::EnsureTestCameraProfile(bright.doc);
  return std::move(bright.doc);
}

TEST_F(VulkanMixer, FailedMixerPublishesNoFrameOrCacheEntry) {
  const auto input = Input();
  auto       doc   = Pair(LayerMode::Normal);
  gpu_dag_test::EnsureTestCameraProfile(doc);
  Expose(doc, "a", 0.5f);
  const auto         plan = GraphCompiler::Compile(doc, input.CompileSource(), {});
  VulkanRenderDevice device;
  std::string        reason;
  device.SetErrorReporter([&](std::string_view text) { reason = text; });
  const auto reject = [&](const ExecutionPlan& bad, const PipelineDocument& owner,
                          const char* error) {
    reason.clear();
    EXPECT_THROW((void)device.Execute(bad, input, owner), std::runtime_error);
    EXPECT_NE(reason.find(error), std::string::npos) << reason;
    EXPECT_FALSE(device.Workspace().IsRendering());
    EXPECT_EQ(device.Workspace().Images().PublishedCount(), 0U);
    EXPECT_EQ(device.Workspace().Images().UnpublishedCount(), 0U);
    EXPECT_EQ(device.Workspace().SceneWork().CurrentBytes(), 0U);
  };
  auto invalid                                                               = plan;
  invalid.passes.at(plan.IndexOf(Pass::LayerMix)).inputs.at(1).expected_kind = Kind::SceneImage;
  reject(invalid, doc, "type mismatch");

  // Invalidation rejects a plan that no longer matches the owner.
  auto wrong = Pair({});
  gpu_dag_test::EnsureTestCameraProfile(wrong);
  reject(plan, wrong, "Missing Layer mode");
  auto invalid_value = Pair(LayerMode::Normal);
  gpu_dag_test::EnsureTestCameraProfile(invalid_value);
  const float nan = std::numeric_limits<float>::quiet_NaN();
  GradeNode(invalid_value, "b")->SetMix(nan);
  reject(plan, invalid_value, "Invalid Grade Mix on b");
  GradeNode(invalid_value, "b")->SetMix(1);
  Expose(invalid_value, "a", nan);
  reject(plan, invalid_value, "Nonfinite Grade parameter on a");
  EXPECT_EQ(device.Workspace().Device().SubmitCount(), 0U);
  device.Workspace().Device().FailUploadAfter(1);
  reject(plan, doc, "injected failure");
  EXPECT_GT(device.Workspace().Device().SubmitCount(), 0U);

  auto       bright   = OverflowMixer();
  const auto overflow = GraphCompiler::Compile(bright, input.CompileSource(), {});
  reject(overflow, bright, "Nonfinite arithmetic in LayerMix on overlap");

  const auto display = device.Execute(plan, input, doc);
  device.WaitIdle();
  const auto pixels = DownloadImage(device, display);
  ExpectFiniteImage("recovered Mixer", pixels, kWidth, kHeight);
  ExpectInRange("recovered Mixer", pixels, -0.1f, 1.1f);
  EXPECT_GT(device.Workspace().Images().PublishedCount(), 0U);
  EXPECT_EQ(device.Workspace().Images().UnpublishedCount(), 0U);
}

TEST_F(VulkanMixer, AllLayerModesRespectTheirOverlapRules) {
  const auto  r    = Patches();
  const float stop = 1.f / 17.52f;
  for (auto mode :
       {LayerMode::Normal, LayerMode::Color, LayerMode::Luminosity, LayerMode::Multiply,
        LayerMode::Add, LayerMode::Screen, LayerMode::SoftLight, LayerMode::Difference}) {
    SCOPED_TRACE(static_cast<int>(mode));
    auto doc = Pair(mode);
    Expose(doc, "a", 1);
    const auto  full = Render(doc, r);
    const float tolerance =
        mode == LayerMode::Normal || mode == LayerMode::SoftLight ? 1e-5f : 1e-4f;
    Pixels expected = r;
    for (std::size_t i = 0; i < r.size(); i += 4) {
      if (mode == LayerMode::Color || mode == LayerMode::Luminosity) {
        const auto lab = [&](const Pixels& p, float offset) {
          return LinearAp1ToOkLab({AcesccDecode(p[i] + offset), AcesccDecode(p[i + 1] + offset),
                                   AcesccDecode(p[i + 2] + offset)});
        };
        const auto bg = lab(r, stop), fg = lab(r, 0);
        const bool color = mode == LayerMode::Color;
        const auto composite =
            OkLabToLinearAp1(color ? Rgb{bg[0], fg[1], fg[2]} : Rgb{fg[0], bg[1], bg[2]});
        for (unsigned c = 0; c < 3; ++c) expected[i + c] = AcesccEncode(composite[c]);
        continue;
      }
      for (std::size_t j = i; j < i + 3; ++j) {
        float       base = r[j] + stop, top = r[j];
        const float b = AcesccDecode(base), f = AcesccDecode(top);
        if (mode == LayerMode::Multiply) expected[j] = AcesccEncode(b * f);
        if (mode == LayerMode::Add) expected[j] = AcesccEncode(b + f);
        if (mode == LayerMode::Difference) expected[j] = AcesccEncode(std::abs(b - f));
        if (mode == LayerMode::Screen)
          expected[j] = AcesccEncode(b + f - std::clamp(b, 0.f, 1.f) * std::clamp(f, 0.f, 1.f));
        if (mode == LayerMode::SoftLight) {
          const float x = std::clamp(base, 0.f, 1.f), y = std::clamp(top, 0.f, 1.f);
          const float g = x > 0.25f ? std::sqrt(x) : 16 * x * x * x - 12 * x * x + 4 * x;
          expected[j]   = base + (2 * y - 1) * (y < 0.5f ? x * (1 - x) : g - x);
        }
      }
    }
    Check(full, expected, tolerance);
    // Live full overlap and isolated renders determine the three disjoint areas.
    Expose(doc, "b", -0.5f);
    const auto both = Render(doc, r);
    auto&      a    = *GradeNode(doc, "a");
    auto&      b    = *GradeNode(doc, "b");
    a.SetMix(0);
    const auto upper = Render(doc, r);
    a.SetMix(1);
    b.SetMix(0);
    const auto lower = Render(doc, r);
    for (const auto c : {0.625f, 1e-4f, 1e-8f}) {
      a.SetMix(0.375f);
      b.SetMix(c);
      for (std::size_t j = 0; j < r.size(); ++j)
        expected[j] =
            std::lerp(std::lerp(r[j], lower[j], a.Mix()), std::lerp(upper[j], both[j], a.Mix()), c);
      const auto partial = Render(doc, r);
      Check(partial, expected, tolerance);
      if (mode == LayerMode::Luminosity && c == 1e-8f) {
        // Blue HDR produces a large negative green overlap. Even this small foreground
        // must move green by more than a float step relative to the isolated background.
        const float isolated = std::lerp(r[13], lower[13], a.Mix());
        EXPECT_LT(partial[13], isolated - 5e-7f);
      }
    }
  }
}

TEST_F(VulkanMixer, NestedMixersKeepBranchSamplesAndSceneAlpha) {
  Branches b;
  b.Grade("prefix").SetMix(0.5f);
  b.Grade("left", "prefix");
  auto& skin = b.Grade("skin", "prefix");
  grade_mask_test::AddMask(skin, grade_mask_test::MakeRadialMask(MaskId{"face"}));
  b.Grade("sibling");
  b.Mixer("inside", {{"bottom", "left"}, {"top", "skin"}}, LayerMode::Normal);
  b.Mixer("outside", {{"one", "inside"}, {"two", "sibling"}});
  b.Connect("outside", "drt");
  Expose(b.doc, "prefix", 1.f);
  Expose(b.doc, "left", 1.f);
  Expose(b.doc, "sibling", -0.5f);
  const auto             r        = Patches();
  auto                   expected = r;
  std::vector<std::byte> mask(kWidth * kHeight);
  for (std::size_t i = 0; i < mask.size(); ++i) {
    unsigned weight = 255 * (i % kWidth) / (kWidth - 1);
    mask[i]         = static_cast<std::byte>(weight);
    for (unsigned j = 0; j < 3; ++j) expected[i * 4 + j] += (1.f - weight / 255.f) / 17.52f;
  }
  PipelinePointSampleRecord sample{PipelineSampleStage::GradeInput, NodeId{"skin"}, 0.5f, 0.5f};
  Check(Render(b.doc, r, mask, &sample), expected);
  EXPECT_TRUE(sample.recorded);

  // Real mask evaluation, with a delayed read of the prefix after both groups.
  const auto         input = Input();
  auto               plan  = GraphCompiler::Compile(b.doc, input.CompileSource(), {});
  VulkanRenderDevice device;
  const auto observe = [&](VulkanRenderDevice& target, const char* name, PipelineSampleStage stage,
                           TransientAllocationPolicy policy =
                               TransientAllocationPolicy::SessionPacked) {
    PipelinePointSampleRecord probe{stage, NodeId{name}, 0.5f, 0.5f};
    const auto                display =
        target.Execute(plan, input, b.doc, true, policy, ResultPersistenceScope::AllCurrentResults,
                       nullptr, nullptr, nullptr, &probe);
    target.WaitIdle();
    EXPECT_TRUE(probe.recorded);
    const auto pixels = DownloadImage(target, display);
    ExpectFiniteImage("nested Mixer", pixels, kWidth, kHeight);
    ExpectInRange("nested Mixer", pixels, -0.1f, 1.1f);
    const auto mean =
        PipelinePointSampleFromSums(probe, ReadPipelinePointSampleSums(target)).value();
    EXPECT_EQ(mean.pixel_count, 25U);
    return mean.rgb;
  };
  const auto prefix   = observe(device, "skin", PipelineSampleStage::GradeInput);
  const auto base     = observe(device, "prefix", PipelineSampleStage::GradeInput);
  const auto adjusted = observe(device, "prefix", PipelineSampleStage::GradeHlsInput);
  for (unsigned j = 0; j < 3; ++j) {
    EXPECT_NEAR(prefix[j] - base[j], 0.5f / 17.52f, 1e-5f);
    EXPECT_NEAR(adjusted[j] - base[j], 1.f / 17.52f, 1e-5f);
  }
  EXPECT_EQ(device.PassStats().drt_skip, 2U);

  VulkanRenderDevice batch;
  const auto         delayed = observe(batch, "skin", PipelineSampleStage::GradeInput,
                                       TransientAllocationPolicy::ExactRelease);
  EXPECT_EQ(batch.PassStats().drt_entry_scene_members, 2U);
  EXPECT_GT(batch.PassStats().drt_entry_retired_members, 0U);
  for (unsigned j = 0; j < 3; ++j) EXPECT_NEAR(delayed[j], prefix[j], 1e-5f);
}

TEST_F(VulkanMixer, DetailAndLocalToneKeepObservationsBeforeFractionalMix) {
  auto r = Patches();
  for (unsigned y = 0; y < kHeight; ++y)
    for (unsigned x = 0; x < kWidth; ++x) {
      const float value = 0.18f + 0.40f * x / kWidth + 0.04f * ((x + y) % 2);
      for (unsigned c = 0; c < 3; ++c) r[4 * (y * kWidth + x) + c] = value;
    }
  for (bool tone : {false, true}) {
    SCOPED_TRACE(tone);
    auto doc = Pair({});
    if (tone)
      multi_grade_test::GradeAdjustment<ShadowsModel>(doc, NodeId{"a"}, type_ids::Shadows())
          .SetValue(80.f);
    else
      multi_grade_test::GradeAdjustment<GradeSharpenModel>(doc, NodeId{"a"},
                                                           type_ids::GradeSharpen())
          .ApplyUpdate({.amount = 80.f, .radius = 1.5f});
    PipelinePointSampleRecord  sample{PipelineSampleStage::GradeHlsInput, NodeId{"a"}, 0.5f, 0.5f};
    std::vector<std::uint32_t> first, second;
    Rgb                        before{}, after{};
    auto                       adjusted = Render(doc, r, {}, &sample, &first, &before);
    EXPECT_GT(Compare(r, adjusted, Uniform(1e-5)).largest, 1e-4);
    GradeNode(doc, "a")->SetMix(0.25f);
    for (std::size_t i = 0; i < r.size(); ++i) adjusted[i] = std::lerp(r[i], adjusted[i], 0.25f);
    Check(Render(doc, r, {}, &sample, &second, &after), adjusted);
    ASSERT_EQ(first.size(), kCurveInputHistogramValueCount);
    EXPECT_EQ(first, second);
    EXPECT_EQ(before, after);
    for (unsigned c = 0; c < 3; ++c) {
      unsigned count = 0;
      for (unsigned i = 0; i < kCurveInputHistogramBins; ++i)
        count += first[c * kCurveInputHistogramBins + i];
      EXPECT_EQ(count, kWidth * kHeight);
    }
  }
}

TEST_F(VulkanMixer, ParallelOrderAndLayerPriorityHoldForThreeOverlappingMasks) {
  const auto             r = Patches();
  std::vector<std::byte> mask(kWidth * kHeight);
  for (std::size_t i = 0; i < mask.size(); ++i)
    mask[i] = static_cast<std::byte>(255 * (i % kWidth) / (kWidth - 1));
  const std::array names{"a", "b", "c"};
  const std::array stops{1.f, -1.f, 1.f};
  std::array       order{0, 1, 2};
  Pixels           first;
  do {
    for (bool layer : {false, true}) {
      Branches b;
      for (unsigned j = 0; j < 3; ++j) {
        auto& grade = b.Grade(names[j]);
        grade_mask_test::AddMask(grade, grade_mask_test::MakeRadialMask(MaskId{names[j]}));
        grade.SetMix(0.5f);
        Expose(b.doc, names[j], stops[j]);
      }
      const auto port = [&](int j) { return std::pair{names[order[j]], names[order[j]]}; };
      b.Mixer("group", {port(0), port(1), port(2)},
              layer ? std::optional{LayerMode::Normal} : std::nullopt);
      b.Connect("group", "drt");
      const auto output   = Render(b.doc, r, mask);
      auto       expected = r;
      for (std::size_t i = 0; i < mask.size(); ++i) {
        const float t      = 0.5f * std::to_integer<unsigned>(mask[i]) / 255.f;
        float       change = 0;
        for (int j : order) change = layer ? std::lerp(change, stops[j], t) : change + stops[j] * t;
        for (unsigned c = 0; c < 3; ++c) expected[i * 4 + c] += change / 17.52f;
      }
      Check(output, expected);
      if (!layer) {
        if (first.empty()) first = output;
        EXPECT_EQ(output, first);
      }
    }
  } while (std::next_permutation(order.begin(), order.end()));
}

TEST_F(VulkanMixer, ADirectForegroundRestoresTheSplitAndAHiddenPathLeavesTheLook) {
  const auto r = Patches();
  for (bool direct : {false, true}) {
    Branches b;
    b.Grade("look");
    Expose(b.doc, "look", 1);
    if (!direct) b.Grade("hidden").SetEnabled(false);
    b.Mixer("group", {{"base", "look"}, {"top", direct ? "grade.primary" : "hidden"}},
            LayerMode::Normal);
    b.Connect("group", "drt");
    auto expected = r;
    if (!direct)
      for (std::size_t i = 0; i < r.size(); ++i)
        if (i % 4 != 3) expected[i] += 1.f / 17.52f;
    Check(Render(b.doc, r), expected);
  }
}

TEST_F(VulkanMixer, SwitchingBranchPreviewsKeepsBothMasksAndTheFinalFrame) {
  auto doc = Pair(LayerMode::Normal);
  gpu_dag_test::EnsureTestCameraProfile(doc);
  for (const auto* id : {"a", "b"}) {
    LinearGradientMaskSource gradient;
    gradient.start_value = gradient.end_value = id[0] == 'a' ? 0.25f : 0.75f;
    grade_mask_test::AddMask(*GradeNode(doc, id),
                             grade_mask_test::MakeLinearGradientMask(MaskId{id}, gradient));
    Expose(doc, id, id[0] == 'a' ? 1.f : -1.f);
  }
  doc.MarkTopologyChanged();
  const auto         input = Input();
  auto               plan  = GraphCompiler::Compile(doc, input.CompileSource(), {});
  VulkanRenderDevice device;
  auto               display = device.Execute(plan, input, doc);
  device.WaitIdle();
  const auto frame = DownloadImage(device, display);
  ExpectFiniteImage("Layer frame", frame, kWidth, kHeight);
  ExpectInRange("Layer frame", frame, -0.1f, 1.1f);
  for (const auto* id : {"a", "b", "a"}) {
    MaskCoverageProbeRecord<VulkanBackend> probe{{NodeId{id}, MaskId{id}, {}}};
    GraphCompiler::BindFrameGeometry(plan, doc, {}, {.probe = &probe.probe, .thumbnails = true});
    const auto result =
        device.Execute(plan, input, doc, true, TransientAllocationPolicy::SessionPacked,
                       ResultPersistenceScope::AllCurrentResults, &probe);
    device.WaitIdle();
    ASSERT_NE(probe.target, nullptr);
    Pixels preview(kWidth * kHeight * 4);
    device.Workspace().Device().DownloadTexture2D(
        probe.target->texture, std::as_writable_bytes(std::span(preview)), device.CommandContext());
    ExpectFiniteImage("selected branch", preview, kWidth, kHeight);
    ExpectInRange("selected branch", preview, 0.f, 1.f);
    for (std::size_t i = 0; i < preview.size(); i += 4)
      ASSERT_NEAR(preview[i], id[0] == 'a' ? 0.25f : 0.75f, 1.f / 255);
    GradeThumbnailBatch<VulkanBackend> batch;
    batch.Record(device, plan, {});
    const auto tiles = batch.Download(device);
    ASSERT_TRUE(tiles);
    ASSERT_EQ(tiles->size(), 2U);
    constexpr auto side = GradeThumbnail::size;
    for (const auto& tile : *tiles) {
      ASSERT_TRUE(tile.pixels);
      ASSERT_EQ(tile.pixels->size(), side * side);
      EXPECT_NEAR(tile.pixels->at(side / 2 * side + side / 2),
                  tile.grade_id == NodeId{"a"} ? 64 : 191, 1);
    }
    Check(DownloadImage(device, result), frame);
  }
}

TEST_F(VulkanMixer, WarmLayerModeUsesTheCurrentOwnerAndCachedCoverage) {
  Branches b;
  b.Grade("look");
  auto& face = b.Grade("face");
  grade_mask_test::AddMask(face, grade_mask_test::MakeRadialMask(MaskId{"skin"}));
  Expose(b.doc, "look", 0.75f);
  gpu_dag_test::EnsureTestCameraProfile(b.doc);
  const auto install = [&](LayerMode mode) {
    b.Mixer("group", {{"bottom", "look"}, {"top", "face"}}, mode);
    b.Connect("group", "drt");
    return b.doc.Freeze();
  };
  const auto         normal = install(LayerMode::Normal);
  const auto         input  = Input();
  const auto         plan   = GraphCompiler::Compile(*normal, input.CompileSource(), {});
  VulkanRenderDevice device;
  auto&              stats  = device.PassStats();
  const auto         render = [&](const PipelineDocument& owner) {
    device.ResetPassStats();
    const auto id = device.Execute(plan, input, owner);
    device.WaitIdle();
    const auto pixels = DownloadImage(device, id);
    ExpectFiniteImage("Layer display", pixels, kWidth, kHeight);
    ExpectInRange("Layer display", pixels, -0.1f, 1.1f);
    return pixels;
  };
  const auto first = render(*normal);
  EXPECT_EQ(stats.mask_union_execute, 1U);
  b.doc.Graph().RemoveNode(NodeId{"group"});
  const auto add      = install(LayerMode::Add);
  const auto brighter = render(*add);
  EXPECT_EQ(stats.mask_union_skip, 1U);
  EXPECT_EQ(stats.mask_execute, 0U);
  EXPECT_EQ(stats.drt_execute, 1U);
  EXPECT_GT(Compare(first, brighter, Uniform(1e-5)).largest, 1e-3);
  Check(render(*normal), first);
  EXPECT_EQ(stats.mask_union_skip, 1U);
  EXPECT_EQ(stats.drt_execute, 1U);
  const auto reads = device.Workspace().Device().DeviceToHostCopyCount();
  Check(render(*normal), first);
  EXPECT_EQ(stats.drt_skip, 1U);
  // The only download on a complete cache hit is the test's display read.
  EXPECT_EQ(device.Workspace().Device().DeviceToHostCopyCount(), reads + 1);
}

TEST_F(VulkanMixer, RegionAndInteractiveMembersMatchInspectionWithoutChangingWarmBindings) {
  const auto input = Input();
  auto       doc   = Pair({});
  gpu_dag_test::EnsureTestCameraProfile(doc);
  Expose(doc, "a", 0.5f);
  Expose(doc, "b", -0.5f);
  VulkanRenderDevice device;
  auto&              ws      = device.Workspace();
  auto&              pool    = ws.SceneWork();
  auto&              backend = ws.Device();
  for (bool region : {false, true}) {
    PipelineApplyRequest request;
    if (region) request.geometry.view.visible_rect_in_edit_space = {0.25f, 0.f, 0.5f, 1.f};
    const auto plan = GraphCompiler::Compile(doc, input.CompileSource(), request.geometry);
    if (region) EXPECT_LT(plan.geometry.render_extent.width, kWidth);
    const auto          before      = pool.CurrentBytes();
    const auto          allocated   = pool.AllocationCount();
    const auto          waits       = backend.WaitCount();
    const auto          submissions = backend.SubmitCount();
    SceneMemoryBindings bindings;
    bindings.capacity = [&](SceneWorkMember m) { return pool.Capacity(m); };
    const auto predicted =
        DescribeSceneMemory(plan, doc, request, VulkanInputRequirements, bindings);
    ASSERT_TRUE(predicted.plan) << predicted.reason;
    EXPECT_EQ(pool.CurrentBytes(), before);
    EXPECT_EQ(pool.AllocationCount(), allocated);
    EXPECT_EQ(backend.WaitCount(), waits);
    EXPECT_EQ(backend.SubmitCount(), submissions);
    const auto& events = predicted.plan->events;
    const auto  entry =
        std::ranges::find(events, InputAction::DisplayEntry, &InputMemoryEvent::action);
    ASSERT_NE(entry, events.end());
    const auto display = device.Execute(plan, input, doc);
    device.WaitIdle();
    EXPECT_EQ(device.PassStats().drt_entry_scene_members, entry->scene_members);
    EXPECT_EQ(device.PassStats().drt_entry_scene_bytes, entry->scene_bytes);
    EXPECT_EQ(device.PassStats().drt_entry_retired_members, 0U);
    EXPECT_EQ(pool.CurrentBytes(), entry->scene_bytes);
    backend.SetMemoryLimitBytes(backend.AllocationTotals().live_bytes);
    EXPECT_FALSE(backend.CanKeepSceneSpare(plan.scene_bytes));
    backend.SetMemoryLimitBytes(0);
    if (region) {
      EXPECT_EQ(pool.AllocationCount(), allocated);
      EXPECT_GT(pool.CurrentBytes(), plan.scene_bytes * pool.MemberCount());
    }
    const auto pixels = DownloadImage(device, display);
    const auto area   = plan.geometry.render_extent;
    ExpectFiniteImage("Mixer region", pixels, area.width, area.height);
    ExpectInRange("Mixer region", pixels, -0.1f, 1.1f);
    std::printf("Scene %u x %u predicted %llu actual %zu members %zu\n", area.width, area.height,
                entry->scene_bytes, pool.CurrentBytes(), pool.MemberCount());
  }
}

TEST_F(VulkanMixer, FailedMixerCannotPublishOrReleaseAReferencedImage) {
  const auto input = Input();
  auto       doc   = Pair({});
  gpu_dag_test::EnsureTestCameraProfile(doc);
  Expose(doc, "a", 0.25f);
  const auto         plan = GraphCompiler::Compile(doc, input.CompileSource(), {});
  VulkanRenderDevice device;
  auto&              ws      = device.Workspace();
  const auto         display = device.Execute(plan, input, doc);
  device.WaitIdle();
  const auto  expected = DownloadImage(device, display);
  auto        held     = ws.Textures().DuplicateLease(ws.Images().Find(display)->Handle());
  const auto  drt      = device.PassStats().drt_execute;
  auto        bad      = OverflowMixer();
  const auto  overflow = GraphCompiler::Compile(bad, input.CompileSource(), {});
  std::string error;
  device.SetErrorReporter([&](std::string_view message) { error = message; });
  EXPECT_THROW(
      (void)device.Execute(overflow, input, bad, true, TransientAllocationPolicy::ExactRelease),
      std::runtime_error);
  EXPECT_NE(error.find("Nonfinite arithmetic in LayerMix on overlap"), std::string::npos) << error;
  EXPECT_EQ(device.PassStats().drt_execute, drt);
  EXPECT_EQ(ws.SceneWork().MemberCount(), 0U);
  EXPECT_EQ(ws.Images().UnpublishedCount(), 0U);
  EXPECT_FALSE(ws.IsRendering());
  ASSERT_TRUE(ws.Textures().Contains(held.Handle()));
  Pixels pixels(expected.size());
  ws.Device().DownloadTexture2D(held.Texture(), std::as_writable_bytes(std::span(pixels)),
                                device.CommandContext());
  ExpectFiniteImage("Held display", pixels, kWidth, kHeight);
  ExpectInRange("Held display", pixels, -0.1f, 1.1f);
  EXPECT_EQ(pixels, expected);
  (void)device.Execute(plan, input, doc);
  device.WaitIdle();
  EXPECT_GT(ws.Images().PublishedCount(), 0U);
}

TEST_F(VulkanMixer, ExactReleaseCompletesTheMixerBeforeReturningItsWorkSlots) {
  auto doc = Pair(LayerMode::Add);
  gpu_dag_test::EnsureTestCameraProfile(doc);
  Expose(doc, "a", 0.5f);
  Expose(doc, "b", -0.5f);
  const auto input  = Input();
  const auto plan   = GraphCompiler::Compile(doc, input.CompileSource(), {});
  const auto render = [&](TransientAllocationPolicy policy) {
    VulkanRenderDevice device;
    auto&              workspace = device.Workspace();
    const auto         display   = device.Execute(plan, input, doc, false, policy);
    EXPECT_EQ(workspace.Images().PublishedCount(), 0U);
    if (policy == TransientAllocationPolicy::ExactRelease) {
      EXPECT_EQ(workspace.SceneWork().CurrentBytes(), 0U);
      EXPECT_EQ(workspace.Images().Find(plan.develop_output), nullptr);
    } else {
      EXPECT_GT(workspace.SceneWork().CurrentBytes(), 0U);
    }
    device.WaitIdle();
    const auto output = DownloadImage(device, display);
    ExpectFiniteImage("Layer display", output, kWidth, kHeight);
    ExpectInRange("Layer display", output, -0.1f, 1.1f);
    return output;
  };
  const auto packed = render(TransientAllocationPolicy::SessionPacked);
  Check(render(TransientAllocationPolicy::ExactRelease), packed);
}

}  // namespace
}  // namespace altraw
