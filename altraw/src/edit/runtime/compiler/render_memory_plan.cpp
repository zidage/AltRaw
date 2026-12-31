//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <compare>
#include <iterator>
#include <map>
#include <queue>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>

#include "render_memory_placement.hpp"

namespace altraw::placement {
namespace {
using enum InputStorage;

auto Resolve(const RenderMemoryRequest& request, const InputRange& r, bool existing) -> RangeCost {
  RangeCost  cost;
  const auto kind    = r.allocation.storage;
  const bool staging = kind == InputStorage::Upload || kind == InputStorage::Download;
  if (!r.allocation.bytes || !r.count || !r.requirements.alignment ||
      r.requirements.bytes < r.allocation.bytes || r.capacity / r.count < r.requirements.bytes)
    throw std::invalid_argument("Missing allocation size or alignment");
  if (kind == Host) {
    if (!existing) cost.resident.host = r.capacity;
    return cost;
  }
  if (!request.resolve || (kind != Provider && !r.requirements.memory_types))
    throw std::invalid_argument("Missing allocator requirements");
  auto& b         = cost.backing;
  b               = request.resolve(r);
  const auto heap = [&](std::uint32_t index) -> const vulkan::RenderMemoryUsage& {
    if (index >= request.heaps.size() || index >= VK_MAX_MEMORY_HEAPS ||
        !request.heaps[index].headroom)
      throw std::invalid_argument("Missing heap headroom");
    return request.heaps[index];
  };
  if (!b.heap) throw std::invalid_argument("Missing allocation heap");
  const auto& limits = heap(*b.heap);
  if (existing) {
    b.growth     = 0;
    b.releasable = false;
  } else if (!b.growth || (*b.growth && *b.growth < r.capacity))
    throw std::invalid_argument("Insufficient backing bound");
  if (!*b.growth || b.retain_block) b.releasable = false;
  auto& u          = cost.resident;
  u.heaps[*b.heap] = *b.growth;
  if (staging || limits.unified || limits.heap.shares_ram) u.host = *b.growth;
  if (staging)
    u.staging = r.capacity;
  else {
    u.device     = r.capacity;
    u.additional = *b.growth;
  }
  if (!b.releasable || !b.copy || limits.unified || limits.heap.shares_ram ||
      (kind != Buffer && kind != R8) || r.count != 1) {
    b.copy.reset();
    return cost;
  }
  const auto& layout = *b.copy;
  if (layout.host_bytes < r.allocation.bytes) throw std::invalid_argument("Incomplete host copy");
  cost.copy.host = cost.copy.swap = layout.host_bytes;
  cost.staging.staging = cost.staging.host = cost.staging.swap = layout.staging;
  for (auto [index, part] :
       {std::pair{layout.host_heap, &cost.copy}, std::pair{layout.staging_heap, &cost.staging}}) {
    if (!index || !part->host) continue;
    heap(*index);
    part->heaps[*index] = part->host;
  }
  if (cost.copy.heaps[*b.heap] >= *b.growth) b.copy.reset();
  return cost;
}

struct Access {
  Id                after   = 0;
  Id                binding = 0;
  std::optional<Id> value;
  bool              movable = false, dead = false, idle = false;
};

/// Derive gaps from physical accesses. A read through any alias ends the same gap.
void FindGaps(Schedule& s) {
  const auto&         trace = s.request.trace;
  const auto          n     = trace.events.size();
  std::vector<Access> last(trace.ranges.size());
  auto                append = [&](Id range, Id end, bool idle) {
    const auto& prev = last[range];
    if (prev.after >= end || !s.costs[prev.binding].backing.releasable) return;
    // Only Advance at step entry can synchronize earlier readers. Encoder-owned
    // releases (including Film and Post) stay in the trace at their actual completion.
    if (!prev.value || !s.points[prev.after].boundary) return;
    if (idle && trace.ranges[prev.binding].allocation.storage != Buffer) return;
    if (end < n && trace.events[end].action == Reuse) {
      const auto& write = trace.events[end];
      if (!write.step) return;
      // A queue handoff to a different resource is not a write to the old scene slot.
      if (trace.mode == RenderAllocationMode::QueueReuse && write.range != prev.binding) return;
    }
    if (!idle && !s.costs[prev.binding].backing.copy) return;
    const auto index = s.gaps.size();
    s.gaps.push_back({prev.after, end, prev.binding, prev.value, idle});
    s.points[prev.after].start.push_back(index);
    s.points[end].finish.push_back(index);
  };
  for (Id first = 0, after = 0; first < n; first = after) {
    after = first + 1;
    while (after < n && !s.points[after].boundary) ++after;
    for (Id i = first; i < after; ++i) {
      s.result.event = i;
      const auto& e  = trace.events[i];
      if (!e.range) continue;
      const auto id   = *e.range;
      const auto root = trace.ranges[id].backing;
      auto&      prev = last[root];
      if (e.action == Reuse || e.action == Release || e.discardable) {
        // The pool can decide to keep a dead member much later than its final reader.
        // One return covers both intervals. Reacquire only at the next actual reuse.
        if (e.discardable) {
          if (!prev.dead) prev.after = after;
          prev.idle = true;
          continue;
        }
        if (prev.idle || (prev.movable && prev.dead)) append(root, i, true);
        prev         = {};
        prev.binding = id;
        continue;
      }
      if (e.action == Retain) continue;
      prev.binding = id;
      if (prev.idle) throw std::invalid_argument("Read of discarded backing");
      if (e.action == LastUse && prev.value && e.value && prev.value != e.value) continue;
      if (prev.movable && (e.action == Read || e.action == Alias)) append(root, first, false);
      if (e.movable) {
        prev.movable = true;
        prev.value   = e.value;
      }
      if (e.action == Write) prev.movable = false;
      prev.after = after;
      prev.dead  = e.action == LastUse;
    }
  }
  for (Id id = 0; id < last.size(); ++id)
    if (last[id].idle || (last[id].movable && last[id].dead)) append(id, n, true);
}
}  // namespace

void Schedule::Build() {
  const auto& t = request.trace;
  const auto  n = t.events.size();
  if (!n || request.heaps.empty())
    throw std::invalid_argument("Missing events or manager observation");
  points.resize(n + 1);
  costs.resize(t.ranges.size());
  std::vector<std::optional<Id>>           active(t.ranges.size());
  std::vector<bool>                        seen(t.ranges.size());
  std::vector<Id>                          pending(t.ranges.size());
  Id                                       completed = 0;
  Use                                      held;
  std::unordered_map<std::string_view, Id> stages;
  for (Id i = 0; i < n; ++i) {
    result.event  = i;
    const auto& e = t.events[i];
    auto&       p = points[i];
    // DisplayEntry follows ReleaseExcept inside the DRT encoder. Advance has
    // already run by then. Download and Develop have no transfer entry at all.
    p.boundary    = e.step && (!i || e.step != t.events[i - 1].step);
    if (e.movable && (e.action != Bind || !e.value || !e.step))
      throw std::invalid_argument("Missing movable scene binding");
    if (e.discardable && e.action != Retain) throw std::invalid_argument("Invalid idle return");
    if (i && e.step && t.events[i - 1].step && *e.step < *t.events[i - 1].step)
      throw std::invalid_argument("Scene step out of order");
    const auto [it, added] = stages.try_emplace(e.stage, stages.size());
    if (added) result.stages.push_back({e.stage});
    p.stage = it->second;
    if (e.action == Complete) completed = i + 1;
    if (e.range) {
      const auto  id      = *e.range;
      const auto& r       = t.ranges.at(id);
      const auto  root    = r.backing;
      auto&       current = active.at(root);
      if (!seen[id]) {
        if (e.action != Acquire && e.action != Reuse)
          throw std::invalid_argument("Access before acquisition");
        seen[id] = true;
        if (id == root) {
          costs[id] = Resolve(request, r, e.action == Reuse);
          held.Apply(costs[id].resident, true);
        } else {
          const auto& original = t.ranges.at(root);
          if (!current || e.action != Reuse || original.requirements.dedicated ||
              r.requirements.dedicated || original.capacity != r.capacity ||
              r.requirements.memory_types != original.requirements.memory_types ||
              r.allocation.cache_priority != original.allocation.cache_priority ||
              !r.requirements.alignment ||
              original.requirements.alignment % r.requirements.alignment || !r.requirements.bytes ||
              r.requirements.bytes < r.allocation.bytes || r.requirements.bytes > r.capacity)
            throw std::invalid_argument("Incompatible backing reuse");
          costs[id] = Resolve(request, r, false);
          if (costs[id].backing.heap != costs[root].backing.heap ||
              costs[id].backing.retain_block != costs[root].backing.retain_block ||
              costs[id].backing.growth != costs[root].backing.growth)
            throw std::invalid_argument("Backing changed heap or size on reuse");
        }
        current = id;
      } else if (current != id || e.action == Acquire)
        throw std::invalid_argument("Inactive allocation");
      if (e.action == Read || e.action == Write || e.action == LastUse || e.action == Bind ||
          e.action == Alias)
        pending[root] = i + 1;
      if ((e.action == Release || e.discardable) && pending[root] > completed &&
          r.allocation.storage != InputStorage::Host)
        throw std::invalid_argument("Return before device completion");
      if (e.action == Release) {
        costs[root].ReleaseFrom(held);
        current.reset();
      }
    } else if (e.action != Complete && e.action != DisplayEntry)
      throw std::invalid_argument("Missing allocation index");
    p.held = held;
  }
  FindGaps(*this);
}

auto Schedule::Check(const Use& u) const -> Failure {
  if (request.device_growth_limit && u.additional > *request.device_growth_limit)
    return {DeviceLimit, u.additional - *request.device_growth_limit, "Application device limit"};
  for (Id i = 0; i < u.heaps.size(); ++i) {
    if (!u.heaps[i]) continue;
    const auto& h        = request.heaps[i];
    auto        capacity = *h.headroom;
    if (ignore_pending && h.reconciled)
      capacity = h.heap_without_pending.value_or(Excess(h.heap.Limit(), *h.reconciled));
    if (u.heaps[i] > capacity)
      return {DeviceLimit, u.heaps[i] - capacity, "Device heap limit", h.heap_holder};
  }
  const auto& h    = request.heaps[0];
  const auto  host = ignore_pending ? h.host_without_pending : h.host_headroom;
  const auto  swap = ignore_pending ? h.swap_without_pending : h.swap_headroom;
  if ((u.host && !host) || (u.swap && !swap)) return {Unresolved, 0, "Missing RAM budget"};
  if (u.host - u.swap > host.value_or(0))
    return {HostLimit, u.host - u.swap - *host, "Normal RAM limit", h.host_holder};
  const auto ram_excess = Excess(u.host, host.value_or(0));
  const auto cap_excess = Excess(u.swap, swap.value_or(0));
  if (ram_excess || cap_excess)
    return {SwapLimit, std::max(ram_excess, cap_excess), "Swap or available RAM limit",
            ram_excess >= cap_excess ? h.host_holder : h.swap_holder};
  return {};
}

void Schedule::Fail(Id index, Failure f, std::optional<Id> range) {
  result.status  = f.status;
  result.event   = index;
  result.reason  = f.reason;
  if (f.status == HostLimit) {
    const auto& h    = request.heaps.front();
    const auto  room = (ignore_pending ? h.host_without_pending : h.host_headroom).value();
    result.reason += ", need " + std::to_string(room + f.deficit) + " bytes, headroom " +
                     std::to_string(room) + " bytes";
  }
  result.deficit = f.deficit;
  result.holder  = f.holder;
  if (index >= request.trace.events.size()) return;
  const auto& e = request.trace.events[index];
  result.stage  = e.stage;
  if (!range) range = e.range;
  if (range && *range < request.trace.ranges.size())
    result.owner = request.trace.ranges[*range].owner;
}

namespace {
/// All paths with the same boundary and off-device set have identical future choices.
/// Minimize the extra RAM required first, then traffic and synchronized copies.
struct Cost {
  Bytes excess = 0, traffic = 0;
  Id    copies = 0, splits = 0;
  auto  operator<=>(const Cost&) const = default;
};
using Locations = std::vector<Id>;
struct Node {
  Id                                event;
  Locations                         away;
  Cost                              cost;
  Id                                parent;
  std::optional<RenderMemoryAction> action;
};

class Search {
 public:
  explicit Search(Schedule& schedule) : s_(schedule) {}
  auto Run() -> std::optional<std::vector<RenderMemoryAction>>;

