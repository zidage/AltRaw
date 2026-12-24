//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "edit/mask/ai_mask_asset_references.hpp"

#include <stdexcept>
#include <string>
#include <vector>

#include "edit/mask/mask_model.hpp"

namespace altraw {

void CollectAiMaskAssetKeys(const nlohmann::json& value, std::set<MaskAssetKey>& keys) {
  MaskReferences references;
  references.Collect(value);
  keys.insert(references.ai.begin(), references.ai.end());
}

void MaskReferences::Collect(const nlohmann::json& value) {
  // Explicit stack: history batches nest documents several levels deep, and a deep JSON value
  // must not overflow the call stack.
  std::vector<const nlohmann::json*> pending{&value};
  while (!pending.empty()) {
    const auto* current = pending.back();
    pending.pop_back();
    if (current->is_object()) {
      const auto kind = current->find("kind");
      if (kind != current->end() && *kind == "ai_segmentation") {
        const auto key = current->find("asset_key");
        if (key == current->end() || !key->is_string() ||
            key->get_ref<const std::string&>().empty())
          throw std::runtime_error("Missing AI mask asset key");
        ai.emplace(key->get<std::string>());
      } else if (kind != current->end() && *kind == "brush") {
#ifdef ALCEDO_ENABLE_BRUSH_MASK
        brush.insert(std::get<BrushMaskSource>(MaskSourceFromJson(*current)).state_key);
#else
        throw std::runtime_error("Brush mask requires Brush support");
#endif
      }
    }
    if (current->is_structured()) {
      for (const auto& child : *current) {
        if (child.is_structured()) {
          pending.push_back(&child);
        }
      }
    }
  }
}

}  // namespace altraw
