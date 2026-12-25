//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "../../support/scene_join.hpp"
#include "../graph/test_camera_profile.hpp"
#include "../input/prepared_raw_test_support.hpp"
#include "edit/input/raw_input_loader.hpp"
#include "edit/operators/models/sharpen_model.hpp"
#include "edit/runtime/bound_scene.hpp"
#include "edit/runtime/frame_work.hpp"
#include "edit/runtime/pipeline_point_sample.hpp"
#include "edit/runtime/texture_pool.hpp"
#include "edit/runtime/vulkan/vulkan_develop_pass.hpp"
#include "edit/runtime/vulkan/vulkan_geometry_camera_pass.hpp"
#include "edit/runtime/vulkan/vulkan_pass_encoder.hpp"
#include "edit/runtime/vulkan/vulkan_primary_grade_pass.hpp"
#include "edit/runtime/vulkan/vulkan_scene_view.hpp"
#include "mask_range_test_support.hpp"
#include "mixer_test_support.hpp"
#include "multi_grade_runtime_test_support.hpp"
#include "scene_cost_support.hpp"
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
      std::uint32_t   width;
    };
    const auto  extent = workspace.SceneWork().Extent();
    const Push  push{a.buffer, b.buffer, out.buffer, extent.width};
    const auto& pipeline  = cache_.Pipeline({"select_scene_channels", {}, sizeof(Push)});
    const auto  recording = backend.BeginCommand(command);
    functions_.vkCmdBindPipeline(recording, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline.pipeline);
    functions_.vkCmdPushConstants(recording, pipeline.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0,
                                  sizeof(push), &push);
    functions_.vkCmdDispatch(recording, (push.width + 63) / 64, extent.height, 1);
    vulkan::NoteVulkanDispatch();
    command.NoteWrite();
    if (interrupt) throw std::runtime_error("Interrupted after channel selection");
    if (!capture) return;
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
  bool   capture   = true;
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

/// Build a left fold or two independent pairs followed by their parent join.
/// Every leaf reads the same adjusted image. The last branch is deliberately inserted first.
auto Split(int count, bool nested, bool sharpen) -> PipelineDocument {
  auto doc = CreateDefaultPipelineDocument();
  gpu_dag_test::EnsureTestCameraProfile(doc);
  auto&        graph = doc.Graph();
  const PortId image{"image"};
  const NodeId shared{"grade.primary"}, drt{"drt"};
  graph.Disconnect(shared, image, drt, image);
  std::vector<GraphValueId> leaves(count);
  for (int i = count - 1; i >= 0; --i) {
    const NodeId id{"leaf" + std::to_string(i)};
    graph.AddNode(CreateCleanColorGradeNode(id));
    graph.Connect(shared, image, id, image);
    scene_cost::Exposure(doc, id).SetValue(0.125f * (i + 1));
    leaves[i] = {id, image};
    if (sharpen && i == 0) {
      auto& op =
          multi_grade_test::GradeAdjustment<GradeSharpenModel>(doc, id, type_ids::GradeSharpen());
      op.SetAmount(65);
      op.SetRadius(3);
    }
  }
  int        index = 0;
  const auto pair  = [&](const GraphValueId& a, const GraphValueId& b) -> GraphValueId {
    const NodeId id{"pair" + std::to_string(index++)};
    graph.AddNode(std::make_unique<test::SceneJoin>(false, id));
    graph.Connect(b.producer, b.output_port, id, PortId{"layer"});
    graph.Connect(a.producer, a.output_port, id, PortId{"base"});
    return {id, PortId{"result"}};
  };
  auto result = pair(leaves[0], leaves[1]);
  if (nested) {
    result = pair(result, pair(leaves.at(2), leaves.at(3)));
  } else {
    for (int i = 2; i < count; ++i) result = pair(result, leaves[i]);
  }
  graph.Connect(result.producer, result.output_port, drt, image);
  return doc;
}