 private:
  void Offer(Node next) {
    const auto key   = std::pair{next.event, next.away};
    auto [it, added] = best_.try_emplace(key, next.cost);
    if (!added && it->second <= next.cost) return;
    if (nodes_.size() >= s_.request.search_limit) {
      s_.result.event = std::min(next.event, s_.request.trace.events.size() - 1);
      throw std::runtime_error("Placement search allowance exhausted");
    }
    it->second = next.cost;
    queue_.emplace(next.cost, nodes_.size());
    nodes_.push_back(std::move(next));
  }

  Schedule&                                s_;
  std::vector<Node>                        nodes_;
  std::map<std::pair<Id, Locations>, Cost> best_;
  using Entry = std::pair<Cost, Id>;
  std::priority_queue<Entry, std::vector<Entry>, std::greater<>> queue_;
};

auto Search::Run() -> std::optional<std::vector<RenderMemoryAction>> {
  const auto& trace = s_.request.trace;
  const auto  n     = trace.events.size();
  Offer({});
  while (!queue_.empty()) {
    auto [cost, id] = queue_.top();
    queue_.pop();
    const auto node = nodes_[id];
    const auto i    = node.event;
    if (best_.at({i, node.away}) != cost) continue;
    if (i == n) {
      std::vector<RenderMemoryAction> actions;
      for (auto j = id; j; j = nodes_[j].parent)
        if (nodes_[j].action) actions.push_back(*nodes_[j].action);
      std::reverse(actions.begin(), actions.end());
      return actions;
    }
    ++s_.result.explored;
    auto before = i ? s_.points[i - 1].held : Use{};
    for (auto j : s_.points[i].start) {
      const auto& gap = s_.gaps[j];
      if (gap.idle) before.Apply(s_.costs[gap.range].resident, false);
    }
    auto during = s_.points[i].held;
    bool due    = false;
    for (auto g : node.away) {
      const auto& gap = s_.gaps[g];
      const auto& r   = s_.costs[gap.range];
      due |= gap.end == i;
      for (auto* u : {&before, &during}) {
        u->Apply(r.resident, false);
        u->Apply(r.copy, true);
      }
    }
    auto accept = [&](const Use& u, Cost& candidate) {
      const auto failure = s_.Check(u);
      if (failure.status == Unresolved) throw std::invalid_argument("Missing transfer budget");
      if (failure.status == SwapLimit)
        candidate.excess = std::max(candidate.excess, failure.deficit);
      return !failure || failure.status == SwapLimit;
    };
    auto advance = cost;
    if (!due && accept(during, advance)) Offer({i + 1, node.away, advance, id, {}});
    if (!s_.points[i].boundary) continue;
    std::vector<Id> choices;
    for (Id j = 0; j < s_.gaps.size(); ++j) {
      const auto& g = s_.gaps[j];
      if (!g.idle && g.begin <= i && i <= g.end) choices.push_back(j);
    }
    std::ranges::sort(choices, {}, [&](Id j) {
      const auto& g = s_.gaps[j];
      const auto& r = s_.costs[g.range];
      return std::tuple{n - g.end, ~*r.backing.growth, r.copy.swap, g.value, j};
    });
    for (auto j : choices) {
      const auto& gap       = s_.gaps[j];
      auto        locations = node.away;
      const auto  it        = std::lower_bound(locations.begin(), locations.end(), j);
      const bool  restore   = it != locations.end() && *it == j;
      if (!restore && i == gap.end) continue;
      const auto& r       = s_.costs[gap.range];
      auto        overlap = before;
      overlap.Apply(restore ? r.resident : r.copy, true);
      overlap.Apply(r.staging, true);
      auto next = cost;
      if (!accept(overlap, next)) continue;
      if (restore)
        locations.erase(it);
      else
        locations.insert(it, j);
      next.traffic = Sum(cost.traffic, trace.ranges[gap.range].allocation.bytes);
      ++next.copies;
      // One Advance synchronizes all moves at the same step.
      if (!node.action) ++next.splits;
      Offer(
          {i, std::move(locations), next, id,
           RenderMemoryAction{i, gap.range, restore ? Restore : RenderMove::Download, gap.value}});
    }
  }
  return {};
}
}  // namespace

void Schedule::Solve() {
  Use                                   idle, movable;
  std::optional<std::pair<Id, Failure>> pressure, block;
  bool                                  original_fits = true;
  for (Id i = 0; i < request.trace.events.size(); ++i) {
    result.event = i;
    auto& p      = points[i];
    for (auto j : p.start) {
      const auto& g = gaps[j];
      (g.idle ? idle : movable).Apply(costs[g.range].resident, true);
      if (g.idle) trim.push_back({i, g.range, ReleaseIdle, g.value});
    }
    for (auto j : p.finish) {
      const auto& g = gaps[j];
      (g.idle ? idle : movable).Apply(costs[g.range].resident, false);
      if (g.idle && request.trace.events[i].action == Reuse)
        trim.push_back({i, g.range, Reacquire, g.value});
    }
    if (auto f = Check(p.held); f) {
      if (f.status == Unresolved) {
        Fail(i, f);
        return;
      }
      original_fits = false;
    }
    p.held.Apply(idle, false);
    if (auto f = Check(p.held); f && !pressure) pressure = {{i, f}};
    auto required = p.held;
    required.Apply(movable, false);
    if (auto f = Check(required); f && !block) block = {{i, f}};
    for (auto* row : {&result.peak, &result.stages[p.stage]}) {
      Peak(row->without_swap, p.held.device, i);
      Peak(row->mandatory, required.device, i);
    }
  }
  if (original_fits) {
    Replay({});
    return;
  }
  if (block) {
    Fail(block->first, block->second);
    result.evidence = PlacementEvidence::MandatorySet;
    return;
  }
  if (!pressure) {
    ReplayRequiredMoves(trim);
    return;
  }
  auto path = Search(*this).Run();
  if (!path) {
    if (result.reason.empty()) {
      Fail(pressure->first, pressure->second);
      result.evidence = PlacementEvidence::ExhaustiveSearch;
      result.reason   = "No transfer order satisfies the heap limits";
    }
    return;
  }
  std::vector<RenderMemoryAction> actions;
  const auto                      order = [](const RenderMemoryAction& a) {
    return std::pair{a.before, a.move == ReleaseIdle ? 0 : a.move == Reacquire ? 2 : 1};
  };
  std::ranges::merge(*path, trim, std::back_inserter(actions), {}, order, order);
  ReplayRequiredMoves(actions, true);
}

}  // namespace altraw::placement
