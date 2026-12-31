//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <array>
#include <barrier>
#include <cstdint>
#include <limits>
#include <thread>
#include <utility>

#include "render_memory_test_support.hpp"
#include "vulkan/macos_host_memory.hpp"
#include "vulkan/render_memory_manager.hpp"
#include "vulkan/render_swap_limit.hpp"

namespace altraw::vulkan::test {
namespace {

TEST(RenderMemory, MacFileCacheAllowsUnifiedGrowthOnlyAboveTheHostReserve) {
  constexpr uint64_t gib  = 1ULL << 30;
  constexpr uint64_t page = 16384;
  constexpr uint32_t unit = gib / page;
  SimulatedAdapter   gpu;
  gpu.limits.unified  = true;
  gpu.limits.heaps[0] = {8 * gib, 5 * gib, 0, kDeviceReserveBytes, true};
  auto& host          = gpu.limits.host;
  host                = {.physical = 8 * gib};
  // 1 GiB free includes 0.5 GiB of the 2.25 GiB file cache. Another 0.25 GiB is volatile.
  host.available = MacAvailableBytes(host.physical, page, unit, unit / 2, 9 * unit / 4, unit / 4);
  ASSERT_EQ(host.available, 3 * gib);
  constexpr uint64_t headroom = 5 * gib / 2;
  EXPECT_EQ(gpu.manager.InspectDeviceLocal().host_headroom, headroom);
  auto claim = gpu.Reserve("Mixer", {{0, headroom}});
  ASSERT_TRUE(claim.reservation);
  EXPECT_EQ(gpu.manager.InspectDeviceLocal().host_headroom, 0U);
  claim.reservation = {};
  const auto denied = gpu.Reserve("Mixer", {{0, headroom + 1}});
  EXPECT_EQ(denied.status, MemoryStatus::HostLimit);
  EXPECT_EQ(denied.deficit, 1U);
  host.available = MacAvailableBytes(host.physical, page, unit / 2, 0, 0, 0);
  ASSERT_EQ(host.available, 512ULL << 20);
  EXPECT_EQ(gpu.Reserve("Parameter arena", {{0, 4096}}).status, MemoryStatus::HostLimit);
  *host.available += 4096;
  EXPECT_EQ(gpu.Reserve("Parameter arena", {{0, 4096}}).status, MemoryStatus::Fits);
}

TEST(RenderMemory, ExportAndMaskCannotSpendTheSameHeadroom) {
  SimulatedAdapter gpu;
  auto             claim = gpu.manager.ReserveLocal("Export", 80);
  auto             mask  = gpu.Reserve("AI Mask", {{0, 35}});
  EXPECT_EQ(mask.status, MemoryStatus::Busy);
  EXPECT_EQ(mask.holder, "Export");
  EXPECT_EQ(mask.deficit, 15);
  EXPECT_EQ(gpu.Reserve("AI Mask", {{0, 101}}).status, MemoryStatus::DeviceLimit);
  RenderMemoryDemand demand{0, 64};
  auto allocation = gpu.manager.TryReserve("physical block", {&demand, 1}, claim.Pending());
  ASSERT_TRUE(allocation.reservation);
  auto block = allocation.reservation.Commit();
  gpu.ExpectHeap(0, 16, 64, 20);
  claim = {};
  gpu.ExpectHeap(0, 0, 64, 36);
  auto external = gpu.manager.ReserveLocal("AI Mask", 32).CommitExternal();
  gpu.ExpectHeap(0, 0, 64, 12);
  // The budget now reflects the other process. Only the stricter ceiling applies.
  gpu.Report(0, 96, 68);
  gpu.ExpectHeap(0, 0, 64, 12);
  EXPECT_EQ(gpu.Reserve("request", {{0, 13}}).status, MemoryStatus::DeviceLimit);
  external.reset();
  gpu.ExpectHeap(0, 0, 64, 12);
}

TEST(RenderMemory, CompetingClaimReportsTheHolderBeforeNewGrowth) {
  SimulatedAdapter         gpu;
  auto                     frame = gpu.manager.ReserveLocal("Export", 90);
  const RenderMemoryDemand first{0, 60}, next{0, 90};
  auto live = gpu.manager.TryReserve("Develop", {&first, 1}, frame.Pending()).reservation.Commit();
  ASSERT_TRUE(live);
  gpu.ExpectHeap(0, 30, 60, 10);
  live.reset();
  gpu.ExpectHeap(0, 30, 0, 70);
  auto       preview = gpu.manager.ReserveLocal("Preview", 40);
  const auto check  = [&] { return gpu.manager.RecheckFrame(frame, "Export / Scene", {&next, 1}); };
  const auto denied = check();
  EXPECT_EQ(denied.status, MemoryStatus::Busy);
  EXPECT_EQ(denied.owner, "Export / Scene");
  EXPECT_EQ(denied.holder, "Preview");
  EXPECT_EQ(denied.heap, 0u);
  EXPECT_EQ(denied.deficit, 30u);
  gpu.ExpectHeap(0, 70, 0, 30);
  gpu.Report(0, 109, 4);
  const auto reduced = check();
  EXPECT_EQ(reduced.status, MemoryStatus::DeviceLimit);
  EXPECT_TRUE(reduced.holder.empty());
  EXPECT_EQ(reduced.deficit, 1u);
  gpu.ExpectHeap(0, 70, 0, 19);
  gpu.Report(0, 120, 4);
  preview = {};
  ASSERT_EQ(check().status, MemoryStatus::Fits);
  gpu.ExpectHeap(0, 90, 0, 10);
  EXPECT_EQ(gpu.Reserve("Preview", {{0, 11}}).holder, "Export");
  auto image = gpu.manager.TryReserve("Scene", {&next, 1}, frame.Pending()).reservation.Commit();
  ASSERT_TRUE(image);
  gpu.ExpectHeap(0, 0, 90, 10);
  image.reset();
  frame = {};
  gpu.ExpectHeap(0, 0, 0, 100);
}

TEST(RenderMemory, RecheckChargesSharedRamOnceAndKeepsSavedSwapThroughRestore) {
  auto             host = RenderMemoryManager::CreateHost(64);
  SimulatedAdapter gpu(host), other(host);
  other.limits.unified = true;
  const std::array initial{RenderMemoryDemand{0, 80}, RenderMemoryDemand{1, 48, 1, HostUse::Swap}};
  auto             frame = gpu.manager.TryReserve("Export", initial).reservation;
  ASSERT_TRUE(frame);
  const RenderMemoryDemand copy{1, 32, 1, HostUse::Swap};
  auto saved = gpu.manager.TryReserve("Download", {&copy, 1}, frame.Pending()).reservation.Commit();
  ASSERT_TRUE(saved);
  auto             mask = other.manager.ReserveLocal("AI Mask", 64);
  const std::array remaining{RenderMemoryDemand{0, 50},
                             RenderMemoryDemand{{}, 17, 1, HostUse::Normal},
                             RenderMemoryDemand{1, 16, 1, HostUse::Swap}};
  const auto       check   = [&] { return gpu.manager.RecheckFrame(frame, "Restore", remaining); };
  const auto       blocked = check();
  EXPECT_EQ(blocked.status, MemoryStatus::Busy);
  EXPECT_EQ(blocked.holder, "AI Mask");
  EXPECT_EQ(blocked.deficit, 1u);
  gpu.ExpectHeap(0, 80, 0, 20);
  gpu.ExpectHost(80, 32, 16, 32, 16, 16);
  gpu.limits.host.available = 64;
  const auto refused        = check();
  EXPECT_EQ(refused.status, MemoryStatus::HostLimit);
  EXPECT_EQ(refused.deficit, 1u);
  EXPECT_TRUE(refused.holder.empty());
  gpu.limits.host.available.reset();
  EXPECT_EQ(check().status, MemoryStatus::Unresolved);
  gpu.limits.host.available = 128;
  mask                      = {};
  SetSwapLimit(*host, 16);
  ASSERT_EQ(check().status, MemoryStatus::Fits);
  gpu.ExpectHeap(0, 50, 0, 50);
  gpu.ExpectHost(33, 32, 16, 32, 63, 0);
  SetSwapLimit(*host, 0);
  const RenderMemoryDemand extra{1, 17, 1, HostUse::Swap};
  const auto               excess = gpu.manager.RecheckFrame(frame, "Next copy", {&extra, 1});
  EXPECT_EQ(excess.status, MemoryStatus::SwapLimit);
  EXPECT_EQ(excess.deficit, 1u);
  // The lower policy preserves existing claims. Giving one back rules out new swap.
  const RenderMemoryDemand readback{{}, 12, 1, HostUse::Normal};
  ASSERT_EQ(gpu.manager.RecheckFrame(frame, "Readback", {&readback, 1}).status, MemoryStatus::Fits);
  gpu.ExpectHeap(0, 0, 0, 100);
  gpu.ExpectHost(12, 32, 0, 32, 84, 0);
  saved.reset();
  EXPECT_EQ(gpu.manager.RecheckFrame(frame, "Next copy", {&copy, 1}).status,
            MemoryStatus::SwapLimit);
  frame = {};
  // The simulated OS still reports 128 available. Keep the 32-unit host reserve.
  gpu.ExpectHost(0, 0, 0, 0, 96, 0);
}

TEST(RenderMemory, UnifiedFrameCannotReplaceMissingHostCapacityWithSwap) {
  SimulatedAdapter gpu;
  gpu.limits.unified        = true;
  auto frame                = gpu.manager.ReserveLocal("Export", 90);
  gpu.limits.host.available = 92;
  const RenderMemoryDemand scene{0, 60};
  ASSERT_EQ(gpu.manager.RecheckFrame(frame, "Scene", {&scene, 1}).status, MemoryStatus::Fits);
  gpu.ExpectHost(60, 0, 0, 0, 0, 0);
  --*gpu.limits.host.available;
  const auto refusal = gpu.manager.RecheckFrame(frame, "Scene", {&scene, 1});
  EXPECT_EQ(refusal.status, MemoryStatus::HostLimit);
  EXPECT_EQ(refusal.deficit, 1u);
  const RenderMemoryDemand swap{{}, 1, 1, HostUse::Swap};
  EXPECT_EQ(gpu.manager.RecheckFrame(frame, "Copy", {&swap, 1}).status, MemoryStatus::SwapLimit);
  frame = {};
  gpu.ExpectHost(0, 0, 0, 0, 59, 0);
}

TEST(RenderMemory, DifferentAdaptersShareOnlyTheHostLimit) {
  auto             host = RenderMemoryManager::CreateHost();
  SimulatedAdapter first(host), second(host);
  auto             claim = first.manager.ReserveLocal("Export", 100, 120);
  EXPECT_EQ(second.manager.InspectDeviceLocal().headroom, 100u);
  EXPECT_EQ(second.manager.InspectDeviceLocal().host_headroom, 8u);
  auto mask = second.Reserve("AI Mask", {{0, 100}, {std::nullopt, 9, 1, HostUse::Normal}});
  EXPECT_EQ(mask.status, MemoryStatus::Busy);
  EXPECT_EQ(mask.holder, "Export");
  EXPECT_EQ(second.Reserve("unknown", {{std::nullopt, 100}}).status, MemoryStatus::Unresolved);
  claim       = {};
  auto loaded = second.manager.ReserveLocal("AI Mask", 100, 120).CommitExternal();
  EXPECT_EQ(first.manager.InspectDeviceLocal().headroom, 100u);
  EXPECT_EQ(first.manager.InspectDeviceLocal().host_headroom, 8u);
}

TEST(RenderMemory, TwoClientsCannotReserveTheSameLastBlock) {
  SimulatedAdapter         gpu;
  std::barrier             start(2);
  SimulatedAdapter::Result preview;
  std::thread              worker([&] {
    start.arrive_and_wait();
    preview = gpu.Reserve("preview", {{.heap = 0, .bytes = 100}});
  });
  start.arrive_and_wait();
  auto batch = gpu.Reserve("batch", {{.heap = 0, .bytes = 100}});
  worker.join();
  if (!preview.reservation) std::swap(preview, batch);
  ASSERT_EQ(preview.status, MemoryStatus::Fits);
  ASSERT_TRUE(preview.reservation);
  EXPECT_EQ(batch.status, MemoryStatus::Busy);
  EXPECT_EQ(batch.holder, preview.owner);
  EXPECT_EQ(batch.heap, 0U);
  EXPECT_EQ(batch.deficit, 100U);
  EXPECT_FALSE(batch.reservation);
  gpu.ExpectHeap(0, 100, 0, 0);
  auto block = preview.reservation.Commit();
  gpu.ExpectHeap(0, 0, 100, 0);
  block.reset();
  gpu.ExpectHeap(0, 0, 0, 100);
}

TEST(RenderMemory, AllocationReplacesItsClaimOnce) {
  SimulatedAdapter gpu;
  gpu.Report(0, 120, 40);
  auto claim = gpu.Reserve("preview", {{.heap = 0, .bytes = 16, .count = 2}});
  gpu.ExpectHeap(0, 32, 0, 32);
  auto retained = claim.reservation.Commit();
  ASSERT_TRUE(retained);
  EXPECT_FALSE(claim.reservation.Commit());
  gpu.ExpectHeap(0, 0, 32, 32);
  gpu.Report(0, 120, 51);
  gpu.ExpectHeap(0, 0, 32, 32);
  auto next = gpu.Grow(8);
  gpu.ExpectHeap(0, 0, 40, 24);
  gpu.Report(0, 120, 80);
  gpu.ExpectHeap(0, 0, 40, 24);
  gpu.Submit(retained);
  EXPECT_FALSE(gpu.Reuse(retained));
  gpu.ExpectHeap(0, 0, 40, 24);
  gpu.Complete();
  auto reused = gpu.Reuse(retained);
  ASSERT_TRUE(reused);
  EXPECT_EQ(reused, retained);
  gpu.ExpectHeap(0, 0, 40, 24);
  retained.reset();
  gpu.Submit(std::move(reused));
  next.reset();
  gpu.ExpectHeap(0, 0, 32, 24);
  gpu.Report(0, 120, 72);
  gpu.ExpectHeap(0, 0, 32, 32);
  gpu.Complete();
  gpu.ExpectHeap(0, 0, 0, 32);
  gpu.Report(0, 120, 40);
  gpu.ExpectHeap(0, 0, 0, 64);
}

TEST(RenderMemory, SharedHeapCountsImportedStorageOnce) {
  const auto       host = RenderMemoryManager::CreateHost(64);
  SimulatedAdapter gpu(host), other(host);
  gpu.limits.unified = true;
  auto claim         = gpu.Reserve("display", {{.heap = 0, .bytes = 48, .host = HostUse::Normal}});
  gpu.ExpectHeap(0, 48, 0, 52);
  gpu.ExpectHost(48, 0, 0, 0, 80, 0);
  auto source   = claim.reservation.Commit();
  auto imported = source;
  auto view     = imported;
  source.reset();
  imported.reset();
  gpu.ExpectHeap(0, 0, 48, 52);
  gpu.ExpectHost(0, 48, 0, 0, 80, 0);
  other.ExpectHeap(0, 0, 0, 100);
  auto independent = other.Grow(100);
  other.ExpectHeap(0, 0, 100, 0);
  auto same_pool = gpu.Reserve("copy", {{.bytes = 1, .host = HostUse::Swap}});
  EXPECT_EQ(same_pool.status, MemoryStatus::SwapLimit);
  EXPECT_FALSE(same_pool.reservation);
  auto shared = gpu.Grow(32);
  gpu.ExpectHost(0, 80, 0, 0, 48, 0);
  other.ExpectHost(0, 80, 0, 0, 48, 48);
  shared.reset();
  view.reset();
  independent.reset();
  gpu.ExpectHeap(0, 0, 0, 100);
  other.ExpectHeap(0, 0, 0, 100);
  other.ExpectHost(0, 0, 0, 0, 128, 64);
}

TEST(RenderMemory, ReserveAboveBudgetLeavesZeroHeadroom) {
  SimulatedAdapter gpu;
  gpu.Report(0, 15, 0);
  gpu.ExpectHeap(0, 0, 0, 0);
  auto none = gpu.Reserve("export", {{.heap = 0, .bytes = 1}});
  EXPECT_EQ(none.status, MemoryStatus::DeviceLimit);
  EXPECT_EQ(none.deficit, 1U);
  gpu.Report(0, 200, 12);
  gpu.ExpectHeap(0, 0, 0, 100);
  auto over = gpu.Reserve("export", {{.heap = 0, .bytes = 101}});
  EXPECT_EQ(over.status, MemoryStatus::DeviceLimit);
  EXPECT_EQ(over.deficit, 1U);
  gpu.ExpectHeap(0, 0, 0, 100);
  auto exact = gpu.Grow(100);
  gpu.ExpectHeap(0, 0, 100, 0);
  exact.reset();
  EXPECT_FALSE(gpu.Grow(100, false));
  gpu.ExpectHeap(0, 0, 0, 100);
}

TEST(RenderMemory, UnknownBudgetAndOverflowPreventReservation) {
  SimulatedAdapter gpu;
  gpu.limits.heaps[1].budget.reset();
  EXPECT_FALSE(gpu.manager.Inspect(1).headroom);
  const auto unknown = gpu.Reserve("film", {{.heap = 0, .bytes = 20}, {.heap = 1, .bytes = 1}});
  EXPECT_EQ(unknown.status, MemoryStatus::Unresolved);
  EXPECT_EQ(unknown.owner, "film");
  EXPECT_EQ(unknown.heap, 1U);
  gpu.ExpectHeap(0, 0, 0, 100);
  constexpr auto max = std::numeric_limits<uint64_t>::max();
  EXPECT_EQ(gpu.Reserve("table", {{.heap = 0, .bytes = max / 2 + 1, .count = 2}}).status,
            MemoryStatus::Unresolved);
  EXPECT_EQ(gpu.Reserve("sum", {{.heap = 0, .bytes = max}, {.heap = 0, .bytes = 1}}).status,
            MemoryStatus::Unresolved);
  EXPECT_EQ(gpu.Reserve("scratch", {{.heap = 0}}).status, MemoryStatus::Unresolved);
  EXPECT_EQ(gpu.Reserve("index", {{.heap = VK_MAX_MEMORY_HEAPS, .bytes = 1}}).status,
            MemoryStatus::Unresolved);
  gpu.limits.host.available.reset();
  EXPECT_EQ(gpu.Reserve("host", {{.bytes = 1, .host = HostUse::Normal}}).status,
            MemoryStatus::Unresolved);
  EXPECT_FALSE(gpu.manager.Inspect(0).swap_headroom);
  auto local = gpu.Grow(1);
  gpu.ExpectHeap(0, 0, 1, 99);
  local.reset();
  gpu.ExpectHeap(0, 0, 0, 100);
}

TEST(RenderMemory, FailureOnAnotherHeapOrHostReturnsEveryClaim) {
  SimulatedAdapter gpu;
  auto             first = gpu.Reserve("preview", {{.heap = 0, .bytes = 64}});
  auto impossible = gpu.Reserve("export", {{.heap = 0, .bytes = 48}, {.heap = 1, .bytes = 81}});
  EXPECT_EQ(impossible.status, MemoryStatus::DeviceLimit);
  EXPECT_EQ(impossible.heap, 1U);
  EXPECT_TRUE(impossible.holder.empty());
  EXPECT_EQ(impossible.deficit, 1U);
  gpu.ExpectHeap(0, 64, 0, 36);
  gpu.ExpectHeap(1, 0, 0, 80);
  auto excessive = gpu.Reserve("batch", {{.heap = 0, .bytes = 36},
                                         {.heap = 1, .bytes = 64, .host = HostUse::Swap},
                                         {.bytes = 65, .host = HostUse::Normal}});
  EXPECT_EQ(excessive.status, MemoryStatus::HostLimit);
  EXPECT_EQ(excessive.deficit, 1U);
  gpu.ExpectHost(0, 0, 0, 0, 128, 64);
  {
    auto exact = gpu.Reserve("batch", {{.heap = 0, .bytes = 36},
                                       {.heap = 1, .bytes = 64, .host = HostUse::Swap},
                                       {.bytes = 64, .host = HostUse::Normal}});
    ASSERT_TRUE(exact.reservation);
    gpu.ExpectHeap(0, 100, 0, 0);
    gpu.ExpectHeap(1, 64, 0, 16);
    gpu.ExpectHost(128, 0, 64, 0, 0, 0);
    // Physical acquisition fails before commit.
  }
  gpu.ExpectHeap(0, 64, 0, 36);
  gpu.ExpectHeap(1, 0, 0, 80);
  gpu.ExpectHost(0, 0, 0, 0, 128, 64);
  first.reservation = {};
  gpu.ExpectHeap(0, 0, 0, 100);
}

TEST(RenderMemory, AdaptersShareSwapAndAccountForPendingNormalRam) {
  auto             host = RenderMemoryManager::CreateHost(64);
  SimulatedAdapter a(host), b(host);
  auto             copy = a.Reserve("transfer", {{.bytes = 32, .host = HostUse::Swap}});
  b.ExpectHost(32, 0, 32, 0, 96, 32);
  auto busy = b.Reserve("mask", {{.bytes = 33, .host = HostUse::Swap}});
  EXPECT_EQ(busy.status, MemoryStatus::Busy);
  EXPECT_EQ(busy.holder, "transfer");
  EXPECT_EQ(busy.deficit, 1U);
  auto block = copy.reservation.Commit();
  b.ExpectHost(0, 32, 0, 32, 96, 32);
  b.limits.host.available = 128;
  b.ExpectHost(0, 32, 0, 32, 96, 32);
  auto ordinary = b.Reserve("writer", {{.bytes = 80, .host = HostUse::Normal}});
  b.ExpectHost(80, 32, 0, 32, 16, 16);
  auto second  = b.Reserve("readback", {{.heap = 1, .bytes = 16, .host = HostUse::Swap}});
  auto staging = second.reservation.Commit();
  b.ExpectHeap(1, 0, 16, 64);
  b.ExpectHost(80, 48, 0, 48, 0, 0);
  ordinary.reservation = {};
  b.ExpectHost(0, 48, 0, 48, 80, 16);
  staging.reset();
  block.reset();
  b.limits.host.available = 160;
  b.ExpectHost(0, 0, 0, 0, 128, 64);
  b.ExpectHeap(1, 0, 0, 80);
}

TEST(RenderMemory, LowerCapKeepsOutstandingClaimsAndStopsNewGrowth) {
  auto             host = RenderMemoryManager::CreateHost(64);
  SimulatedAdapter first(host), second(host);
  auto held    = first.Reserve("edit", {{.bytes = 32, .host = HostUse::Swap}}).reservation.Commit();
  auto pending = second.Reserve("export", {{.bytes = 24, .host = HostUse::Swap}});
  ASSERT_TRUE(held && pending.reservation);
  std::barrier phase(2);
  std::thread  change([&] {
    phase.arrive_and_wait();
    SetSwapLimit(*host, 16);
    phase.arrive_and_wait();
  });
  first.ExpectHost(24, 32, 24, 32, 72, 8);
  phase.arrive_and_wait();
  phase.arrive_and_wait();
  change.join();
  EXPECT_EQ(first.manager.InspectDeviceLocal().configured_swap, 16U);
  second.ExpectHost(24, 32, 24, 32, 72, 0);
  EXPECT_EQ(first.Reserve("more", {{.bytes = 1, .host = HostUse::Swap}}).status,
            MemoryStatus::SwapLimit);
  RenderMemoryDemand transfer{.bytes = 25, .host = HostUse::Swap};
  auto               draw = [&] {
    return second.manager.TryReserve("copy", {&transfer, 1}, pending.reservation.Pending());
  };
  EXPECT_EQ(draw().status, MemoryStatus::SwapLimit);
  transfer.bytes = 24;
  auto copy      = draw().reservation.Commit();
  ASSERT_TRUE(copy);
  first.ExpectHost(0, 56, 0, 56, 72, 0);
  held.reset();
  second.ExpectHost(0, 24, 0, 24, 104, 0);
  copy.reset();
  first.ExpectHost(0, 0, 0, 0, 128, 16);
  EXPECT_EQ(second.Reserve("next", {{.bytes = 16, .host = HostUse::Swap}}).status,
            MemoryStatus::Fits);
  SetSwapLimit(*host, 0);
  EXPECT_EQ(second.Reserve("off", {{.bytes = 1, .host = HostUse::Swap}}).status,
            MemoryStatus::SwapLimit);
  SetSwapLimit(*host, std::nullopt);
  EXPECT_FALSE(SwapLimit(*host));
  first.ExpectHost(0, 0, 0, 0, 128, 128);
  second.limits.unified = true;
  second.ExpectHost(0, 0, 0, 0, 128, 0);
}

TEST(RenderMemory, ExternalPressureCannotSpendPendingOrSubmittedStorage) {
  SimulatedAdapter gpu;
  gpu.Submit(gpu.Grow(48));
  gpu.Report(0, 72, 52);
  gpu.ExpectHeap(0, 0, 48, 4);
  auto last = gpu.Reserve("mask", {{.heap = 0, .bytes = 4}});
  gpu.Report(0, 40, 52);
  gpu.ExpectHeap(0, 4, 48, 0);
  auto refused = gpu.Reserve("export", {{.heap = 0, .bytes = 1}});
  EXPECT_EQ(refused.status, MemoryStatus::DeviceLimit);
  last.reservation = {};
  gpu.ExpectHeap(0, 0, 48, 0);
  gpu.Complete();
  gpu.ExpectHeap(0, 0, 0, 0);
  gpu.Report(0, 120, 4);
  gpu.ExpectHeap(0, 0, 0, 100);
}

TEST(RenderMemory, AutomaticAndZeroSwapCapsPreserveTheHostReserve) {
  SimulatedAdapter automatic(RenderMemoryManager::CreateHost());
  automatic.limits.host.available = 512;
  automatic.ExpectHost(0, 0, 0, 0, 480, 128);
  automatic.limits.host = {.physical = uint64_t{64} << 30, .available = uint64_t{8} << 30};
  automatic.ExpectHost(0, 0, 0, 0, (8ULL << 30) - (512ULL << 20), 4ULL << 30);
  automatic.limits.host.available = 1;
  automatic.ExpectHost(0, 0, 0, 0, 0, 0);
  SimulatedAdapter disabled(RenderMemoryManager::CreateHost(0));
  EXPECT_EQ(disabled.Reserve("swap", {{.bytes = 1, .host = HostUse::Swap}}).status,
            MemoryStatus::SwapLimit);
  disabled.ExpectHost(0, 0, 0, 0, 128, 0);
}

TEST(RenderMemory, ReverseCommitOrderUsesTheLowerObservedBase) {
  SimulatedAdapter gpu;
  gpu.Report(0, 120, 40);
  auto first = gpu.Reserve("preview", {{.heap = 0, .bytes = 16}});
  gpu.ExpectHeap(0, 16, 0, 48);
  // An unrelated allocation is freed before the second client reserves its block.
  gpu.Report(0, 120, 8);
  auto second = gpu.Reserve("batch", {{.heap = 0, .bytes = 64}});
  gpu.ExpectHeap(0, 80, 0, 16);
  auto batch = second.reservation.Commit();
  gpu.ExpectHeap(0, 16, 64, 16);
  auto preview = first.reservation.Commit();
  gpu.ExpectHeap(0, 0, 80, 16);
  gpu.Report(0, 120, 88);
  gpu.ExpectHeap(0, 0, 80, 16);
  gpu.Report(0, 120, 70);
  gpu.ExpectHeap(0, 0, 80, 24);
  batch.reset();
  gpu.ExpectHeap(0, 0, 16, 34);
  preview.reset();
  gpu.Report(0, 120, 8);
  gpu.ExpectHeap(0, 0, 0, 96);
}

TEST(RenderMemory, BudgetDropsDuringCopyAndRestoreKeepBothSourcesCharged) {
  constexpr auto   owner = "Mixer";
  SimulatedAdapter gpu;
  auto             frame  = gpu.manager.ReserveLocal(owner, 60);
  auto             source = gpu.Grow(40);
  gpu.Submit(source);
  source.reset();
  // The same frame claim is still pending when the driver withdraws one byte.
  gpu.Report(0, 119, 4);
  RenderMemoryDemand growth{0, 60};
  const auto         denied = gpu.manager.TryReserve(owner, {&growth, 1}, frame.Pending());
  EXPECT_EQ(denied.status, MemoryStatus::DeviceLimit);
  EXPECT_EQ(denied.deficit, 1u);
  EXPECT_FALSE(denied.reservation);
  gpu.ExpectHeap(0, 60, 40, 0);
  frame     = {};
  auto copy = gpu.Reserve(owner, {{1, 40, 1, HostUse::Swap}}).reservation.Commit();
  ASSERT_TRUE(copy);
  gpu.Report(1, 40, 0);
  EXPECT_EQ(gpu.Reserve(owner, {{1, 1, 1, HostUse::Swap}}).status, MemoryStatus::DeviceLimit);
  gpu.ExpectHeap(1, 0, 40, 0);
  gpu.ExpectHeap(0, 0, 40, 59);
  gpu.Complete();
  gpu.Report(0, 59, 4);
  const auto restore = gpu.Reserve(owner, {{0, 40}});
  EXPECT_EQ(restore.status, MemoryStatus::DeviceLimit);
  EXPECT_EQ(restore.deficit, 1u);
  gpu.ExpectHeap(0, 0, 0, 39);
  EXPECT_EQ(gpu.manager.Inspect(1).held_swap, 40u);
  gpu.Report(0, 60, 4);
  auto restored = gpu.Grow(40);
  gpu.ExpectHeap(0, 0, 40, 0);
  copy.reset();
  restored.reset();
  gpu.ExpectHeap(0, 0, 0, 40);
  gpu.ExpectHeap(1, 0, 0, 40);
  gpu.ExpectHost(0, 0, 0, 0, 128, 64);
}

}  // namespace
}  // namespace altraw::vulkan::test
