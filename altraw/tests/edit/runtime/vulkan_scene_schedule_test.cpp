//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include "../../support/scene_join.hpp"
#include "../graph/test_camera_profile.hpp"
#include "../input/prepared_raw_test_support.hpp"
#include "edit/input/raw_input_loader.hpp"
#include "edit/runtime/vulkan/vulkan_pass_encoder.hpp"
#include "edit/runtime/vulkan/vulkan_scene_view.hpp"
#include "mask_range_test_support.hpp"
#include "multi_grade_runtime_test_support.hpp"
#include "vulkan/vulkan_compute_pipeline_cache.hpp"
#include "vulkan/vulkan_context.hpp"
#include "vulkan/vulkan_shader_module_registry.hpp"
#include "vulkan_pass_test_support.hpp"
#include "vulkan_workspace_test_support.hpp"

namespace altraw {
namespace {

constexpr unsigned kWidth = 65, kHeight = 48;
using namespace vulkan_pass_test;

auto Input() -> PreparedRawInput {
  return RawInputLoader::FromDirectRgb(gpu_dag_test::MakeF32RgbaPlane(kWidth, kHeight),
                                       gpu_dag_test::FullSensor(kWidth, kHeight));
}

void SetExposure(PipelineDocument& doc, const char* id, float stops) {
  multi_grade_test::GradeAdjustment<ExposureModel>(doc, NodeId{id}, type_ids::Exposure())
      .SetValue(stops);
}

auto Branches(bool reverse = false) -> PipelineDocument {
  auto doc = test::JoinedDocument(reverse);
  gpu_dag_test::EnsureTestCameraProfile(doc);
  SetExposure(doc, "grade.primary", 0.25f);
  SetExposure(doc, "left", 1.0f);
  SetExposure(doc, "right", -1.0f);
  return doc;
}

auto Compile(const PipelineDocument& doc, const PreparedRawInput& input) -> ExecutionPlan {
  const std::array operations{SceneOperation{OperatorTypeId{"test.join"}, GpuPassKind::SceneJoin}};
  auto             plan = GraphCompiler::CompileStatic(doc, input.CompileSource(), 0, operations);
  GraphCompiler::BindFrameGeometry(plan, doc, {});
  return plan;
}

/// The separate inventory and cache live until all test commands finish. No product kernel
/// catalog or document registration knows this operation.
class ChannelSelection {
 public:
  void Record(VulkanRenderDevice& device, const GpuPassDesc& pass,
              std::span<const FrameSceneBinding> inputs, const FrameSceneBinding& destination) {
    if (inputs.size() != 2 || !inputs[0].IsWorkImage() || !inputs[1].IsWorkImage())
      throw std::runtime_error("Expected two scene buffers");
    EXPECT_NE(inputs[0], inputs[1]);
    EXPECT_NE(destination, inputs[0]);
    EXPECT_NE(destination, inputs[1]);
    first_port = pass.inputs.front().port;
    ++calls;
    auto&      workspace = device.Workspace();
    auto&      backend   = workspace.Device();
    auto&      command   = device.CommandContext();
    const auto a         = VulkanBindScene(device, inputs[0]);
    const auto b         = VulkanBindScene(device, inputs[1]);
    const auto out       = VulkanBindScene(device, destination);
    struct Push {
      VkDeviceAddress first, second, result;
      std::uint32_t   count;
    };
    const Push  push{a.buffer, b.buffer, out.buffer, kWidth * kHeight};
    const auto& pipeline  = cache_.Pipeline({"select_scene_channels", {}, sizeof(Push)});
    const auto  recording = backend.BeginCommand(command);
    functions_.vkCmdBindPipeline(recording, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline.pipeline);
    functions_.vkCmdPushConstants(recording, pipeline.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0,
                                  sizeof(push), &push);
    functions_.vkCmdDispatch(recording, (push.count + 63) / 64, 1, 1);
    command.NoteWrite();
    if (interrupt) throw std::runtime_error("Interrupted after channel selection");
    // Preserve the three operands before DRT scratch can overwrite any of them.
    for (const auto& binding : {inputs[0], inputs[1], destination}) {
      auto& image =
          observed_.emplace_back(backend.CreateTexture2D(kWidth, kHeight, TextureFormat::Rgba32f));
      backend.CopyBufferToImage(workspace.SceneWork().Member(binding.member).Storage(), 0, image,
                                command);
    }
  }

