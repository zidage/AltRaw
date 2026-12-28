//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <stdexcept>
#include <vector>

#include "edit/graph/color_grade_node_model.hpp"
#include "edit/mask/mask_expression.hpp"
#include "edit/runtime/compiled_mask_stack.hpp"

namespace altraw {
/// A postorder expression. Index zero denotes absence, including disabled groups.
template <class Scratch>
struct MaskComposition {
  struct Operand {
    MaskOp              op     = MaskOp::Leaf;
    const GraphValueId* source = nullptr;
    std::size_t         left   = 0;
    std::size_t         right  = 0;
    bool                needed = false;
    Scratch             scratch{};
  };
  std::vector<Operand> nodes = std::vector<Operand>(1);
  std::size_t          root = 0, selected = 0, previous = 0;
  MaskOp               operation    = MaskOp::Leaf;
  bool                 has_previous = false;
};

/// Resolve disabled operands and the two additional readers of a relation display.
/// Source pointers borrow the compiled stack for the duration of recording or inspection.
template <class Scratch>
auto PlanMaskComposition(const CompiledMaskStack& stack, const ColorGradeNodeModel& grade,
                         const MaskId* relation, bool cached) -> MaskComposition<Scratch> {
  MaskComposition<Scratch> plan;
  auto&                    nodes    = plan.nodes;
  auto&                    selected = plan.selected;
  auto&                    previous = plan.previous;
  std::vector<std::size_t> operands;
  // Track the selected subtree by stack depth, even when a disabled sibling disappears.
  std::size_t              depth = 0;
  bool                     local = false;
  for (const auto& term : grade.Expression()) {
    if (term.op == MaskOp::Leaf) {
      const auto* source = stack.FindSource(term.mask);
      if (!source) throw std::runtime_error("Missing compiled mask operand");
      if (!grade.FindMask(term.mask)->enabled) {
        operands.push_back(0);
        continue;
      }
      operands.push_back(nodes.size());
      nodes.emplace_back().source = &source->effective_output;
      if (relation && term.mask == *relation) {
        selected = operands.back();
        depth    = operands.size();
        local    = true;
      }
      continue;
    }
    if (term.op == MaskOp::Group) {
      if (!term.enabled) {
        operands.back() = 0;
        if (depth == operands.size()) selected = previous = depth = 0;
      }
      continue;
    }
    std::size_t right = 0;
    if (term.op != MaskOp::Complement) {
      right = operands.back();
      if (depth == operands.size()) {
        --depth;
        if (local) {
          plan.operation    = term.op;
          plan.has_previous = operands[depth - 1] != 0;
          if (term.op != MaskOp::Add) previous = operands[depth - 1];
        }
        local = false;
      } else if (depth + 1 == operands.size()) {
        local = false;
      }
      operands.pop_back();
      if (!right) continue;
      if (!operands.back()) {
        if (term.op != MaskOp::Subtract) operands.back() = right;
        continue;
      }
    }
    if (!operands.back()) continue;
    auto& node      = nodes.emplace_back();
    node.op         = term.op;
    node.left       = operands.back();
    node.right      = right;
    operands.back() = nodes.size() - 1;
    if (local && depth == operands.size() && term.op == MaskOp::Complement) {
      selected = operands.back();
    }
  }
  const auto root = plan.root = operands.back();
  nodes[root].needed          = !cached;
  if (selected && selected != root) nodes[selected].needed = true;
  if (previous && previous != root) nodes[previous].needed = true;
  for (auto i = nodes.size() - 1; i > 0; --i) {
    if (nodes[i].needed) {
      nodes[nodes[i].left].needed  = true;
      nodes[nodes[i].right].needed = true;
    }
  }
  return plan;
}
}  // namespace altraw
