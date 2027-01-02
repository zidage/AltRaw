//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "edit/runtime/scene_memory.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "../graph/grade_owned_mask_support.hpp"
#include "../input/prepared_raw_test_support.hpp"
#include "edit/graph/drt_node_model.hpp"
#include "edit/history/edit_commit.hpp"
#include "edit/history/pipeline_document_checkpoint.hpp"
#include "edit/history/pipeline_edit_batch.hpp"
#include "edit/input/raw_input_loader.hpp"
#include "edit/operators/models/clarity_model.hpp"
#include "edit/operators/models/grade_skin_retouch_model.hpp"
#include "edit/operators/models/sharpen_model.hpp"
#include "edit/runtime/ai_mask_coverage_work.hpp"
#include "edit/runtime/compiled_mask_stack.hpp"
#include "edit/runtime/graph_compiler.hpp"
#include "edit/runtime/local_tone_cache_ids.hpp"
#include "edit/runtime/render_memory_plan.hpp"
#include "edit/runtime/scene_work_image_pool.hpp"
#include "edit/runtime/vulkan/vulkan_renderer.hpp"
#include "json.hpp"
#include "mixer_test_support.hpp"
#include "multi_grade_runtime_test_support.hpp"
#include "render_memory_test_support.hpp"
#include "vulkan/render_memory_manager.hpp"