struct SplitCase {
  const char* name;
  int         leaves;
  bool        nested  = false;
  bool        sharpen = false;
};
constexpr std::array kSplits{SplitCase{"two", 2}, SplitCase{"four", 4}, SplitCase{"eight", 8},
                             SplitCase{"nested", 4, true}, SplitCase{"detail", 2, false, true}};

/// Compare the actual encoder arguments with the frame planner, including its image-to-buffer
/// index mapping. No other scene alias or cache hit is expected in these active Grades.
TEST_F(VulkanSceneSchedule, RecordedJoinsUseScheduledInputsAndPeakStorage) {
  const auto input = Input();
  for (const auto& c : kSplits) {
    SCOPED_TRACE(c.name);
    auto doc = Split(c.leaves, c.nested, c.sharpen);
    SetExposure(doc, "grade.primary", 0.1f);
    auto               plan = Compile(doc, input);
    VulkanRenderDevice device;
    ChannelSelection   join;
    for (bool warm : {false, true}) {
      if (warm) SetExposure(doc, "grade.primary", 0.2f);
      const auto reads = GraphCompiler::BindFrameReads(
          plan, doc, {.decode_in_drt = true},
          [&](const auto& output) { return warm && output.value == plan.develop_output; });
      const auto               work = ScheduleFrameWork(plan, reads);
      std::vector<std::size_t> members;
      for (std::size_t i = 0; i < work.work_slots.size(); ++i)
        if (work.work_slots[i].storage == WorkStorage::Buffer) members.push_back(i);
      const auto slot = [&](std::size_t v) {
        const auto s = work.values.at(v).slot.value();
        return FrameSceneBinding::WorkImage(
            static_cast<SceneWorkMember>(std::ranges::find(members, s) - members.begin()));
      };
      std::size_t pos   = 0;
      join.capture      = false;
      const auto output = PlanExecutor<VulkanBackend>::Execute<VulkanRenderDevice>(
          device, plan, input, doc, true, TransientAllocationPolicy::SessionPacked,
          ResultPersistenceScope::AllCurrentResults, nullptr, nullptr, nullptr, nullptr,
          [&](auto& d, const auto& pass, auto inputs, const auto& dest) {
            while (pos < work.steps.size() &&
                   plan.passes.at(work.steps[pos].pass).kind != GpuPassKind::SceneJoin)
              ++pos;
            const auto& step = work.steps.at(pos++);
            ASSERT_EQ(&pass, &plan.passes.at(step.pass));
            ASSERT_EQ(step.reads.size(), 2U);
            ASSERT_EQ(inputs.size(), 2U);
            for (auto read : step.reads) {
              EXPECT_EQ(pass.inputs.at(read.input).source, work.values.at(read.value).id);
              EXPECT_EQ(inputs[read.input], slot(read.value));
            }
            EXPECT_EQ(dest, slot(step.writes.at(0)));
            join.Record(d, pass, inputs, dest);
          });
      device.WaitIdle();
      EXPECT_EQ(join.calls, (warm ? 2 : 1) * (c.leaves - 1));
      EXPECT_EQ(device.Workspace().SceneWork().MemberCount(), members.size());
      EXPECT_EQ(device.Workspace().SceneWork().PeakBytes(), members.size() * plan.scene_bytes);
      const auto pixels = DownloadImage(device, output);
      ExpectFiniteImage(c.name, pixels, kWidth, kHeight);
      ExpectInRange(c.name, pixels, -0.1f, 1.1f);
      // Channel selection keeps red and blue from the first leaf and green from the last.
      // Compare the same operation with all unselected branches removed.
      if (!c.sharpen) {
        auto two = Split(2, false, false);
        SetExposure(two, "grade.primary", warm ? 0.2f : 0.1f);
        SetExposure(two, "leaf1", 0.125f * c.leaves);
        VulkanRenderDevice other;
        ChannelSelection   pair;
        const auto         reduced = Compile(two, input);
        pair.Render(other, reduced, input, two);
        EXPECT_EQ(DownloadImage(other, reduced.display_output), pixels);
      }
    }
  }
}

