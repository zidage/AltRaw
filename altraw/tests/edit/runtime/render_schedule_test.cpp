//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <iostream>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "edit/runtime/render_memory_plan.hpp"
#include "render_memory_test_support.hpp"

namespace altraw {
namespace {
using enum InputAction;
using enum RenderPlacement;

// Each producer has a unique bit. A second name aliases the same bytes. Cached inputs
// are pinned and already paid for. The final observations read every producer together.
struct Operation {
  unsigned reads, bytes, scratch;
  bool     cached, alias;
};
struct Schedule {
  std::vector<Operation> ops;
  unsigned               device, swap;
};

/// Enumerate every legal subset between operations. The final simultaneous reads require
/// space for all outputs. Thus restoring all earlier results before choosing the next
/// subset is always possible in a feasible schedule, even after an unrelated large scratch.
auto Oracle(const Schedule& s) -> RenderPlacement {
  unsigned total = 0;
  for (const auto& op : s.ops)
    if (!op.cached) total += op.bytes;
  if (total > s.device) return DeviceLimit;
  unsigned active = 0, bytes = 0, needed = 0;
  for (unsigned i = 0; i < s.ops.size(); ++i) {
    const auto& op = s.ops[i];
    if (!op.cached) bytes += op.bytes;
    const unsigned candidates = active & ~op.reads;
    unsigned       minimum    = total + 1;
    for (unsigned mask = candidates;; mask = (mask - 1) & candidates) {
      unsigned away = 0;
      for (auto bits = mask; bits; bits &= bits - 1) away += s.ops[std::countr_zero(bits)].bytes;
      if (bytes - away + op.scratch <= s.device) minimum = std::min(minimum, away);
      if (!mask || !minimum) break;
    }
    if (minimum > total) return DeviceLimit;
    needed = std::max(needed, minimum);
    if (!op.cached) active |= 1u << i;
  }
  return needed > s.swap ? SwapLimit : needed ? UsesSwap : Fits;
}

auto Trace(const Schedule& s) -> InputMemoryPlan {
  InputMemoryPlan trace;
  const auto      n     = s.ops.size();
  auto            range = [&](unsigned bytes, std::string_view owner) {
    const auto id = trace.ranges.size();
    trace.ranges.push_back({owner, {InputStorage::Buffer, bytes}, {bytes, 1, 1}, bytes, id});
    return id;
  };
  for (const auto& op : s.ops) range(op.bytes, op.cached ? "Cache" : "Branch");
  for (unsigned i = 0; i <= n; ++i) {
    for (unsigned j = 0; j < i; ++j) {
      if (i < n && !(s.ops[i].reads & (1u << j))) continue;
      const auto value = s.ops[j].alias && i % 2 ? j + n : j;
      trace.events.push_back({"Join", Read, j, {}, i, value});
      if (i == n && s.ops[j].alias)
        trace.events.push_back({"Probe", Read, j, {}, i, value == j ? j + n : j});
    }
    if (i == n) break;
    const auto& op = s.ops[i];
    trace.events.push_back({"Grade", op.cached ? Reuse : Acquire, i, {}, i});
    trace.events.push_back({"Grade", Bind, i, {}, i, i});
    trace.events.back().movable = !op.cached;
    if (op.alias) {
      trace.events.push_back({"Mask", Alias, i, {}, i});
      trace.events.push_back({"Mask", Bind, i, {}, i, i + n});
    }
    if (op.scratch) {
      const auto id = range(op.scratch, "Scratch");
      trace.events.push_back({"Grade", Acquire, id, {}, i});
      trace.events.push_back({"Grade", Complete, {}, {}, i});
      trace.events.push_back({"Grade", Release, id, {}, i});
    }
  }
  return trace;
}

/// Check each movement against the independent producer identities and read sets.
auto Check(const Schedule& s, RenderPlacement& status) -> std::string {
  const auto                     trace = Trace(s);
  vulkan::test::SimulatedAdapter adapter(vulkan::RenderMemoryManager::CreateHost(s.swap));
  // A zero-size heap denotes an absent heap. Use one occupied byte for zero headroom.
  adapter.limits.heaps[0] = {s.device + 1, s.device + 1, 1, 0};
  adapter.limits.host     = {4096, 4096, 0};
  const std::array          usage{adapter.manager.Inspect(0)};
  const RenderMemoryRequest request{trace, usage, [](const InputRange& r) {
                                      return RenderBacking{0, r.capacity, true,
                                                           RenderCopyLayout{r.capacity}};
                                    }};
  const auto                p = PlanRenderMemory(request);
  status                      = p.status;
  const auto again            = PlanRenderMemory(request);
  if (status != again.status || p.actions != again.actions || p.event != again.event ||
      p.explored != again.explored || p.peak.planned.bytes != again.peak.planned.bytes)
    return "Non-repeatable placement";
  if (status != Oracle(s))
    return "Expected " + std::to_string(int(Oracle(s))) + " got " + std::to_string(int(status)) +
           " at " + std::to_string(p.event) + " " + p.reason;
  if (status != Fits && status != UsesSwap) return p.actions.empty() ? "" : "Refused with actions";
  const auto replay = ReplayRenderMemory(request, p.actions);
  if (replay.status != status || replay.peak.planned.bytes != p.peak.planned.bytes ||
      replay.peak.swap.bytes != p.peak.swap.bytes || p.peak.additional.bytes > s.device ||
      p.peak.swap.bytes > s.swap || p.peak.bytes_out != p.peak.bytes_in)
    return "Replay or capacity mismatch";
  unsigned    resident = 0, host = 0, ram = 0, traffic = 0, peak = 0;
  std::size_t cursor = 0;
  for (std::size_t i = 0; i < trace.events.size(); ++i) {
    const auto& e = trace.events[i];
    while (cursor < p.actions.size() && p.actions[cursor].before == i) {
      const auto& a = p.actions[cursor++];
      if (a.range >= s.ops.size() || a.value != a.range || s.ops[a.range].cached || !i ||
          e.step == trace.events[i - 1].step)
        return "Unapproved move";
      const unsigned bit   = 1u << a.range;
      const unsigned bytes = s.ops[a.range].bytes;
      if (a.move == RenderMove::Download && (resident & bit)) {
        ram += bytes;
        traffic += bytes;
        peak = std::max(peak, ram);
      } else if (a.move == RenderMove::Restore && (host & bit)) {
        ram -= bytes;
      } else
        return "Wrong source";
      resident ^= bit;
      host ^= bit;
    }
    if (!e.range || *e.range >= s.ops.size()) continue;
    const unsigned bit = 1u << *e.range;
    if (e.action == Bind && e.value == e.range) {
      if ((resident | host) & bit) return "Overwritten producer";
      resident |= bit;
    } else if ((e.action == Read || e.action == Alias || e.action == Bind) && !(resident & bit))
      return "Missing producer at " + std::to_string(i);
  }
  return host || ram || traffic != p.peak.bytes_out || peak != p.peak.swap.bytes
             ? "Unbalanced transfer"
             : "";
}

/// Retain the shortest failing operation subsequence with its original limits. Rebuild
/// dependency bits after removal and save all inputs in the test result for reproduction.
auto Minimize(const Schedule& s) -> std::string {
  const unsigned end = 1u << s.ops.size();
  for (int length = 1; length <= int(s.ops.size()); ++length) {
    for (unsigned mask = 1; mask < end; ++mask) {
      if (std::popcount(mask) != length) continue;
      Schedule sub{{}, s.device, s.swap};
      for (unsigned i = 0; i < s.ops.size(); ++i) {
        if (!(mask & (1u << i))) continue;
        auto op  = s.ops[i];
        op.reads = 0;
        for (unsigned j = 0; j < i; ++j)
          if (s.ops[i].reads & mask & (1u << j))
            op.reads |= 1u << std::popcount(mask & ((1u << j) - 1));
        sub.ops.push_back(op);
      }
      RenderPlacement status;
      const auto      reason = Check(sub, status);
      if (reason.empty()) continue;
      std::ostringstream out;
      out << reason << " device=" << s.device << " swap=" << s.swap
          << " (reads, bytes, scratch, cached, alias)";
      for (const auto& op : sub.ops)
        out << " {" << op.reads << ',' << op.bytes << ',' << op.scratch << ',' << op.cached << ','
            << op.alias << '}';
      return out.str();
    }
  }
  return "Failure did not repeat";
}

TEST(RenderSchedules, GeneratedPlacementsRespectEveryRead) {
  std::mt19937            random(1741);
  std::array<unsigned, 7> counts{};
  unsigned                small = 0;
  for (unsigned trial = 0; trial < 10000; ++trial) {
    const auto draw = [&](unsigned n) { return unsigned(random() % n); };
    Schedule   s{{}, 0, draw(40)};
    unsigned   total = 0, movable = 0;
    for (unsigned i = 0; i < 2 + trial % 11; ++i) {
      const bool cached = i && draw(5) == 0;
      unsigned   reads  = draw(1u << i);
      if (trial % 4 == 0 && i) reads = 1u << (i - 1);
      if (trial % 4 == 1 && i) reads = i % 3 ? 1u << (i - i % 3) : 3u << (i - 2);
      const unsigned bytes = 1 + draw(13);
      s.ops.push_back({reads, bytes, draw(32), cached, !draw(4)});
      if (!cached) {
        total += bytes;
        ++movable;
      }
    }
    small += movable <= 6;
    s.device = trial % 5 == 0 ? total - 1 : total + draw(36);
    RenderPlacement status;
    const auto      error = Check(s, status);
    if (!error.empty()) {
      const auto minimal = Minimize(s);
      RecordProperty("schedule", minimal);
      FAIL() << "trial " << trial << " " << error << " " << minimal;
    }
    ++counts[static_cast<unsigned>(status)];
  }
  std::cout << "Schedules with <=6 movable values " << small
            << " fits/swap/device/swap limit/unresolved " << counts[0] << '/' << counts[1] << '/'
            << counts[3] << '/' << counts[5] << '/' << counts[6] << '\n';
  for (unsigned i : {0, 1, 3, 5}) EXPECT_GT(counts[i], 0u);
  EXPECT_EQ(counts[6], 0u);
}
}  // namespace
}  // namespace altraw
