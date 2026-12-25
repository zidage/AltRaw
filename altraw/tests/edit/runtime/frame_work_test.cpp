//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "edit/runtime/frame_work.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "../../support/scene_join.hpp"
#include "../graph/grade_owned_mask_support.hpp"
#include "edit/runtime/graph_compiler.hpp"

namespace altraw {
namespace {

auto Image(std::string name) -> GraphValueId { return {NodeId{std::move(name)}, PortId{"image"}}; }

/// Small one-pixel graphs make each RGBA slot cost exactly 16 bytes.
auto Add(ExecutionPlan& plan, const std::string& name,
         std::initializer_list<std::string> inputs = {}, bool replace = false) -> GpuPassDesc& {
  plan.geometry.render_extent = {1, 1};
  const auto index            = plan.passes.size();
  plan.frame_reads.required_passes.push_back(index);
  auto& pass =
      plan.passes.emplace_back(MakeGpuPass(GpuPassKind::SceneJoin, NodeId{name},
                                           static_cast<std::uint32_t>(index), {}, {{Image(name)}}));
  for (const auto& input : inputs) {
    pass.inputs.push_back({PortId{std::to_string(pass.inputs.size())}, Image(input)});
  }
  if (replace) pass.in_place_input = PortId{"0"};
  pass.scratch_bytes = 0;
  return pass;
}

auto Value(const FrameWork& work, const GraphValueId& id) -> const WorkValue& {
  const auto it = std::ranges::find(work.values, id, &WorkValue::id);
  if (it == work.values.end()) throw std::runtime_error("Missing result");
  return *it;
}

/// Replay writes without using computed last uses. A late reader must still find its own value.
void CheckReaders(const ExecutionPlan& plan, const FrameWork& work) {
  std::vector<std::optional<std::size_t>> contents(work.work_slots.size());
  for (const auto& step : work.steps) {
    const auto& pass = plan.passes.at(step.pass);
    for (auto read : step.reads) {
      const auto& value = work.values.at(read.value);
      if (value.leased || value.resource.storage == WorkStorage::EncoderPrivate) {
        EXPECT_FALSE(value.slot);
        continue;
      }
      ASSERT_TRUE(value.slot);
      EXPECT_EQ(contents.at(*value.slot), read.value);
    }
    for (auto write : step.writes) {
      const auto& value = work.values.at(write);
      if (value.resource.storage == WorkStorage::EncoderPrivate) continue;
      ASSERT_TRUE(value.slot);
      EXPECT_EQ(work.work_slots.at(*value.slot), value.resource);
      for (auto read : step.reads) {
        if (work.values.at(read.value).slot == value.slot)
          EXPECT_EQ(pass.in_place_input, pass.inputs.at(read.input).port);
      }
      contents.at(*value.slot) = write;
    }
  }
  for (std::size_t i = 0; i < work.values.size(); ++i) {
    const auto& value = work.values[i];
    if (value.retained && !value.leased) EXPECT_EQ(contents.at(value.slot.value()), i);
  }
}

TEST(FrameWorkPlan, LinearScanMatchesPeakOverlap) {
  // Six definitions with every possible inclusive endpoint give 6! interval families.
  constexpr std::size_t count = 6;
  for (std::size_t code = 0; code < 720; ++code) {
    ExecutionPlan                  plan;
    std::array<std::size_t, count> overlap{};
    auto                           rest = code;
    for (std::size_t i = 0; i < count; ++i) Add(plan, std::to_string(i));
    for (std::size_t i = 0; i < count; ++i) {
      const auto end = i + rest % (count - i);
      rest /= count - i;
      for (auto j = i; j <= end; ++j) ++overlap[j];
      if (end != i) {
        const auto name = std::to_string(i);
        plan.passes[end].inputs.push_back({PortId{name}, Image(name)});
      }
    }
    const auto work = AllocateFrameWork(plan, plan.frame_reads, plan.frame_reads.required_passes);
    CheckReaders(plan, work);
    EXPECT_EQ(work.work_slots.size(), std::ranges::max(overlap)) << code;
    for (std::size_t i = 0; i < count; ++i) EXPECT_EQ(work.steps[i].live_bytes, overlap[i] * 16);
  }
}

auto Branches(bool binary, bool replace) -> ExecutionPlan {
  ExecutionPlan plan;
  Add(plan, "X");
  Add(plan, "A1", {"X"});
  Add(plan, "A2", {"A1"});
  Add(plan, "B", {"X"});
  Add(plan, "C", {"X"});
  if (binary) {
    Add(plan, "M1", {"A2", "B"}, replace);
    Add(plan, "M", {"M1", "C"}, replace);
  } else {
    Add(plan, "M", {"A2", "B", "C"});
  }
  plan.frame_reads.roots.push_back({FrameReadKind::Display, Image("M"), NodeId{"drt"}});
  return plan;
}

TEST(FrameWorkPlan, OrderedJoinRespectsLastUse) {
  for (const auto [binary, replace] : {std::pair{false, false}, {true, false}, {true, true}}) {
    const auto  plan  = Branches(binary, replace);
    auto        order = plan.frame_reads.required_passes;
    std::size_t legal = 0, minimum = order.size();
    do {
      const auto before = [&](int a, int b) {
        return std::ranges::find(order, a) < std::ranges::find(order, b);
      };
      if (order.front() || order.back() != order.size() - 1 || !before(1, 2)) continue;
      if (binary && (!before(2, 5) || !before(3, 5))) continue;
      ++legal;
      const auto work = AllocateFrameWork(plan, plan.frame_reads, order);
      CheckReaders(plan, work);
      minimum = std::min(minimum, work.work_slots.size());
      if (!replace) EXPECT_EQ(work.work_slots.size(), 4U);
    } while (std::next_permutation(order.begin(), order.end()));
    EXPECT_EQ(legal, binary ? 15U : 12U);
    EXPECT_EQ(minimum, replace ? 3U : 4U);
    const auto best = ScheduleFrameWork(plan, plan.frame_reads);
    CheckReaders(plan, best);
    EXPECT_EQ(best.work_slots.size(), minimum);
    EXPECT_EQ(best.peak_active_bytes, 16 * minimum);
    EXPECT_EQ(best.reserved_bytes, 16 * minimum);
    EXPECT_EQ(best.retained_bytes, 16U);
  }
}

TEST(FrameWorkPlan, AliasKeepsSharedInputAlive) {
  auto  doc   = test::JoinedDocument();
  auto& graph = doc.Graph();
  graph.Connect(NodeId{"left"}, PortId{"image"}, NodeId{"join"}, PortId{"extra"});
  dynamic_cast<ColorGradeNodeModel&>(*graph.FindNode(NodeId{"left"})).SetEnabled(false);
  auto& shared = dynamic_cast<ColorGradeNodeModel&>(*graph.FindNode(NodeId{"grade.primary"}));
  shared.SetMix(0.0f);
  auto mask = grade_mask_test::MakeRadialMask(MaskId{"radial"});
  grade_mask_test::AddMask(shared, std::move(mask));
  const std::array ops{SceneOperation{OperatorTypeId{"test.join"}, GpuPassKind::SceneJoin}};
  auto             plan = GraphCompiler::CompileStatic(
      doc, {DevelopInputKind::DirectRgb, {8, 8}, {8, 8}, {8, 8}}, 0, ops);
  const PipelinePointSampleRequest sample{PipelineSampleStage::GradeHlsInput, shared.Id()};
  GraphCompiler::BindFrameGeometry(plan, doc, {}, {.sample = &sample});
  const auto work = ScheduleFrameWork(plan, plan.frame_reads);
  CheckReaders(plan, work);
  ASSERT_EQ(plan.frame_reads.observation_only.size(), 1U);
  const auto observed =
      std::ranges::find(work.steps, plan.frame_reads.observation_only[0], &WorkStep::pass);
  ASSERT_NE(observed, work.steps.end());
  EXPECT_TRUE(observed->writes.empty());
  ASSERT_EQ(observed->reads.size(), 1U);
  EXPECT_EQ(work.values[observed->reads[0].value].id, plan.develop_output);
  const auto joined =
      std::ranges::find(work.steps, plan.IndexOf(GpuPassKind::SceneJoin), &WorkStep::pass);
  ASSERT_NE(joined, work.steps.end());
  const auto& join = *joined;
  ASSERT_EQ(join.reads.size(), 3U);
  EXPECT_EQ(join.reads[0].value, join.reads[2].value);
  EXPECT_EQ(work.values[join.reads[0].value].id, plan.develop_output);
  EXPECT_EQ(work.values[join.reads[1].value].id, Image("right"));
  EXPECT_EQ(work.root_values.at(1), join.reads[0].value);
  EXPECT_EQ(Value(work, plan.develop_output).last, std::max(joined, observed) - work.steps.begin());
  EXPECT_FALSE(work.peak_active_bytes);
  const auto text = DescribeFrameWork(plan, work);
  EXPECT_NE(text.find("owner=join read=base:grade.primary.image from=develop.image slot="),
            std::string::npos);
  EXPECT_NE(text.find("write=join.result slot="), std::string::npos);
  EXPECT_NE(text.find("scratch=unknown"), std::string::npos);

  const auto hit = GraphCompiler::BindFrameReads(
      plan, doc, {.sample = &sample},
      [&](const auto& output) { return output.value == plan.display_output; });
  const auto cached = ScheduleFrameWork(plan, hit);
  CheckReaders(plan, cached);
  EXPECT_EQ(cached.lease_bytes, 8U * 8 * 16);
  EXPECT_TRUE(Value(cached, plan.display_output).leased);
  EXPECT_EQ(cached.steps.back().pass, hit.observation_only.at(0));
  EXPECT_TRUE(cached.steps.back().writes.empty());
  auto missing = hit;
  missing.required_passes.pop_back();
  EXPECT_THROW((void)ScheduleFrameWork(plan, missing), std::runtime_error);
}

TEST(FrameWorkPlan, PrivateDisplayAndDevelopStepsDoNotReserveExtraImages) {
  const auto    doc = CreateDefaultPipelineDocument();
  RenderRequest request;
  request.view.visible_rect_in_edit_space = {0.25f, 0.25f, 0.25f, 0.25f};
  const auto plan                         = GraphCompiler::Compile(
      doc, {DevelopInputKind::DirectRgb, {1024, 1024}, {1024, 1024}, {1024, 1024}}, request);
  const auto work = ScheduleFrameWork(plan, plan.frame_reads);
  CheckReaders(plan, work);
  const auto& base = Value(work, plan.drt.scene_output);
  EXPECT_EQ(base.resource.storage, WorkStorage::EncoderPrivate);
  EXPECT_FALSE(base.slot);
  EXPECT_FALSE(Value(work, plan.passes.front().outputs.front().value).slot);
  EXPECT_EQ(Value(work, plan.sensor_linear_output).bytes, 1024U * 1024 * 16);
  EXPECT_EQ(Value(work, plan.geometry_output).bytes, plan.scene_bytes);
  EXPECT_LT(plan.scene_bytes, 1024U * 1024 * 16);
  EXPECT_EQ(work.retained_bytes, plan.scene_bytes);
  EXPECT_TRUE(Value(work, plan.display_output).slot);
  auto invalid            = plan.frame_reads;
  invalid.roots[0].source = plan.drt.scene_output;
  EXPECT_THROW((void)ScheduleFrameWork(plan, invalid), std::runtime_error);
}

TEST(FrameWorkPlan, SerialStepsAlternateTwoSlotsAndKeepEqualEndpointsDistinct) {
  ExecutionPlan plan;
  Add(plan, "0");
  for (int i = 1; i < 256; ++i) Add(plan, std::to_string(i), {std::to_string(i - 1)});
  const auto work = ScheduleFrameWork(plan, plan.frame_reads);
  CheckReaders(plan, work);
  ASSERT_EQ(work.steps.size(), 256U);
  EXPECT_EQ(work.work_slots.size(), 2U);
  for (std::size_t i = 0; i < work.steps.size(); ++i) {
    EXPECT_EQ(work.steps[i].pass, i);
    EXPECT_EQ(work.values[i].slot, i % 2);
  }
}

TEST(FrameWorkPlan, DelayedAliasReaderPreventsAnOtherwiseLegalOverwrite) {
  ExecutionPlan plan;
  Add(plan, "source");
  Add(plan, "alias", {"source"});
  Add(plan, "second", {"alias"});
  Add(plan, "change", {"source"}, true);
  Add(plan, "delayed", {"second", "change"});
  auto& reads           = plan.frame_reads;
  reads.required_passes = {0, 3, 4};
  reads.aliases         = {{Image("alias"), Image("source")}, {Image("second"), Image("alias")}};
  const auto work       = ScheduleFrameWork(plan, reads);
  CheckReaders(plan, work);
  EXPECT_EQ(Value(work, Image("source")).last, 2U);
  EXPECT_NE(Value(work, Image("source")).slot, Value(work, Image("change")).slot);
  EXPECT_EQ(work.work_slots.size(), 3U);
  reads.required_passes.pop_back();
  const auto reuse = ScheduleFrameWork(plan, reads);
  CheckReaders(plan, reuse);
  EXPECT_EQ(reuse.work_slots.size(), 1U);
  reads.aliases[Image("alias")] = Image("change");
  EXPECT_THROW((void)ScheduleFrameWork(plan, reads), std::runtime_error);
}

TEST(FrameWorkPlan, StoragePermutationPreservesNestedJoinPriorityAndAllocation) {
  auto plan = Branches(true, true);
  Add(plan, "outer", {"B", "M", "B"}, true);
  plan.frame_reads.roots.clear();
  const auto reference = ScheduleFrameWork(plan, plan.frame_reads);
  CheckReaders(plan, reference);
  const auto text = DescribeFrameWork(plan, reference);
  EXPECT_NE(Value(reference, Image("outer")).slot, Value(reference, Image("B")).slot);
  for (std::size_t i = 0; i < plan.passes.size(); ++i) {
    std::rotate(plan.passes.begin(), plan.passes.begin() + 1, plan.passes.end());
    std::ranges::reverse(plan.frame_reads.required_passes);
    const auto work = ScheduleFrameWork(plan, plan.frame_reads);
    CheckReaders(plan, work);
    EXPECT_EQ(DescribeFrameWork(plan, work), text);
  }
}

TEST(FrameWorkPlan, CostlySubtreeRunsFirstAndScratchPeaksStaySeparate) {
  ExecutionPlan plan;
  Add(plan, "cheap");
  Add(plan, "expensive").scratch_bytes = 128;
  Add(plan, "join", {"cheap", "expensive"});
  const auto fixed = AllocateFrameWork(plan, plan.frame_reads, plan.frame_reads.required_passes);
  EXPECT_EQ(fixed.peak_active_bytes, 160U);
  const auto work = ScheduleFrameWork(plan, plan.frame_reads);
  CheckReaders(plan, work);
  ASSERT_EQ(work.steps.size(), 3U);
  EXPECT_EQ(work.steps[0].pass, 1U);
  EXPECT_EQ(work.peak_live_bytes, 48U);
  EXPECT_EQ(work.peak_scratch_bytes, 128U);
  EXPECT_EQ(work.peak_active_bytes, 144U);
  plan.passes[1].scratch_bytes.reset();
  const auto unknown = ScheduleFrameWork(plan, plan.frame_reads);
  EXPECT_FALSE(unknown.peak_scratch_bytes);
  EXPECT_FALSE(unknown.peak_active_bytes);
  EXPECT_EQ(unknown.peak_live_bytes, 48U);
}

TEST(FrameWorkPlan, HeldAndObservedResultsCannotBecomeDestinations) {
  ExecutionPlan plan;
  Add(plan, "cache");
  Add(plan, "a", {"cache"}, true);
  Add(plan, "b", {"a"}, true);
  Add(plan, "c", {"b"}, true);
  plan.frame_reads.required_passes.erase(plan.frame_reads.required_passes.begin());
  plan.frame_reads.held.push_back(Image("cache"));
  plan.frame_reads.roots.push_back({FrameReadKind::GradeInput, Image("a"), NodeId{"b"}});
  WorkResources resources{{Image("cache"), {.extent = {1, 1}}}};
  const auto    work = ScheduleFrameWork(plan, plan.frame_reads, resources);
  CheckReaders(plan, work);
  EXPECT_EQ(work.lease_bytes, 16U);
  EXPECT_EQ(work.reserved_bytes, 32U);
  EXPECT_EQ(work.peak_live_bytes, 48U);
  EXPECT_EQ(Value(work, Image("cache")).resource.access, WorkAccess::ReadOnly);
  EXPECT_NE(Value(work, Image("a")).slot, Value(work, Image("b")).slot);
  EXPECT_EQ(Value(work, Image("b")).slot, Value(work, Image("c")).slot);
  plan.frame_reads.required_passes.clear();
  plan.frame_reads.roots[0].source = Image("cache");
  const auto hit                   = ScheduleFrameWork(plan, plan.frame_reads);
  EXPECT_TRUE(hit.steps.empty());
  EXPECT_TRUE(hit.work_slots.empty());
  EXPECT_EQ(hit.peak_active_bytes, 16U);
}

TEST(FrameWorkPlan, OnlyCompatibleFreeSlotsAreReusedInIndexOrder) {
  ExecutionPlan plan;
  for (auto name : {"first", "second", "image", "mask", "usage", "aligned", "again"})
    Add(plan, name);
  plan.passes[1].inputs.push_back({PortId{"source"}, Image("first")});
  plan.passes[3].outputs.front().kind = CompiledValueKind::Mask;
  WorkResources resources{{Image("image"), {.storage = WorkStorage::Image, .extent = {1, 1}}},
                          {Image("usage"), {.extent = {1, 1}, .usage = 1}},
                          {Image("aligned"), {.extent = {1, 1}, .alignment = 256}}};
  const auto    work =
      AllocateFrameWork(plan, plan.frame_reads, plan.frame_reads.required_passes, resources);
  CheckReaders(plan, work);
  EXPECT_EQ(work.work_slots.size(), 6U);
  EXPECT_EQ(Value(work, Image("again")).slot, 0U);
  EXPECT_EQ(work.reserved_bytes, 4 * 16 + 1 + 256);
  EXPECT_EQ(work.peak_live_bytes, 256U);
  EXPECT_EQ(Value(work, Image("mask")).resource.format, WorkFormat::R8);
}

TEST(FrameWorkPlan, WideSplitCountsEachReaderAndSharedProducerOnce) {
  ExecutionPlan plan;
  Add(plan, "shared").scratch_bytes = 4096;
  constexpr std::size_t count       = 512;
  for (std::size_t i = 0; i < count; ++i) Add(plan, std::to_string(i), {"shared", "shared"});
  auto& join = Add(plan, "join");
  for (std::size_t i = 0; i < count; ++i)
    join.inputs.push_back({PortId{std::to_string(i)}, Image(std::to_string(i))});
  const auto work = ScheduleFrameWork(plan, plan.frame_reads);
  CheckReaders(plan, work);
  ASSERT_EQ(work.steps.size(), count + 2);
  EXPECT_EQ(work.steps.front().pass, 0U);
  EXPECT_EQ(work.steps.back().pass, count + 1);
  EXPECT_EQ(Value(work, Image("shared")).last, count);
  EXPECT_EQ(work.work_slots.size(), count + 1);
  EXPECT_EQ(work.peak_active_bytes, (count + 1) * 16);
}

/// Fix the operation order. Only the time at which an independent operand is produced changes.
/// The initial accumulator is leaf 0. Each step selects RB from it and G from the next leaf.
TEST(FrameWorkPlan, BranchCountDoesNotPinEveryResult) {
  for (int count : {2, 4, 8, 32}) {
    for (bool replace : {false, true}) {
      ExecutionPlan plan;
      Add(plan, "shared");
      const auto leaf = [](int i) { return "leaf" + std::to_string(i); };
      for (int i = 0; i < count; ++i) Add(plan, leaf(i), {"shared"});
      auto acc = leaf(0);
      for (int i = 1; i < count; ++i) {
        auto next = "select" + std::to_string(i);
        Add(plan, next, {acc, leaf(i)}, replace);
        acc = next;
      }
      auto& reads = plan.frame_reads;
      reads.roots.push_back({FrameReadKind::Display, Image(acc), NodeId{"drt"}});
      const auto eager = AllocateFrameWork(plan, reads, reads.required_passes);
      const auto work  = ScheduleFrameWork(plan, reads);
      CheckReaders(plan, eager);
      CheckReaders(plan, work);
      EXPECT_EQ(eager.work_slots.size(), static_cast<std::size_t>(count + 1));
      EXPECT_EQ(work.work_slots.size(), replace || count == 2 ? 3U : 4U);
      EXPECT_EQ(work.peak_live_bytes, work.work_slots.size() * 16);
      // Replay both schedules from the same leaf pixels. Include fractional branch coverage.
      const auto evaluate = [&](const FrameWork& order) {
        using Pixel = std::array<float, 3>;
        std::vector<Pixel> slots(order.work_slots.size());
        for (const auto& step : order.steps) {
          const auto read = [&](std::size_t port) {
            return slots.at(order.values.at(step.reads.at(port).value).slot.value());
          };
          Pixel result{0.1f, 0.2f, 0.3f};
          if (step.reads.size() == 1) {
            result = read(0);
            for (auto& value : result) value += 0.25f * static_cast<float>(step.pass);
          } else if (step.reads.size() == 2) {
            result    = read(0);
            result[1] = read(1)[1];
          }
          slots.at(order.values.at(step.writes.at(0)).slot.value()) = result;
        }
        return slots.at(Value(order, Image(acc)).slot.value());
      };
      const auto result = evaluate(work);
      EXPECT_EQ(result, evaluate(eager));
      EXPECT_FLOAT_EQ(result[0], 0.35f);
      EXPECT_FLOAT_EQ(result[1], 0.2f + 0.25f * count);
      EXPECT_FLOAT_EQ(result[2], 0.55f);
    }
  }
}

/// Model a repeated point operation on one retained source. The two uses straddle
/// independent work. Sharing saves a dispatch but holds one more result across the join.
TEST(FrameWorkPlan, SharingAndRecomputationTradeOneWriteForALongerLifetime) {
  for (bool share : {false, true}) {
    ExecutionPlan plan;
    Add(plan, "source");
    Add(plan, "adjusted", {"source"});
    Add(plan, "early", {"adjusted"});
    Add(plan, "a", {"source"});
    Add(plan, "b", {"source"});
    Add(plan, "pair", {"a", "b"});
    if (!share) Add(plan, "again", {"source"});
    Add(plan, "display", {"early", "pair", share ? "adjusted" : "again"});
    auto& reads = plan.frame_reads;
    reads.roots.push_back({FrameReadKind::Display, Image("display"), NodeId{"drt"}});
    // A published source belongs to the cache in both variants, even when no pass reads it late.
    reads.held.push_back(Image("source"));
    reads.required_passes.erase(reads.required_passes.begin());
    const auto work = AllocateFrameWork(plan, reads, reads.required_passes);
    CheckReaders(plan, work);
    EXPECT_EQ(work.lease_bytes, 16U);
    EXPECT_EQ(work.steps.size(), share ? 6U : 7U);
    EXPECT_EQ(work.peak_live_bytes, share ? 96U : 80U);
    EXPECT_EQ(Value(work, Image("adjusted")).last, share ? 5U : 1U);
    // A retained observation of that result removes the apparent saving of recomputation.
    reads.roots.push_back({FrameReadKind::GradeInput, Image("adjusted"), NodeId{"probe"}});
    const auto observed = AllocateFrameWork(plan, reads, reads.required_passes);
    CheckReaders(plan, observed);
    EXPECT_EQ(observed.peak_live_bytes, 96U);
  }
}

TEST(FrameWorkPlan, FoldingABranchIntoAJoinCannotDiscardAnObservedWrite) {
  for (bool fused : {false, true}) {
    ExecutionPlan plan;
    Add(plan, "source");
    Add(plan, "base", {"source"});
    if (!fused) Add(plan, "adjusted", {"source"});
    Add(plan, "display", {"base", fused ? "source" : "adjusted"});
    auto& reads = plan.frame_reads;
    reads.roots.push_back({FrameReadKind::Display, Image("display"), NodeId{"drt"}});
    const auto work = ScheduleFrameWork(plan, reads);
    CheckReaders(plan, work);
    EXPECT_EQ(work.steps.size(), fused ? 3U : 4U);
    EXPECT_EQ(work.peak_live_bytes, 48U);
    reads.roots.push_back({FrameReadKind::GradeInput, Image("adjusted"), NodeId{"probe"}});
    if (fused) {
      EXPECT_THROW((void)ScheduleFrameWork(plan, reads), std::runtime_error);
    } else {
      const auto observed = ScheduleFrameWork(plan, reads);
      CheckReaders(plan, observed);
      EXPECT_TRUE(Value(observed, Image("adjusted")).retained);
    }
  }
}

TEST(FrameWorkPlan, MalformedDependenciesAndOrdersFailBeforeAllocation) {
  ExecutionPlan plan;
  Add(plan, "a", {"b"});
  Add(plan, "b", {"a"});
  auto& reads = plan.frame_reads;
  EXPECT_THROW((void)ScheduleFrameWork(plan, reads), std::runtime_error);
  reads.aliases = {{Image("a"), Image("b")}, {Image("b"), Image("a")}};
  EXPECT_THROW((void)ScheduleFrameWork(plan, reads), std::runtime_error);
  reads.aliases.clear();
  plan.passes[0].inputs.clear();
  EXPECT_THROW((void)AllocateFrameWork(plan, reads, std::array<std::size_t, 2>{1, 0}),
               std::runtime_error);
  EXPECT_THROW((void)AllocateFrameWork(plan, reads, std::array<std::size_t, 2>{0, 0}),
               std::runtime_error);
  EXPECT_THROW((void)AllocateFrameWork(plan, reads, {}), std::runtime_error);
  reads.held.push_back(Image("a"));
  EXPECT_THROW((void)ScheduleFrameWork(plan, reads), std::runtime_error);
  reads.held.clear();
  reads.required_passes = {1};
  EXPECT_THROW((void)ScheduleFrameWork(plan, reads), std::runtime_error);
  reads.required_passes = {0};
  reads.roots.push_back({FrameReadKind::Display, Image("b"), NodeId{"drt"}});
  EXPECT_THROW((void)ScheduleFrameWork(plan, reads), std::runtime_error);
}

TEST(FrameWorkPlan, RejectsReadOnlyWritesInvalidLayoutAndByteOverflow) {
  ExecutionPlan plan;
  Add(plan, "scene");
  WorkResources resources;
  auto&         layout = resources[Image("scene")];
  layout.extent        = {1, 1};
  const auto schedule  = [&] { return ScheduleFrameWork(plan, plan.frame_reads, resources); };
  layout.access        = WorkAccess::ReadOnly;
  EXPECT_THROW((void)schedule(), std::runtime_error);
  layout.access    = WorkAccess::ReadWrite;
  layout.alignment = 3;
  EXPECT_THROW((void)schedule(), std::runtime_error);
  layout.alignment = 1;
  layout.extent    = {2, 2};
  EXPECT_THROW((void)schedule(), std::runtime_error);
  layout.extent = {1, 1};
  layout.format = WorkFormat::R8;
  EXPECT_THROW((void)schedule(), std::runtime_error);
  layout.format                = WorkFormat::Rgba32f;
  plan.passes[0].scratch_bytes = std::numeric_limits<std::size_t>::max();
  EXPECT_THROW((void)schedule(), std::overflow_error);
  plan.passes[0].scratch_bytes = 0;
  layout.extent = plan.geometry.render_extent = {0xffffffffU, 0xffffffffU};
  EXPECT_THROW((void)schedule(), std::overflow_error);
  layout.extent = plan.geometry.render_extent = {1, 1};
  layout.alignment                            = std::size_t{1} << 63;
  Add(plan, "other", {"scene"});
  resources[Image("other")] = layout;
  EXPECT_THROW((void)schedule(), std::overflow_error);
}

}  // namespace
}  // namespace altraw
