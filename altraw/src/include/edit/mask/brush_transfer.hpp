//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <map>
#include <memory>
#include <set>
#include <string>

#include "edit/mask/brush_state.hpp"

namespace altraw {
/// A copy must survive project closure. Package owners share these immutable records until
/// the last paste or preview ends. Only the selected roots and their dependencies travel.
struct BrushTransfer {
  static constexpr std::size_t                             kMaxBytes   = 256 * 1024 * 1024;
  static constexpr std::size_t                             kMaxRecords = 262144;
  std::map<std::string, BrushBytes>                        objects;
  std::map<MaskAssetKey, std::shared_ptr<const MaskAsset>> tiles;

  /// Reject missing, corrupt, oversized or unrelated objects before any destination write.
  void Validate(const std::set<std::string>& states) const;
};
}  // namespace altraw
