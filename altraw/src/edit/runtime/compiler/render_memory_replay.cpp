//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <iterator>
#include <unordered_set>

#include "render_memory_placement.hpp"

namespace altraw::placement {

void Use::Apply(const Use& delta, bool add) {
  const auto apply = [&](Bytes& total, Bytes bytes) {
    if (!add && total < bytes) throw std::logic_error("Release exceeds held bytes");
    total = add ? Sum(total, bytes) : total - bytes;
  };
  for (Id i = 0; i < heaps.size(); ++i) apply(heaps[i], delta.heaps[i]);
  apply(device, delta.device);
  apply(additional, delta.additional);
  apply(host, delta.host);
  apply(swap, delta.swap);
  apply(staging, delta.staging);
}

namespace {
enum class Location { Absent, Device, Host, Returned };
struct Binding {
  Location               at    = Location::Absent;
  Id                     range = 0;
  std::unordered_set<Id> values;
  std::optional<Id>      gap;
  bool                   available = false;
};

/// Record the replay peaks between actual execution boundaries. The reverse pass excludes
/// completed peaks and subtracts bindings that are still charged to the manager at entry.
class RemainingGrowth {
 public:
  void Begin(ExportBoundary boundary, const Use& held) {
    intervals_.push_back({boundary, held.additional, held.host, held.swap});
    peaks_.push_back(intervals_.back());
  }

  void Observe(const Use& held) {
    if (peaks_.empty()) return;
    auto& peak  = peaks_.back();
    peak.device = std::max(peak.device, held.additional);
    peak.host   = std::max(peak.host, held.host);
    peak.swap   = std::max(peak.swap, held.swap);
  }

  auto Finish() -> std::vector<RemainingRenderMemory> {
    Bytes device = 0, host = 0, swap = 0;
    for (Id i = intervals_.size(); i-- > 0;) {
      device       = std::max(device, peaks_[i].device);
      host         = std::max(host, peaks_[i].host);
      swap         = std::max(swap, peaks_[i].swap);
      auto& entry  = intervals_[i];
      entry.device = device - entry.device;
      entry.swap   = swap - entry.swap;
      entry.host   = std::max(entry.swap, host - entry.host);
    }
    return std::move(intervals_);
  }

