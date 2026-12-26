//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <optional>

#include "vulkan/render_memory_manager.hpp"

namespace altraw {

/// A dedicated allocation on a host-visible heap. The device writes and reads the final
/// RAM range directly. The CPU never maps it. Padding counts against both limits.
struct VulkanSwapLayout {
  VkDeviceSize  size, capacity;
  std::uint32_t heap, type, pitch;
};

/// Return no layout when the copy would use local memory or cannot fit one buffer.
/// A nonzero width requests padded R8 rows, otherwise bytes are contiguous.
[[nodiscard]] auto VulkanSwapRequirements(std::uint64_t bytes, std::uint32_t width = 0)
    -> std::optional<VulkanSwapLayout>;

struct VulkanMemoryPlacement {
  std::uint32_t type, heap;
};
/// Select the same heap for the trace and the dedicated allocation.
[[nodiscard]] auto VulkanPlacementFor(std::uint32_t bits, bool staging) -> VulkanMemoryPlacement;

/// Reserve incremental storage before VMA runs. A policy refusal never reports a driver error.
[[nodiscard]] auto ReserveRenderAllocation(const char* owner, std::uint32_t heap,
                                           VkDeviceSize bytes, bool swap)
    -> vulkan::RenderMemoryManager::Reservation;

/// One live result. The recording and each submitted copy retain it through completion.
class VulkanSwapRange {
 public:
  explicit VulkanSwapRange(const VulkanSwapLayout& layout);
  ~VulkanSwapRange();
  VulkanSwapRange(const VulkanSwapRange&)                                  = delete;
  auto               operator=(const VulkanSwapRange&) -> VulkanSwapRange& = delete;

  [[nodiscard]] auto Native() const -> VkBuffer { return buffer_; }
  [[nodiscard]] auto Pitch() const -> std::uint32_t { return pitch_; }

 private:
  VmaAllocator                            allocator_;
  std::uint32_t                           pitch_;
  VkBuffer                                buffer_{};
  VmaAllocation                           allocation_{};
  vulkan::RenderMemoryManager::Allocation charge_;
};

}  // namespace altraw
