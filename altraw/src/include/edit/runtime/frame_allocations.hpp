//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

namespace altraw {

/// Keep the selected allocation policy through readback and cleanup on the render thread.
/// The backend outlives this scope. Standalone executions use the scope of their own recording.
template <class Backend>
class FrameAllocations {
 public:
  FrameAllocations()                                           = default;
  FrameAllocations(const FrameAllocations&)                    = delete;
  auto operator=(const FrameAllocations&) -> FrameAllocations& = delete;

  /// Start independent creation after reservation, before the first encoder.
  void UseIndependent(Backend& backend) noexcept {
    if (backend_) return;
    backend_  = &backend;
    previous_ = backend.SetManagedAllocations(true);
  }

  ~FrameAllocations() {
    if constexpr (requires(Backend& b) { b.SetManagedAllocations(false); }) {
      if (backend_) backend_->SetManagedAllocations(previous_);
    }
  }

 private:
  Backend* backend_  = nullptr;
  bool     previous_ = false;
};

}  // namespace altraw
