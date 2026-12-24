//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "edit/mask/mask_expression.hpp"

#include <algorithm>
#include <array>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace altraw {
namespace {
constexpr std::array<std::string_view, 7> kNames{"",    "add",        "intersect", "subtract",
                                                 "xor", "complement", ""};

auto IsBinary(MaskOp op) -> bool { return op >= MaskOp::Add && op <= MaskOp::Xor; }

auto CheckTerms(const MaskExpression& expression) -> std::set<std::string_view> {
  std::set<std::string_view> ids;
  std::size_t                depth = 0;
  for (const auto& term : expression) {
    if (term.op > MaskOp::Group || (!term.enabled && term.op != MaskOp::Group) ||
        (term.op == MaskOp::Leaf) == term.mask.Empty()) {
      throw std::runtime_error("Invalid mask operation or operand");
    }
    if (term.op == MaskOp::Leaf) {
      if (!ids.insert(term.mask.Value()).second) throw std::runtime_error("Duplicate mask operand");
      ++depth;
    } else {
      if (depth < (IsBinary(term.op) ? 2u : 1u)) throw std::runtime_error("Missing mask operand");
      if (IsBinary(term.op)) --depth;
    }
  }
  if (!expression.empty() && depth != 1) throw std::runtime_error("Extra mask operands");
  return ids;
}

/// A disabled wrapper may move or be enabled, but must still enclose the same leaves.
/// Number the original leaves once. A span covers exactly its original set when its
/// first and last positions and its length agree, even after a reorder.
void CheckDisabledGroups(const MaskExpression& before, const MaskExpression& after) {
  if (std::none_of(before.begin(), before.end(), [](const auto& term) { return !term.enabled; }))
    return;
  std::map<MaskId, std::size_t> positions;
  for (const auto& term : before) {
    if (term.op == MaskOp::Leaf) positions.emplace(term.mask, positions.size());
  }
  using Span = std::array<std::size_t, 3>;
  std::multiset<Span> required;
  const auto          visit = [&](const MaskExpression& terms, bool original) {
    std::vector<Span> stack;
    for (const auto& term : terms) {
      if (term.op == MaskOp::Leaf) {
        const auto index = positions.at(term.mask);
        stack.push_back({index, index, 1});
      } else if (IsBinary(term.op)) {
        const auto right = stack.back();
        stack.pop_back();
        auto& left = stack.back();
        left = {std::min(left[0], right[0]), std::max(left[1], right[1]), left[2] + right[2]};
      } else if (term.op == MaskOp::Group) {
        if (original) {
          if (!term.enabled) required.insert(stack.back());
        } else if (const auto it = required.find(stack.back()); it != required.end()) {
          required.erase(it);
        }
      }
    }
  };
  visit(before, true);
  visit(after, false);
  if (!required.empty()) throw std::runtime_error("Enable a disabled mask group before ungrouping");
}

auto ParseTerm(const nlohmann::json& value) -> MaskTerm {
  if (value.is_string()) {
    for (std::size_t i = 1; i <= static_cast<std::size_t>(MaskOp::Complement); ++i) {
      if (value.get_ref<const std::string&>() == kNames[i]) return {static_cast<MaskOp>(i)};
    }
  } else if (value.is_object() && value.size() == 1) {
    if (value.contains("mask") && value.at("mask").is_string()) {
      return {MaskOp::Leaf, MaskId{value.at("mask").get<std::string>()}};
    }
    if (value.contains("group")) {
      const auto& group = value.at("group");
      if (group.size() == 1 && group.contains("enabled") && group.at("enabled").is_boolean()) {
        return {MaskOp::Group, {}, group.at("enabled").get<bool>()};
      }
    }
  }
  throw std::runtime_error("Malformed mask expression term");
}

}  // namespace

void ValidateMaskExpression(const MaskExpression& expression) { (void)CheckTerms(expression); }

void ValidateMaskExpression(const MaskExpression& expression, MaskListView masks) {
  if (expression.empty()) return;
  auto ids = CheckTerms(expression);
  for (const auto& mask : masks) {
    if (!ids.erase(mask.id.Value())) throw std::runtime_error("Missing grade mask operand");
  }
  if (!ids.empty())
    throw std::runtime_error("Operand outside the grade: " + std::string{*ids.begin()});
}

auto ReplaceMaskSpan(const MaskExpression& expression, MaskListView masks,
                     const MaskExpressionEdit& edit) -> MaskExpression {
  MaskExpression implicit;
  if (expression.empty()) {
    for (const auto& mask : masks) {
      implicit.push_back({MaskOp::Leaf, mask.id});
      if (implicit.size() > 1) implicit.push_back({MaskOp::Add});
    }
  }
  const auto& terms = expression.empty() ? implicit : expression;
  const auto  count = edit.expected.size();
  if (count == 0 || edit.first > terms.size() || count > terms.size() - edit.first ||
      !std::equal(edit.expected.begin(), edit.expected.end(), terms.begin() + edit.first)) {
    throw std::runtime_error("Mask expression span does not match");
  }
  const auto expected_ids = CheckTerms(edit.expected);
  if (edit.replacement.empty()) {
    if (count != terms.size()) throw std::runtime_error("Only the root can reset to implicit Add");
    CheckDisabledGroups(edit.expected, edit.replacement);
    return {};
  }
  if (expected_ids != CheckTerms(edit.replacement)) {
    throw std::runtime_error("Mask edit changed subtree membership");
  }
  if (edit.expected == edit.replacement) return expression;
  CheckDisabledGroups(edit.expected, edit.replacement);
  const auto     start = terms.begin() + edit.first;
  MaskExpression result(terms.begin(), start);
  result.insert(result.end(), edit.replacement.begin(), edit.replacement.end());
  result.insert(result.end(), start + count, terms.end());
  return result;
}

