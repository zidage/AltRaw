//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "../graph/grade_owned_mask_support.hpp"
#include "edit/graph/mixer_node_model.hpp"
#include "edit/input/prepared_raw_input.hpp"
#include "edit/operators/models/scalar_operator_model.hpp"
#include "edit/operators/models/sharpen_model.hpp"
#include "edit/runtime/bound_scene.hpp"
#include "edit/runtime/compiled_mask_stack.hpp"
#include "edit/runtime/curve_input_histogram.hpp"
#include "edit/runtime/frame_work.hpp"
#include "edit/runtime/graph_compiler.hpp"
#include "edit/runtime/mask_coverage_probe.hpp"
#include "edit/runtime/parameter_arena.hpp"
#include "edit/runtime/pipeline_point_sample.hpp"
#include "edit/runtime/result_content_key.hpp"
#include "edit/runtime/runtime_invalidation.hpp"
#include "edit/runtime/static_execution_plan_cache.hpp"
#include "mixer_test_support.hpp"
#include "multi_grade_runtime_test_support.hpp"

namespace altraw {
namespace {
using namespace mixer_test;

auto Value(const FrameWork& work, const GraphValueId& id) -> const WorkValue& {
  const auto it = std::ranges::find(work.values, id, &WorkValue::id);
  if (it == work.values.end())
    throw std::runtime_error("Missing " + std::string{id.output_port.Value()});
  return *it;
}

void Expose(PipelineDocument& doc, const char* name, float stops) {
  multi_grade_test::GradeAdjustment<ExposureModel>(doc, NodeId{name}, type_ids::Exposure())
      .SetValue(stops);
}

TEST(MixerFrame, ModeChangeKeepsSiblingKeys) {
  Branches b;
  b.Grade("a");
  b.Grade("b");
  b.Grade("c");
  b.Mixer("group", {{"x", "a"}, {"y", "b"}, {"z", "c"}}, LayerMode::Normal);
  b.Grade("last", "group");
  b.Connect("last", "drt");
  StaticExecutionPlanCache cache;
  RuntimeInvalidationState state;
  const PreparedRawInput   input{};
  const auto               frame = [&] {
    auto frozen = b.doc.Freeze();
    auto plan   = cache.GetOrCompile(*frozen, kSource);
    GraphCompiler::BindFrameGeometry(plan, *frozen, {});
    state.CollectAndPropagate(plan, *frozen, input);
    return BuildFrameResultContentKeys(plan, input, *frozen);
  };
  const auto change = [&](std::optional<LayerMode> mode, bool reverse) {
    b.doc.Graph().RemoveNode(NodeId{"group"});
    if (reverse)
      b.Mixer("group", {{"y", "b"}, {"x", "a"}, {"z", "c"}}, mode);
    else
      b.Mixer("group", {{"x", "a"}, {"y", "b"}, {"z", "c"}}, mode);
    b.Connect("group", "last");
    return frame();
  };
  const auto first    = frame();
  const auto branch   = state.RequiredRevision(Image("b"));
  const auto group    = Image("group");
  const auto original = state.RequiredRevision(group);
  ASSERT_NE(original, 0U);
  EXPECT_EQ(frame().values, first.values);
  EXPECT_EQ(state.RequiredRevision(group), original);
  const auto color = change(LayerMode::Color, false);
  EXPECT_EQ(cache.GetStats().compiles, 1U);
  EXPECT_NE(first.values.at(group), color.values.at(group));
  EXPECT_NE(first.drt_display, color.drt_display);
  EXPECT_GT(state.RequiredRevision(group), original);
  EXPECT_EQ(state.RequiredRevision(Image("last")), state.RequiredRevision(group));
  EXPECT_EQ(state.RequiredRevision({NodeId{"drt"}, PortId{"display"}}),
            state.RequiredRevision(group));
  const auto reordered = change(LayerMode::Color, true);
  EXPECT_NE(reordered.drt_display, color.drt_display);
  const auto parallel = change({}, true);
  EXPECT_NE(parallel.drt_display, reordered.drt_display);
  const auto before = state.RequiredRevision(group);
  const auto stable = change({}, false);
  EXPECT_EQ(stable.values, parallel.values);
  EXPECT_EQ(state.RequiredRevision(group), before);
  EXPECT_EQ(state.RequiredRevision(Image("b")), branch);
  for (const auto& keys : {&color, &reordered, &parallel, &stable}) {
    for (const auto* id : {"grade.primary", "a", "b", "c"})
      EXPECT_EQ(keys->values.at(Image(id)), first.values.at(Image(id)));
  }
}

TEST(MixerFrame, MixMaskAndAdjustmentInvalidateOnlyTheirReaders) {
  auto  doc = Pair(LayerMode::Normal);
  auto& a   = *multi_grade_test::GradeNode(doc, "a");
  grade_mask_test::AddMask(a, grade_mask_test::MakeRadialMask(MaskId{"skin"}));
  const auto               plan = GraphCompiler::Compile(doc, kSource, {});
  const auto               u    = Find(plan, Pass::GradeAdjust, "a").outputs.front().value;
  const auto               d    = Find(plan, Pass::GradeMix, "a").outputs.back().value;
  const auto               mask = MaskUnionValue(NodeId{"a"});
  RuntimeInvalidationState state;
  const PreparedRawInput   input{};
  const auto               frame = [&] {
    state.CollectAndPropagate(plan, doc, input);
    return BuildFrameResultContentKeys(plan, input, doc);
  };
  const auto first    = frame();
  const auto revision = state.RequiredRevision(u);
  a.SetMix(0.5f);
  const auto half = frame();
  EXPECT_EQ(state.RequiredRevision(u), revision);
  EXPECT_GT(state.RequiredRevision(d), revision);
  EXPECT_EQ(first.values.at(u), half.values.at(u));
  EXPECT_NE(first.values.at(d), half.values.at(d));
  EXPECT_NE(first.drt_display, half.drt_display);
  EXPECT_NE(half.values.at(d), half.values.at(Image("a")));
  a.SetMaskEnabled(MaskId{"skin"}, false);
  const auto disabled = frame();
  EXPECT_NE(disabled.values.at(mask), half.values.at(mask));
  EXPECT_NE(disabled.values.at(d), half.values.at(d));
  EXPECT_EQ(state.RequiredRevision(u), revision);
  EXPECT_EQ(state.RequiredRevision(d), state.RequiredRevision(mask));
  Expose(doc, "a", 1.f);
  const auto adjusted = frame();
  EXPECT_NE(adjusted.values.at(u), disabled.values.at(u));
  EXPECT_GT(state.RequiredRevision(u), revision);
  EXPECT_EQ(state.RequiredRevision(u), state.RequiredRevision(d));
  EXPECT_EQ(state.RequiredRevision(u), state.RequiredRevision(plan.display_output));
  EXPECT_EQ(state.RequiredRevision(Image("b")), revision);
  EXPECT_EQ(adjusted.values.at(Image("b")), first.values.at(Image("b")));
}

TEST(MixerFrame, UnequalBranchesRequestTheUnionAtTheSplit) {
  auto doc = Pair({});
  doc.Geometry().SetCropRect({0.25f, 0.25f, 0.5f, 0.5f});
  const auto sharpen = [&](const char* id, float radius) {
    multi_grade_test::GradeAdjustment<GradeSharpenModel>(doc, NodeId{id}, type_ids::GradeSharpen())
        .ApplyUpdate({.amount = 50.f, .radius = radius});
  };
  sharpen("grade.primary", 2.f);
  sharpen("a", 2.f);
  sharpen("b", 10.f);
  constexpr DevelopCompileSource source{
      DevelopInputKind::DirectRgb, {1024, 1024}, {1024, 1024}, {1024, 1024}};
  auto          plan = GraphCompiler::CompileStatic(doc, source);
  RenderRequest request;
  for (float x : {0.f, 0.75f})
    for (float y : {0.f, 0.75f}) {
      request.view.visible_rect_in_edit_space = {x, y, 0.25f, 0.25f};
      GraphCompiler::BindFrameGeometry(plan, doc, request);
      EXPECT_EQ(plan.frame_reads.margin, 40U);
      EXPECT_EQ(plan.output_region, (RectI{x == 0 ? 0 : 64, y == 0 ? 0 : 64, 128, 128}));
      EXPECT_EQ(plan.geometry.render_extent, (Extent2D{192, 192}));
    }
  multi_grade_test::GradeNode(doc, "b")->SetMix(0.f);
  GraphCompiler::BindFrameGeometry(plan, doc, request);
  EXPECT_EQ(plan.frame_reads.margin, 16U);
  EXPECT_EQ(plan.geometry.render_extent, (Extent2D{144, 144}));
  const auto work = ScheduleFrameWork(plan, plan.frame_reads);
  EXPECT_EQ(Value(work, Find(plan, Pass::GradeMix, "b").outputs.back().value).bytes,
            144U * 144U * 16U);
}

/// Count allocations while the real parameter arena selects active Grade stages.
struct ParameterDevice {
  struct Buffer {};
  struct CommandContext {};
  int  allocations = 0;

