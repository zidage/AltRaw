//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>

namespace altraw::vulkan {

/// Estimate available RAM from HOST_VM_INFO64. XNU includes speculative pages in both
/// free and external pages. Limit the extra file cache estimate to the inactive count.
/// Neither inactive anonymous pages alone nor the size of the active file set adds RAM.
[[nodiscard]] inline auto MacAvailableBytes(uint64_t physical, uint64_t page_size,
                                            uint32_t free_pages, uint32_t speculative,
                                            uint32_t inactive, uint32_t external)
    -> std::optional<uint64_t> {
  if (!page_size || speculative > free_pages || speculative > external) return {};
  const uint64_t pages = uint64_t{free_pages} + (std::min)(inactive, external - speculative);
  if (pages > physical / page_size) return {};
  return pages * page_size;
}

}  // namespace altraw::vulkan
