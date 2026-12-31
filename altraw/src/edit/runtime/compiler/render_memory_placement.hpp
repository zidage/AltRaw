//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <algorithm>
#include <array>
#include <limits>
#include <stdexcept>

#include "edit/runtime/render_memory_plan.hpp"

namespace altraw::placement {
using Id    = std::size_t;
using Bytes = std::uint64_t;
using enum InputAction;
using enum RenderMove;
using enum RenderPlacement;

inline auto Sum(Bytes a, Bytes b) -> Bytes {
  if (b > (std::numeric_limits<Bytes>::max)() - a)
    throw std::overflow_error("Placement byte overflow");
  return a + b;
}
inline auto Excess(Bytes used, Bytes limit) -> Bytes { return used - std::min(used, limit); }

struct Use {
  std::array<Bytes, VK_MAX_MEMORY_HEAPS> heaps{};
  Bytes device = 0, additional = 0, host = 0, swap = 0, staging = 0;
  void  Apply(const Use& delta, bool add);
};

/// One interval between indivisible operations. End is the first operation that needs
/// the original contents or that reuses the vacant slot.
struct Gap {
  Id                begin, end, range;
  std::optional<Id> value;
  bool              idle;
};

struct RangeCost {
  RenderBacking backing;
  Use           resident, copy, staging;

  /// A returned suballocation need not return the enclosing heap block.
  void          ReleaseFrom(Use& held) const {
    if (!backing.retain_block)
      held.Apply(resident, false);
    else
      held.Apply(Use{.device = resident.device, .staging = resident.staging}, false);
  }
};

struct Point {
  Use             held;
  Id              stage    = 0;
  bool            boundary = false;
  std::vector<Id> start, finish;
};

struct Failure {
  RenderPlacement  status  = Fits;
  Bytes            deficit = 0;
  std::string_view reason, holder;
  explicit         operator bool() const { return status != Fits; }
};

/// Fixed order and allocator choices shared by the search and the independent event replay.
struct Schedule {
  const RenderMemoryRequest&      request;
  RenderMemoryPlan&               result;
  std::vector<Point>              points;
  std::vector<RangeCost>          costs;
  std::vector<Gap>                gaps;
  std::vector<RenderMemoryAction> trim;
  bool                            ignore_pending = false;

  void                            Build();
  auto                            Check(const Use& use) const -> Failure;
  void                            Fail(Id event, Failure failure, std::optional<Id> range = {});
  auto Replay(std::span<const RenderMemoryAction> actions, bool relaxed = false, bool trial = false)
      -> bool;
  /// Remove unnecessary idle returns only after replay verifies the remaining moves.
  void ReplayRequiredMoves(std::span<const RenderMemoryAction> actions, bool relaxed = false);
  void Solve();
};

inline void Peak(RenderMemoryPeak& peak, Bytes bytes, Id event) {
  if (bytes > peak.bytes) peak = {bytes, event};
}

}  // namespace altraw::placement
