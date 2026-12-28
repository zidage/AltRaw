//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>

namespace altraw {

/// Index into the workspace pool. The named indices are convenient for isolated pass callers.
enum class SceneWorkMember : std::size_t { Member0 = 0, Member1 = 1 };

}  // namespace altraw
