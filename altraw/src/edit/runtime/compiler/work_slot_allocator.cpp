//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <cstddef>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "work_planning.hpp"

namespace altraw {
namespace {

/// Keep a separate ordered free list for every binding class.
struct ResourceOrder {
  static auto Key(const WorkResource& r) {
    return std::tie(r.storage, r.format, r.extent.width, r.extent.height, r.usage, r.alignment,
                    r.access);
  }
  bool operator()(const WorkResource& a, const WorkResource& b) const { return Key(a) < Key(b); }
};

/// Record the peak at this step, including scratch only while this pass runs.
void RecordDemand(FrameWork& work, const GpuPassDesc& pass, std::size_t live) {
  work.peak_live_bytes = std::max(work.peak_live_bytes, live);
  if (!pass.scratch_bytes) {
    work.peak_scratch_bytes.reset();
    work.peak_active_bytes.reset();
    return;
  }
  const auto active = compiler::AddBytes(live, *pass.scratch_bytes);
  if (work.peak_active_bytes) {
    work.peak_active_bytes  = std::max(*work.peak_active_bytes, active);
    work.peak_scratch_bytes = std::max(*work.peak_scratch_bytes, *pass.scratch_bytes);
  }
}

auto Label(const GraphValueId& id) -> std::string {
  return std::string{id.producer.Value()} + "." + std::string{id.output_port.Value()};
}

auto Bytes(std::optional<std::size_t> bytes) -> std::string {
  return bytes ? std::to_string(*bytes) : "unknown";
}

}  // namespace

void compiler::AssignSlots(const ExecutionPlan& plan, FrameWork& work) {
  std::map<WorkResource, std::set<std::size_t>, ResourceOrder> free;
  std::vector<std::optional<std::size_t>>                      owners;
  std::vector<std::vector<std::size_t>>                        expires(work.steps.size() + 1);
  auto                                                         live = work.lease_bytes;
  work.peak_active_bytes = work.peak_live_bytes = live;
  for (std::size_t i = 0; i < work.steps.size(); ++i) {
    auto& step = work.steps[i];
    for (const auto read : step.reads) {
      const auto& value = work.values[read.value];
      if (value.last == i &&
          std::ranges::find(step.last_reads, read.value) == step.last_reads.end())
        step.last_reads.push_back(read.value);
      if (value.leased || value.resource.storage == WorkStorage::EncoderPrivate) continue;
      if (!value.slot || owners.at(*value.slot) != read.value)
        throw std::runtime_error("Read after slot replacement " + Label(value.id));
    }
    for (auto write : step.writes) {
      auto& value = work.values[write];
      if (value.resource.storage == WorkStorage::EncoderPrivate) continue;
      if (value.leased || value.resource.access != WorkAccess::ReadWrite)
        throw std::runtime_error("Read-only destination " + Label(value.id));
      if (step.replaceable && work.values[*step.replaceable].last == i) {
        value.slot = work.values[*step.replaceable].slot;
      } else {
        auto& available = free[value.resource];
        if (available.empty()) {
          value.slot = owners.size();
          owners.emplace_back();
          work.work_slots.push_back(value.resource);
          work.reserved_bytes = AddBytes(work.reserved_bytes, value.bytes);
        } else {
          value.slot = *available.begin();
          available.erase(available.begin());
        }
        live = AddBytes(live, value.bytes);
      }
      auto& owner = owners.at(value.slot.value());
      if ((owner && owner != step.replaceable) || work.work_slots[*value.slot] != value.resource)
        throw std::runtime_error("Conflicting work slot " + Label(value.id));
      owner = write;
      expires[value.last].push_back(write);
    }
    step.live_bytes = live;
    RecordDemand(work, plan.passes[step.pass], live);
    // Expire after every read and write. An in-place result now owns its predecessor's slot.
    for (auto index : expires[i]) {
      const auto& value = work.values[index];
      auto&       owner = owners[*value.slot];
      if (owner != index) continue;
      owner.reset();
      free[value.resource].insert(*value.slot);
      live -= value.bytes;
    }
  }
}

auto ScheduleFrameWork(const ExecutionPlan& plan, const FrameReads& reads,
                       const WorkResources& resources) -> FrameWork {
  auto       bound = compiler::BindWork(plan, reads, resources);
  const auto order = compiler::SchedulePasses(plan, bound);
  auto       work  = compiler::AnalyzeUses(plan, std::move(bound), order);
  compiler::AssignSlots(plan, work);
  return work;
}

auto AllocateFrameWork(const ExecutionPlan& plan, const FrameReads& reads,
                       std::span<const std::size_t> order, const WorkResources& resources)
    -> FrameWork {
  auto work = compiler::AnalyzeUses(plan, compiler::BindWork(plan, reads, resources), order);
  compiler::AssignSlots(plan, work);
  return work;
}

auto DescribeFrameWork(const ExecutionPlan& plan, const FrameWork& work) -> std::string {
  std::ostringstream out;
  const auto         describe = [&](const WorkValue& value) {
    out << Label(value.id) << " slot=";
    if (value.slot)
      out << *value.slot;
    else
      out << (value.leased ? "lease" : "private");
    out << " last=" << value.last;
  };
  for (const auto& value : work.values) {
    if (value.leased) {
      describe(value);
      out << '\n';
    }
  }
  for (std::size_t i = 0; i < work.steps.size(); ++i) {
    const auto& step = work.steps[i];
    const auto& pass = plan.passes.at(step.pass);
    out << "step=" << i << " owner=" << pass.owner.Value();
    for (auto read : step.reads) {
      const auto& input = pass.inputs.at(read.input);
      out << " read=" << input.port.Value() << ':' << Label(input.source) << " from=";
      describe(work.values[read.value]);
    }
    for (auto write : step.writes) {
      out << " write=";
      describe(work.values[write]);
    }
    out << " live=" << step.live_bytes << " scratch=" << Bytes(pass.scratch_bytes) << '\n';
  }
  out << "reserved=" << work.reserved_bytes << " leases=" << work.lease_bytes
      << " retained=" << work.retained_bytes << " peak_live=" << work.peak_live_bytes
      << " peak_scratch=" << Bytes(work.peak_scratch_bytes)
      << " peak_active=" << Bytes(work.peak_active_bytes);
  return out.str();
}
}  // namespace altraw
