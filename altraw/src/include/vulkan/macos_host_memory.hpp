//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <optional>

namespace altraw::vulkan {

/// XNU counts speculative pages as both free and file-backed. File-backed pages can
/// move between the active and inactive queues without changing the cache size.
/// Of the anonymous pages, count only the volatile pages that XNU can purge.
[[nodiscard]] inline auto MacAvailableBytes(uint64_t physical, uint64_t page_size,
                                            uint32_t free_pages, uint32_t speculative,
                                            uint32_t external, uint32_t purgeable)
    -> std::optional<uint64_t> {
  if (!page_size || speculative > free_pages || speculative > external) return {};
  const uint64_t pages = uint64_t{free_pages} - speculative + external + purgeable;
  if (pages > physical / page_size) return {};
  return pages * page_size;
}

}  // namespace altraw::vulkan
