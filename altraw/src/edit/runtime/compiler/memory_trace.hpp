//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <algorithm>
#include <limits>
#include <span>
#include <stdexcept>

#include "edit/runtime/input_memory.hpp"
#include "edit/runtime/vulkan/vulkan_allocation_layout.hpp"
#include "edit/runtime/vulkan/vulkan_staging_buffers.hpp"
#include "edit/runtime/vulkan/vulkan_submission_split.hpp"

namespace altraw::memory {
using Bytes = std::uint64_t;
using Id    = std::size_t;
using enum InputAction;
using enum InputStorage;

inline auto Add(Bytes a, Bytes b) -> Bytes {
  if (b > std::numeric_limits<Bytes>::max() - a)
    throw std::overflow_error("Input byte sum overflow");
  return a + b;
}

inline auto Size(Extent2D extent, Bytes stride) -> Bytes {
  const auto pixels = Bytes{extent.width} * extent.height;
  if (!pixels || !stride || pixels > std::numeric_limits<Bytes>::max() / stride)
    throw std::overflow_error("Invalid input plane size");
  return pixels * stride;
}

inline auto Align(Bytes value, Bytes alignment) -> Bytes {
  return Add(value, alignment - 1) / alignment * alignment;
}

/// Holds only allocation decisions for this inspection. A last read and the completion that
/// permits destruction are separate events. No command context or live binding is touched.
class InputTrace {
 public:
  InputTrace(const InputRequirementQuery& query, bool keep, bool banded)
      : query_(query), keep_(keep), banded_(banded) {
    if (banded)
      plan.mode = keep ? RenderAllocationMode::QueueReuse : RenderAllocationMode::Independent;
  }
  InputMemoryPlan   plan;
  std::vector<Id>   activations;
  std::string_view  stage = "Input";
  std::string_view  owner = "Prepared pixels";

  std::optional<Id> step;
  std::size_t       scene_members = 0;
  Bytes             scene_bytes   = 0;

  void Event(InputAction action, std::optional<Id> id = {}, std::optional<Id> value = {},
             std::optional<Id> member = {}) {
    const auto index = plan.events.size();
    plan.events.push_back(
        {stage, action, id, held_, step, value, member, scene_members, scene_bytes});
    if (held_.device > plan.events[plan.device_peak].held.device) plan.device_peak = index;
    if (held_.host > plan.events[plan.host_peak].held.host) plan.host_peak = index;
  }

  auto Allocate(std::string_view name, Bytes size, InputStorage kind = Buffer, Extent2D extent = {},
                bool existing = false, Bytes count = 1, bool cache_priority = false) -> Id {
    owner = name;
    const InputAllocation allocation{kind, size, extent, cache_priority};
    if (!size) throw std::runtime_error("Unknown allocation size");
    const bool host_only = kind == Host || kind == Provider;
    const auto r         = host_only ? InputRequirements{size, 1, 0} : query_(allocation);
    if (r.bytes < size || !r.alignment || (!host_only && !r.memory_types))
      throw std::runtime_error("Missing allocation requirements");
    const bool keepable = keep_ && IsDevice(kind) && !r.dedicated;
    // Only use capacity with proven compatibility. The eventual VMA offset is unknown.
    if (keepable && !existing) {
      auto best = free_.end();
      for (auto it = free_.begin(); it != free_.end(); ++it) {
        const auto& range = plan.ranges[*it];
        if (range.allocation.cache_priority == cache_priority &&
            range.requirements.memory_types == r.memory_types &&
            range.requirements.alignment % r.alignment == 0 && range.capacity >= r.bytes &&
            range.capacity - r.bytes <= r.bytes / VulkanBackend::kKeptMemoryFitDivisor &&
            (best == free_.end() || range.capacity < plan.ranges[*best].capacity))
          best = it;
      }
      if (best != free_.end()) {
        const auto& previous = plan.ranges[*best];
        const Id    id       = plan.ranges.size();
        plan.ranges.push_back({name, allocation, r, previous.capacity, previous.backing});
        free_.erase(best);
        held_.retained -= plan.ranges[id].capacity;
        Event(Reuse, id);
        return id;
      }
    }
    const auto unit = keepable && !existing ? KeptAllocationSize(r.bytes) : r.bytes;
    if (count > std::numeric_limits<Bytes>::max() / unit)
      throw std::overflow_error("Upload capacity overflow");
    const auto bytes = unit * count;
    const Id   id    = plan.ranges.size();
    plan.ranges.push_back({name, allocation, r, bytes, id, count});
    auto& total = Total(kind);
    total       = Add(total, bytes);
    if (kind == Upload || kind == Download) held_.staging = Add(held_.staging, bytes);
    Event(existing ? Reuse : Acquire, id);
    return id;
  }

