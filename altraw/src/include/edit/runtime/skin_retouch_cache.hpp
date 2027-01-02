//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <array>
#include <cstdint>

#include "edit/graph/graph_ids.hpp"

namespace altraw {

// The full edit grid and the two viewports can have different pixels at the same time.
// The image cache already separates the viewports by presentation target.
inline constexpr std::array<const char*, 3> kSkinViewPorts{"skin.low", "skin.broad",
                                                           "skin.adjusted"};
inline constexpr std::array<const char*, 3> kSkinGridPorts{"skin.grid.low", "skin.grid.broad",
                                                           "skin.grid.adjusted"};

enum class SkinReuse { None, Build, Apply, Read };

struct SkinCache {
  SkinReuse          action     = SkinReuse::None;
  bool               grid       = false;
  std::uint64_t      filter_key = 0;

  [[nodiscard]] auto Id(const NodeId& owner, unsigned index) const -> GraphValueId {
    return {owner, PortId{(grid ? kSkinGridPorts : kSkinViewPorts).at(index)}};
  }
};

}  // namespace altraw