  auto Pixels(VulkanRenderDevice& device, std::size_t index) -> std::vector<float> {
    std::vector<float> values(kWidth * kHeight * 4);
    device.Workspace().Device().DownloadTexture2D(
        observed_.at(index), std::as_writable_bytes(std::span(values)), device.CommandContext());
    ExpectFiniteImage("scene", values, kWidth, kHeight);
    ExpectInRange("scene", values, -2, 3);
    return values;
  }

  void Render(VulkanRenderDevice& device, const ExecutionPlan& plan, const PreparedRawInput& input,
              const PipelineDocument&   doc,
              TransientAllocationPolicy policy = TransientAllocationPolicy::SessionPacked,
              MaskCoverageProbeRecord<VulkanBackend>* probe    = nullptr,
              PipelinePointSampleRecord*              sample   = nullptr,
              RenderProgressReporter*                 progress = nullptr) {
    observed_.clear();
    const auto display = PlanExecutor<VulkanBackend>::Execute<VulkanRenderDevice>(
        device, plan, input, doc, true, policy, ResultPersistenceScope::AllCurrentResults, probe,
        nullptr, progress, sample,
        [this](auto& d, const auto& pass, auto inputs, const auto& dest) {
          Record(d, pass, inputs, dest);
        });
    device.WaitIdle();
    EXPECT_EQ(display, plan.display_output);
    const auto pixels = DownloadImage(device, display);
    ExpectFiniteImage("display", pixels, kWidth, kHeight);
    ExpectInRange("display", pixels, -0.1f, 1.1f);
  }

  int    calls     = 0;
  bool   interrupt = false;
  PortId first_port;