auto AppendMaskOperand(const MaskExpression& expression, const MaskId& id) -> MaskExpression {
  if (expression.empty()) return {};
  auto result = expression;
  result.push_back({MaskOp::Leaf, id});
  result.push_back({MaskOp::Add});
  return result;
}

auto RemoveMaskOperand(const MaskExpression& expression, const MaskId& id,
                       const MaskExpressionEdit& replacement) -> MaskExpression {
  if (!replacement.expected.empty() || !replacement.replacement.empty() || replacement.first != 0) {
    const auto& expected = replacement.expected;
    if (expected.empty() || expected.back().op != MaskOp::Subtract ||
        replacement.first > expression.size() ||
        expected.size() > expression.size() - replacement.first ||
        !std::equal(expected.begin(), expected.end(), expression.begin() + replacement.first)) {
      throw std::runtime_error("Expected a complete subtraction at the removal span");
    }
    auto remaining = CheckTerms(expected);
    if (!remaining.erase(id.Value()) || remaining != CheckTerms(replacement.replacement)) {
      throw std::runtime_error("Subtraction replacement must keep all other operands");
    }
    CheckDisabledGroups(expected, replacement.replacement);
    const auto     first = expression.begin() + replacement.first;
    MaskExpression result(expression.begin(), first);
    result.insert(result.end(), replacement.replacement.begin(), replacement.replacement.end());
    result.insert(result.end(), first + expected.size(), expression.end());
    return result;
  }
  if (expression.empty()) return {};
  ValidateMaskExpression(expression);
  MaskExpression    result;
  std::vector<bool> present;
  bool              removed = false;
  for (const auto& term : expression) {
    if (term.op == MaskOp::Leaf) {
      present.push_back(term.mask != id);
      removed |= !present.back();
    } else if (IsBinary(term.op)) {
      const bool right = present.back();
      present.pop_back();
      if (!present.back() && right && term.op == MaskOp::Subtract) {
        throw std::runtime_error("Cannot remove the selection from a subtraction");
      }
      if (!present.back() || !right) {
        present.back() = present.back() || right;
        continue;
      }
    }
    if (present.back()) result.push_back(term);
  }
  if (!removed) throw std::runtime_error("Unknown mask operand");
  return result;
}

auto MaskExpressionToJson(const MaskExpression& expression) -> nlohmann::json {
  if (expression.empty()) return nullptr;
  auto out = nlohmann::json::array();
  for (const auto& term : expression) {
    if (term.op == MaskOp::Leaf)
      out.push_back({{"mask", std::string{term.mask.Value()}}});
    else if (term.op == MaskOp::Group)
      out.push_back({{"group", {{"enabled", term.enabled}}}});
    else
      out.push_back(std::string{kNames.at(static_cast<std::size_t>(term.op))});
  }
  return out;
}

auto MaskExpressionFromJson(const nlohmann::json& json) -> MaskExpression {
  if (json.is_null()) return {};
  if (!json.is_array() || json.empty())
    throw std::runtime_error("Expected a nonempty mask expression");
  MaskExpression result;
  for (const auto& value : json) result.push_back(ParseTerm(value));
  ValidateMaskExpression(result);
  return result;
}

auto GradeMasksToJson(MaskListView masks, const MaskExpression& expression) -> nlohmann::json {
  auto items = nlohmann::json::array();
  bool exclusion = false;
  for (const auto& mask : masks) {
    exclusion |= mask.range_mode != MaskRangeMode::Include;
    items.push_back(MaskModelToJson(mask));
  }
  if (expression.empty()) {
    if (!exclusion) return items;
    return {{"items", std::move(items)}};
  }
  return {{"items", std::move(items)}, {"expression", MaskExpressionToJson(expression)}};
}

auto GradeMasksFromJson(const nlohmann::json& json, MaskExpression& expression)
    -> std::vector<MaskModel> {
  const bool explicit_order = json.contains("expression");
  if (!json.is_array() &&
      !(json.size() == (explicit_order ? 2U : 1U) && json.contains("items") &&
        json.at("items").is_array() && (!explicit_order || json.at("expression").is_array()))) {
    throw std::runtime_error("Expected a masks array or items with an optional expression");
  }
  bool                   exclusion = false;
  const auto&            items = json.is_array() ? json : json.at("items");
  std::vector<MaskModel> masks;
  masks.reserve(items.size());
  for (const auto& item : items) {
    if (json.is_array() && item.contains("range_mode")) {
      throw std::runtime_error("Mask range_mode requires a masks object");
    }
    auto mask = MaskModelFromJson(item);
    exclusion |= mask.range_mode != MaskRangeMode::Include;
    if (json.is_object()) {
      const auto fields = MaskModelToJson(mask);
      for (const auto& [key, value] : fields.items()) {
        if (!item.contains(key)) throw std::runtime_error("Missing explicit mask field: " + key);
      }
      if (fields.size() != item.size()) throw std::runtime_error("Unsupported explicit mask field");
    }
    masks.push_back(std::move(mask));
  }
  if (json.is_object() && !explicit_order && !exclusion) {
    throw std::runtime_error("Implicit Add with Include requires a masks array");
  }
  expression = explicit_order ? MaskExpressionFromJson(json.at("expression")) : MaskExpression{};
  ValidateMaskExpression(expression, masks);
  return masks;
}
}  // namespace altraw
