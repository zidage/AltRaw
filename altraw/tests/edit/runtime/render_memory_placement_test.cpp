//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <limits>
#include <string>
#include <vector>

#include "edit/runtime/render_memory_plan.hpp"
#include "render_memory_test_support.hpp"

namespace altraw {
namespace {
using enum InputAction;
using enum RenderPlacement;
using Id            = std::size_t;
using Bytes         = std::uint64_t;
constexpr Bytes mib = 1ULL << 20;

struct Order {
  InputMemoryPlan              trace;
  Id                           step    = 0;
  Bytes                        staging = 0;
  std::optional<std::uint32_t> staging_heap;
  auto                         Add(Bytes size, InputStorage kind = InputStorage::Buffer) -> Id {
    const auto id = trace.ranges.size();
    trace.ranges.push_back({"Branch", {kind, size}, {size, 1, 1}, size, id});
    Event(Acquire, id);
    return id;
  }
  void Event(InputAction action, Id id) {
    trace.events.push_back({"Mixer", action, id, {}, step});
    if (action == Bind || action == Read) trace.events.back().value = id;
    trace.events.back().movable = action == Bind;
  }
  auto Produce(Bytes size) -> Id {
    auto id = Add(size);
    Event(Bind, id);
    return id;
  }
  void Scratch(Bytes size) {
    auto id                   = Add(size);
    trace.events.back().stage = "Grade";
    trace.ranges[id].owner    = "Scratch";
    trace.events.push_back({"Grade", Complete, {}, {}, step});
    Event(Release, id);
  }
  auto Plan(Bytes device, Bytes swap, Id allowance = 50000, bool unified = false,
            Bytes ram = 1ULL << 40) const -> RenderMemoryPlan {
    vulkan::test::SimulatedAdapter adapter(vulkan::RenderMemoryManager::CreateHost(swap));
    adapter.limits.heaps[0] = {device, device, 0, 0, unified};
    adapter.limits.host     = {ram, ram, 0};
    adapter.limits.unified  = unified;
    const std::array    usage{adapter.manager.Inspect(0)};
    RenderMemoryRequest request{
        trace, usage,
        [&](const InputRange& r) {
          return RenderBacking{0, r.capacity, true,
                               RenderCopyLayout{r.allocation.bytes, staging, {}, staging_heap}};
        },
        allowance};
    request.collect_stage_ranges = true;
    auto result = PlanRenderMemory(request);
    if (result.status == Fits || result.status == UsesSwap) {
      auto replay = ReplayRenderMemory(request, result.actions);
      EXPECT_EQ(replay.status, result.status) << replay.reason;
      EXPECT_EQ(replay.peak.planned.bytes, result.peak.planned.bytes);
    }
    return result;
  }
};

auto Branch(bool read = false) -> Order {
  Order o;
  o.staging        = 64 * mib;
  const auto value = o.Produce(1024 * mib);
  ++o.step;
  if (read) o.Event(Read, value);
  o.Scratch(5888 * mib);
  ++o.step;
  o.Event(Read, value);
  return o;
}

TEST(RenderPlacementTest, RemainingGrowthExcludesCompletedPeaksAndTheSavedBranch) {
  auto order                      = Branch();
  order.trace.mode                = RenderAllocationMode::Independent;
  order.trace.boundaries.scene    = 0;
  order.trace.boundaries.readback = order.trace.events.size();
  order.Add(32 * mib, InputStorage::Host);
  const auto plan = order.Plan(6144 * mib, 1088 * mib);
  ASSERT_EQ(plan.status, UsesSwap) << plan.reason;
  ASSERT_EQ(plan.remaining.size(), 6u);
  const auto& scene = plan.remaining[0];
  EXPECT_EQ(scene.boundary, ExportBoundary::Scene);
  EXPECT_EQ(scene.device, 5888 * mib);
  EXPECT_EQ(scene.host, 1088 * mib);
  const auto& download = plan.remaining[1];
  EXPECT_EQ(download.boundary, ExportBoundary::Transfer);
  EXPECT_EQ(download.device, (5888 - 1024) * mib);
  EXPECT_EQ(download.swap, 1088 * mib);
  const auto& released = plan.remaining[2];
  EXPECT_EQ(released.boundary, ExportBoundary::Released);
  EXPECT_EQ(released.device, 5888 * mib);
  EXPECT_EQ(released.swap, 64 * mib);
  const auto& restore = plan.remaining[3];
  EXPECT_EQ(restore.boundary, ExportBoundary::Transfer);
  EXPECT_EQ(restore.device, 1024 * mib);
  EXPECT_EQ(restore.host, 64 * mib);
  EXPECT_EQ(restore.swap, 64 * mib);
  const auto& readback = plan.remaining[5];
  EXPECT_EQ(readback.boundary, ExportBoundary::Readback);
  EXPECT_EQ(readback.device, 0u);
  EXPECT_EQ(readback.swap, 0u);
  EXPECT_EQ(readback.host, 32 * mib);
}

TEST(RenderPlacementTest, WholeBranchNeedsMoreSwapThanTheDeviceDeficit) {
  auto       o = Branch();
  const auto p = o.Plan(6144 * mib, 1088 * mib);
  ASSERT_EQ(p.status, UsesSwap) << p.reason;
  EXPECT_EQ(p.peak.without_swap.bytes, 6912 * mib);
  EXPECT_EQ(p.peak.mandatory.bytes, 5888 * mib);
  EXPECT_EQ(p.peak.planned.bytes, 5888 * mib);
  EXPECT_EQ(p.peak.swap.bytes, 1088 * mib);
  EXPECT_EQ(p.peak.combined.bytes, 6912 * mib);
  EXPECT_EQ(p.peak.device_at_combined, 5888 * mib);
  EXPECT_EQ(p.peak.combined.event, p.peak.planned.event);
  EXPECT_EQ(p.peak.staging.bytes, 64 * mib);
  EXPECT_EQ(p.peak.bytes_out, 1024 * mib);
  EXPECT_EQ(p.peak.bytes_in, 1024 * mib);
  ASSERT_EQ(p.actions.size(), 2);
  EXPECT_EQ(p.actions[0].move, RenderMove::Download);
  EXPECT_EQ(p.actions[1].move, RenderMove::Restore);
  EXPECT_EQ(p.peak_ranges, std::vector<Id>{1});
  ASSERT_EQ(p.stages.size(), 2u);
  EXPECT_EQ(p.stages[0].stage, "Mixer");
  EXPECT_EQ(p.stages[0].peak_ranges, std::vector<Id>{0});
  EXPECT_EQ(p.stages[1].stage, "Grade");
  EXPECT_EQ(p.stages[1].peak_ranges, std::vector<Id>{1});
  EXPECT_EQ(o.Plan(6144 * mib, 1088 * mib - 1).status, SwapLimit);
  const auto fail = o.Plan(6144 * mib, 1024 * mib);
  EXPECT_EQ(fail.status, SwapLimit);
  EXPECT_EQ(fail.swap_witness, 1088 * mib);
  ASSERT_EQ(fail.stages.size(), 2u);
  EXPECT_EQ(fail.stages[1].peak_ranges, (std::vector<Id>{0, 1}));
  EXPECT_TRUE(fail.actions.empty());
}

TEST(RenderPlacementTest, DownloadStillHoldsTheSourceAtStageEntry) {
  auto order                               = Branch();
  // Enter Grade with the branch still resident. The following scratch is smaller.
  order.trace.ranges[1].allocation.bytes   = 128 * mib;
  order.trace.ranges[1].requirements.bytes = 128 * mib;
  order.trace.ranges[1].capacity           = 128 * mib;
  const auto plan                          = order.Plan(1024 * mib, 1088 * mib);
  ASSERT_EQ(plan.status, UsesSwap) << plan.reason;
  ASSERT_EQ(plan.stages.size(), 2u);
  EXPECT_EQ(plan.stages[1].planned.bytes, 1024 * mib);
  EXPECT_EQ(plan.stages[1].peak_ranges, std::vector<Id>{0});
}

TEST(RenderPlacementTest, RequiredInputsCannotMoveDuringTheirRead) {
  const auto p = Branch(true).Plan(6144 * mib, 8192 * mib);
  EXPECT_EQ(p.status, DeviceLimit);
  EXPECT_EQ(p.deficit, 768 * mib);
  EXPECT_EQ(p.stage, "Grade");
  EXPECT_EQ(p.owner, "Scratch");
  EXPECT_EQ(p.peak.mandatory.bytes, 6912 * mib);
  EXPECT_TRUE(p.actions.empty());
}

TEST(RenderPlacementTest, RestorePeakCanInvalidateAnEarlierChoice) {
  Order o;
  auto  a = o.Produce(4), b = o.Produce(5);
  ++o.step;
  const auto pinned = o.Add(5);
  ++o.step;
  o.Event(Read, a);
  o.trace.events.push_back({"Mixer", Complete, {}, {}, o.step});
  o.Event(Release, pinned);
  ++o.step;
  o.Event(Read, b);
  const auto p = o.Plan(10, 5);
  ASSERT_EQ(p.status, UsesSwap) << p.reason;
  ASSERT_EQ(p.actions.size(), 2);
  EXPECT_EQ(p.actions.front().range, b);
  EXPECT_EQ(p.actions.back().range, b);
  EXPECT_EQ(p.peak.planned.bytes, 9);
  EXPECT_EQ(o.Plan(10, 4).status, SwapLimit);
  EXPECT_EQ(o.Plan(10, 5).actions, p.actions);
}

TEST(RenderPlacementTest, RepeatedCopiesReuseHostCapacity) {
  Order o;
  o.staging = 2;
  auto a    = o.Produce(7);
  for (int i = 0; i < 3; ++i) {
    ++o.step;
    o.Scratch(9);
    ++o.step;
    o.Event(Read, a);
  }
  const auto p = o.Plan(12, 9);
  ASSERT_EQ(p.status, UsesSwap) << p.reason;
  EXPECT_EQ(p.peak.swap.bytes, 9);
  EXPECT_EQ(p.peak.bytes_in, 21);
  EXPECT_EQ(p.peak.bytes_out, 21);
  EXPECT_EQ(p.actions.size(), 6);
  EXPECT_EQ(o.Plan(12, 9, 50000, false, 8).status, SwapLimit);
}

TEST(RenderPlacementTest, SharedMemoryCopyCannotCreateHeadroom) {
  auto o = Branch();
  EXPECT_EQ(o.Plan(6144 * mib, 8192 * mib, 50000, true).status, DeviceLimit);
  const auto refused = o.Plan(6912 * mib, 8192 * mib, 50000, true, 6912 * mib - 1);
  ASSERT_EQ(refused.status, HostLimit);
  EXPECT_EQ(refused.deficit, 1U);
  EXPECT_NE(refused.reason.find(std::to_string(6912 * mib)), std::string::npos);
  EXPECT_NE(refused.reason.find(std::to_string(6912 * mib - 1)), std::string::npos);
  o.staging_heap = 0;
  o.staging      = 5120 * mib + 1;
  EXPECT_EQ(o.Plan(6144 * mib, 8192 * mib).status, DeviceLimit);
}

TEST(RenderPlacementTest, SearchLimitCannotProveAnInvalidGraph) {
  auto       o = Branch();
  const auto p = o.Plan(6144 * mib, 0, 1);
  EXPECT_EQ(p.status, Unresolved);
  EXPECT_NE(p.reason.find("allowance"), std::string::npos);
  EXPECT_FALSE(p.swap_witness);
  EXPECT_EQ(o.Plan(6144 * mib, 0).status, SwapLimit);
  const auto warm = o.Plan(6912 * mib, 0, 0);
  EXPECT_EQ(warm.status, Fits);
  EXPECT_TRUE(warm.actions.empty());
  EXPECT_EQ(warm.explored, 0);
}

TEST(RenderPlacementTest, ReplayRejectsAReadOnTheHostOrTheWrongBinding) {
  auto       o = Branch();
  const auto p = o.Plan(6144 * mib, 1088 * mib);
  ASSERT_EQ(p.actions.size(), 2);
  vulkan::test::SimulatedAdapter adapter(vulkan::RenderMemoryManager::CreateHost(1088 * mib));
  adapter.limits.heaps[0] = {6144 * mib, 6144 * mib, 0, 0};
  adapter.limits.host     = {4096 * mib, 4096 * mib, 0};
  const std::array          usage{adapter.manager.Inspect(0)};
  const RenderMemoryRequest request{
      o.trace, usage, [](const InputRange& r) {
        return RenderBacking{0, r.capacity, true, RenderCopyLayout{r.allocation.bytes, 64 * mib}};
      }};
  EXPECT_EQ(ReplayRenderMemory(request, p.actions).status, UsesSwap);
  auto bad         = p.actions;
  bad.back().value = 1;
  EXPECT_EQ(ReplayRenderMemory(request, bad).status, Unresolved);
  bad                = p.actions;
  bad.front().before = 1;
  EXPECT_EQ(ReplayRenderMemory(request, bad).status, Unresolved);
  bad = p.actions;
  bad.pop_back();
  EXPECT_EQ(ReplayRenderMemory(request, bad).status, Unresolved);
  EXPECT_EQ(ReplayRenderMemory(request, {}).status, DeviceLimit);
}

TEST(RenderPlacementTest, TemporaryClaimsBlockOnlyAnOtherwiseFeasibleRequest) {
  vulkan::test::SimulatedAdapter adapter;
  auto                           claim = adapter.Reserve("thumbnail", {{.heap = 0, .bytes = 15}});
  ASSERT_TRUE(claim.reservation);
  Order o;
  o.Add(86);
  const std::array    usage{adapter.manager.Inspect(0)};
  RenderMemoryRequest request{o.trace, usage,
                              [](const InputRange& r) { return RenderBacking{0, r.capacity}; }};
  const auto          busy = PlanRenderMemory(request);
  EXPECT_EQ(busy.status, Busy);
  EXPECT_EQ(busy.holder, "thumbnail");
  EXPECT_EQ(busy.deficit, 1);
  ++o.step;
  o.Add(15);
  EXPECT_EQ(PlanRenderMemory(request).status, DeviceLimit);
  adapter.ExpectHeap(0, 15, 0, 85);
}

TEST(RenderPlacementTest, IdleBackingReturnsBeforeNewGrowthAndRebindsBeforeReuse) {
  Order o;
  auto  a = o.Produce(8);
  o.trace.events.push_back({"Mixer", Complete, {}, {}, o.step});
  o.Event(Retain, a);
  o.trace.events.back().discardable = true;
  ++o.step;
  o.Scratch(10);
  ++o.step;
  o.trace.ranges.push_back({"Second", {InputStorage::Buffer, 6}, {6, 1, 1}, 8, a});
  o.Event(Reuse, 2);
  o.Event(Bind, 2);
  const auto p = o.Plan(10, 0);
  ASSERT_EQ(p.status, Fits) << p.reason;
  ASSERT_EQ(p.actions.size(), 2);
  EXPECT_EQ(p.actions[0].move, RenderMove::ReleaseIdle);
  EXPECT_EQ(p.actions[1].move, RenderMove::Reacquire);
  EXPECT_EQ(p.peak.planned.bytes, 10);
  EXPECT_EQ(o.Plan(18, 0).actions.size(), 0);
  o.trace.ranges.back().requirements.memory_types = 2;
  EXPECT_EQ(o.Plan(18, 0).status, Unresolved);
}

TEST(RenderPlacementTest, MissingBoundsAndOverflowIdentifyTheFirstUnsupportedOwner) {
  Order o;
  o.Add((std::numeric_limits<Bytes>::max)());
  o.Add(1);
  auto p = o.Plan(128, 0);
  EXPECT_EQ(p.status, Unresolved);
  EXPECT_EQ(p.owner, "Branch");
  EXPECT_EQ(p.event, 1);
  o.trace.ranges.front().requirements.bytes = 0;
  EXPECT_EQ(o.Plan(128, 0).event, 0);
}

/// Every value is written before the first operation and read after the last. At each
/// boundary the oracle can restore everything, then copy out any subset of unread values.
/// Only this fixture has enough device space for that intermediate state.
auto Exhaustive(const std::vector<Bytes>& sizes, const std::vector<unsigned>& reads,
                const std::vector<Bytes>& scratch, Bytes device, Bytes swap) -> RenderPlacement {
  Bytes total = 0;
  for (auto bytes : sizes) total += bytes;
  if (total > device) return DeviceLimit;
  bool uses = false, shortage = false;
  for (Id i = 0; i < reads.size(); ++i) {
    if (total + scratch[i] <= device) continue;
    uses          = true;
    bool possible = false, fits = false;
    for (unsigned mask = 0; mask < (1u << sizes.size()); ++mask) {
      if (mask & reads[i]) continue;
      Bytes away = 0;
      for (Id bit = 0; bit < sizes.size(); ++bit)
        if (mask & (1u << bit)) away += sizes[bit];
      if (total - away + scratch[i] > device) continue;
      possible = true;
      if (away <= swap) fits = true;
    }
    if (!possible) return DeviceLimit;
    shortage |= !fits;
  }
  return shortage ? SwapLimit : uses ? UsesSwap : Fits;
}

TEST(RenderPlacementTest, AllReadSetsAgreeWithExhaustivePlacementForUnequalBranches) {
  const std::vector<Bytes> sizes{2, 3, 5}, scratch{5, 6};
  for (unsigned a = 0; a < 8; ++a)
    for (unsigned b = 0; b < 8; ++b) {
      const std::vector<unsigned> reads{a, b};
      Order                       o;
      for (auto size : sizes) o.Produce(size);
      for (Id i = 0; i < reads.size(); ++i) {
        ++o.step;
        for (Id j = 0; j < sizes.size(); ++j)
          if (reads[i] & (1u << j)) o.Event(Read, j);
        o.Scratch(scratch[i]);
      }
      ++o.step;
      for (Id j = 0; j < sizes.size(); ++j) o.Event(Read, j);
      for (Bytes device : {9, 10, 12, 16})
        for (Bytes swap : {0, 2, 3, 4, 5, 6, 7, 10}) {
          SCOPED_TRACE(::testing::Message()
                       << a << "/" << b << " device " << device << " swap " << swap);
          const auto p = o.Plan(device, swap);
          EXPECT_EQ(p.status, Exhaustive(sizes, reads, scratch, device, swap)) << p.reason;
        }
    }
}

TEST(RenderPlacementTest, ADelayedMaskAliasRestoresOnePaddedCopyForBothReaders) {
  Order      o;
  const auto mask                         = o.Produce(7);
  o.trace.ranges[mask].allocation.storage = InputStorage::R8;
  o.Event(Alias, mask);
  o.Event(Bind, mask);
  o.trace.events.back().movable = false;
  o.trace.events.back().value   = 3;
  ++o.step;
  o.Scratch(10);
  ++o.step;
  o.Event(Read, mask);
  o.trace.events.back().value = 3;
  o.Event(Read, mask);
  vulkan::test::SimulatedAdapter adapter;
  adapter.limits.heaps[0] = {12, 12, 0, 0};
  adapter.limits.heaps[1] = {12, 12, 0, 0, true};
  std::array                usage{adapter.manager.Inspect(0), adapter.manager.Inspect(1)};
  const RenderMemoryRequest request{
      o.trace, usage, [](const InputRange& r) {
        return RenderBacking{0, r.capacity, true, RenderCopyLayout{r.capacity + 2, 3, 1, 1}};
      }};
  const auto p = PlanRenderMemory(request);
  ASSERT_EQ(p.status, UsesSwap) << p.reason;
  ASSERT_EQ(p.actions.size(), 2);
  EXPECT_EQ(p.actions.front().value, 0);
  EXPECT_EQ(p.peak.swap.bytes, 12);
  EXPECT_EQ(p.peak.bytes_out, 7);
  EXPECT_EQ(p.peak.bytes_in, 7);
  EXPECT_EQ(p.stages.at(1).bytes_out, 7);
  EXPECT_EQ(p.stages.at(0).bytes_in, 7);
  usage[1].headroom  = 11;
  const auto blocked = PlanRenderMemory(request);
  EXPECT_EQ(blocked.status, DeviceLimit);
  EXPECT_EQ(blocked.evidence, PlacementEvidence::ExhaustiveSearch);
  usage[1].headroom.reset();
  EXPECT_EQ(PlanRenderMemory(request).status, Unresolved);
}

TEST(RenderPlacementTest, RetainedBlocksAndExistingLeasesNeverCreateFreeHeapBytes) {
  Order o;
  auto  a                      = o.Add(100);
  o.trace.events.back().action = Reuse;
  o.Event(Bind, a);
  ++o.step;
  o.Scratch(40);
  ++o.step;
  o.Event(Read, a);
  o.Add(48);
  vulkan::test::SimulatedAdapter adapter;
  std::array                     usage{adapter.manager.Inspect(0)};
  bool                           retain = true;
  RenderMemoryRequest            request{o.trace, usage, [&](const InputRange& r) {
                                return RenderBacking{0, r.capacity + 16, true,
                                                     RenderCopyLayout{r.capacity}, retain};
                              }};
  const auto                     refused = PlanRenderMemory(request);
  EXPECT_EQ(refused.status, DeviceLimit);
  EXPECT_EQ(refused.deficit, 20);
  EXPECT_EQ(refused.evidence, PlacementEvidence::MandatorySet);
  retain = false;
  auto p = PlanRenderMemory(request);
  ASSERT_EQ(p.status, Fits) << p.reason;
  EXPECT_EQ(p.peak.planned.bytes, 148);
  EXPECT_EQ(p.peak.additional.bytes, 64);
  request.device_growth_limit = 63;
  EXPECT_EQ(PlanRenderMemory(request).status, DeviceLimit);
  request.resolve = [](const InputRange&) { return RenderBacking{0, 0}; };
  EXPECT_EQ(PlanRenderMemory(request).peak.additional.bytes, 0);
  request.resolve = [](const InputRange&) { return RenderBacking{0}; };
  EXPECT_EQ(PlanRenderMemory(request).status, Unresolved);
}

TEST(RenderPlacementTest, CompletedScratchHasNoLaterReader) {
  Order      order;
  const auto scratch = order.Add(24);
  order.Event(Alias, scratch);
  order.Event(Bind, scratch);
  order.Event(Read, scratch);
  order.Event(LastUse, scratch);
  order.trace.events.push_back({"Mixer", Complete, {}, {}, order.step});
  order.Event(Release, scratch);
  ++order.step;
  order.Scratch(32);
  const auto valid = order.Plan(32, 0);
  ASSERT_EQ(valid.status, Fits) << valid.reason;
  EXPECT_EQ(valid.peak.planned.bytes, 32);
  EXPECT_TRUE(valid.actions.empty());

  vulkan::test::SimulatedAdapter adapter;
  const std::array               heaps{adapter.manager.Inspect(0)};
  const RenderMemoryRequest      request{
      order.trace, heaps, [](const InputRange& range) { return RenderBacking{0, range.capacity}; }};
  for (auto action : {Alias, Read, Write, Bind, Reuse}) {
    SCOPED_TRACE(static_cast<int>(action));
    order.Event(action, scratch);
    for (const auto& rejected : {PlanRenderMemory(request), ReplayRenderMemory(request, {})}) {
      EXPECT_EQ(rejected.status, Unresolved);
      EXPECT_EQ(rejected.event, order.trace.events.size() - 1);
      EXPECT_EQ(rejected.reason, "Inactive allocation");
      EXPECT_TRUE(rejected.actions.empty());
    }
    order.trace.events.pop_back();
  }
}

TEST(RenderPlacementTest, PendingReadCannotReleaseItsStorageToTheNextOperation) {
  Order o;
  auto  a = o.Produce(7);
  o.Event(Read, a);
  o.Event(LastUse, a);
  ++o.step;
  o.Scratch(9);
  o.Event(Release, a);
  const auto p = o.Plan(9, 0);
  ASSERT_EQ(p.status, Fits) << p.reason;
  ASSERT_EQ(p.actions.size(), 1);
  EXPECT_EQ(p.actions.front().move, RenderMove::ReleaseIdle);
  EXPECT_EQ(p.actions.front().before, 4);
  o.trace.events.erase(o.trace.events.begin() + 5);
  EXPECT_EQ(o.Plan(16, 0).status, Unresolved);
}

TEST(RenderPlacementTest, ReplayingWithoutRedundantIdleReturnsKeepsTheOnlyRequiredSplit) {
  Order      o;
  const auto large = o.Produce(8);
  const auto small = o.Produce(2);
  o.Event(LastUse, large);
  o.Event(LastUse, small);
  ++o.step;
  o.Scratch(8);
  ++o.step;
  for (auto id : {large, small}) {
    o.Event(Reuse, id);
    o.Event(Bind, id);
  }
  const auto p = o.Plan(10, 0);
  ASSERT_EQ(p.status, Fits) << p.reason;
  ASSERT_EQ(p.actions.size(), 2u);
  EXPECT_EQ(p.actions.front().move, RenderMove::ReleaseIdle);
  EXPECT_EQ(p.actions.back().move, RenderMove::Reacquire);
  for (const auto& action : p.actions) EXPECT_EQ(action.range, large);
  EXPECT_EQ(p.peak.planned.bytes, 10u);
  const auto grade = std::ranges::find(p.stages, "Grade", &RenderStageMemory::stage);
  ASSERT_NE(grade, p.stages.end());
  EXPECT_EQ(grade->planned.bytes, 10u);
  EXPECT_EQ(grade->peak_ranges, (std::vector<Id>{small, 2}));
}

TEST(RenderPlacementTest, DisplayEntryCannotMoveAnInputPastAnEarlierReadInTheSameStep) {
  Order      o;
  const auto input = o.Produce(8);
  ++o.step;
  o.Event(Read, input);
  o.trace.events.push_back({"Display", DisplayEntry, {}, {}, o.step});
  o.Scratch(10);
  ++o.step;
  o.Event(Read, input);
  const auto blocked = o.Plan(12, 8);
  ASSERT_EQ(blocked.status, DeviceLimit);
  EXPECT_EQ(blocked.evidence, PlacementEvidence::MandatorySet);
  EXPECT_TRUE(blocked.actions.empty());
  EXPECT_EQ(blocked.deficit, 6u);
  // Moving the read to the previous step makes the copy legal only at step entry.
  o.trace.events[2].step = 0;
  const auto p           = o.Plan(12, 8);
  ASSERT_EQ(p.status, UsesSwap) << p.reason;
  ASSERT_EQ(p.actions.size(), 2u);
  EXPECT_EQ(p.actions.front().before, 3u);
}

TEST(RenderPlacementTest, UnboundOrPrematureTransfersCannotAuthorizeExecution) {
  auto                           o = Branch();
  vulkan::test::SimulatedAdapter adapter(vulkan::RenderMemoryManager::CreateHost(2 * 1024 * mib));
  adapter.limits.heaps[0] = {6144 * mib, 6144 * mib, 0, 0};
  adapter.limits.host     = {4096 * mib, 4096 * mib, 0};
  const std::array          heaps{adapter.manager.Inspect(0)};
  const RenderMemoryRequest request{o.trace, heaps, [](const InputRange& r) {
                                      return RenderBacking{0, r.capacity, true,
                                                           RenderCopyLayout{r.capacity}};
                                    }};
  const auto                valid = PlanRenderMemory(request);
  ASSERT_EQ(valid.status, UsesSwap);
  auto actions = valid.actions;
  actions.front().value.reset();
  auto rejected = ReplayRenderMemory(request, actions);
  EXPECT_EQ(rejected.status, Unresolved);
  EXPECT_TRUE(rejected.actions.empty());
  actions               = valid.actions;
  actions.back().before = actions.front().before + 1;
  rejected              = ReplayRenderMemory(request, actions);
  EXPECT_EQ(rejected.status, Unresolved);
  EXPECT_TRUE(rejected.actions.empty());
  for (bool missing_step : {false, true}) {
    auto& binding = o.trace.events.at(1);
    binding.value = 0;
    if (missing_step)
      binding.step.reset();
    else
      binding.value.reset();
    const auto invalid = PlanRenderMemory(request);
    EXPECT_EQ(invalid.status, Unresolved);
    EXPECT_EQ(invalid.event, 1u);
    EXPECT_TRUE(invalid.actions.empty());
  }
}

TEST(RenderPlacementTest, BusyIdentifiesTheHolderOnTheTransferHeap) {
  Order      o;
  const auto a = o.Produce(7);
  ++o.step;
  o.Scratch(10);
  ++o.step;
  o.Event(Read, a);
  vulkan::test::SimulatedAdapter adapter;
  adapter.limits.heaps[0] = {12, 12, 0, 0};
  auto claim              = adapter.Reserve("readback", {{.heap = 1, .bytes = 74}});
  ASSERT_TRUE(claim.reservation);
  const std::array          usage{adapter.manager.Inspect(0), adapter.manager.Inspect(1)};
  const RenderMemoryRequest request{o.trace, usage, [](const InputRange& r) {
                                      return RenderBacking{0, r.capacity, true,
                                                           RenderCopyLayout{r.capacity, 0, 1}};
                                    }};
  const auto                p = PlanRenderMemory(request);
  EXPECT_EQ(p.status, Busy);
  EXPECT_EQ(p.holder, "readback");
  EXPECT_EQ(p.deficit, 1);
}

TEST(RenderPlacementTest, LastReadPrecedesTheExportPoolsLaterRetentionDecision) {
  Order      o;
  const auto a = o.Produce(7);
  o.Event(Read, a);
  o.Event(LastUse, a);
  ++o.step;
  o.Scratch(9);
  o.Event(Retain, a);
  o.trace.events.back().discardable = true;
  ++o.step;
  o.Event(Reuse, a);
  o.Event(Bind, a);
  const auto p = o.Plan(9, 0);
  ASSERT_EQ(p.status, Fits) << p.reason;
  ASSERT_EQ(p.actions.size(), 2);
  EXPECT_EQ(p.actions.front().move, RenderMove::ReleaseIdle);
  EXPECT_EQ(p.actions.front().before, 4);
  EXPECT_EQ(p.actions.back().move, RenderMove::Reacquire);
  EXPECT_EQ(p.actions.back().before, 8);
  EXPECT_EQ(p.peak.planned.bytes, 9);
}
}  // namespace
}  // namespace altraw
