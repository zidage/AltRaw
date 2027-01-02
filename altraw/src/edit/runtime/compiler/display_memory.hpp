//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <functional>
#include <map>
#include <span>
#include <vector>

#include "edit/runtime/clarity_pyramid_plan.hpp"
#include "edit/runtime/execution_plan.hpp"
#include "edit/runtime/frame_scene_binding.hpp"
#include "edit/runtime/parameter_arena.hpp"
#include "edit/runtime/spatial_references.hpp"
#include "gpu/transient_buffer_arena.hpp"
#include "memory_trace.hpp"

namespace altraw::memory {
/// Ordered texture leases can reuse a returned texture in this recording. Only the final
/// lease makes it available. Destruction additionally requires a completed submission.
class Textures {
 public:
  explicit Textures(InputTrace& trace) : t_(trace) {}

  auto Take(std::string_view name, InputStorage format, ImageExtent extent) -> Id {
    return Take(name, format, Extent2D{extent.width, extent.height});
  }
  auto Take(std::string_view name, InputStorage format, Extent2D extent) -> Id {
    for (auto& [id, count] : leases_) {
      const auto& a = t_.plan.ranges[id].allocation;
      if (!count && a.storage == format && a.extent == extent) {
        ++count;
        t_.Event(Reuse, id);
        return id;
      }
    }
    const auto stride = format == R8 ? 1 : format == R32f ? 4 : format == Rgba16f ? 8 : 16;
    const auto id     = t_.Allocate(name, Size(extent, stride), format, extent);
    leases_[id]       = 1;
    return id;
  }

  void Adopt(Id id) { ++leases_[id]; }
  void Return(Id id) {
    auto& count = leases_.at(id);
    if (!count) throw std::logic_error("Texture has no remaining reader");
    if (!--count) t_.Event(Retain, id);
  }
  void ReleaseIdle() {
    for (auto it = leases_.begin(); it != leases_.end();) {
      if (it->second)
        ++it;
      else {
        t_.Drop(it->first);
        it = leases_.erase(it);
      }
    }
  }

 private:
  InputTrace&      t_;
  std::map<Id, Id> leases_;
};

/// Track packed and exact transient slabs across Grade, Film Print and Post.
class TransientStorage {
 public:
  TransientStorage(InputTrace& trace, bool exact) : t_(trace), exact_(exact) {}
  void BindRetained(const std::function<std::size_t(std::size_t)>& capacity) {
    if (exact_ || !capacity) return;
    first_retained_ = t_.plan.ranges.size();
    while (const auto bytes = capacity(slabs_.size())) {
      const auto id = t_.Allocate("Retained scratch", bytes, Buffer, {}, true);
      slabs_.emplace_back(id, 0);
      t_.plan.retained_slab_used.push_back(false);
    }
  }

  auto Plane(std::string_view name, Extent2D extent, Bytes stride) -> Id {
    using Arena      = TransientBufferArena<VulkanBackend>;
    const auto bytes = Size(extent, stride);
    const auto bind  = [&](Id id, Bytes offset) {
      if (id >= first_retained_ && id - first_retained_ < t_.plan.retained_slab_used.size())
        t_.plan.retained_slab_used[id - first_retained_] = true;
      t_.Event(Bind, id);
      t_.plan.events.back().plane = TransientPlane{name, extent, offset, bytes};
      return id;
    };
    if (!exact_) {
      for (auto& [id, used] : slabs_) {
        const auto end = Add(Align(used, Arena::kDefaultAlignment), bytes);
        if (end <= t_.plan.ranges[id].allocation.bytes) {
          used = end;
          t_.Event(Reuse, id);
          return bind(id, end - bytes);
        }
      }
    }
    const auto capacity = exact_                          ? Align(bytes, Arena::kDefaultAlignment)
                          : bytes <= Arena::kMinSlabBytes ? Arena::kMinSlabBytes
                                                          : Align(bytes, Arena::kSlabQuantumBytes);
    const auto id       = t_.Allocate(name, capacity, Buffer, extent);
    slabs_.emplace_back(id, bytes);
    return bind(id, 0);
  }

  /// Give back a single completed exact slab while the other film planes remain in use.
  void Release(Id id) {
    t_.Retire(id);
    t_.Finish();
    std::erase_if(slabs_, [id](const auto& slab) { return slab.first == id; });
  }

  void PrepareFilm(Bytes bytes) {
    if (std::ranges::any_of(slabs_, [&](const auto& slab) {
          return !slab.second && t_.plan.ranges[slab.first].allocation.bytes >= bytes;
        }))
      return;
    std::erase_if(slabs_, [&](const auto& slab) {
      if (slab.second) return false;
      t_.Retire(slab.first);
      return true;
    });
  }

  /// Post rewinds to the mark after Film Print. Packed film planes stay occupied.
  void Mark() { mark_ = CaptureMark(); }

  /// Preserve earlier allocations when a pass releases only its horizontal results.
  auto CaptureMark() const -> std::vector<Bytes> {
    std::vector<Bytes> offsets;
    offsets.reserve(slabs_.size());
    for (auto [id, used] : slabs_) offsets.push_back(used);
    return offsets;
  }

  void Rewind() { RewindToMark(mark_); }

