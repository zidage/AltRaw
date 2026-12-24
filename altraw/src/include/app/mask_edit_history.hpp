//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <span>
#include <utility>
#include <vector>

namespace altraw {

/// Local history for one mask tool on its owner thread. The first state is the undo limit.
/// The tool supplies either a recipe or the reversible edit that led to each state.
template <class State>
class MaskEditHistory {
 public:
  explicit MaskEditHistory(State initial = {}) { states_.push_back(std::move(initial)); }

  auto Current() const -> const State& { return states_[current_]; }
  auto StateCount() const -> std::size_t { return states_.size(); }
  auto CanUndo() const -> bool { return current_ != 0; }
  auto CanRedo() const -> bool { return current_ + 1 < states_.size(); }
  /// Applied steps exclude the initial state and the redo branch.
  auto Applied() const -> std::span<const State> { return {states_.data() + 1, current_}; }

  /// Record a successful edit. Failed and unchanged inputs never call Push.
  void Push(State next) {
    states_.resize(current_ + 1);
    states_.push_back(std::move(next));
    ++current_;
  }

  /// Restore the transition before moving the cursor. On error the tool can retry the step.
  template <class Restore>
  auto Step(bool undo, Restore restore) -> bool {
    if (undo ? !CanUndo() : !CanRedo()) return false;
    const auto next = undo ? current_ - 1 : current_ + 1;
    restore(Current(), states_[next]);
    current_ = next;
    return true;
  }

 private:
  std::vector<State> states_;
  std::size_t        current_ = 0;
};
}  // namespace altraw
