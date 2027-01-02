//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <set>
#include <utility>

namespace altraw {

/// A Mixer stays in the same position relative to all other retained nodes.
/// Count only actual insertions and removals, in both directions of history replay.
template <class Removed, class Inserted, class RemovedId, class InsertedId>
auto RetainsMixerPosition(std::size_t before, std::size_t after, const Removed& removed,
                          const Inserted& inserted, RemovedId old_id, InsertedId new_id) -> bool {
  // Remove the entries absent on the other side before comparing positions.
  const auto rank = [](auto pos, const auto& from, const auto& to, auto read, auto other) {
    using Id = typename decltype(other(*to.begin()))::second_type;
    std::set<Id> present;
    for (const auto& item : to) present.insert(other(item).second);
    auto retained = pos;
    for (const auto& item : from) {
      const auto [index, id] = read(item);
      if (index < pos && !present.contains(id)) --retained;
    }
    return retained;
  };
  return rank(before, removed, inserted, old_id, new_id) ==
         rank(after, inserted, removed, new_id, old_id);
}

}  // namespace altraw