  /// Exact allocations each own a slab. Packed allocations return only their suffix.
  void RewindToMark(std::span<const Bytes> mark) {
    for (Id i = 0; i < slabs_.size(); ++i) {
      auto& [id, used]   = slabs_[i];
      const Bytes before = i < mark.size() ? mark[i] : 0;
      if (used == before) continue;
      if (exact_)
        t_.Retire(id);
      else {
        t_.Event(LastUse, id);
        t_.Event(Retain, id);
        used = before;
      }
    }
    if (exact_) {
      t_.Finish();
      slabs_.resize(mark.size());
    }
  }

 private:
  InputTrace&                       t_;
  bool                              exact_;
  Id                                first_retained_ = 0;
  std::vector<std::pair<Id, Bytes>> slabs_;
  std::vector<Bytes>                mark_;
};

/// The same pools and parameter slots span scene and display work in a single recording.
class SceneStorage {
 public:
  SceneStorage(InputTrace& events, ParameterArena<ParameterStorage>& arena, bool exact_release,
               Extent2D extent)
      : trace(events),
        parameters(arena),
        exact(exact_release),
        render(extent),
        textures(events),
        scratch(events, exact) {}

  InputTrace&                       trace;
  ParameterArena<ParameterStorage>& parameters;
  bool                              exact;
  Extent2D                          render;
  Textures                          textures;
  TransientStorage                  scratch;

  void                              DummyLut() {
    if (!dummy_lut_) dummy_lut_ = trace.Allocate("Unused LUT binding", 16);
  }
  void DummyColor() {
    if (!dummy_color_) dummy_color_ = trace.Image("Unused scene binding", {1, 1});
  }
  void DummyImages() {
    DummyColor();
    if (!dummy_mask_) dummy_mask_ = trace.Allocate("Unused mask binding", 1, R8, {1, 1});
  }

  void Upload(std::string_view name, Bytes bytes) {
    const auto id = trace.Allocate(name, bytes);
    trace.Stage(bytes);
    trace.Event(Read, id);
  }

  const SpatialReferences* references = nullptr;

  void                     Clarity(const NodeId& owner, const GradeNeighborParams& params) {
    const auto* ref   = references ? references->FindClarity(owner) : nullptr;
    const auto plan  = MakeClarityPyramidPlan(params);
    const auto plane = [&](int level, Bytes channels = 1) {
      scratch.Plane(
          "Clarity",
          {ClarityLevelExtent(render.width, level), ClarityLevelExtent(render.height, level)},
          channels * sizeof(float));
    };
    const bool sample = ref && !ref->build;
    const int  guide  = sample ? ref->guide_levels : plan.deepest_level;
    if (guide)
      for (int i = 0; i <= guide; ++i) plane(i);
    if (sample) {
      const Extent2D grid{ref->Storage().width, ref->Storage().height};
      trace.Event(Read, trace.Allocate("Clarity reference", Size(grid, 4), R32f, grid, true));
      plane(ref->local_level, 2);
    } else {
      for (int i = plan.deepest_level; i >= plan.gain_level; --i) plane(i, 2);
      plane(plan.gain_level, 2);
      if (ref) textures.Take("Clarity reference", R32f, ref->Storage());
    }
    for (int i = sample ? ref->local_level - 1 : plan.band_low; i >= 0; --i) {
      if (i) plane(i, 2);
      if (plan.snap_weights[i] != 0.f)
        for (int offset : {0, 1, 2, 3, 2, 1}) plane(i + offset);
    }
  }

  /// Film uses distinct table ports once each. Grade may look up the same key repeatedly.
  void Table(std::string_view name, Bytes bytes, ContentKey key = {}) {
    const auto found = std::ranges::find(luts_, key, &LutEntry::key);
    if (!key.Empty() && found != luts_.end()) {
      trace.Event(Read, found->id);
      std::rotate(found, found + 1, luts_.end());
      return;
    }

    while (!luts_.empty() && Add(lut_bytes_, bytes) > VulkanBackend::kDefaultLutByteBudget) {
      const auto id = luts_.front().id;
      lut_bytes_ -= trace.plan.ranges[id].allocation.bytes;
      trace.Retire(id);
      luts_.erase(luts_.begin());
    }
    const auto id = trace.Cache(name, bytes);
    trace.Stage(bytes);
    luts_.push_back({key, id});
    lut_bytes_ = Add(lut_bytes_, bytes);
    trace.Event(Read, id);
  }

  /// Allocate or reuse staging for a blocking read. The previous band can still be on the host.
  auto Readback(std::string_view name, Bytes bytes, std::optional<Id> busy = {}) -> Id;
  void DownloadImage(Id source, Extent2D extent);
  void Output(Id display, const ExecutionPlan& plan, bool download);

 private:
  std::optional<Id> dummy_lut_, dummy_color_, dummy_mask_;
  std::vector<Id>   downloads_;
  struct LutEntry {
    ContentKey key;
    Id         id;
  };
  std::vector<LutEntry> luts_;
  Bytes                 lut_bytes_ = 0;
};

/// Run the production write sequence without creating Vulkan objects or touching the workspace.
auto TraceDisplay(SceneStorage& storage, const ExecutionPlan& plan, const PipelineDocument& doc,
                  const FrameSceneBinding& scene, Id scene_input, SceneWorkMember member,
                  const std::function<Id()>& acquire, bool persist) -> Id;
}  // namespace altraw::memory
