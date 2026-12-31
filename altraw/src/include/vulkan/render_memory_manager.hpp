//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>

// clang-format off
#include <volk.h>
#include <vma/vk_mem_alloc.h>
// clang-format on

namespace altraw::vulkan {

inline constexpr uint64_t kDeviceReserveBytes = uint64_t{512} << 20;

/// Byte measurements from one budget query. Absent evidence blocks only the affected domain.
struct RenderHeapBudget {
  uint64_t                size = 0;
  std::optional<uint64_t> budget;
  std::optional<uint64_t> usage;
  uint64_t                reserve    = kDeviceReserveBytes;
  bool                    shares_ram = false;
  /// VMA totals from DeviceLocalBudget. A returned range can leave its block allocated.
  uint64_t                allocator_bytes = 0;
  uint64_t                block_bytes     = 0;

  /// Usable heap size after one device reserve.
  [[nodiscard]] auto      Limit() const noexcept -> uint64_t;
};

struct RenderHostBudget {
  uint64_t                physical = 0;
  std::optional<uint64_t> available;
  uint64_t                reserve = uint64_t{512} << 20;
};

struct RenderMemoryBudget {
  std::array<RenderHeapBudget, VK_MAX_MEMORY_HEAPS> heaps{};
  RenderHostBudget                                  host;
  bool                                              unified = false;
};

enum class HostUse { None, Normal, Swap };

/// One new physical range. Staging may charge both a heap and the host, once in each domain.
/// Include padding and allocator growth. Leave bytes absent for a required but unknown bound.
struct RenderMemoryDemand {
  std::optional<uint32_t> heap;
  std::optional<uint64_t> bytes;
  uint64_t                count = 1;
  HostUse                 host  = HostUse::None;
};

enum class MemoryStatus { Fits, Busy, DeviceLimit, HostLimit, SwapLimit, Unresolved };

/// A single observation for a planner. Headroom excludes all outstanding growth.
struct RenderMemoryUsage {
  RenderHeapBudget        heap;
  uint64_t                committed = 0;
  uint64_t                pending   = 0;
  std::optional<uint64_t> reconciled;
  std::optional<uint64_t> headroom;
  std::optional<uint64_t> heap_without_pending;
  uint64_t                external     = 0;  ///< Other processes, outside Vulkan process usage.
  /// The configured cap is absent in automatic mode. Policy includes already held swap.
  std::optional<uint64_t> configured_swap;
  uint64_t                swap_policy  = 0;
  bool                    unified      = false;
  uint64_t                held_host    = 0;
  uint64_t                pending_host = 0;
  uint64_t                held_swap    = 0;
  uint64_t                pending_swap = 0;
  std::optional<uint64_t> host_headroom;
  std::optional<uint64_t> swap_headroom;
  /// Compare the same request with and without pending claims from this observation.
  std::optional<uint64_t> host_without_pending;
  std::optional<uint64_t> swap_without_pending;
  std::string             heap_holder, host_holder, swap_holder;
};

/// Shared by every client of one physical adapter. A common host serializes reservations across
/// adapters. No GPU submission, allocation, release callback or wait runs under its lock.
class RenderMemoryManager {
  struct Adapter;

 public:
  /// Opaque ownership of the RAM policy and commitments. A zero policy disables swap.
  struct Host;
  [[nodiscard]] static auto CreateHost(std::optional<uint64_t> swap_cap = std::nullopt)
      -> std::shared_ptr<Host>;

  /// Live context. The device and allocator must outlive all queries.
  RenderMemoryManager(std::shared_ptr<Host> host, VkPhysicalDevice device, VmaAllocator allocator,
                      bool unified);
  /// Simulation. The provider owns the measurements and changes them only between operations.
  RenderMemoryManager(std::shared_ptr<Host> host, const RenderMemoryBudget& measurements);
  RenderMemoryManager(std::shared_ptr<Host>, RenderMemoryBudget&&) = delete;

  /// The allocation owner keeps this reference through device completion and physical release.
  /// Aliases, imported views and retained ranges share it. Last reference returns the charge.
  struct Block;
  using Allocation = std::shared_ptr<const Block>;

  class Reservation {
   public:
    Reservation()                                          = default;
    Reservation(Reservation&&) noexcept                    = default;
    auto operator=(Reservation&&) noexcept -> Reservation& = default;
    /// Internal construction. Dropping an uncommitted reservation cancels the entire request.
    explicit Reservation(std::shared_ptr<Block> block);
    [[nodiscard]] explicit operator bool() const noexcept { return block_ != nullptr; }
    /// Opaque reference valid only while this claim is pending.
    auto                   Pending() const -> Block* { return block_.get(); }
    /// Convert once after successful acquisition. Empty after cancellation or a prior commit.
    [[nodiscard]] auto     Commit() -> Allocation;
    /// Keep sidecar residency separate from the calling process's Vulkan budget.
    [[nodiscard]] auto     CommitExternal() -> Allocation;

   private:
    std::shared_ptr<Block> block_;
  };

  struct Result {
    MemoryStatus            status = MemoryStatus::Unresolved;
    std::string             owner;
    std::string             holder;
    std::optional<uint32_t> heap;
    uint64_t                deficit = 0;
    Reservation             reservation;
    /// Describe a refusal without reporting a driver fault.
    [[nodiscard]] auto      Diagnostic() const -> std::string;
  };

  /// Check incremental backing on every affected heap and RAM together. Failure changes no claim.
  [[nodiscard]] auto TryReserve(std::string owner, std::span<const RenderMemoryDemand> demand,
                                Block* allowance = nullptr) -> Result;
  /// Replace a frame's unspent allowance with the remaining growth at an execution boundary.
  /// The caller owns the pending reservation. Failure preserves it and all other clients' claims.
  [[nodiscard]] auto RecheckFrame(Reservation& frame, std::string stage,
                                  std::span<const RenderMemoryDemand> demand) -> Result;
  /// Claim the selected local heap and normal RAM in one operation. Throws the diagnostic on
  /// refusal.
  [[nodiscard]] auto ReserveLocal(std::string owner, uint64_t device_bytes, uint64_t host_bytes = 0)
      -> Reservation;
  /// Local heap index for adapter-specific requests.
  [[nodiscard]] auto LocalHeap() const -> uint32_t;
  /// The RAM policy shared by physical devices in this process.
  [[nodiscard]] auto SharedHost() const -> std::shared_ptr<Host>;
  /// Sample usage and current commitments without reserving space. Unknown heaps lack headroom.
  [[nodiscard]] auto Inspect(uint32_t heap) const -> RenderMemoryUsage;
  /// Include outstanding client claims when deciding whether to retain idle device capacity.
  [[nodiscard]] auto InspectDeviceLocal() const -> RenderMemoryUsage;
  /// VMA measurements for the existing backend diagnostics and allocation checks.
  [[nodiscard]] auto DeviceLocalBudget() const noexcept -> RenderHeapBudget;

 private:
  /// Draw only the acquired bytes, or replace the entire pending amount under the host lock.
  auto Admit(std::string owner, std::span<const RenderMemoryDemand> demand, Block* allowance,
             bool replace) -> Result;
  std::shared_ptr<Adapter> adapter_;
};

}  // namespace altraw::vulkan