 private:
  std::vector<RemainingRenderMemory> intervals_, peaks_;
};

/// Recover contributors once at the winning event. Rebuilding this set on every new peak
/// would make a sequence of acquisitions quadratic.
void Contributors(const Schedule& s, std::span<const RenderMemoryAction> actions, bool before_event,
                  RenderMemoryPeak peak, std::vector<Id>& ranges) {
  if (!peak.bytes) return;
  const auto&                    t = s.request.trace;
  std::vector<std::optional<Id>> active(t.ranges.size());
  Id                             j = 0;
  for (Id i = 0; i <= peak.event; ++i) {
    while (j < actions.size() && actions[j].before == i) {
      const auto& a    = actions[j++];
      auto&       slot = active[t.ranges[a.range].backing];
      if (a.move == ReleaseIdle || a.move == Download)
        slot.reset();
      else
        slot = a.range;
    }
    if (before_event && i == peak.event) break;
    const auto& e = t.events[i];
    if (!e.range || !s.costs[*e.range].resident.device) continue;
    auto& slot = active[t.ranges[*e.range].backing];
    if (e.action == Release) slot.reset();
    if (e.action == Acquire || e.action == Reuse) slot = e.range;
  }
  for (auto id : active)
    if (id) ranges.push_back(*id);
}
}  // namespace

/// Removing a release keeps the original member through the next write. Test the complete
/// schedule, including transient copy overlap, before saving a split or a fresh allocation.
void Schedule::ReplayRequiredMoves(std::span<const RenderMemoryAction> actions, bool relaxed) {
  if (trim.empty()) {
    Replay(actions, relaxed);
    return;
  }
  std::vector<RenderMemoryAction> required;
  const auto copy = [](const auto& a) { return a.move == Download || a.move == Restore; };
  std::ranges::copy_if(actions, std::back_inserter(required), copy);
  if (Replay(required, false, true)) {
    Replay(required);
    return;
  }

  required.assign(actions.begin(), actions.end());
  std::vector<RenderMemoryAction> candidate;
  // Work backwards so erasure does not change earlier indices.
  for (Id i = required.size(); i-- > 0;) {
    if (required[i].move != ReleaseIdle) continue;
    candidate.clear();
    bool paired = false;
    for (Id j = 0; j < required.size(); ++j) {
      if (i == j) continue;
      if (j > i && !paired && required[j].range == required[i].range &&
          required[j].move == Reacquire) {
        paired = true;
        continue;
      }
      candidate.push_back(required[j]);
    }
    if (Replay(candidate, false, true)) required.swap(candidate);
  }
  Replay(required, relaxed);
}

auto Schedule::Replay(std::span<const RenderMemoryAction> actions, bool relaxed, bool trial)
    -> bool {
  const auto&          t = request.trace;
  std::vector<Binding> slots(t.ranges.size());
  Use                  held;
  RemainingGrowth                  growth;
  const bool                       export_frame = !trial && t.mode != RenderAllocationMode::Default;
  Id                   cursor = 0, peak_cursor = 0;
  bool                 peak_before_event = false;
  // A restore can reach the peak just before the event reads the returned storage.
  std::vector<std::pair<Id, bool>> positions;
  if (!trial && request.collect_stage_ranges) positions.resize(result.stages.size());
  auto reject = [&](Id i, std::string_view reason, std::optional<Id> range = {}) {
    if (!trial) Fail(i, {Unresolved, 0, reason}, range);
    return false;
  };
  for (Id i = 0; i < t.events.size(); ++i) {
    if (!trial && result.reason.empty()) result.event = i;
    const auto& e      = t.events[i];
    auto&       stage  = result.stages[points[i].stage];
    if (export_frame) {
      const auto& entries = t.boundaries;
      if (entries.geometry == i) growth.Begin(ExportBoundary::Geometry, held);
      if (entries.color == i) growth.Begin(ExportBoundary::Color, held);
      if (entries.scene == i) growth.Begin(ExportBoundary::Scene, held);
      if (entries.readback == i) growth.Begin(ExportBoundary::Readback, held);
      if (e.action == DisplayEntry) growth.Begin(ExportBoundary::Display, held);
    }
    const auto record = [&](std::optional<Id> range, bool moving = true, bool downloading = false) {
      if (trial) return !Check(held);
      if (const auto f = Check(held); f) {
        if (!relaxed || f.status != SwapLimit) {
          Fail(i, f, range);
          return false;
        }
        if (result.reason.empty()) Fail(i, f, range);
      }
      growth.Observe(held);
      // A download still holds its source until the copy has completed.
      const auto applied = downloading ? cursor - 1 : cursor;
      if (request.collect_stage_ranges && held.device > stage.planned.bytes)
        positions[points[i].stage] = {applied, moving};
      if (held.device > result.peak.planned.bytes) {
        peak_cursor       = applied;
        peak_before_event = moving;
      }
      for (auto* row : {&result.peak, &stage}) {
        if (request.collect_stage_ranges) {
          const auto total = Sum(held.device, held.swap);
          if (total > row->combined.bytes) {
            row->combined           = {total, i};
            row->device_at_combined = held.device;
          }
        }
        Peak(row->planned, held.device, i);
        Peak(row->additional, held.additional, i);
        Peak(row->host, held.host, i);
        Peak(row->swap, held.swap, i);
        Peak(row->staging, held.staging, i);
      }
      return true;
    };
    for (const auto j : points[i].start) {
      const auto& g                        = gaps[j];
      slots[t.ranges[g.range].backing].gap = j;
    }
    while (cursor < actions.size() && actions[cursor].before == i) {
      const auto& a = actions[cursor++];
      if (!e.step || !a.value) return reject(i, "Missing scene step or binding");
      if (a.range >= t.ranges.size()) return reject(i, "Unknown move range");
      const auto& r = t.ranges[a.range];
      auto&       b = slots[r.backing];
      const auto& c = costs[a.range];
      if (b.range != a.range || !b.gap) return reject(i, "No legal gap", a.range);
      const auto& g = gaps[*b.gap];
      if (a.value != g.value || g.range != a.range)
        return reject(i, "Wrong value for move", a.range);
      if (g.idle) {
        if (a.move == ReleaseIdle && points[i].boundary && i == g.begin &&
            b.at == Location::Device) {
          held.Apply(c.resident, false);
          b.at = Location::Returned;
          if (export_frame) growth.Begin(ExportBoundary::Released, held);
        } else if (a.move == Reacquire && i == g.end && b.at == Location::Returned &&
                   e.action == Reuse) {
          // PrepareWrite at step entry is permission only. Charge the member here,
          // after earlier restores and immediately before the actual lazy write.
          held.Apply(c.resident, true);
          b.at = Location::Device;
        } else
          return reject(i, "Invalid idle range change", a.range);
      } else {
        const bool out = a.move == Download;
        if (!points[i].boundary || (out && i >= g.end) || (!out && a.move != Restore) ||
            b.at != (out ? Location::Device : Location::Host) || !c.backing.copy)
          return reject(i, "Invalid transfer boundary or source", a.range);
        if (export_frame) growth.Begin(ExportBoundary::Transfer, held);
        held.Apply(out ? c.copy : c.resident, true);
        held.Apply(c.staging, true);
        if (!record(a.range, true, out)) return false;
        held.Apply(c.staging, false);
        held.Apply(out ? c.resident : c.copy, false);
        b.at = out ? Location::Host : Location::Device;
        if (export_frame) growth.Begin(ExportBoundary::Released, held);
        if (!trial) {
          for (auto* row : {&result.peak, &stage}) {
            auto& traffic = out ? row->bytes_out : row->bytes_in;
            traffic       = Sum(traffic, r.allocation.bytes);
          }
        }
      }
      if (!record(a.range)) return false;
    }
    for (auto j : points[i].finish) {
      const auto& g    = gaps[j];
      auto&       slot = slots[t.ranges[g.range].backing];
      if (slot.at == Location::Host) return reject(i, "Missing restore before consumer", g.range);
      if (slot.gap == j) slot.gap.reset();
    }
    if (e.range) {
      const auto id   = *e.range;
      const auto root = t.ranges[id].backing;
      auto&      b    = slots[root];
      if (e.action == Acquire || e.action == Reuse) {
        if (b.at == Location::Absent)
          held.Apply(costs[id].resident, true);
        else if (b.at != Location::Device || (id != b.range && !b.available))
          return reject(i, "Reuse of unavailable range");
        b.at        = Location::Device;
        b.range     = id;
        b.available = false;
        b.values.clear();
      } else if (e.action == Release) {
        if (b.at == Location::Device)
          costs[id].ReleaseFrom(held);
        else if (b.at != Location::Returned)
          return reject(i, "Release of unavailable range");
        b.at = Location::Absent;
      } else if (e.action == Retain) {
        b.available = e.discardable;
      } else {
        if (b.at != Location::Device || b.range != id || b.available)
          return reject(i, "Access without device storage");
        if (e.action == Bind && e.value) b.values.insert(*e.value);
        if (e.action == Read && e.value && !b.values.contains(*e.value))
          return reject(i, "Read of a replaced value");
      }
    }
    if (!record(e.range, false)) return false;
  }
  if (cursor != actions.size() || held.swap)
    return reject(t.events.size() - 1, "Incomplete move sequence");
  if (trial) return true;
  if (result.status == SwapLimit) {
    result.evidence     = PlacementEvidence::LargerSwap;
    result.swap_witness = result.peak.swap.bytes;
    result.peak = {.without_swap = result.peak.without_swap, .mandatory = result.peak.mandatory};
    for (auto& row : result.stages)
      row = {.stage = row.stage, .without_swap = row.without_swap, .mandatory = row.mandatory};
    return false;
  }
  result.evidence = PlacementEvidence::Replayed;
  result.status   = result.peak.swap.bytes ? UsesSwap : Fits;
  result.actions.assign(actions.begin(), actions.end());
  result.remaining = growth.Finish();
  Contributors(*this, actions.first(peak_cursor), peak_before_event, result.peak.planned,
               result.peak_ranges);
  for (Id i = 0; i < positions.size(); ++i) {
    auto& row = result.stages[i];
    Contributors(*this, actions.first(positions[i].first), positions[i].second, row.planned,
                 row.peak_ranges);
  }
  return true;
}

auto Inspect(const RenderMemoryRequest&                         request,
             std::optional<std::span<const RenderMemoryAction>> replay, bool ignore_pending = false)
    -> RenderMemoryPlan {
  RenderMemoryPlan result;
  result.mode = request.trace.mode;
  Schedule         s{request, result};
  s.ignore_pending = ignore_pending;
  try {
    s.Build();
    if (replay)
      s.Replay(*replay);
    else
      s.Solve();
    if (request.collect_stage_ranges && result.status != Fits && result.status != UsesSwap &&
        result.status != Unresolved) {
      for (auto& row : result.stages)
        Contributors(s, s.trim, false, row.without_swap, row.peak_ranges);
    }
  } catch (const std::exception& error) {
    s.Fail(result.event, {Unresolved, 0, error.what()});
  }
  if (result.status == Unresolved) {
    result.actions.clear();
    result.peak = {};
    result.stages.clear();
  }
  return result;
}
}  // namespace altraw::placement