TEST_F(VulkanSceneSchedule, DISABLED_ExposureChangesRenderFullSizeAndInspectionRegions) {
  for (const auto size : scene_cost::kSources) {
    const auto input = scene_cost::Input(size);
    for (const auto& c : kSplits) {
      auto doc = Split(c.leaves, c.nested, c.sharpen);
      for (bool full : {false, true}) {
        ChannelSelection join;
        join.capture = false;
        scene_cost::Measure(
            c.name, size, doc, full,
            [&] {
              const std::array operations{
                  SceneOperation{OperatorTypeId{"test.join"}, GpuPassKind::SceneJoin}};
              return GraphCompiler::CompileStatic(doc, input.CompileSource(), 0, operations);
            },
            [&](VulkanRenderDevice& device, const ExecutionPlan& plan) {
              join.calls        = 0;
              const auto output = PlanExecutor<VulkanBackend>::Execute<VulkanRenderDevice>(
                  device, plan, input, doc, true, TransientAllocationPolicy::SessionPacked,
                  ResultPersistenceScope::AllCurrentResults, nullptr, nullptr, nullptr, nullptr,
                  [&](auto& d, const auto& pass, auto inputs, const auto& dest) {
                    join.Record(d, pass, inputs, dest);
                  });
              EXPECT_EQ(join.calls, c.leaves - 1);
              return output;
            });
      }
    }
  }
}

/// Isolate two Grade writes from Develop and display. Reuse only the fixed first
/// result of this experiment. The selector reads buffers, so a hit pays for a copy.
enum class Trial { Separate, Combined, Sharpen, RetainSharpen };

