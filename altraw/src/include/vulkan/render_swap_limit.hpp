//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <memory>
#include <optional>

#include "vulkan/render_memory_manager.hpp"

namespace altraw::vulkan {

/// Every context and provider in this process uses this host, including after device recreation.
[[nodiscard]] auto ProcessRenderHost() -> std::shared_ptr<RenderMemoryManager::Host>;

/// An absent limit selects automatic sizing. An explicit zero disallows new swap.
[[nodiscard]] auto SwapLimit(RenderMemoryManager::Host& host) -> std::optional<std::uint64_t>;
/// Change future reservations without withdrawing pending or committed storage.
void SetSwapLimit(RenderMemoryManager::Host& host, std::optional<std::uint64_t> bytes);

}  // namespace altraw::vulkan
