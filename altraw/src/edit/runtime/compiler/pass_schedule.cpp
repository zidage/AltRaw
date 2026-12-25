//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <compare>
#include <cstddef>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "work_planning.hpp"

namespace altraw::compiler {
namespace {

/// The output port uniquely identifies a definition, independent of the pass array.
auto StableKey(const GpuPassDesc& pass) {
  return std::tuple{pass.owner.Value(), pass.outputs.front().value.output_port.Value(),
                    pass.instance.ordinal};
}

/// Additional bytes while executing, then the change after the last reads.
struct Cost {
  bool        unknown                        = false;
  std::size_t additional                     = 0;
  std::size_t produced                       = 0;
  std::size_t released                       = 0;
  auto        operator<=>(const Cost&) const = default;
};

/// Keep unknown-scratch steps in a separate comparison class. Compare their materialized
/// demand independently of the maximum for steps with known scratch.
struct Peaks {
  std::size_t unknown_live                    = 0;
  std::size_t known_active                    = 0;
  auto        operator<=>(const Peaks&) const = default;
};

/// Track one remaining count per distinct reader for storage, one per port for readiness.
/// XOR identifies the sole remaining reader without rescanning all consumers of a fan-out.
class Pressure {
 public:
  Pressure(const ExecutionPlan& plan, const BoundWork& bound)
      : bound_(bound),
        live_(bound.work.lease_bytes),
        costs_(bound.work.steps.size()),
        remaining_(bound.uses.size()) {
    for (std::size_t i = 0; i < costs_.size(); ++i) {
      const auto& step    = bound.work.steps[i];
      auto&       cost    = costs_[i];
      const auto  scratch = plan.passes[step.pass].scratch_bytes;
      cost.unknown        = !scratch;
      if (scratch) cost.additional = *scratch;
      for (auto write : step.writes) {
        const auto& value = bound.work.values[write];
        cost.additional   = AddBytes(cost.additional, value.bytes);
        if (value.retained || !bound.uses[write].readers.empty())
          cost.produced = AddBytes(cost.produced, value.bytes);
      }
    }
    for (std::size_t v = 0; v < bound.uses.size(); ++v) {
      auto&       uses  = remaining_[v];
      const auto& value = bound.work.values[v];
      if (value.retained || value.leased) continue;
      // BindInputs appends all ports of a step together.
      for (auto reader : bound.uses[v].readers) {
        if (uses.previous == reader) continue;
        uses.previous = reader;
        ++uses.count;
        uses.reader ^= reader;
      }
      uses.previous.reset();
      if (uses.count == 1) LastUse(v, uses.reader);
    }
  }

  auto At(std::size_t index) const -> const Cost& { return costs_[index]; }
  auto Demand() const -> Peaks { return peaks_; }

  /// Include all dying inputs until this operation has read them.
  auto Rank(const Cost& cost) const {
    const auto peak = cost.unknown ? peaks_.unknown_live : peaks_.known_active;
    return std::tuple{cost.unknown, std::max(peak, AddBytes(live_, cost.additional)),
                      AddBytes(live_ - cost.released, cost.produced), cost.released == 0};
  }

  /// Update only readers whose cost changed when this pass consumed its inputs.
  template <class Update>
  void Consume(std::size_t index, Update update) {
    const auto& cost                                      = costs_[index];
    const auto [unknown, peak, after, starts]             = Rank(cost);
    (unknown ? peaks_.unknown_live : peaks_.known_active) = peak;
    live_                                                 = after;
    for (auto read : bound_.work.steps[index].reads) {
      auto& uses = remaining_[read.value];
      if (!uses.count || uses.previous == index) continue;
      uses.previous = index;
      uses.reader ^= index;
      if (--uses.count == 1) {
        const auto old = costs_[uses.reader];
        LastUse(read.value, uses.reader);
        update(uses.reader, old);
      }
    }
  }

 private:
  struct Readers {
    std::size_t                count  = 0;
    std::size_t                reader = 0;
    std::optional<std::size_t> previous;
  };

  /// In-place writes replace exactly one compatible last-use input.
  void LastUse(std::size_t value, std::size_t reader) {
    auto&      cost  = costs_[reader];
    const auto bytes = bound_.work.values[value].bytes;
    cost.released    = AddBytes(cost.released, bytes);
    if (bound_.work.steps[reader].replaceable == value) cost.additional -= bytes;
  }

