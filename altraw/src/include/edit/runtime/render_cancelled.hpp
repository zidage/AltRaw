//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <stdexcept>

namespace altraw {

/// The request callback stopped execution. Preserve this outcome through the scheduler promise
/// so a concurrent cancellation cannot hide an unrelated render exception.
class RenderCancelled final : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

}  // namespace altraw
