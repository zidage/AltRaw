//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "edit/mask/mask_model.hpp"
#include "json.hpp"

namespace altraw {

/// Operation codes 1 to 5 also select the formula in mask_compose_r8.
enum class MaskOp : std::uint8_t {
  Leaf       = 0,
  Add        = 1,
  Intersect  = 2,
  Subtract   = 3,
  Xor        = 4,
  Complement = 5,
  Group      = 6
};

/// Only Leaf has an ID. Only Group can be disabled.
struct MaskTerm {
  MaskOp op;
  MaskId mask{};
  bool   enabled                                   = true;
  auto   operator==(const MaskTerm&) const -> bool = default;
};

/// Postfix order. Empty denotes the implicit union in display order.
using MaskExpression = std::vector<MaskTerm>;

/// One subtree of the current expression. A command owns its expected terms until session dispatch.
struct MaskExpressionEdit {
  std::size_t    first = 0;
  MaskExpression expected;
  MaskExpression replacement;
};

/// Throw before publication on malformed operations, arity or duplicate IDs.
void ValidateMaskExpression(const MaskExpression& expression);
/// Also require an explicit expression to reference each member once.
void ValidateMaskExpression(const MaskExpression& expression, MaskListView masks);
/// Return the edited sequence. Reject a stale span or ungrouping a disabled group.
auto ReplaceMaskSpan(const MaskExpression& expression, MaskListView masks,
                     const MaskExpressionEdit& edit) -> MaskExpression;
/// Union a new member with an explicit root. Implicit lists stay implicit.
auto AppendMaskOperand(const MaskExpression& expression, const MaskId& id) -> MaskExpression;
/// Drop empty ancestors. Only an explicit whole-subtraction replacement may promote its right side.
auto RemoveMaskOperand(const MaskExpression& expression, const MaskId& id,
                       const MaskExpressionEdit& replacement = {}) -> MaskExpression;

/// Encode a history side. Null denotes implicit Add.
auto MaskExpressionToJson(const MaskExpression& expression) -> nlohmann::json;
/// Decode a history side. Reject malformed or empty explicit sequences.
auto MaskExpressionFromJson(const nlohmann::json& json) -> MaskExpression;
/// Shared document and transfer format. Implicit Add with Include keeps its original array.
auto GradeMasksToJson(MaskListView masks, const MaskExpression& expression) -> nlohmann::json;
/// Read the original array or a strict object with items and an optional expression into new
/// storage.
auto GradeMasksFromJson(const nlohmann::json& json, MaskExpression& expression)
    -> std::vector<MaskModel>;

}  // namespace altraw