  auto Cache(std::string_view name, Bytes size, InputStorage kind = Buffer, Extent2D extent = {})
      -> Id {
    return Allocate(name, size, kind, extent, false, 1, true);
  }

  auto Image(std::string_view name, Extent2D extent) -> Id {
    owner = name;
    return Allocate(name, Size(extent, 16), Rgba32f, extent);
  }

  auto Banded() const -> bool { return banded_; }

  void Drop(Id id) {
    const auto& range = plan.ranges[id];
    const auto  kind  = range.allocation.storage;
    if (keep_ && IsDevice(kind) && !range.requirements.dedicated) {
      free_.push_back(id);
      held_.retained = Add(held_.retained, range.capacity);
      Event(Retain, id);
      plan.events.back().discardable = true;
    } else {
      Total(kind) -= range.capacity;
      if (kind == Upload || kind == Download) held_.staging -= range.capacity;
      Event(Release, id);
    }
  }

  /// Destruction of a temporary in an open recording waits for completion.
  void Retire(Id id) {
    Event(LastUse, id);
    pending_.push_back(id);
  }

  void Finish() {
    Event(Complete);
    for (const auto id : pending_) Drop(id);
    pending_.clear();
    for (auto id : recording_) {
      if (plan.ranges[id].allocation.bytes > VulkanStagingBuffers::kKeptChunkBytes)
        Drop(id);
      else {
        idle_.push_back(id);
        Event(Retain, id);
      }
    }
    recording_.clear();
    used_ = 0;
  }

  /// Upload chunks are recycled only at completion. Export band sizes depend on timestamps
  /// unavailable before recording. Bound them by one minimum chunk per 1 MiB unit.
  void Stage(Bytes bytes) {
    using Pool = VulkanStagingBuffers;
    owner      = "Upload staging";
    if (banded_ && bytes > kVulkanUploadBandBytes) {
      plan.banded_upload_bound = true;
      const auto units         = Align(bytes, kVulkanUploadBandBytes) / kVulkanUploadBandBytes;
      const auto id =
          Allocate("Export upload bands", Pool::kMinChunkBytes, Upload, {}, false, units);
      Event(Read, id);
      Event(Retain, id);
      return;
    }
    const auto end = Add(Align(used_, Pool::kRangeAlignment), bytes);
    if (!recording_.empty() && end <= plan.ranges[recording_.back()].allocation.bytes) {
      used_ = end;
    } else {
      auto best = idle_.end();
      for (auto it = idle_.begin(); it != idle_.end(); ++it) {
        const auto capacity = plan.ranges[*it].allocation.bytes;
        if (capacity >= bytes &&
            (best == idle_.end() || capacity < plan.ranges[*best].allocation.bytes))
          best = it;
      }
      if (best == idle_.end()) {
        recording_.push_back(
            Allocate(owner, std::max<Bytes>(Pool::kMinChunkBytes, Align(bytes, 1 << 20)), Upload));
      } else {
        recording_.push_back(*best);
        Event(Reuse, *best);
        idle_.erase(best);
      }
      used_ = bytes;
    }
    Event(Read, recording_.back());
  }

 private:
  static auto IsDevice(InputStorage kind) -> bool {
    return kind != Host && kind != Provider && kind != Upload && kind != Download;
  }
  auto Total(InputStorage kind) -> Bytes& {
    if (kind == Provider) return held_.provider;
    return kind == Host || kind == Upload || kind == Download ? held_.host : held_.device;
  }
  const InputRequirementQuery& query_;
  bool                         keep_, banded_;
  InputBytes                   held_;
  std::vector<Id>              pending_, free_, recording_, idle_;
  Bytes                        used_ = 0;
};

/// Run the same slot binding and dirty range merging as the renderer on a local arena.
struct ParameterStorage {
  using Buffer = std::size_t;
  struct CommandContext {};
  InputTrace&       trace;
  std::optional<Id> block;
  std::optional<Id> mirror;
  bool              recording = false;
  auto              HasInFlightSubmission() const -> bool { return false; }
  auto              CreateBuffer(std::size_t bytes) -> Buffer {
    const auto next = trace.Allocate("Parameter arena", bytes);
    if (block) {
      if (recording)
        trace.Retire(*block);
      else
        trace.Drop(*block);
    }
    block           = next;
    const auto host = trace.Allocate("Parameter mirror", bytes, InputStorage::Host);
    if (mirror) trace.Drop(*mirror);
    mirror = host;
    return next;
  }
  void NoteHostToDeviceBegin() {}
  void UploadBufferRange(Buffer, std::uint32_t, std::span<const std::byte> bytes, CommandContext&) {
    trace.Stage(bytes.size());
  }
};

}  // namespace altraw::memory