auto TrialPixels(const PreparedRawInput& input, Extent2D size, Trial trial) -> std::vector<float> {
  const bool branch = trial == Trial::Sharpen || trial == Trial::RetainSharpen;
  auto       doc    = branch ? Split(2, false, true) : CreateDefaultPipelineDocument();
  if (branch) {
    doc.PrimaryGrade()->SetEnabled(false);
  } else {
    gpu_dag_test::EnsureTestCameraProfile(doc);
    multi_grade_test::ResetGradeLookToIdentity(*doc.PrimaryGrade());
    SetExposure(doc, "grade.primary", 0.25f);
    multi_grade_test::AddCleanGradesBeforeDrt(doc, {"second"});
  }
  const NodeId       first{branch ? "leaf0" : "grade.primary"}, second{branch ? "leaf1" : "second"};
  const auto         plan = Compile(doc, input);
  VulkanRenderDevice device;
  auto&              workspace = device.Workspace();
  auto&              command   = device.CommandContext();
  ChannelSelection   join;
  join.capture                         = false;
  const auto                   develop = FrameSceneBinding::CachedImage(plan.develop_output);
  const auto                   a       = FrameSceneBinding::WorkImage(SceneWorkMember::Member0);
  const auto                   b       = FrameSceneBinding::WorkImage(SceneWorkMember::Member1);
  const auto                   out     = FrameSceneBinding::WorkImage(SceneWorkMember{2});
  ResourceLease<VulkanBackend> retained;
  std::vector<double>          times, gpu;
  std::vector<float>           hit_pixels;
  int                          hits       = 0;
  double                       cold       = 0;
  std::uint64_t                dispatches = 0;
  // Time the lease check and Grade work. Exclude source preparation, display and readback.
  device.BeginRender();
  workspace.PrepareResultValidity(plan, doc, input);
  ExecuteVulkanDevelop(device, plan, input, doc);
  ExecuteVulkanGeometryResample(device, plan);
  ExecuteVulkanCameraColor(device, plan, doc);
  auto&      validity       = workspace.ResultInvalidation();
  const auto representation = validity.MakeImageRepresentation(
      plan.develop_output, {size.width, size.height}, TextureFormat::Rgba32f);
  workspace.Images().RecordUnpublished(plan.develop_output,
                                       validity.RequiredRevision(plan.develop_output),
                                       representation, command.SubmissionId());
  device.EndRender();
  device.WaitIdle();
  device.PublishResults();
  const auto base_bytes = workspace.Textures().LeasedBytes();
  for (int frame = 0; frame <= 36; ++frame) {
    scene_cost::Exposure(doc, second).SetValue(-0.5f + std::min(frame, 35) * 0.01f);
    command.SetPreviewTimingRequest(frame + 1);
    const auto before = vulkan::ReadVulkanApiCounters();
    const auto start  = scene_cost::Clock::now();
    if (frame == 36 && !retained.Empty()) {
      retained.Release();
      workspace.Textures().ReleaseUnleased();
    }
    device.BeginRender();
    workspace.PrepareResultValidity(plan, doc, input);
    workspace.EnsureSceneWorkImages({size.width, size.height});
    const BoundScene bound(workspace.Parameters(), plan, doc, nullptr, nullptr, nullptr, false,
                           true, [&](const auto& output) {
                             return output.value == plan.develop_output &&
                                    workspace.Images().BindValidResult(
                                        output.value, validity.RequiredRevision(output.value),
                                        representation, workspace.Device().CompletedSubmission());
                           });
    const auto       encode = [&](const NodeId& id, const auto& src, const auto& dest,
                            const GradeSchedule& schedule) {
      const auto result = ExecuteVulkanPrimaryGrade(device, plan, input, doc, *plan.FindGrade(id),
                                                          src, dest, schedule);
      EXPECT_EQ(result.output_binding, dest);
    };
    if (trial == Trial::Combined) {
      // This pair has full Mix, no mask, LUT or observation, and one exposure per Grade.
      GradeSchedule combined;
      auto&         offsets = combined.ops.emplace_back().fused_offsets;
      for (const auto& id : {first, second}) {
        const auto& ops = bound.Grade(id).ops;
        if (ops.size() != 1 || ops[0].kind != CompiledGradeStageKind::Pointwise)
          throw std::logic_error("This trial needs two pointwise Grades");
        offsets.insert(offsets.end(), ops[0].fused_offsets.begin(), ops[0].fused_offsets.end());
      }
      combined.skip_final_mix  = true;
      combined.gpu_write_count = 1;
      encode(second, develop, b, combined);
    } else {
      if (retained.Empty()) {
        encode(first, develop, a, bound.Grade(first));
        if (trial == Trial::RetainSharpen) {
          retained =
              workspace.Textures().Acquire({size.width, size.height, TextureFormat::Rgba32f});
          workspace.Device().CopyBufferToImage(workspace.SceneWork().Member(a.member).Storage(), 0,
                                               retained.Texture(), command);
        }
      } else {
        ++hits;
        workspace.Device().CopyImageToBuffer(
            retained.Texture(), workspace.SceneWork().Member(a.member).Storage(), 0, command);
      }
      encode(second, branch ? develop : a, b, bound.Grade(second));
      if (branch)
        join.Record(device, plan.passes.at(plan.IndexOf(GpuPassKind::SceneJoin)), std::array{a, b},
                    out);
    }
    device.EndRender();
    device.WaitIdle();
    const auto elapsed = scene_cost::Milliseconds(start);
    const auto count =
        vulkan::VulkanApiCounterDelta(before, vulkan::ReadVulkanApiCounters()).dispatches;
    if (frame == 0) cold = elapsed;
    if (frame >= 6 && frame < 36) {
      if (frame == 6) dispatches = count;
      EXPECT_EQ(count, dispatches);
      times.push_back(elapsed);
      gpu.push_back(command.PreviewTimings().pipeline_ms);
    }
    if (frame == 35 || frame == 36) {
      auto pixels = DownloadScene(device, branch ? out : b);
      ExpectFiniteImage("trial", pixels, size.width, size.height);
      ExpectInRange("trial", pixels, -2, 3);
      if (frame == 35) {
        std::cout << "trial " << static_cast<int>(trial) << " cold=" << cold;
        scene_cost::Report("frame", times);
        scene_cost::Report("gpu", gpu);
        std::cout << " dispatch=" << dispatches << " hits=" << hits
                  << " lease=" << workspace.Textures().LeasedBytes() - base_bytes
                  << " work=" << workspace.SceneWork().CurrentBytes() << std::endl;
        EXPECT_EQ(hits, trial == Trial::RetainSharpen ? 35 : 0);
        EXPECT_EQ(workspace.Textures().LeasedBytes(),
                  base_bytes + (trial == Trial::RetainSharpen ? plan.scene_bytes : 0));
        EXPECT_EQ(workspace.SceneWork().CurrentBytes(),
                  plan.scene_bytes * (branch                     ? 3
                                      : trial == Trial::Combined ? 1
                                                                 : 2));
        EXPECT_EQ(dispatches, trial == Trial::Combined ? 1U : trial == Trial::Sharpen ? 5U : 2U);
        if (trial != Trial::RetainSharpen) return pixels;
        hit_pixels = std::move(pixels);
      } else {
        EXPECT_EQ(count, 5U);
        EXPECT_EQ(hit_pixels, pixels);
        std::cout << "eviction and refill=" << elapsed << std::endl;
        return pixels;
      }
    }
  }
  throw std::logic_error("Missing trial frame");
}