 private:
  vulkan::VulkanContext&             context_   = vulkan::VulkanContext::Instance();
  const VolkDeviceTable&             functions_ = context_.PipelineDeviceFunctions();
  vulkan::VulkanShaderModuleRegistry modules_{
      context_.PipelineQueue().device, functions_, {{}, ALTRAW_JOIN_KERNELS}};
  vulkan::VulkanComputePipelineCache cache_{
      {context_.PipelineQueue().device, &functions_, {}, 128}, modules_, {}};
  std::vector<VulkanBackend::Texture2D> observed_;
};

class VulkanSceneSchedule : public vulkan_workspace_test::VulkanWorkspaceFixture {};

TEST_F(VulkanSceneSchedule, SecondBranchKeepsFirstResult) {
  const auto input = Input();
  for (bool reverse : {false, true}) {
    auto               doc  = Branches(reverse);
    const auto         plan = Compile(doc, input);
    VulkanRenderDevice device;
    ChannelSelection   join;
    join.Render(device, plan, input, doc);
    ASSERT_EQ(join.calls, 1);
    EXPECT_EQ(join.first_port, PortId{reverse ? "layer" : "base"});
    EXPECT_EQ(device.PassStats().primary_grade_execute, 3U);
    EXPECT_EQ(device.Workspace().SceneWork().MemberCount(), 3U);
    const auto first = join.Pixels(device, 0), second = join.Pixels(device, 1),
               out      = join.Pixels(device, 2);
    std::size_t changed = 0;
    for (std::size_t i = 0; i < out.size(); i += 4) {
      ASSERT_EQ(out[i], first[i]);
      ASSERT_EQ(out[i + 1], second[i + 1]);
      ASSERT_EQ(out[i + 2], first[i + 2]);
      if ((reverse ? -1 : 1) * (first[i + 1] - second[i + 1]) > 0.01f) ++changed;
    }
    EXPECT_GT(changed, kWidth * kHeight / 2);
    PipelinePointSampleRecord sample{PipelineSampleStage::GradeInput, NodeId{"right"}, 0.5f, 0.5f};
    join.Render(device, plan, input, doc, TransientAllocationPolicy::SessionPacked, nullptr,
                &sample);
    EXPECT_TRUE(sample.recorded);
    EXPECT_EQ(join.calls, 1);
    EXPECT_EQ(device.PassStats().drt_skip, 1U);
    EXPECT_EQ(device.PassStats().primary_grade_execute, 4U);
  }
}

TEST_F(VulkanSceneSchedule, DelayedRangeReadsSharedInput) {
  const auto input     = Input();
  auto       doc       = Branches();
  auto       mask      = mask_range_test::MakeFullCoverageMask("range");
  mask.luminance_range = LuminanceRangeModel{0.35f, 0.72f, 0.05f};
  grade_mask_test::AddMask(*multi_grade_test::GradeNode(doc, "right"), std::move(mask));
  auto plan = Compile(doc, input);
  // The left pointwise pass has known zero scratch. It runs before the range evaluation.
  for (auto& pass : plan.passes)
    if (pass.owner == NodeId{"left"}) pass.scratch_bytes = 0;
  const auto run = [&] {
    VulkanRenderDevice                     device;
    ChannelSelection                       join;
    MaskCoverageProbeRecord<VulkanBackend> probe{{NodeId{"right"}, MaskId{"range"}}};
    bool                                   second_read = false;
    RenderProgressReporter                 progress(
        [&](const RenderProgress& p) {
          if (p.group == DevelopGroup::ColorGrade && p.grade_index == 1)
            second_read = device.PassStats().mask_execute == 0 &&
                          device.Workspace().SceneWork().MemberCount() == 1;
        },
        true, false);
    join.Render(device, plan, input, doc, TransientAllocationPolicy::SessionPacked, &probe, nullptr,
                &progress);
    EXPECT_TRUE(second_read);
    EXPECT_EQ(device.PassStats().mask_execute, 1U);
    if (!probe.target) throw std::runtime_error("Missing range probe");
    std::vector<float> values(kWidth * kHeight * 4);
    device.Workspace().Device().DownloadTexture2D(
        probe.target->texture, std::as_writable_bytes(std::span(values)), device.CommandContext());
    ExpectFiniteImage("range", values, kWidth, kHeight);
    ExpectInRange("range", values, 0, 1);
    float low = 1, high = 0;
    for (std::size_t i = 0; i < values.size(); i += 4) {
      low  = std::min(low, values[i]);
      high = std::max(high, values[i]);
    }
    EXPECT_GT(high - low, 0.5f);
    return values;
  };
  const auto original = run();
  SetExposure(doc, "left", -2);
  EXPECT_EQ(run(), original);
  SetExposure(doc, "grade.primary", -2);
  EXPECT_NE(run(), original);
}

TEST_F(VulkanSceneSchedule, ZeroMixKeepsTheSharedInputAndItsHlsObservation) {
  const auto input = Input();
  auto       doc   = Branches();
  multi_grade_test::GradeNode(doc, "left")->SetMix(0);
  const auto                plan = Compile(doc, input);
  VulkanRenderDevice        device;
  ChannelSelection          join;
  PipelinePointSampleRecord sample{PipelineSampleStage::GradeHlsInput, NodeId{"left"}, 0.5f, 0.5f};
  join.Render(device, plan, input, doc, TransientAllocationPolicy::SessionPacked, nullptr, &sample);
  EXPECT_TRUE(sample.recorded);
  EXPECT_EQ(join.calls, 1);
  const auto a = join.Pixels(device, 0), b = join.Pixels(device, 1);
  EXPECT_NE(a, b);
  SetExposure(doc, "left", -2);
  VulkanRenderDevice other;
  ChannelSelection   second_join;
  second_join.Render(other, plan, input, doc);
  EXPECT_EQ(second_join.Pixels(other, 0), a);
  EXPECT_EQ(second_join.Pixels(other, 1), b);
  EXPECT_EQ(other.PassStats().primary_grade_execute, 2U);
}

TEST_F(VulkanSceneSchedule, DirectDrtAndAnIdentityGradeReadTheSameDevelopImage) {
  const auto input  = Input();
  auto       doc    = multi_grade_test::MakeIdentityGradeDocument();
  const auto render = [&] {
    VulkanRenderDevice device;
    const auto         plan    = GraphCompiler::Compile(doc, input.CompileSource(), {});
    const auto         display = device.Execute(plan, input, doc);
    device.WaitIdle();
    EXPECT_EQ(device.PassStats().primary_grade_execute, 0U);
    EXPECT_EQ(device.PassStats().drt_execute, 1U);
    const auto pixels = DownloadImage(device, display);
    ExpectFiniteImage("direct display", pixels, kWidth, kHeight);
    ExpectInRange("direct display", pixels, -0.1f, 1.1f);
    return pixels;
  };
  const auto with_grade = render();
  const auto id         = doc.PrimaryGrade()->Id();
  auto&      graph      = doc.Graph();
  graph.RemoveNode(id);
  graph.Connect(NodeId{"develop"}, PortId{"image"}, NodeId{"drt"}, PortId{"image"});
  EXPECT_EQ(render(), with_grade);
}

TEST_F(VulkanSceneSchedule, ExactReleaseKeepsDevelopThroughBothBranchReads) {
  const auto input = Input();
  auto       doc   = Branches();
  doc.PrimaryGrade()->SetEnabled(false);
  const auto plan = Compile(doc, input);
  ASSERT_EQ(plan.grade_nodes.size(), 2U);
  for (const auto& grade : plan.grade_nodes) ASSERT_EQ(grade.scene_input, plan.develop_output);
  VulkanRenderDevice device;
  ChannelSelection   join;
  EXPECT_THROW((void)device.Execute(plan, input, doc), std::runtime_error);
  EXPECT_EQ(device.Workspace().Images().PublishedCount(), 0U);
  join.Render(device, plan, input, doc, TransientAllocationPolicy::ExactRelease);
  EXPECT_EQ(join.calls, 1);
  EXPECT_EQ(device.PassStats().primary_grade_execute, 2U);
  EXPECT_NE(join.Pixels(device, 0), join.Pixels(device, 1));
  EXPECT_EQ(device.Workspace().Images().Find(plan.develop_output), nullptr);
  EXPECT_EQ(device.Workspace().SceneWork().CurrentBytes(), 0U);
}

TEST_F(VulkanSceneSchedule, FailedJoinPublishesNothingAndExactReleaseCanRenderAgain) {
  const auto         input = Input();
  auto               doc   = Branches();
  const auto         plan  = Compile(doc, input);
  VulkanRenderDevice device;
  ChannelSelection   join;
  std::string        reason;
  device.SetErrorReporter([&](std::string_view text) { reason = text; });
  join.interrupt = true;
  EXPECT_THROW(join.Render(device, plan, input, doc), std::runtime_error);
  EXPECT_EQ(reason, "Interrupted after channel selection");
  EXPECT_EQ(device.Workspace().Images().PublishedCount(), 0U);
  EXPECT_EQ(device.Workspace().Images().UnpublishedCount(), 0U);
  EXPECT_EQ(device.Workspace().SceneWork().CurrentBytes(), 0U);
  join.interrupt = false;
  join.Render(device, plan, input, doc, TransientAllocationPolicy::ExactRelease);
  EXPECT_EQ(join.calls, 2);
  EXPECT_EQ(device.Workspace().SceneWork().CurrentBytes(), 0U);
  EXPECT_EQ(device.Workspace().Images().Find(plan.develop_output), nullptr);
  EXPECT_NE(device.Workspace().Images().Find(plan.display_output), nullptr);
}
}  // namespace
}  // namespace altraw