namespace altraw {

auto PlanRenderMemory(const RenderMemoryRequest& request) -> RenderMemoryPlan {
  using enum RenderPlacement;
  auto result = placement::Inspect(request, {});
  if (result.status == DeviceLimit || result.status == HostLimit || result.status == SwapLimit) {
    const auto pending = std::ranges::any_of(
        request.heaps, [](const auto& h) { return h.pending || h.pending_host || h.pending_swap; });
    if (pending) {
      auto free = placement::Inspect(request, {}, true);
      free.holder.clear();
      if (free.status == Fits || free.status == UsesSwap) {
        // The failed no-copy path can be on another heap. Check the successful
        // sequence against the original claims to identify the actual blocker.
        const auto blocked = placement::Inspect(request, free.actions);
        result.holder      = blocked.holder;
        result.deficit     = blocked.deficit;
        result.stage       = blocked.stage;
        result.owner       = blocked.owner;
        result.event       = blocked.event;
        result.evidence    = PlacementEvidence::Replayed;
        result.status      = Busy;
        result.reason      = "Temporary reservation prevents placement";
        result.swap_witness.reset();
      } else {
        return free;
      }
    }
  }
  if (result.status != Busy) result.holder.clear();
  return result;
}

auto ReplayRenderMemory(const RenderMemoryRequest&          request,
                        std::span<const RenderMemoryAction> actions) -> RenderMemoryPlan {
  return placement::Inspect(request, actions);
}
}  // namespace altraw
