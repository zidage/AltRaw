//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace altraw {

/// A change to managed device bytes, staging capacity or a completed transfer band.
/// Copy bytes exclude padding. Staging events have no backend live count.
struct VulkanMemoryEvent {
  enum class Kind { Allocate, Release, Download, Restore, Stage, FreeStage };
  Kind          kind;
  std::uint64_t bytes;
  std::uint64_t live;
};

/// Optional render-thread diagnostics. The caller owns the fixed storage and reads it after
/// rendering. No allocation, callbacks or waits in the allocator, including on destruction.
class VulkanMemoryEvents {
 public:
  explicit VulkanMemoryEvents(std::span<VulkanMemoryEvent> storage) noexcept
      : storage_(storage), previous_(current_) {
    current_ = this;
  }
  ~VulkanMemoryEvents() { current_ = previous_; }
  VulkanMemoryEvents(const VulkanMemoryEvents&)                           = delete;
  auto        operator=(const VulkanMemoryEvents&) -> VulkanMemoryEvents& = delete;

  /// Record on the calling thread only. Overflow invalidates this measurement.
  static void Record(VulkanMemoryEvent::Kind kind, std::uint64_t bytes,
                     std::uint64_t live) noexcept {
    if (!current_) return;
    const auto index = current_->count_++;
    if (index < current_->storage_.size()) current_->storage_[index] = {kind, bytes, live};
  }

  /// Count includes any events lost due to insufficient storage.
  [[nodiscard]] auto Count() const noexcept -> std::size_t { return count_; }

 private:
  inline static thread_local VulkanMemoryEvents* current_ = nullptr;
  std::span<VulkanMemoryEvent>                   storage_;
  VulkanMemoryEvents*                            previous_;
  std::size_t                                    count_ = 0;
};

}  // namespace altraw
