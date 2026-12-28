//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <atomic>
#include <cstdint>

namespace altraw {
/// One running editor request. The GUI can read the live counters while the worker holds
/// the render lock. The last submitting command can retain swap past the transfer owner.
struct FrameMemoryUsage {
  std::atomic<std::uint64_t> device{0}, swap{0};
};
}  // namespace altraw
