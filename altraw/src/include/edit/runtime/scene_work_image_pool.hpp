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
#include <vector>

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

  /// Read retained capacity without allocating a slot or changing its extent.
  [[nodiscard]] auto Capacity(SceneWorkMember member) const -> std::size_t {
    const auto i = static_cast<std::size_t>(member);
    return i < slots_.size() && slots_[i].image ? slots_[i].image->Bytes() : 0;
  }

  /// After device completion, retire every member without a current or later reader.
  void ReleaseExcept(const std::vector<bool>& live) {
    for (std::size_t i = 0; i < slots_.size(); ++i)
      if (i >= live.size() || !live[i]) ReleaseMember(SceneWorkMember{i});
  }

  /// Permit a new first write to this member only. Allocation stays lazy.
  void PrepareWrite(SceneWorkMember member) { Lookup(member).released = false; }

  /// Drop a completed buffer. Reads fail until PrepareWrite or a new frame.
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

  /// Look up an existing producer. A missing read must never create empty storage.
  [[nodiscard]] auto Resident(SceneWorkMember member) -> Image& {
    auto& slot = Lookup(member);
    if (!slot.image) throw std::runtime_error("Missing scene buffer for download");
    return *slot.image;
  }

  /// Publish the new address only after the upload completes. A failed upload retires
  /// the temporary through the backend without making the member readable.
  template <class Upload>
  void Restore(SceneWorkMember member, Upload upload) {
    auto& slot = Lookup(member);
    if (!slot.released || slot.image) throw std::runtime_error("Expected a released scene slot");
    auto image = backend_->CreateSceneWorkImage(extent_.width, extent_.height);
    upload(image);
    Install(slot, std::move(image));
  }

  /// Allocate on first write. A failed allocation leaves no binding and changes no counters.
  [[nodiscard]] auto Member(SceneWorkMember member) -> Image& {
    auto& slot = Lookup(member);
    if (slot.released) throw std::runtime_error("Scene work slot was released");
    if (!slot.image) Install(slot, backend_->CreateSceneWorkImage(extent_.width, extent_.height));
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

  void Install(Slot& slot, Image&& image) {
    slot.image.emplace(std::move(image));
    slot.released = false;
    ++allocation_count_;
    ++count_;
    current_bytes_ += slot.image->Bytes();
    peak_bytes_ = std::max(peak_bytes_, current_bytes_);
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