  const BoundWork&     bound_;
  std::size_t          live_;
  Peaks                peaks_;
  std::vector<Cost>    costs_;
  std::vector<Readers> remaining_;
};

struct Candidate {
  std::vector<std::size_t> order;
  Peaks                    peak;
  bool                     choice = false;
};

/// Bucket identical costs so wide equal-size splits need one comparison per cost class.
/// Reconsider a queued reader only when one of its inputs becomes a last use.
auto ReadyOrder(const ExecutionPlan& plan, const BoundWork& bound) -> Candidate {
  const auto& steps = bound.work.steps;
  Pressure    pressure(plan, bound);
  const auto  stable = [&](std::size_t a, std::size_t b) {
    return StableKey(plan.passes[steps[a].pass]) < StableKey(plan.passes[steps[b].pass]);
  };
  std::map<Cost, std::set<std::size_t, decltype(stable)>> ready;
  std::vector<std::size_t>                                pending(steps.size());
  const auto                                              insert = [&](std::size_t i) {
    ready.try_emplace(pressure.At(i), stable).first->second.insert(i);
  };
  const auto remove = [&](std::size_t i, const Cost& cost) {
    auto it = ready.find(cost);
    it->second.erase(i);
    if (it->second.empty()) ready.erase(it);
  };
  for (std::size_t i = 0; i < steps.size(); ++i) {
    for (auto read : steps[i].reads)
      if (bound.uses[read.value].writer) ++pending[i];
    if (!pending[i]) insert(i);
  }
  Candidate result;
  result.order.reserve(steps.size());
  while (!ready.empty()) {
    result.choice |= ready.size() > 1 || ready.begin()->second.size() > 1;
    auto best = ready.begin();
    for (auto it = std::next(best); it != ready.end(); ++it) {
      const auto rank    = pressure.Rank(it->first);
      const auto current = pressure.Rank(best->first);
      // Costs sort by scratch availability and additional bytes. Later peaks cannot decrease.
      if (it->first.unknown != best->first.unknown || std::get<1>(rank) > std::get<1>(current))
        break;
      if (rank < current || (rank == current && stable(*it->second.begin(), *best->second.begin())))
        best = it;
    }
    const auto next = *best->second.begin();
    remove(next, best->first);
    result.order.push_back(next);
    pressure.Consume(next, [&](std::size_t reader, const Cost& old) {
      if (pending[reader]) return;
      remove(reader, old);
      insert(reader);
    });
    for (auto write : steps[next].writes)
      for (auto reader : bound.uses[write].readers)
        if (--pending[reader] == 0) insert(reader);
  }
  if (result.order.size() != steps.size()) {
    for (std::size_t i = 0; i < steps.size(); ++i) {
      if (!pending[i]) continue;
      for (auto input : steps[i].reads) {
        const auto writer = bound.uses[input.value].writer;
        if (writer && pending[*writer]) {
          const auto& pass = plan.passes[steps[i].pass];
          throw std::runtime_error("Blocked work input " + std::string{pass.owner.Value()} + "." +
                                   std::string{pass.inputs[input.input].port.Value()});
        }
      }
    }
    throw std::runtime_error("Incomplete work schedule");
  }
  result.peak = pressure.Demand();
  return result;
}

/// Sethi-Ullman ordering for independent inputs. Stop each estimate at shared definitions.
/// A single iterative postorder then visits all dependencies, including shared producers once.
auto TreeOrder(const ExecutionPlan& plan, const BoundWork& bound, const Candidate& ready)
    -> Candidate {
  const auto& steps = bound.work.steps;
  struct Subtree {
    std::vector<std::size_t> inputs;
    std::size_t              users    = 0;
    std::size_t              peak     = 0;
    std::size_t              retained = 0;
    bool                     unknown  = false;
  };
  std::vector<Subtree>     trees(steps.size());
  std::vector<std::size_t> roots;
  for (auto i : ready.order) {
    for (auto read : steps[i].reads) {
      const auto writer = bound.uses[read.value].writer;
      if (!writer) continue;
      trees[i].inputs.push_back(*writer);
      ++trees[*writer].users;
    }
  }
  const auto priority = [&](std::size_t i) {
    const auto& tree = trees[i];
    return std::pair{tree.unknown, tree.peak - tree.retained};
  };
  const auto prefer = [&](std::size_t a, std::size_t b) {
    if (priority(a) != priority(b)) return priority(a) > priority(b);
    return StableKey(plan.passes[steps[a].pass]) < StableKey(plan.passes[steps[b].pass]);
  };
  for (auto i : ready.order) {
    auto& tree = trees[i];
    if (!tree.users) roots.push_back(i);
    std::ranges::sort(tree.inputs, prefer);
    std::size_t held = 0;
    for (auto child : tree.inputs) {
      const auto& input = trees[child];
      if (input.users != 1) continue;
      tree.unknown |= input.unknown;
      tree.peak = std::max(tree.peak, AddBytes(held, input.peak));
      held      = AddBytes(held, input.retained);
    }
    for (auto write : steps[i].writes)
      tree.retained = AddBytes(tree.retained, bound.work.values[write].bytes);
    auto       demand  = AddBytes(held, tree.retained);
    const auto scratch = plan.passes[steps[i].pass].scratch_bytes;
    if (scratch)
      demand = AddBytes(demand, *scratch);
    else
      tree.unknown = true;
    tree.peak = std::max(tree.peak, demand);
  }
  std::ranges::sort(roots, prefer);
  Candidate result;
  result.order.reserve(steps.size());
  Pressure                                         pressure(plan, bound);
  std::vector<bool>                                visited(steps.size());
  std::vector<std::pair<std::size_t, std::size_t>> stack;
  for (auto root : roots) {
    stack.emplace_back(root, 0);
    while (!stack.empty()) {
      auto& [index, next] = stack.back();
      const auto& inputs  = trees[index].inputs;
      if (next < inputs.size()) {
        const auto child = inputs[next++];
        if (!visited[child]) stack.emplace_back(child, 0);
        continue;
      }
      visited[index] = true;
      result.order.push_back(index);
      pressure.Consume(index, [](auto, const auto&) {});
      stack.pop_back();
    }
  }
  result.peak = pressure.Demand();
  return result;
}
}  // namespace

auto SchedulePasses(const ExecutionPlan& plan, const BoundWork& bound) -> std::vector<std::size_t> {
  auto best = ReadyOrder(plan, bound);
  if (best.choice) {
    auto tree = TreeOrder(plan, bound, best);
    if (tree.peak < best.peak) best = std::move(tree);
  }
  for (auto& index : best.order) index = bound.work.steps[index].pass;
  return std::move(best.order);
}
}  // namespace altraw::compiler