namespace altraw {
namespace {
using namespace mixer_test;
using enum InputAction;

auto Requirements(const InputAllocation& a) -> InputRequirements { return {a.bytes, 1, 1}; }

void Expose(PipelineDocument& doc, const std::string& id) {
  multi_grade_test::GradeAdjustment<ExposureModel>(doc, NodeId{id}, type_ids::Exposure())
      .SetValue(0.25f);
}

auto Mixer(int count, bool nested = false) -> PipelineDocument {
  Branches            b;
  std::vector<PortId> ports;
  for (int i = 0; i < count; ++i) {
    const auto name = "branch" + std::to_string(i);
    b.Grade(name.c_str()).SetMix(0.5f);
    Expose(b.doc, name);
    ports.emplace_back(name);
  }
  if (nested) b.Mixer("inner", {{"direct", "grade.primary"}, {"child", "branch0"}});
  b.doc.Graph().AddNode(std::make_unique<MixerNodeModel>(
      NodeId{"mix"}, std::move(ports), nested ? std::optional{LayerMode::Normal} : std::nullopt));
  for (int i = 0; i < count; ++i) {
    const auto name = "branch" + std::to_string(i);
    b.Connect(nested && !i ? "inner" : name.c_str(), "mix", name.c_str());
  }
  b.Connect("mix", "drt");
  return std::move(b.doc);
}

auto Entry(const InputMemoryPlan& p) -> const InputMemoryEvent& {
  const auto it = std::ranges::find(p.events, DisplayEntry, &InputMemoryEvent::action);
  if (it == p.events.end()) throw std::runtime_error("No display handoff");
  return *it;
}

auto Count(const InputMemoryPlan& p, std::string_view owner) {
  return std::ranges::count(p.ranges, owner, &InputRange::owner);
}

TEST(SceneMemory, IndependentClarityBranchesShareTheLargestMarginAndSerialReadsAdd) {
  auto               doc = Mixer(2);
  constexpr Extent2D size{7952, 5304};
  RenderRequest      request;
  request.view.visible_rect_in_edit_space = {.4f, .4f, .2f, .18f};
  const auto compile                      = [&] {
    return GraphCompiler::Compile(doc, {DevelopInputKind::DirectRgb, size, size, size}, request);
  };
  const auto set = [&](const char* name) {
    multi_grade_test::GradeAdjustment<GradeClarityModel>(doc, NodeId{name},
                                                         type_ids::GradeClarity())
        .ApplyUpdate({38.f, 98.f, 70.f, 60.f});
  };
  set("branch0");
  const auto one = compile().frame_reads.margin;
  EXPECT_GT(one, 0);
  EXPECT_LT(one, 512);
  set("branch1");
  EXPECT_EQ(compile().frame_reads.margin, one);
  set("grade.primary");
  const auto plan = compile();
  EXPECT_EQ(plan.frame_reads.margin, 2 * one);
  EXPECT_LT(plan.geometry.render_extent.width, size.width / 2);
  EXPECT_LT(plan.geometry.render_extent.height, size.height * 2 / 3);
  EXPECT_EQ(plan.source.develop_output_extent, size);
}

TEST(SceneMemory, FlatMixersReuseSlotsAtTwoFourAndEightInputs) {
  std::size_t slots = 0;
  for (auto n : {2, 4, 8}) {
    SCOPED_TRACE(n);
    auto       doc    = Mixer(n);
    const auto plan   = GraphCompiler::Compile(doc, kSource, {});
    const auto result = DescribeSceneMemory(plan, doc, {}, Requirements);
    ASSERT_TRUE(result.plan) << result.reason;
    const auto& p     = *result.plan;
    const auto& entry = Entry(p);
    if (!slots) slots = entry.scene_members;
    EXPECT_EQ(entry.scene_members, slots);
    EXPECT_EQ(entry.scene_bytes, slots * plan.scene_bytes);
    EXPECT_EQ(Count(p, "Mixer status"), 1);
    EXPECT_EQ(Count(p, "Mixer readback"), 1);
    std::map<std::size_t, std::size_t> owners;
    std::set<std::size_t>              reads;
    std::optional<std::size_t>         step;
    int                                reductions = 0, writes = 0;
    for (const auto& e : p.events) {
      if (e.step != step) {
        reads.clear();
        step = e.step;
      }
      if (e.action == Read && e.range && e.value) {
        if (owners.contains(*e.range)) EXPECT_EQ(owners.at(*e.range), *e.value);
        reads.insert(*e.range);
      }
      if (e.action != Bind || !e.member) continue;
      ASSERT_TRUE(e.range && e.value);
      EXPECT_FALSE(reads.contains(*e.range));
      owners[*e.range] = *e.value;
      ++writes;
      if (e.stage == "ParallelMix") {
        EXPECT_EQ(reads.size(), 3u);
        ++reductions;
      }
    }
    EXPECT_EQ(reductions, n - 1);
    EXPECT_EQ(owners.size(), slots);
    EXPECT_GT(writes, slots);
  }
}

TEST(SceneMemory, ColdNestedMemberStaysWarmOnlyWhenAffordable) {
  auto       doc  = Mixer(2, true);
  const auto plan = GraphCompiler::Compile(doc, kSource, {});
  const auto cold = DescribeSceneMemory(plan, doc, {}, Requirements);
  ASSERT_TRUE(cold.plan) << cold.reason;
  const auto          members = Entry(*cold.plan).scene_members;
  SceneMemoryBindings bindings;
  bindings.lease = [&](const auto& out) -> std::optional<std::uint64_t> {
    if (out.value == plan.develop_output) return 17;
    return {};
  };
  bindings.capacity = [&](SceneWorkMember m) {
    return static_cast<std::size_t>(m) < members ? plan.scene_bytes : 0;
  };
  const auto warm     = DescribeSceneMemory(plan, doc, {}, Requirements, bindings);
  bindings.keep_spare = false;
  const auto limited  = DescribeSceneMemory(plan, doc, {}, Requirements, bindings);
  ASSERT_TRUE(warm.plan && limited.plan) << warm.reason << limited.reason;
  EXPECT_EQ(Entry(*warm.plan).scene_members, members);
  EXPECT_EQ(Entry(*limited.plan).scene_members + 1, members);
  EXPECT_EQ(Entry(*warm.plan).held.device, Entry(*limited.plan).held.device + plan.scene_bytes);
  EXPECT_EQ(Count(*warm.plan, "Warm scene member"), members);
  EXPECT_EQ(Count(*warm.plan, "Published image"), 1);
}

TEST(SceneMemory, ProbeAndMaskAliasesKeepTheirLastReader) {
  Branches b;
  b.Grade("prefix");
  b.Grade("alias", "prefix").SetMix(0);
  auto& grade = b.Grade("masked", "alias");
  grade_mask_test::AddMask(grade, grade_mask_test::MakeRadialMask(MaskId{"leaf"}));
  b.Grade("other");
  b.Mixer("mix", {{"a", "masked"}, {"b", "other"}});
  b.Connect("mix", "drt");
  Expose(b.doc, "prefix");
  Expose(b.doc, "masked");
  const auto           plan = GraphCompiler::Compile(b.doc, kSource, {});
  const NodeId         id{"masked"};
  const auto           leaf = MaskSourceValue(id, MaskId{"leaf"});
  PipelineApplyRequest request;
  request.role                = ExecutorRole::Batch;
  request.mask_coverage_probe = MaskCoverageProbe{id, MaskId{"leaf"}};
  request.pipeline_point_sample =
      PipelinePointSampleRequest{PipelineSampleStage::GradeInput, id, 0.5f, 0.5f};
  SceneMemoryBindings bindings;
  bindings.lease = [&](const auto& out) -> std::optional<std::uint64_t> {
    if (out.value == leaf) return 41;
    return {};
  };
  const auto result = DescribeSceneMemory(plan, b.doc, request, Requirements, bindings);
  ASSERT_TRUE(result.plan) << result.reason;
  const auto& p = *result.plan;
  EXPECT_EQ(Count(p, "Published image"), 1);
  EXPECT_EQ(Count(p, "Mask coverage"), 0);
  EXPECT_EQ(Count(p, "Coverage display"), 1);
  EXPECT_EQ(Count(p, "Sample sums"), 1);
  EXPECT_EQ(Entry(p).scene_members, 2U);
  const auto alias = std::ranges::find(p.events, Alias, &InputMemoryEvent::action);
  ASSERT_NE(alias, p.events.end());
  ASSERT_TRUE(alias->range);
  EXPECT_EQ(p.ranges[*alias->range].owner, "Published image");
  const auto drt = std::ranges::find(p.events, DisplayEntry, &InputMemoryEvent::action);
  EXPECT_TRUE(std::any_of(drt, p.events.end(), [&](const auto& e) {
    return e.stage == "Observations" && e.action == Read && e.range == alias->range;
  }));
  EXPECT_FALSE(std::ranges::any_of(
      p.events, [&](const auto& e) { return e.action == Release && e.range == alias->range; }));
  EXPECT_EQ(p.events.back().scene_bytes, 0U);
}

TEST(SceneMemory, GradeScratchAndMaskFeatherRemainUntilCompletion) {
  auto  doc     = Mixer(2);
  auto& grade   = *multi_grade_test::GradeNode(doc, "branch0");
  auto  ai      = grade_mask_test::MakeAiSegmentationSource();
  ai.descriptor = AiMaskCandidateDescriptor(ai.analysis_extent);
  grade_mask_test::AddMask(grade, grade_mask_test::MakeAiSegmentationMask(MaskId{"face"}, ai));
  multi_grade_test::GradeAdjustment<GradeSharpenModel>(doc, grade.Id(), type_ids::GradeSharpen())
      .ApplyUpdate({.amount = 50.f, .radius = 2.f});
  PipelineApplyRequest request;
  request.role      = ExecutorRole::Batch;
  const auto plan   = GraphCompiler::Compile(doc, kSource, {});
  const auto result = DescribeSceneMemory(plan, doc, request, Requirements);
  ASSERT_TRUE(result.plan) << result.reason;
  const auto& p = *result.plan;
  EXPECT_EQ(Count(p, "Feather rows"), 1);
  EXPECT_EQ(Count(p, "Expand"), 1);
  for (auto name : {"Sharpen rows", "Feather weights"}) {
    const auto it = std::ranges::find(p.ranges, name, &InputRange::owner);
    ASSERT_NE(it, p.ranges.end()) << name;
    const auto id   = it - p.ranges.begin();
    bool       used = false, complete = false, released = false;
    for (const auto& e : p.events) {
      if (e.range == id && e.action == LastUse) used = true;
      if (used && e.action == Complete) complete = true;
      if (e.range == id && e.action == Release) {
        EXPECT_TRUE(complete);
        released = true;
      }
    }
    EXPECT_TRUE(released);
  }
}

TEST(SceneMemory, ColdInputContinuesThroughMixerAndReportsMissingMaskRequirements) {
  auto doc = Mixer(2);
  gpu_dag_test::EnsureTestCameraProfile(doc);
  const auto           input = RawInputLoader::FromDirectRgb(gpu_dag_test::MakeF32RgbaPlane(65, 48),
                                                             gpu_dag_test::FullSensor(65, 48));
  VulkanRenderer       renderer(ExecutorRole::Batch);
  PipelineApplyRequest request;
  request.role                        = ExecutorRole::Batch;
  request.geometry.resolution.quality = RenderQuality::Export;
  const auto result = renderer.InspectInputMemory(doc, input, request, {}, Requirements, true);
  ASSERT_TRUE(result.plan) << result.reason;
  const auto& p = *result.plan;
  EXPECT_EQ(Count(p, "AP1"), 1);
  EXPECT_EQ(Entry(p).scene_members, 1U);
  EXPECT_GT(Entry(p).held.retained, 0U);
  EXPECT_EQ(p.events.back().scene_members, 0U);
  const auto invalid = renderer.InspectInputMemory(
      doc, input, request, {},
      [](const auto& a) {
        return a.storage == InputStorage::R8 ? InputRequirements{} : Requirements(a);
      },
      true);
  EXPECT_FALSE(invalid.plan);
  EXPECT_EQ(invalid.owner, "Unused mask binding");
  EXPECT_FALSE(invalid.reason.empty());
}

TEST(SceneMemory, PlacementReplaysTheExportFromPreparedPixelsThroughReadback) {
  for (bool probe : {false, true}) {
    auto doc = Mixer(2, true);
    gpu_dag_test::EnsureTestCameraProfile(doc);
    const auto     input = RawInputLoader::FromDirectRgb(gpu_dag_test::MakeF32RgbaPlane(65, 48),
                                                         gpu_dag_test::FullSensor(65, 48));
    VulkanRenderer renderer(ExecutorRole::Batch);
    PipelineApplyRequest request;
    request.role                        = ExecutorRole::Batch;
    request.geometry.resolution.quality = RenderQuality::Export;
    request.require_host_output         = true;
    if (probe) {
      auto& grade = *multi_grade_test::GradeNode(doc, "branch0");
      grade_mask_test::AddMask(grade, grade_mask_test::MakeRadialMask(MaskId{"leaf"}));
      request.mask_coverage_probe = MaskCoverageProbe{NodeId{"branch0"}, MaskId{"leaf"}};
    }
    const auto description =
        renderer.InspectInputMemory(doc, input, request, {}, Requirements, true);
    ASSERT_TRUE(description.plan) << description.reason;
    const auto& trace = *description.plan;
    ASSERT_EQ(trace.events.back().stage, "Download");
    vulkan::test::SimulatedAdapter adapter(vulkan::RenderMemoryManager::CreateHost(1ULL << 24));
    constexpr std::uint64_t        capacity = 1ULL << 30;
    adapter.limits.heaps[0]                 = {capacity, capacity, 0, 0};
    adapter.limits.heaps[1]                 = {capacity, capacity, 0, 0, true};
    adapter.limits.host                     = {capacity, capacity, 0};
    std::array                usage{adapter.manager.Inspect(0), adapter.manager.Inspect(1)};
    const RenderMemoryRequest memory{trace, usage, [](const InputRange& r) {
                                       const auto kind    = r.allocation.storage;
                                       const bool staging = kind == InputStorage::Upload ||
                                                            kind == InputStorage::Download;
                                       return RenderBacking{staging ? 1u : 0u, r.capacity, true,
                                                            RenderCopyLayout{r.allocation.bytes}};
                                     }};
    const auto                p = PlanRenderMemory(memory);
    ASSERT_EQ(p.status, RenderPlacement::Fits) << p.reason << " at " << p.event << " " << p.owner;
    EXPECT_TRUE(p.actions.empty());
    EXPECT_EQ(p.peak.planned.bytes, trace.events[trace.device_peak].held.device);
    EXPECT_EQ(p.peak.host.bytes, trace.events[trace.host_peak].held.host);
    EXPECT_LT(p.peak.without_swap.bytes, p.peak.planned.bytes);
    usage[0].headroom = p.peak.without_swap.bytes;
    const auto lean   = PlanRenderMemory(memory);
    ASSERT_EQ(lean.status, RenderPlacement::Fits) << lean.reason << " at " << lean.event;
    EXPECT_FALSE(lean.actions.empty());
    EXPECT_EQ(lean.peak.planned.bytes, p.peak.without_swap.bytes);
    EXPECT_EQ(lean.peak.swap.bytes, 0);
    EXPECT_EQ(ReplayRenderMemory(memory, lean.actions).status, RenderPlacement::Fits);
    usage[0].headroom = p.peak.without_swap.bytes - 1;
    const auto tight  = PlanRenderMemory(memory);
    ASSERT_EQ(tight.status, RenderPlacement::UsesSwap)
        << tight.reason << " at " << tight.event << " " << tight.owner << " "
        << p.peak.mandatory.bytes << " / " << p.peak.without_swap.bytes;
    EXPECT_GT(tight.peak.bytes_out, 0);
    EXPECT_EQ(tight.peak.bytes_out, tight.peak.bytes_in);
    EXPECT_LE(tight.peak.planned.bytes, *usage[0].headroom);
    EXPECT_EQ(ReplayRenderMemory(memory, tight.actions).status, RenderPlacement::UsesSwap);
    const std::string label = probe ? "probe_" : "scene_";
    RecordProperty(label + "without_swap", std::to_string(p.peak.without_swap.bytes));
    RecordProperty(label + "mandatory", std::to_string(p.peak.mandatory.bytes));
    RecordProperty(label + "planned", std::to_string(tight.peak.planned.bytes));
    RecordProperty(label + "swap", std::to_string(tight.peak.swap.bytes));
    usage[0].headroom  = p.peak.mandatory.bytes - 1;
    const auto blocked = PlanRenderMemory(memory);
    EXPECT_EQ(blocked.status, RenderPlacement::DeviceLimit);
    EXPECT_EQ(blocked.evidence, PlacementEvidence::MandatorySet);
    EXPECT_EQ(blocked.deficit, 1);
    EXPECT_TRUE(blocked.actions.empty());
  }
}

constexpr std::uint64_t gib = 1ULL << 30;

/// The real scene pool owns each simulated allocation. A submitted reader can keep
/// the allocation charged after the pool has stopped advertising its capacity.
struct SceneAllocator {
  struct SceneWorkImage {
    std::size_t                                capacity;
    vulkan::test::SimulatedAdapter::Allocation allocation;
    auto                                       Bytes() const -> std::size_t { return capacity; }
    auto TrySetExtent(std::uint32_t w, std::uint32_t h) const -> bool {
      return std::size_t{w} * h * 16 <= capacity;
    }
  };
  vulkan::test::SimulatedAdapter gpu;
  auto CreateSceneWorkImage(std::uint32_t w, std::uint32_t h) -> SceneWorkImage {
    const auto bytes = std::size_t{w} * h * 16;
    return {bytes, gpu.Grow(bytes)};
  }
};

TEST(SceneMemory, RepeatedPortraitGradesUseOnlyIndividualSlabsThatFit) {
  auto doc = multi_grade_test::MakeIdentityGradeDocument();
  multi_grade_test::AddCleanGradesBeforeDrt(doc, {"finish"});
  for (const auto& id : {doc.PrimaryGrade()->Id(), NodeId{"finish"}})
    multi_grade_test::GradeAdjustment<GradeSkinRetouchModel>(doc, id, type_ids::GradeSkinRetouch())
        .ApplyUpdate({.smoothing = 75});
  constexpr Extent2D             size{4498, 6739};
  constexpr DevelopCompileSource source{DevelopInputKind::DirectRgb, size, size, size};
  PipelineApplyRequest           request;
  request.submission.metadata.frame_role = FrameRole::DetailPatch;
  const auto            plan             = GraphCompiler::Compile(doc, source, request.geometry);
  constexpr std::size_t slab             = 384u << 20;
  // Four half-size slabs have the same total as two full ones, but cannot span a plane.
  const std::array      capacities{slab / 2, slab, slab / 2, slab / 2, slab, slab / 2, slab, slab};
  SceneMemoryBindings   bindings;
  bindings.lease = [&](const auto& output) -> std::optional<std::uint64_t> {
    if (output.value == plan.sensor_linear_output) return 1;
    return {};
  };
  const auto inspect = [&](std::size_t count, std::size_t expected) {
    bindings.slab_capacity = [&](std::size_t i) { return i < count ? capacities.at(i) : 0; };
    const auto result      = DescribeSceneMemory(plan, doc, request, Requirements, bindings);
    if (!result.plan) throw std::runtime_error(result.reason);
    const auto& trace = *result.plan;
    EXPECT_EQ(Count(trace, "Retained scratch"), count);
    EXPECT_EQ(trace.retained_slab_used.size(), count);
    for (std::size_t i = 0; i < count; ++i)
      EXPECT_EQ(trace.retained_slab_used.at(i), capacities.at(i) == slab);
    std::vector<std::size_t> planes;
    std::size_t              growth = 0;
    for (const auto& e : trace.events) {
      if (e.action == Acquire && trace.ranges.at(*e.range).owner.starts_with("Skin "))
        growth += trace.ranges.at(*e.range).capacity;
      if (!e.plane || !e.plane->owner.starts_with("Skin ")) continue;
      EXPECT_EQ(e.plane->offset, 0u);
      EXPECT_EQ(trace.ranges.at(*e.range).allocation.bytes, slab);
      planes.push_back(*e.range);
    }
    EXPECT_EQ(growth, expected);
    EXPECT_EQ(planes.size(), 8u);
    if (planes.size() == 8) {
      EXPECT_TRUE(std::equal(planes.begin(), planes.begin() + 4, planes.begin() + 4));
      EXPECT_EQ(std::set<std::size_t>(planes.begin(), planes.end()).size(), 4u);
    }
    vulkan::test::SimulatedAdapter adapter;
    adapter.limits.heaps[0] = {8 * gib, 8 * gib, 0, 0};
    adapter.limits.host     = {8 * gib, 8 * gib, 0};
    const std::array heaps{adapter.manager.Inspect(0)};
    const auto       placement = PlanRenderMemory(
        {trace, heaps, [](const InputRange& r) { return RenderBacking{0u, r.capacity}; }});
    EXPECT_EQ(placement.status, RenderPlacement::Fits) << placement.reason;
    return placement.peak.additional.bytes;
  };
  const auto cold = inspect(0, 4 * slab);
  EXPECT_EQ(inspect(6, 2 * slab) + 2 * slab, cold);
  EXPECT_EQ(inspect(8, 0) + 4 * slab, cold);
}

TEST(SceneMemory, WarmExportCountsOnlyCompletedCompatibleCapacityOnce) {
  const auto           doc  = Mixer(2, true);
  const auto           plan = GraphCompiler::Compile(doc, kSource, {});
  PipelineApplyRequest request;
  request.role                        = ExecutorRole::Batch;
  request.geometry.resolution.quality = RenderQuality::Export;
  request.require_host_output         = true;
  SceneAllocator backend;
  auto&          gpu  = backend.gpu;
  gpu.limits.heaps[0] = {gib, gib, 0, 0};
  gpu.limits.heaps[1] = {gib, gib, 0, 0, true};
  gpu.limits.host     = {gib, gib, 0};
  SceneWorkImagePool<SceneAllocator> pool;
  const auto                         extent = plan.geometry.render_extent;
  pool.Ensure(backend, {extent.width, extent.height});
  SceneMemoryBindings bindings;
  bindings.capacity  = [&](SceneWorkMember member) { return pool.Capacity(member); };
  const auto inspect = [&](std::size_t expected_warm) {
    const auto result = DescribeSceneMemory(plan, doc, request, Requirements, bindings);
    if (!result.plan) throw std::runtime_error(result.reason);
    EXPECT_EQ(Count(*result.plan, "Warm scene member"), expected_warm);
    // The first reuse of an existing slot and all subsequent bindings of that
    // physical allocation have zero growth, even when the logical owner changes.
    std::vector<bool> acquired(result.plan->ranges.size());
    for (const auto& e : result.plan->events) {
      if (e.action == Acquire) acquired.at(result.plan->ranges.at(e.range.value()).backing) = true;
    }
    const std::array          heaps{gpu.manager.Inspect(0), gpu.manager.Inspect(1)};
    const RenderMemoryRequest memory{
        *result.plan, heaps, [&](const InputRange& r) {
          const auto kind   = r.allocation.storage;
          const bool mapped = kind == InputStorage::Upload || kind == InputStorage::Download;
          return RenderBacking{mapped ? 1u : 0u, acquired.at(r.backing) ? r.capacity : 0};
        }};
    const auto placement = PlanRenderMemory(memory);
    if (placement.status == RenderPlacement::Fits) {
      EXPECT_TRUE(placement.actions.empty());
      const auto replay = ReplayRenderMemory(memory, placement.actions);
      EXPECT_EQ(replay.status, placement.status);
      EXPECT_EQ(replay.peak.additional.bytes, placement.peak.additional.bytes);
    }
    return placement;
  };

  const auto cold = inspect(0);
  ASSERT_EQ(cold.status, RenderPlacement::Fits);
  const auto peak  = cold.peak.additional.bytes;
  const auto slot  = SceneWorkMember::Member0;
  const auto bytes = pool.Member(slot).Bytes();
  ASSERT_EQ(bytes, plan.scene_bytes);
  gpu.Report(0, peak, 0);
  const auto warm = inspect(1);
  ASSERT_EQ(warm.status, RenderPlacement::Fits) << warm.reason << " " << warm.owner;
  EXPECT_EQ(warm.peak.additional.bytes + bytes, peak);
  EXPECT_EQ(warm.peak.planned.bytes, cold.peak.planned.bytes);
  EXPECT_EQ(pool.AllocationCount(), 1u);

  gpu.Submit(pool.Resident(slot).allocation);
  pool.ReleaseMember(slot);
  EXPECT_EQ(pool.Capacity(slot), 0u);
  EXPECT_EQ(gpu.manager.Inspect(0).committed, bytes);
  const auto pending = inspect(0);
  EXPECT_EQ(pending.status, RenderPlacement::DeviceLimit);
  EXPECT_GT(pending.deficit, 0u);
  gpu.Complete();
  EXPECT_EQ(gpu.manager.Inspect(0).committed, 0u);
  {
    auto claim = gpu.Reserve("Thumbnail", {{.heap = 0, .bytes = 1}});
    ASSERT_TRUE(claim.reservation);
    const auto busy = inspect(0);
    EXPECT_EQ(busy.status, RenderPlacement::Busy);
    EXPECT_EQ(busy.holder, "Thumbnail");
    EXPECT_EQ(busy.deficit, 1u);
    gpu.Report(0, peak - 1, 0);
    const auto blocked = inspect(0);
    EXPECT_EQ(blocked.status, RenderPlacement::DeviceLimit);
    EXPECT_TRUE(blocked.holder.empty());
    EXPECT_EQ(blocked.deficit, 1u);
  }
  gpu.Report(0, peak, 0);
  EXPECT_EQ(inspect(0).status, RenderPlacement::Fits);
  EXPECT_EQ(gpu.manager.Inspect(0).pending, 0u);
}

/// Compile geometry and storage only. No host pixel plane is needed, even for the 100 MP case.
auto CompileTrace(const PipelineDocument& doc, Extent2D full, bool region) -> InputMemoryResult {
  PipelineApplyRequest request;
  request.require_host_output = true;
  if (region) {
    request.geometry.view.visible_rect_in_edit_space = {0.125f, 0.25f, 0.5f, 0.5f};
  } else {
    request.role                        = ExecutorRole::Batch;
    request.geometry.resolution.quality = RenderQuality::Export;
  }
  const auto plan = GraphCompiler::Compile(doc, {DevelopInputKind::DirectRgb, full, full, full},
                                           request.geometry);
  return DescribeSceneMemory(plan, doc, request, Requirements);
}

/// Give staging its own heap. Only the producers identified by the compiler may move.
auto Simulate(const InputMemoryPlan& trace, std::uint64_t device, std::uint64_t swap,
              bool shared = false, std::uint64_t resident = 0) -> RenderMemoryPlan {
  vulkan::test::SimulatedAdapter gpu(vulkan::RenderMemoryManager::CreateHost(swap));
  gpu.limits.heaps[0] = {device, device, resident, 0, shared};
  gpu.limits.heaps[1] = {32 * gib, 32 * gib, 0, 0, true};
  gpu.limits.host     = {64 * gib, 64 * gib, 0};
  gpu.limits.unified  = shared;
  const std::array          usage{gpu.manager.Inspect(0), gpu.manager.Inspect(1)};
  const RenderMemoryRequest request{
      trace, usage, [](const InputRange& r) {
        const auto kind    = r.allocation.storage;
        const bool staging = kind == InputStorage::Upload || kind == InputStorage::Download;
        return RenderBacking{staging ? 1u : 0u, r.capacity, true,
                             RenderCopyLayout{r.allocation.bytes, 0, 1}};
      }};
  const auto p = PlanRenderMemory(request);
  if (p.status == RenderPlacement::Fits || p.status == RenderPlacement::UsesSwap) {
    const auto replay = ReplayRenderMemory(request, p.actions);
    EXPECT_EQ(replay.status, p.status) << replay.reason << " " << replay.event;
    EXPECT_EQ(replay.peak.planned.bytes, p.peak.planned.bytes);
    EXPECT_LE(p.peak.planned.bytes, device);
    EXPECT_LE(p.peak.swap.bytes, shared ? 0 : swap);
    EXPECT_EQ(p.peak.bytes_out, p.peak.bytes_in);
  } else {
    EXPECT_TRUE(p.actions.empty());
    EXPECT_FALSE(p.reason.empty());
  }
  return p;
}

TEST(SceneMemory, SpatialHitsReadResidentPlanesAndToneSliderRebuildsOnlyTheResult) {
  auto       doc = multi_grade_test::MakeIdentityGradeDocument();
  const auto id  = doc.PrimaryGrade()->Id();
  multi_grade_test::GradeAdjustment<ShadowsModel>(doc, id, type_ids::Shadows()).SetValue(60);
  multi_grade_test::GradeAdjustment<GradeClarityModel>(doc, id, type_ids::GradeClarity())
      .SetValue(80);
  constexpr Extent2D size{2049, 1359};
  const auto         plan =
      GraphCompiler::Compile(doc, {DevelopInputKind::DirectRgb, size, size, size}, {});
  PipelineApplyRequest request;
  request.submission.metadata.frame_role = FrameRole::QualityBase;
  std::uint64_t cold_bytes               = 0;
  for (auto state : {LocalToneAction::RebuildSourceAndResult, LocalToneAction::RebuildResult,
                     LocalToneAction::SampleCanonical}) {
    SpatialReferences refs;
    refs.Resolve(plan, doc, [&](const GraphValueId& value, ImageExtent, unsigned) {
      return state == LocalToneAction::SampleCanonical ||
             (state == LocalToneAction::RebuildResult && value != LocalToneResultId(id));
    });
    ASSERT_EQ(refs.tone.at(id).action, state);
    ASSERT_FALSE(refs.needs_full_input);
    SceneMemoryBindings bindings;
    bindings.references = &refs;
    const auto result   = DescribeSceneMemory(plan, doc, request, Requirements, bindings);
    ASSERT_TRUE(result.plan) << result.reason;
    const auto& trace = *result.plan;
    // Existing planes already count towards driver usage at placement.
    const auto& ref   = refs.clarity.at(id);
    const auto& tone  = refs.tone.at(id);
    const auto  bytes = [](ImageExtent e) { return e.width * e.height * sizeof(float); };
    const auto  resident =
        (ref.build ? 0 : bytes(ref.Storage())) + (tone.reuse_source                           ? 1
                                                  : state == LocalToneAction::SampleCanonical ? 2
                                                                                              : 0) *
                                                     bytes(tone.mask_extent);
    const auto placement = Simulate(trace, 8 * gib, 0, true, resident);
    ASSERT_EQ(placement.status, RenderPlacement::Fits) << placement.reason;
    const auto required = placement.peak.additional.bytes + resident;
    EXPECT_EQ(required, placement.peak.without_swap.bytes);
    ASSERT_GT(required, 0);
    EXPECT_EQ(Simulate(trace, required, 0, true, resident).status, RenderPlacement::Fits);
    EXPECT_EQ(Simulate(trace, required - 1, 0, true, resident).status,
              RenderPlacement::DeviceLimit);
    if (state == LocalToneAction::RebuildSourceAndResult) cold_bytes = required;
    if (state == LocalToneAction::SampleCanonical) EXPECT_LT(required, cold_bytes);
    const auto planes = [&](std::string_view name) {
      return std::ranges::count_if(trace.events, [&](const auto& event) {
        return event.plane && event.plane->owner == name;
      });
    };
    EXPECT_EQ(Count(trace, "Clarity reference"), 1);
    EXPECT_EQ(Count(trace, "Local tone source"), 1);
    EXPECT_EQ(Count(trace, "Local tone reference"), 1);
    const bool hit = state == LocalToneAction::SampleCanonical;
    EXPECT_EQ(planes("Local tone source copy"), hit);
    EXPECT_EQ(planes("Local tone result copy"), hit);
    EXPECT_EQ(planes("Local tone layers") == 0, hit);
    EXPECT_EQ(planes("Local tone result") == 0, hit);
    EXPECT_EQ(ref.build, state == LocalToneAction::RebuildSourceAndResult);
    if (!ref.build)
      EXPECT_TRUE(std::ranges::none_of(trace.events, [&](const auto& event) {
        return event.plane && event.plane->owner == "Clarity" &&
               event.plane->extent.width < ClarityLevelExtent(size.width, ref.local_level + 2);
      }));
  }
}

TEST(SceneMemory, ResolutionAndLimitSweepPreservesAllBounds) {
  using enum RenderPlacement;
  std::array<unsigned, 7> counts{};
  for (const auto size : {Extent2D{3000, 2000}, Extent2D{6000, 4000}, Extent2D{8256, 5504},
                          Extent2D{12500, 8000}, Extent2D{2050, 1538}}) {
    const bool region = size.width == 2050;
    SCOPED_TRACE(size.width);
    auto doc = Mixer(2, true);
    if (region) {
      grade_mask_test::AddMask(*multi_grade_test::GradeNode(doc, "branch0"),
                               grade_mask_test::MakeRadialMask(MaskId{"leaf"}));
      doc.MarkTopologyChanged();
    }
    const auto result = CompileTrace(doc, size, region);
    ASSERT_TRUE(result.plan) << result.owner << result.reason;
    const auto& t = *result.plan;
    EXPECT_EQ(t.output, (region ? Extent2D{1025, 769} : size));
    const auto full = Simulate(t, 32 * gib, 0);
    ASSERT_EQ(full.status, Fits) << full.reason;
    EXPECT_EQ(full.peak.planned.bytes, t.events[t.device_peak].held.device);
    const auto required = full.peak.mandatory.bytes;
    const auto limit    = full.peak.without_swap.bytes;
    for (auto heap : {2, 4, 6, 8, 12, 16}) {
      for (unsigned swap = 0; swap <= 8; ++swap) {
        SCOPED_TRACE(::testing::Message() << heap << " GiB, swap " << swap);
        const auto p = Simulate(t, heap * gib, swap * gib);
        ++counts.at(static_cast<unsigned>(p.status));
        if (heap * gib >= limit)
          EXPECT_EQ(p.status, Fits);
        else if (heap * gib < required)
          EXPECT_EQ(p.status, DeviceLimit);
        else
          EXPECT_EQ(p.status,
                    swap * gib >= size.width * size.height * 16ULL ? UsesSwap : SwapLimit);
      }
    }
    for (auto boundary : {required, limit, full.peak.planned.bytes}) {
      for (int delta : {-1, 0, 1}) {
        const auto bytes = boundary + delta;
        const auto p     = Simulate(t, bytes, 8 * gib);
        EXPECT_EQ(p.status, bytes < required ? DeviceLimit
                            : bytes < limit  ? UsesSwap
                                             : Fits)
            << p.reason << " " << p.stage << " " << bytes;
      }
    }
    if (!region) {
      const auto moved = Simulate(t, limit - 1, 8 * gib);
      ASSERT_EQ(moved.status, UsesSwap) << moved.reason;
      const auto cap = moved.peak.swap.bytes;
      ASSERT_GT(cap, 0u);
      for (int delta : {-1, 0, 1})
        EXPECT_EQ(Simulate(t, limit - 1, cap + delta).status, delta < 0 ? SwapLimit : UsesSwap);
      EXPECT_EQ(Simulate(t, limit - 1, 8 * gib, true).status, DeviceLimit);
    }
    std::cout << "Width " << size.width << " required/no swap/cold " << required << '/' << limit
              << '/' << full.peak.planned.bytes << '\n';
  }
  std::cout << "Heap sweep fits/swap/device/swap limit/unresolved " << counts[0] << '/' << counts[1]
            << '/' << counts[3] << '/' << counts[5] << '/' << counts[6] << '\n';
  EXPECT_EQ(counts[6], 0u);
}

/// Withdraw exactly one byte before each growth in a compiled export. An earlier frame
/// claim cannot authorize a new allocation after a change in the heap or RAM measurement.
TEST(SceneMemory, BudgetDropDuringEachStageStopsBeforeGrowth) {
  using namespace vulkan;
  const auto input = RawInputLoader::FromDirectRgb(gpu_dag_test::MakeF32RgbaPlane(257, 129),
                                                   gpu_dag_test::FullSensor(257, 129));
  PipelineApplyRequest request;
  request.role                        = ExecutorRole::Batch;
  request.require_host_output         = true;
  request.geometry.resolution.quality = RenderQuality::Export;
  auto doc                            = Mixer(2, true);
  gpu_dag_test::EnsureTestCameraProfile(doc);
  grade_mask_test::AddMask(*multi_grade_test::GradeNode(doc, "branch0"),
                           grade_mask_test::MakeRadialMask(MaskId{"leaf"}));
  doc.MarkTopologyChanged();
  dynamic_cast<SharpenModel&>(*doc.Drt()->FindAdjustmentByType(type_ids::Sharpen()))
      .SetAmount(60.f);
  std::set<std::string_view> stages;
  for (const auto method : {DrtMethod::Aldrt, DrtMethod::FilmPrint}) {
    DrtParameterUpdate update;
    update.method              = method;
    update.film_negative       = "kodak_5207";
    update.film_print_material = "kodak_2383";
    update.film_scene_light    = "reference";
    doc.Drt()->Params().ApplyUpdate(update);
    const auto result = DescribeInputMemory(doc, input, request, Requirements, nullptr, {}, 0,
                                            false, DefaultLutResourceResolver().get());
    ASSERT_TRUE(result.plan) << result.reason;
    for (const auto& e : result.plan->events) {
      if (e.action != Acquire) continue;
      const auto& r = result.plan->ranges.at(e.range.value());
      SCOPED_TRACE(::testing::Message() << e.stage << " / " << r.owner);
      stages.insert(e.stage);
      const auto kind    = r.allocation.storage;
      const bool host    = kind == InputStorage::Host;
      const bool staging = kind == InputStorage::Upload || kind == InputStorage::Download;
      const auto heap    = staging ? 1u : 0u;
      vulkan::test::SimulatedAdapter gpu;
      const auto limit = host ? e.held.host : staging ? e.held.staging : e.held.device;
      ASSERT_GE(limit, r.capacity);
      const auto used        = limit - r.capacity;
      gpu.limits.heaps[heap] = {limit, limit, used, 0};
      if (host || staging) gpu.limits.host = {e.held.host, r.capacity, 0};
      const RenderMemoryDemand demand{host ? std::nullopt : std::optional{heap}, r.capacity, 1,
                                      host || staging ? HostUse::Normal : HostUse::None};
      const std::string        owner(r.owner);
      auto                     claim = gpu.Reserve(owner, {demand});
      ASSERT_TRUE(claim.reservation) << claim.Diagnostic();
      if (host)
        gpu.limits.host.available = r.capacity - 1;
      else
        gpu.Report(heap, limit - 1, used);
      const auto denied = gpu.manager.TryReserve(owner, {&demand, 1}, claim.reservation.Pending());
      ASSERT_EQ(denied.status, host ? MemoryStatus::HostLimit : MemoryStatus::DeviceLimit)
          << denied.Diagnostic();
      EXPECT_EQ(denied.deficit, 1u);
      EXPECT_FALSE(denied.reservation);
      const auto state = gpu.manager.Inspect(heap);
      EXPECT_EQ(state.committed, 0u);
      EXPECT_EQ(state.held_host, 0u);
      EXPECT_EQ(state.pending, host ? 0 : r.capacity);
      EXPECT_EQ(state.pending_host, host || staging ? r.capacity : 0);
      claim.reservation = {};
      EXPECT_EQ(gpu.manager.Inspect(heap).pending, 0u);
      EXPECT_EQ(gpu.manager.Inspect(heap).pending_host, 0u);
    }
  }
  for (auto stage :
       {"Input", "Sensor upload", "CameraToAp1", "MaskEvaluate", "GradeMix", "FP6", "Download"})
    EXPECT_TRUE(stages.contains(stage)) << stage;
  std::cout << "Pressure at";
  for (auto stage : stages) std::cout << " [" << stage << ']';
  std::cout << '\n';
}

TEST(SceneMemory, ReopeningOnAnotherDeviceRecomputesValidity) {
  auto                   doc   = Mixer(2, true);
  const auto             root  = ComputeRootId(42, doc, std::nullopt);
  auto&                  grade = *multi_grade_test::GradeNode(doc, "branch0");
  const SetNodeMixChange edit{grade.Id(), grade.Mix(), 0.625f};
  const auto             commit = EditCommit::MakePipelineEdit(
      root, std::nullopt,
      PipelineEditBatch::Make(PipelineEditOperationKind::SetNodeMix, {edit},
                                          "history.operation.set_node_mix"));
  grade.SetMix(edit.after_mix);
  const auto         head  = commit.GetCommitHash();
  const auto         chain = FoldTransactionChainHash(ComputeRootChainHash(root), head);
  const auto         saved = EncodePipelineDocumentCheckpoint(root, head, chain, doc).dump();
  constexpr Extent2D size{6000, 4000};
  const auto         original = CompileTrace(doc, size, false);
  ASSERT_TRUE(original.plan) << original.reason;
  const auto before = Simulate(*original.plan, 8 * gib, 0);
  ASSERT_EQ(before.status, RenderPlacement::Fits);
  const auto opened = DecodePipelineDocumentCheckpoint(nlohmann::json::parse(saved));
  const auto second = CompileTrace(opened.document, size, false);
  ASSERT_TRUE(second.plan) << second.reason;
  const auto tight = before.peak.without_swap.bytes - 1;
  EXPECT_EQ(Simulate(*second.plan, tight, 4 * gib, true).status, RenderPlacement::DeviceLimit);
  EXPECT_EQ(Simulate(*second.plan, tight, 4 * gib, false).status, RenderPlacement::UsesSwap);
  EXPECT_EQ(opened.document.ToJson().at("nodes"), doc.ToJson().at("nodes"));
  EXPECT_EQ(opened.head_commit_hash, head);
  EXPECT_EQ(opened.root_id, root);
  EXPECT_EQ(opened.transaction_chain_hash, chain);
  EXPECT_EQ(EncodePipelineDocumentCheckpoint(opened.root_id, opened.head_commit_hash,
                                             opened.transaction_chain_hash, opened.document)
                .dump(),
            saved);
}

}  // namespace
}  // namespace altraw