TEST_F(VulkanSceneSchedule, PointCommandsAndRetainedDetailPreserveTheRequestedPixels) {
  constexpr Extent2D size{1024, 768};
  const auto         input    = scene_cost::Input(size);
  const auto         separate = TrialPixels(input, size, Trial::Separate);
  EXPECT_EQ(separate, TrialPixels(input, size, Trial::Combined));
  const auto sharpen = TrialPixels(input, size, Trial::Sharpen);
  EXPECT_EQ(sharpen, TrialPixels(input, size, Trial::RetainSharpen));
}

TEST_F(VulkanSceneSchedule, ChangedRequestRebindsAliasedInput) {
  const auto         input = Input();
  auto               doc   = Branches();
  auto               plan  = Compile(doc, input);
  VulkanRenderDevice device;
  ChannelSelection   join;
  std::vector<float> original, sibling;
  for (float mix : {0.0f, 0.5f, 1.0f, 0.0f}) {
    multi_grade_test::GradeNode(doc, "left")->SetMix(mix);
    GraphCompiler::BindFrameGeometry(plan, doc, {});
    device.ResetPassStats();
    join.Render(device, plan, input, doc);
    ASSERT_EQ(device.PassStats().drt_execute, 1U);
    ASSERT_EQ(device.PassStats().primary_grade_execute, mix == 0 ? 2U : 3U);
    const auto a = join.Pixels(device, 0), b = join.Pixels(device, 1), out = join.Pixels(device, 2);
    if (original.empty()) {
      original = a;
      sibling  = b;
    }
    EXPECT_EQ(sibling, b);
    for (std::size_t i = 0; i < a.size(); i += 4) {
      ASSERT_NEAR(a[i], original[i] + mix / 17.52f, 1e-5f);
      ASSERT_EQ(out[i], a[i]);
      ASSERT_EQ(out[i + 1], sibling[i + 1]);
    }
  }
  EXPECT_EQ(join.calls, 4);
}