  auto CreateBuffer(std::size_t) -> Buffer {
    ++allocations;
    return {};
  }
  auto HasInFlightSubmission() const -> bool { return false; }
};

TEST(MixerFrame, ProbeExtendsOnlyItsBranchLifetime) {
  Branches b;
  b.Grade("prefix");
  auto& skin           = b.Grade("skin", "prefix");
  auto  mask           = grade_mask_test::MakeRadialMask(MaskId{"face"});
  mask.luminance_range = LuminanceRangeModel{0.1f, 0.7f};
  grade_mask_test::AddMask(skin, std::move(mask));
  b.Grade("other");
  b.Mixer("group", {{"x", "skin"}, {"y", "other"}});
  b.Connect("group", "drt");
  Expose(b.doc, "prefix", 1.f);
  Expose(b.doc, "other", 0.5f);
  const auto                      plan = GraphCompiler::Compile(b.doc, kSource, {});
  const NodeId                    id{"skin"};
  const MaskCoverageProbe         probe{id, MaskId{"face"}};
  const auto                      leaf     = MaskSourceValue(id, probe.mask_id);
  const auto                      coverage = MaskUnionValue(id);
  const CurveInputHistogramRecord histogram{id};
  const PipelinePointSampleRecord hls{PipelineSampleStage::GradeHlsInput, id};
  ParameterDevice                 device;
  ParameterArena                  arena(device);
  for (const bool cached : {false, true}) {
    const auto       hit = [&](const auto& out) { return cached && out.value == coverage; };
    const BoundScene bound(arena, plan, b.doc, &histogram, &hls, &probe, false, true, hit);
    const auto&      work = bound.Work();
    ASSERT_EQ(work.root_values.size(), 4U);
    EXPECT_EQ(work.values.at(work.root_values[1]).id, Image("prefix"));
    EXPECT_EQ(work.root_values[1], work.root_values[2]);
    EXPECT_EQ(work.values.at(work.root_values[3]).id, leaf);
    EXPECT_TRUE(Value(work, leaf).retained);
    EXPECT_EQ(Value(work, leaf).last, work.steps.size());
    EXPECT_EQ(Value(work, coverage).leased, cached);
    EXPECT_EQ(work.lease_bytes, cached ? plan.mask_bytes : 0U);
    EXPECT_EQ(work.retained_bytes, plan.mask_bytes + plan.scene_bytes);
    EXPECT_EQ(bound.Runs(plan, Pass::MaskUnion), !cached);
    EXPECT_TRUE(bound.Runs(plan, Pass::MaskEvaluate));
    EXPECT_LT(Value(work, Image("other")).last, work.steps.size());
    EXPECT_LT(Value(work, Image("prefix")).last, work.steps.size());
    EXPECT_TRUE(bound.Aliased(id));
    bool observed = false, mixed = false;
    for (const auto& step : work.steps) {
      const auto& pass = plan.passes.at(step.pass);
      if (pass.owner != id) continue;
      if (pass.kind == Pass::GradeAdjust) {
        observed = true;
        EXPECT_TRUE(step.writes.empty());
        EXPECT_EQ(step.reads.front().value, work.root_values[1]);
      }
      if (pass.kind == Pass::GradeMix) {
        mixed = true;
        ASSERT_EQ(step.writes.size(), 2U);
        ASSERT_EQ(step.reads.size(), 5U);
        EXPECT_EQ(work.values.at(step.reads.back().value).id, coverage);
        EXPECT_EQ(bound.AdjustedInput(pass, step), bound.Input(pass, step));
        EXPECT_NE(bound.Intermediate(step.writes.back(), Kind::Contribution),
                  bound.Scene(step.writes.front()).member);
        EXPECT_THROW((void)bound.Scene(step.writes.back()), std::runtime_error);
        EXPECT_THROW((void)bound.Intermediate(step.writes.back(), Kind::AdjustedGrade),
                     std::runtime_error);
      }
    }
    EXPECT_TRUE(observed);
    EXPECT_TRUE(mixed);
  }
  // A cached display prunes the other branch. Observations still need the selected input.
  const auto cached = [&](const auto& out) {
    return out.value == plan.display_output || out.value == leaf;
  };
  const BoundScene warm(arena, plan, b.doc, &histogram, &hls, &probe, false, true, cached);
  EXPECT_FALSE(warm.Writes(Image("other")));
  EXPECT_FALSE(warm.Runs(plan, Pass::MixerScene));
  EXPECT_TRUE(warm.Writes(Image("prefix")));
  EXPECT_TRUE(Value(warm.Work(), leaf).leased);
  EXPECT_EQ(warm.Work().lease_bytes, plan.scene_bytes + plan.mask_bytes);
  EXPECT_FALSE(warm.Runs(plan, Pass::MaskEvaluate));
  const PipelinePointSampleRecord sample{PipelineSampleStage::GradeInput, id};
  const BoundScene delayed(arena, plan, b.doc, nullptr, &sample, nullptr, false, true, {});
  ASSERT_TRUE(delayed.Sample());
  const auto& selected = delayed.Work().values.at(*delayed.Sample());
  EXPECT_EQ(selected.id, Image("prefix"));
  EXPECT_EQ(selected.last, delayed.Work().steps.size());
  EXPECT_FALSE(Value(delayed.Work(), Image("other")).retained);
  EXPECT_EQ(plan.frame_reads.roots.size(), 1U);
}

TEST(MixerFrame, MixerScratchNeverOverwritesALiveRead) {
  for (const int width : {2, 4, 8, 32}) {
    SCOPED_TRACE(width);
    Branches            b;
    std::vector<PortId> ports;
    for (int i = 0; i < width; ++i) {
      auto id = "branch" + std::to_string(i);
      b.Grade(id.c_str());
      Expose(b.doc, id.c_str(), 0.25f);
      ports.emplace_back(id);
    }
    b.doc.Graph().AddNode(
        std::make_unique<MixerNodeModel>(NodeId{"group"}, std::move(ports), std::nullopt));
    for (int i = 0; i < width; ++i) {
      auto id = "branch" + std::to_string(i);
      b.Connect(id.c_str(), "group", id.c_str());
    }
    b.Connect("group", "drt");
    const auto                      plan = GraphCompiler::Compile(b.doc, kSource, {});
    ParameterDevice                 device;
    ParameterArena                  arena(device);
    const PipelinePointSampleRecord delayed{PipelineSampleStage::GradeInput, NodeId{"branch0"}};
    const BoundScene bound(arena, plan, b.doc, nullptr, &delayed, nullptr, false, true, {});
    const auto&      work = bound.Work();
    ASSERT_TRUE(bound.Sample());
    const auto& split = work.values.at(*bound.Sample());
    EXPECT_EQ(split.id, Image("grade.primary"));
    EXPECT_EQ(split.last, work.steps.size());
    const auto                              bytes = plan.scene_bytes;
    std::size_t                             peak  = 0;
    std::vector<std::size_t>                last(work.values.size());
    std::vector<std::optional<std::size_t>> contents(work.work_slots.size());
    int                                     dual = 0;
    for (std::size_t i = 0; i < work.steps.size(); ++i) {
      const auto&           step = work.steps[i];
      const auto&           pass = plan.passes.at(step.pass);
      std::set<std::size_t> occupied;
      for (const auto& read : step.reads) {
        const auto& value = work.values.at(read.value);
        last[read.value]  = i;
        if (!value.slot) continue;
        EXPECT_EQ(contents.at(*value.slot), read.value);
        occupied.insert(*value.slot);
      }
      if (pass.kind == Pass::GradeMix) {
        ++dual;
        ASSERT_EQ(step.writes.size(), 2U);
        EXPECT_TRUE(bound.Grade(pass.owner).skip_final_mix);
        EXPECT_NE(bound.AdjustedInput(pass, step), bound.Input(pass, step));
      }
      for (const auto write : step.writes) {
        const auto& value = work.values.at(write);
        last[write]       = i;
        if (value.resource.storage == WorkStorage::EncoderPrivate) continue;
        EXPECT_EQ(value.bytes, bytes);
        ASSERT_TRUE(value.slot);
        EXPECT_TRUE(occupied.insert(*value.slot).second);
        contents.at(*value.slot) = write;
      }
      std::size_t live = 0;
      for (const auto& value : work.values) {
        if (value.first <= i && i <= value.last) live += value.bytes;
      }
      EXPECT_EQ(step.live_bytes, live);
      peak = std::max(peak, live);
    }
    EXPECT_EQ(dual, width);
    for (std::size_t j = 0; j < work.values.size(); ++j) {
      const auto& value = work.values[j];
      EXPECT_EQ(value.last, value.retained ? work.steps.size() : last[j]);
      if (value.retained) EXPECT_EQ(contents.at(value.slot.value()), j);
    }
    EXPECT_EQ(work.peak_live_bytes, peak);
    EXPECT_EQ(work.reserved_bytes, work.work_slots.size() * bytes);
    EXPECT_EQ(work.retained_bytes, 2 * bytes);
    RecordProperty("peak_live_bytes_" + std::to_string(width), std::to_string(peak));
    RecordProperty("reserved_bytes_" + std::to_string(width), std::to_string(work.reserved_bytes));
  }
}

TEST(MixerFrame, InvalidStorageReadsAndOverflowFailBeforeDeviceAllocation) {
  auto doc = Pair(LayerMode::Normal);
  Expose(doc, "a", 0.5f);
  auto                plan   = GraphCompiler::Compile(doc, kSource, {});
  const auto          change = Find(plan, Pass::GradeMix, "a").outputs.back().value;
  const WorkResources wrong{{change, {.storage = WorkStorage::Image, .extent = {8, 8}}}};
  EXPECT_THROW((void)ScheduleFrameWork(plan, plan.frame_reads, wrong), std::runtime_error);
  ParameterDevice device;
  ParameterArena  arena(device);
  const auto      bind = [&] {
    return BoundScene(arena, plan, doc, nullptr, nullptr, nullptr, false, true, {});
  };
  auto& sum          = plan.passes.at(plan.IndexOf(Pass::LayerMix));
  sum.in_place_input = sum.inputs.at(1).port;
  EXPECT_THROW((void)bind(), std::runtime_error);
  sum.in_place_input.reset();
  const auto reference      = sum.inputs.front().source;
  sum.inputs.front().source = Image("missing");
  EXPECT_THROW((void)bind(), std::runtime_error);
  sum.inputs.front().source   = reference;
  plan.geometry.render_extent = {1U << 30, 1U << 29};
  EXPECT_THROW((void)bind(), std::overflow_error);
  EXPECT_EQ(device.allocations, 0);
  plan.geometry.render_extent = {8, 8};
  const auto valid            = bind();
  EXPECT_EQ(device.allocations, 1);
  EXPECT_TRUE(valid.Writes(change));
  EXPECT_EQ(Value(valid.Work(), change).bytes, 1024U);
}

TEST(MixerFrame, NestedLayerInvalidatesOuterChangeWithoutAnInnerSceneWrite) {
  Branches b;
  b.Grade("prefix");
  b.Grade("hidden", "prefix").SetEnabled(false);
  b.Grade("visible", "prefix");
  b.Grade("sibling");
  const auto inner = [&](LayerMode mode) {
    b.Mixer("inner", {{"off", "hidden"}, {"direct", "prefix"}, {"on", "visible"}}, mode);
  };
  inner(LayerMode::Normal);
  b.Mixer("outer", {{"one", "sibling"}, {"two", "inner"}});
  b.Connect("outer", "drt");
  const auto  original = b.doc.Freeze();
  const auto  plan     = GraphCompiler::Compile(*original, kSource, {});
  const auto& rebased  = Find(plan, Pass::RebaseContribution, "inner");
  const auto  change   = rebased.outputs.front().value;
  const auto  work     = ScheduleFrameWork(plan, plan.frame_reads);
  EXPECT_EQ(std::ranges::find(work.values, Image("inner"), &WorkValue::id), work.values.end());
  EXPECT_EQ(Value(work, change).kind, Kind::Contribution);
  const auto& prefix = Value(work, Image("prefix"));
  EXPECT_GE(prefix.last, Value(work, change).first);
  const PreparedRawInput   input{};
  RuntimeInvalidationState state;
  state.CollectAndPropagate(plan, *original, input);
  const auto before = BuildFrameResultContentKeys(plan, input, *original);
  const auto empty  = Find(plan, Pass::EmptyContribution, "prefix").outputs.front().value;
  const auto direct = Find(plan, Pass::DirectContribution, "prefix").outputs.front().value;
  EXPECT_NE(before.values.at(empty), before.values.at(direct));
  const auto revision = state.RequiredRevision(change);
  b.doc.Graph().RemoveNode(NodeId{"inner"});
  inner(LayerMode::Multiply);
  b.Connect("inner", "outer", "two");
  const auto edited = b.doc.Freeze();
  ASSERT_FALSE(GraphCompiler::NeedsRecompile(plan, *edited, kSource));
  state.CollectAndPropagate(plan, *edited, input);
  const auto after = BuildFrameResultContentKeys(plan, input, *edited);
  EXPECT_NE(before.values.at(change), after.values.at(change));
  EXPECT_NE(before.drt_display, after.drt_display);
  EXPECT_GT(state.RequiredRevision(change), revision);
  EXPECT_EQ(state.RequiredRevision(change), state.RequiredRevision(plan.display_output));
  EXPECT_EQ(state.RequiredRevision(Image("sibling")), revision);
  EXPECT_EQ(BuildFrameResultContentKeys(plan, input, *original).values, before.values);
}
}  // namespace
}  // namespace altraw
