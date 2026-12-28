//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <gtest/gtest.h>

#include <cstdint>
#include <initializer_list>
#include <memory>
#include <string>
#include <utility>

#include "vulkan/render_memory_manager.hpp"

namespace altraw::vulkan::test {

/// Deterministic provider. The simulated allocator reports growth independently of driver samples.
/// A retained block and its submitted readers keep the real allocation reference.
class SimulatedAdapter {
 public:
  using Allocation = RenderMemoryManager::Allocation;
  using Result     = RenderMemoryManager::Result;

  explicit SimulatedAdapter(
      std::shared_ptr<RenderMemoryManager::Host> host = RenderMemoryManager::CreateHost(64))
      : manager(std::move(host), limits) {
    limits.heaps[0] = {.size = 128, .budget = 120, .usage = 4, .reserve = 16};
    limits.heaps[1] = {.size = 80, .budget = 80, .usage = 0, .reserve = 0};
    limits.host     = {.physical = 1024, .available = 160, .reserve = 32};
  }
  SimulatedAdapter(const SimulatedAdapter&)                    = delete;
  auto operator=(const SimulatedAdapter&) -> SimulatedAdapter& = delete;

  /// Apply a measured external change between two events.
  void Report(uint32_t heap, uint64_t budget, uint64_t usage) {
    limits.heaps.at(heap).budget = budget;
    limits.heaps.at(heap).usage  = usage;
  }

  auto Reserve(std::string owner, std::initializer_list<RenderMemoryDemand> demand) -> Result {
    return manager.TryReserve(std::move(owner), demand);
  }

  /// The physical block may exceed the payload. A failed acquisition drops the whole claim.
  auto Grow(uint64_t bytes, bool acquired = true) -> Allocation {
    auto claim = Reserve("pool", {{.heap = 0, .bytes = bytes}});
    EXPECT_EQ(claim.status, MemoryStatus::Fits);
    if (!acquired) return {};
    return claim.reservation.Commit();
  }

  /// A compatible range can be reused only when the last submitted reader has finished.
  auto Reuse(const Allocation& retained) const -> Allocation {
    if (retained.use_count() != 1) return {};
    return retained;
  }

  void Submit(Allocation block) { submitted_ = std::move(block); }
  void Complete() { submitted_.reset(); }

  void ExpectHeap(uint32_t heap, uint64_t pending, uint64_t held, uint64_t free) const {
    const auto state = manager.Inspect(heap);
    EXPECT_EQ(state.pending, pending);
    EXPECT_EQ(state.committed, held);
    EXPECT_EQ(state.headroom, free);
    ASSERT_TRUE(state.reconciled);
    EXPECT_GE(*state.reconciled, held);
    EXPECT_GE(*state.reconciled, *state.heap.usage);
  }

  void ExpectHost(uint64_t pending, uint64_t held, uint64_t swap_pending, uint64_t swap_held,
                  uint64_t free, uint64_t swap_free) const {
    const auto state = manager.Inspect(0);
    EXPECT_EQ(state.pending_host, pending);
    EXPECT_EQ(state.held_host, held);
    EXPECT_EQ(state.pending_swap, swap_pending);
    EXPECT_EQ(state.held_swap, swap_held);
    EXPECT_EQ(state.host_headroom, free);
    EXPECT_EQ(state.swap_headroom, swap_free);
  }

  RenderMemoryBudget  limits;
  RenderMemoryManager manager;

 private:
  Allocation submitted_;
};

}  // namespace altraw::vulkan::test