TEST_F(VulkanSceneSchedule, FusedGradesKeepObservedInputs) {
  const auto input = Input();
  auto       doc   = CreateDefaultPipelineDocument();
  gpu_dag_test::EnsureTestCameraProfile(doc);
  multi_grade_test::AddCleanGradesBeforeDrt(doc, {"middle", "last"});
  SetExposure(doc, "middle", 1.0f);
  SetExposure(doc, "last", -0.5f);
  multi_grade_test::GradeNode(doc, "middle")->SetMix(0.25f);
  multi_grade_test::GradeAdjustment<SaturationModel>(doc, NodeId{"last"}, type_ids::Saturation())
      .SetValue(0.7f);
  auto               plan = GraphCompiler::Compile(doc, input.CompileSource(), {});
  VulkanRenderDevice device;
  std::vector<float> display;
  const auto         sample = [&](PipelineSampleStage stage, const char* id) {
    PipelinePointSampleRecord record{stage, NodeId{id}, 0.5f, 0.5f};
    device.ResetPassStats();
    const auto output = device.Execute(
        plan, input, doc, true, TransientAllocationPolicy::SessionPacked,
        ResultPersistenceScope::AllCurrentResults, nullptr, nullptr, nullptr, &record);
    device.WaitIdle();
    EXPECT_TRUE(record.recorded);
    const auto pixels = DownloadImage(device, output);
    ExpectFiniteImage("observed", pixels, kWidth, kHeight);
    ExpectInRange("observed", pixels, -0.1f, 1.1f);
    if (display.empty()) {
      EXPECT_EQ(device.PassStats().primary_grade_execute, 3U);
      display = pixels;
    } else {
      EXPECT_EQ(device.PassStats().drt_skip, 1U);
      EXPECT_EQ(display, pixels);
    }
    const auto mean =
        PipelinePointSampleFromSums(record, ReadPipelinePointSampleSums(device)).value();
    EXPECT_EQ(mean.pixel_count, 25U);
    return mean.rgb;
  };
  const auto base              = sample(PipelineSampleStage::GradeInput, "middle");
  const auto before_mix        = sample(PipelineSampleStage::GradeHlsInput, "middle");
  const auto after_mix         = sample(PipelineSampleStage::GradeInput, "last");
  const auto before_saturation = sample(PipelineSampleStage::GradeHlsInput, "last");
  for (std::size_t i = 0; i < 3; ++i) {
    EXPECT_NEAR(before_mix[i], base[i] + 1.0f / 17.52f, 1e-5f);
    EXPECT_NEAR(after_mix[i], base[i] + 0.25f / 17.52f, 1e-5f);
    EXPECT_NEAR(before_saturation[i], after_mix[i] - 0.5f / 17.52f, 1e-5f);
  }
}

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

TEST_F(VulkanSceneSchedule, MissingMixerEncoderPublishesNothingAndLeavesDeviceReady) {
  const auto input = Input();
  auto       doc   = mixer_test::Pair(LayerMode::Normal);
  gpu_dag_test::EnsureTestCameraProfile(doc);
  const auto         plan = GraphCompiler::Compile(doc, input.CompileSource(), {});
  VulkanRenderDevice device;
  try {
    (void)device.Execute(plan, input, doc);
    FAIL() << "Accepted an operation without an encoder";
  } catch (const std::runtime_error& e) {
    EXPECT_NE(std::string{e.what()}.find("missing Mixer encoder"), std::string::npos);
  }
  EXPECT_FALSE(device.Workspace().IsRendering());
  EXPECT_EQ(device.Workspace().Images().PublishedCount(), 0U);
  EXPECT_EQ(device.Workspace().Images().UnpublishedCount(), 0U);
  EXPECT_EQ(device.Workspace().SceneWork().CurrentBytes(), 0U);
  auto serial = CreateDefaultPipelineDocument();
  gpu_dag_test::EnsureTestCameraProfile(serial);
  const auto next    = GraphCompiler::Compile(serial, input.CompileSource(), {});
  const auto display = device.Execute(next, input, serial);
  device.WaitIdle();
  const auto pixels = DownloadImage(device, display);
  ExpectFiniteImage("serial after rejected Mixer", pixels, kWidth, kHeight);
  ExpectInRange("serial after rejected Mixer", pixels, -0.1f, 1.1f);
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
