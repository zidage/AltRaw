//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <stdexcept>
#include <utility>

#include "edit/runtime/content_key.hpp"
#include "edit/runtime/scene_work_member.hpp"
#include "edit/runtime/texture_format.hpp"

namespace altraw {

/// Frame-local RGBA32F buffers. Only the workspace owns them. Slots have stable addresses
/// during recording, including when a later write first allocates its buffer.
template <class Backend>
class SceneWorkImagePool {
 public:
  using Image = typename Backend::SceneWorkImage;

  /// Set the next extent after GPU completion. Keep compatible capacity across viewport changes.
  void Ensure(Backend& backend, ImageExtent extent) {
    if (!extent.width || !extent.height) throw std::runtime_error("Invalid scene work extent");
    for (auto& slot : slots_) {
      if (slot.image && !slot.image->TrySetExtent(extent.width, extent.height)) Destroy(slot);
      slot.released = false;
    }
    backend_ = &backend;
    extent_  = extent;
  }

  /// Drop a completed buffer. Access before the next Ensure is an error.
  void ReleaseMember(SceneWorkMember member) {
    auto& slot = Lookup(member);
    Destroy(slot);
    slot.released = true;
  }

  /// After completion, discard surplus slots from a wider graph.
  void Trim(std::size_t count) {
    while (slots_.size() > count) {
      Destroy(slots_.back());
      slots_.pop_back();
    }
  }

  /// Drop all allocations after GPU completion. Keep cumulative measurements.
  void Release() {
    Trim(0);
    backend_ = nullptr;
    extent_  = {};
  }

  /// Allocate on first write. A failed allocation leaves no binding and changes no counters.
  [[nodiscard]] auto Member(SceneWorkMember member) -> Image& {
    auto& slot = Lookup(member);
    if (slot.released) throw std::runtime_error("Scene work slot was released");
    if (!slot.image) {
      slot.image.emplace(backend_->CreateSceneWorkImage(extent_.width, extent_.height));
      ++allocation_count_;
      ++count_;
      current_bytes_ += slot.image->Bytes();
      peak_bytes_ = std::max(peak_bytes_, current_bytes_);
    }
    return *slot.image;
  }

  [[nodiscard]] auto Allocated() const -> bool { return backend_ != nullptr; }
  [[nodiscard]] auto MemberCount() const -> std::size_t { return count_; }
  [[nodiscard]] auto Extent() const -> ImageExtent { return extent_; }
  [[nodiscard]] auto Format() const -> TextureFormat { return TextureFormat::Rgba32f; }
  [[nodiscard]] auto CurrentBytes() const -> std::size_t { return current_bytes_; }
  [[nodiscard]] auto PeakBytes() const -> std::size_t { return peak_bytes_; }
  [[nodiscard]] auto AllocationCount() const -> std::uint64_t { return allocation_count_; }

 private:
  struct Slot {
    std::optional<Image> image;
    bool                 released = false;
  };

  auto Lookup(SceneWorkMember member) -> Slot& {
    if (!backend_) throw std::runtime_error("Missing scene work extent");
    const auto i = static_cast<std::size_t>(member);
    if (i >= slots_.max_size()) throw std::out_of_range("Invalid scene work index");
    if (i >= slots_.size()) slots_.resize(i + 1);
    return slots_[i];
  }

  void Destroy(Slot& slot) {
    if (!slot.image) return;
    current_bytes_ -= slot.image->Bytes();
    --count_;
    slot.image.reset();
  }

  std::deque<Slot> slots_;
  Backend*         backend_ = nullptr;
  ImageExtent      extent_{};
  std::size_t      count_            = 0;
  std::size_t      current_bytes_    = 0;
  std::size_t      peak_bytes_       = 0;
  std::uint64_t    allocation_count_ = 0;
};

}  // namespace altraw
