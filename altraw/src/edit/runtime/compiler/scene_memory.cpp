//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "scene_memory.hpp"

#include <algorithm>
#include <bit>
#include <map>
#include <optional>
#include <set>
#include <tuple>
#include <variant>

#include "edit/graph/adjustment_ownership.hpp"
#include "edit/graph/diffusion_filter_model.hpp"
#include "edit/graph/drt_node_model.hpp"
#include "edit/operators/models/builtin_type_ids.hpp"
#include "edit/runtime/ai_mask_coverage_work.hpp"
#include "edit/runtime/clarity_pyramid_plan.hpp"
#include "edit/runtime/compiled_grade_mask.hpp"
#include "edit/runtime/develop_demosaic.hpp"
#include "edit/runtime/diffusion_filter_plan.hpp"
#include "edit/runtime/grade_lut.hpp"
#include "edit/runtime/local_tone_plan.hpp"
#include "edit/runtime/mask_composition.hpp"
#include "edit/runtime/result_persistence.hpp"
#include "edit/runtime/vulkan/vulkan_drt_pass.hpp"
#include "gpu/transient_buffer_arena.hpp"
#include "vulkan/vulkan_local_tone_kernels.hpp"
#include "vulkan/vulkan_sharpen_kernels.hpp"

namespace altraw::memory {
namespace {
using Pass = GpuPassKind;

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

/// Reproduce the ordered bump allocations of one Grade operation without device addresses.
class GradeScratch {
 public:
  GradeScratch(InputTrace& trace, bool exact) : t_(trace), exact_(exact) {}
  void Plane(std::string_view name, Extent2D extent, Bytes stride) {
    using Arena      = TransientBufferArena<VulkanBackend>;
    const auto bytes = Size(extent, stride);
    if (!exact_) {
      for (auto& [id, used] : slabs_) {
        const auto end = Add(Align(used, Arena::kDefaultAlignment), bytes);
        if (end <= t_.plan.ranges[id].allocation.bytes) {
          used = end;
          t_.Event(Reuse, id);
          return;
        }
      }
    }
    const auto capacity = exact_                          ? Align(bytes, Arena::kDefaultAlignment)
                          : bytes <= Arena::kMinSlabBytes ? Arena::kMinSlabBytes
                                                          : Align(bytes, Arena::kSlabQuantumBytes);
    slabs_.emplace_back(t_.Allocate(name, capacity), bytes);
  }

  void Rewind() {
    for (auto& [id, used] : slabs_) {
      if (!used) continue;
      if (exact_)
        t_.Retire(id);
      else {
        t_.Event(LastUse, id);
        t_.Event(Retain, id);
        used = 0;
      }
    }
    if (exact_) {
      t_.Finish();
      slabs_.clear();
    }
  }

 private:
  InputTrace&                       t_;
  bool                              exact_;
  std::vector<std::pair<Id, Bytes>> slabs_;
};

/// Allocation events for the active encoders. Physical ranges are independent of logical
/// FrameWork values, which can alias a lease or successively use the same member.
class SceneTrace {
 public:
  SceneTrace(InputTrace& trace, const ExecutionPlan& plan, const BoundScene& bound,
             const PipelineDocument& document, const PipelineApplyRequest& request,
             const LutResourceResolver& resources)
      : t_(trace),
        plan_(plan),
        bound_(bound),
        work_(bound.Work()),
        doc_(document),
        request_(request),
        resources_(resources),
        extent_(plan.geometry.render_extent),
        exact_(request.role == ExecutorRole::Batch),
        persist_(ResultPersistenceScopeForRole(request.submission.metadata.frame_role) ==
                 ResultPersistenceScope::AllCurrentResults),
        textures_(trace),
        scratch_(trace, exact_),
        values_(work_.values.size()),
        members_(bound.SlotCount() + 1) {}

  void Run(const SceneMemoryBindings& bindings, const std::map<GraphValueId, Bytes>& leases = {}) {
    masks_           = bindings.masks;
    t_.stage         = "Scene input";
    const auto bytes = Size(extent_, 16);
    if (bindings.capacity) {
      for (Id member = 0; member < members_.size(); ++member) {
        if (member == bound_.SlotCount() && (exact_ || !bindings.keep_spare)) break;
        const auto capacity = bindings.capacity(SceneWorkMember{member});
        if (capacity >= bytes) AcquireMember(member, "Warm scene member", capacity, true);
      }
    }
    std::map<Bytes, Id> handles;
    for (Id i = 0; i < work_.values.size(); ++i) {
      const auto& value = work_.values[i];
      if (value.leased) {
        const auto handle         = leases.at(value.id);
        const auto [it, inserted] = handles.try_emplace(handle);
        if (inserted)
          it->second = t_.Allocate("Published image", value.bytes,
                                   value.resource.format == WorkFormat::R8 ? R8 : Rgba32f,
                                   value.resource.extent, true);
        else {
          const auto& allocation = t_.plan.ranges[it->second].allocation;
          if (allocation.extent != value.resource.extent ||
              allocation.storage != (value.resource.format == WorkFormat::R8 ? R8 : Rgba32f))
            throw std::runtime_error("Incompatible descriptions for one published image");
          t_.Event(Alias, it->second, i);
        }
        // The cache keeps its own reference when a pass returns an alias.
        textures_.Adopt(it->second);
        values_[i] = it->second;
        if (value.id == plan_.develop_output) t_.plan.ap1 = it->second;
        t_.Event(Bind, values_[i], i);
      } else if (value.id == plan_.develop_output) {
        values_[i] = t_.plan.ap1;
        textures_.Adopt(t_.plan.ap1);
        t_.Event(Bind, values_[i], i);
      }
    }
    for (Id position = 0; position < work_.steps.size(); ++position) {
      const auto& step = work_.steps[position];
      const auto& pass = plan_.passes.at(step.pass);
      const auto  kind = pass.kind;
      if (kind == Pass::DisplayToAp1 || kind < Pass::MaskEvaluate) continue;
      t_.stage = GpuPassKindName(kind);
      t_.step  = position;
      if (kind == Pass::Drt) {
        if (exact_) {
          Complete();
          RetireMembers(bound_.DisplayInputs(position));
          textures_.ReleaseIdle();
        }
        t_.Event(DisplayEntry);
      }
      for (const auto read : step.reads) {
        // The geometry port defines the mask grid. Only the range port samples scene pixels.
        if (kind == Pass::MaskEvaluate &&
            pass.inputs.at(read.input).expected_kind == CompiledValueKind::SourceRgb)
          continue;
        ReadValue(read.value);
      }
      if (kind == Pass::MaskUnion)
        Union(pass, step);
      else if (kind == Pass::MaskEvaluate)
        Mask(pass, step);
      else if (kind == Pass::PrimaryColorGrade || kind == Pass::GradeAdjust)
        Grade(pass, step);
      else if (kind == Pass::DiffusionFilter) {
        WriteMembers(step);
        Diffusion();
      } else if (IsMixerPass(kind)) {
        DummyImages();
        WriteMembers(step);
        if (!status_) status_ = t_.Allocate("Mixer status", sizeof(std::uint32_t));
        t_.Event(Bind, status_);
        pending_ = true;
      } else if (kind != Pass::Drt) {
        t_.owner = "Scene encoder";
        throw std::runtime_error("Missing scene allocation description");
      }
      for (auto index : step.last_reads) {
        const auto& v = work_.values[index];
        if (!values_[index]) continue;
        t_.Event(LastUse, values_[index], index);
        if (v.resource.storage == WorkStorage::Image && !v.leased && (exact_ || !persist_))
          textures_.Return(*values_[index]);
      }
    }
    Observe();
    if (exact_ || pending_) Complete();
    if (exact_) {
      RetireMembers({});
      textures_.ReleaseIdle();
    }
  }

 private:
  void ReadValue(Id i) {
    const auto& value = work_.values[i];
    if (!values_[i])
      throw std::logic_error("Missing scene read on " + std::string(value.id.producer.Value()));
    t_.Event(Read, values_[i], i);
  }

  void AcquireMember(Id member, std::string_view name, Bytes bytes, bool existing) {
    ++t_.scene_members;
    t_.scene_bytes   = Add(t_.scene_bytes, bytes);
    members_[member] = t_.Allocate(name, bytes, Buffer, {}, existing);
  }

  void WriteMembers(const WorkStep& step) {
    for (const auto i : step.writes) {
      const auto& value  = work_.values[i];
      const auto  member = static_cast<Id>(bound_.Member(i));
      const auto  name   = value.kind == CompiledValueKind::Contribution    ? "Contribution"
                           : value.kind == CompiledValueKind::AdjustedGrade ? "Adjusted Grade"
                                                                            : "Scene member";
      if (members_[member])
        t_.Event(Reuse, members_[member], i, member);
      else
        AcquireMember(member, name, value.bytes, false);
      values_[i] = members_[member];
      t_.Event(Bind, values_[i], i, member);
    }
  }

  void RetireMembers(const std::vector<bool>& live) {
    for (Id i = 0; i < members_.size(); ++i) {
      auto& id = members_[i];
      if (!id || (i < live.size() && live[i])) continue;
      --t_.scene_members;
      t_.scene_bytes -= t_.plan.ranges[*id].allocation.bytes;
      t_.Drop(*id);
      id.reset();
    }
  }

  void Complete() {
    if (pending_) {
      if (!download_)
        download_ = t_.Allocate("Mixer readback", VulkanStagingBuffers::kMinChunkBytes, Download);
      t_.Event(Read, status_);
      t_.Event(Bind, download_);
      pending_ = false;
    }
    t_.Finish();
  }

  void DummyImages() {
    if (!dummy_color_) dummy_color_ = t_.Image("Unused scene binding", {1, 1});
    if (!dummy_mask_) dummy_mask_ = t_.Allocate("Unused mask binding", 1, R8, {1, 1});
  }

  void Upload(std::string_view name, Bytes bytes) {
    const auto id = t_.Allocate(name, bytes);
    t_.Stage(bytes);
    t_.Event(Read, id);
  }

  void BindMask(Id value, std::optional<Id> alias = {}) {
    if (alias) {
      textures_.Adopt(*alias);
      t_.Event(Alias, alias, value);
      values_[value] = alias;
    } else
      values_[value] = textures_.Take("Mask coverage", R8, extent_);
    t_.Event(Bind, values_[value], value);
  }
  void Coverage(std::string key, const AiMaskCoverageWork& work) {
    t_.owner          = "Mask raster";
    const auto source = work.source.extent;
    if (coverage_.insert(key).second) {
      const auto bytes = Size(source, 1);
      t_.Cache("Mask raster", bytes, R8, source);
      t_.Stage(bytes);
    }
    if (!work.HasEdgeAdjustment()) return;
    key += "/" + std::to_string(std::bit_cast<std::uint32_t>(work.edge.feather_px)) + "/" +
           std::to_string(work.edge.expand_px);
    if (!coverage_.insert(key).second) return;
    const auto dispatch = MakeAiMaskEdgeDispatch(work);
    const auto area     = dispatch.output_extent;
    t_.Cache("Adjusted mask raster", Size(area, 1), R8, area);
    const auto take = [&](InputStorage format, unsigned ordinal) {
      const auto [it, added] = edge_.try_emplace({area.width, area.height, format, ordinal});
      if (added)
        it->second = t_.Allocate(format == R8 ? "Expand" : "Feather rows",
                                 Size(area, format == R8 ? 1 : 4), format, area);
      else
        t_.Event(Reuse, it->second);
    };
    for (unsigned i = 0; i < dispatch.MorphologyWorkTextureCount(); ++i) take(R8, i);
    if (dispatch.HasFeather()) {
      take(R32f, 0);
      const auto bytes = dispatch.feather_weights.size() * sizeof(float);
      const auto id    = t_.Allocate("Feather weights", bytes);
      t_.Stage(bytes);
      t_.Retire(id);
    }
  }

  void Mask(const GpuPassDesc& pass, const WorkStep& step) {
    const auto& mask = RequireMaskModel(doc_, pass.owner, pass.instance.mask_id);
    if (!mask.enabled) return;
    if (!dummy_color_) dummy_color_ = t_.Image("Unused scene binding", {1, 1});
    BindMask(step.writes.at(0));
    if (const auto* ai = std::get_if<AiSegmentationMaskSource>(&mask.source)) {
      t_.owner = "Mask raster";
      Coverage(std::string(ai->asset_key.Value()) + "/" +
                   std::to_string(ai->analysis_extent.width) + "x" +
                   std::to_string(ai->analysis_extent.height),
               MakeAiMaskCoverageWork(ai->descriptor, ai->analysis_extent, ai->edge));
    }
#ifdef ALCEDO_ENABLE_BRUSH_MASK
    if (const auto* brush = std::get_if<BrushMaskSource>(&mask.source)) {
      t_.owner = "Brush raster";
      if (!masks_) throw std::runtime_error("Missing stored Brush raster extent");
      const auto raster = masks_->ReadBrush(brush->state_key);
      if (!raster) throw std::runtime_error("Missing Brush raster");
      const auto& state = raster->state;
      Coverage("brush/" + state.root + "/" + std::to_string(state.reference.width) + "x" +
                   std::to_string(state.reference.height) + "/" + std::to_string(state.side),
               MakeAiMaskCoverageWork(AiMaskCandidateDescriptor(state.raster), state.raster,
                                      {brush->feather_radius, 0}));
    }
#endif
  }

  auto GradeModel(const NodeId& id) const -> const ColorGradeNodeModel& {
    const auto* grade = dynamic_cast<const ColorGradeNodeModel*>(doc_.Graph().FindNode(id));
    if (!grade) throw std::runtime_error("Missing Grade model");
    return *grade;
  }

  void Union(const GpuPassDesc& pass, const WorkStep& step) {
    const auto& model = GradeModel(pass.owner);
    const auto& probe = request_.mask_coverage_probe;
    const auto* relation =
        probe && probe->target == MaskCoverageTarget::Relation && probe->grade_id == pass.owner
            ? &probe->mask_id
            : nullptr;
    const bool cached = relation && bound_.CachedRelation();
    const auto input  = [&](const GraphValueId& source) -> Id {
      for (auto read : step.reads)
        if (work_.values[read.value].id == source) return values_[read.value].value();
      throw std::runtime_error("Missing mask operand");
    };
    if (model.Expression().empty()) {
      if (!cached) {
        std::optional<Id> alias;
        if (step.reads.size() == 1) alias = values_[step.reads.front().value];
        BindMask(step.writes.at(0), alias);
      }
      if (relation && MaskSourceIsEnabled(doc_, pass.owner, *relation)) DisplayProbe();
      return;
    }
    auto expression = PlanMaskComposition<std::optional<Id>>(
        RequireMaskStack(*plan_.FindGrade(pass.owner)), model, relation, cached);
    auto&      nodes = expression.nodes;
    const auto root  = expression.root;
    if (!cached && (!root || nodes[root].source)) {
      std::optional<Id> alias;
      if (root) alias = input(*nodes[root].source);
      BindMask(step.writes.at(0), alias);
    }
    for (Id i = 1; i < nodes.size(); ++i) {
      auto& node = nodes[i];
      if (!node.needed || node.source) continue;
      if (i == root)
        BindMask(step.writes.at(0));
      else
        node.scratch = textures_.Take("Mask expression", R8, extent_);
      for (auto child : {node.left, node.right}) {
        auto& id = nodes[child].scratch;
        if (!id) continue;
        t_.Event(Read, id);
        if (child != expression.selected && child != expression.previous) {
          textures_.Return(*id);
          id.reset();
        }
      }
    }
    if (expression.selected) {
      DisplayProbe();
      for (auto i : {expression.selected, expression.previous})
        if (nodes[i].scratch) {
          t_.Event(Read, nodes[i].scratch);
          textures_.Return(*nodes[i].scratch);
        }
    }
  }

  void DisplayProbe() { t_.Image("Coverage display", extent_); }

  void Sample(Bytes commands) {
    const auto bytes = commands * sizeof(std::uint32_t);
    t_.Allocate("Sample order", std::max<Bytes>(bytes, sizeof(std::uint32_t)));
    if (bytes) t_.Stage(bytes);
    t_.Allocate("Sample sums", kPipelinePointSampleSumCount * sizeof(float));
  }

  void Observe() {
    t_.step  = work_.steps.size();
    t_.stage = "Observations";
    if (auto i = bound_.Sample()) {
      ReadValue(*i);
      Sample(0);
    }
    const auto& probe = request_.mask_coverage_probe;
    if (auto i = bound_.Candidate()) {
      ReadValue(*i);
      const auto& selected = probe->candidate->selection;
      t_.owner             = "Candidate raster";
      Coverage("candidate",
               MakeAiMaskCoverageWork(AiMaskCandidateDescriptor(selected.analysis_extent),
                                      selected.analysis_extent, selected.edge));
      DisplayProbe();
    }
    std::set<Id> observed;
    for (auto i : work_.root_values) {
      if (!observed.insert(i).second) continue;
      const auto& value = work_.values[i];
      if (!values_[i] || value.resource.format != WorkFormat::R8) continue;
      ReadValue(i);
      if (!probe || probe->grade_id != value.id.producer) continue;
      if ((probe->target == MaskCoverageTarget::Grade &&
           value.id == MaskUnionValue(probe->grade_id)) ||
          (probe->target == MaskCoverageTarget::Leaf &&
           value.id == MaskSourceValue(probe->grade_id, probe->mask_id)))
        DisplayProbe();
    }
    for (Id i = 0; i < values_.size(); ++i) {
      const auto& value = work_.values[i];
      if (!values_[i] || !value.retained || value.leased) continue;
      t_.Event(LastUse, values_[i], i);
      if (exact_ && value.id == plan_.develop_output) textures_.Return(*values_[i]);
    }
  }

  void Clarity(const GradeNeighborParams& params) {
    const auto plan  = MakeClarityPyramidPlan(params);
    const auto plane = [&](int level, Bytes channels = 1) {
      scratch_.Plane(
          "Clarity",
          {ClarityLevelExtent(extent_.width, level), ClarityLevelExtent(extent_.height, level)},
          channels * sizeof(float));
    };
    for (int i = 0; i <= plan.deepest_level; ++i) plane(i);
    for (int i = plan.deepest_level; i >= plan.gain_level; --i) plane(i, 2);
    plane(plan.gain_level, 2);
    for (int i = plan.band_low; i >= 0; --i) {
      if (i) plane(i, 2);
      if (plan.snap_weights[i] != 0.f)
        for (int offset : {0, 1, 2, 3, 2, 1}) plane(i + offset);
    }
    scratch_.Rewind();
  }

  void LocalTone(const GradeSchedule& schedule) {
    const auto& g = plan_.geometry;
    const auto  decision =
        DecideLocalTone(persist_, {}, CoversFullEditSpace(g),
                        std::max(extent_.width, extent_.height), extent_.width, extent_.height, g);
    const auto samples =
        local_tone_mapping::BuildSamples(ClampedLocalToneShadow(schedule.shadows_slider),
                                         ClampedLocalToneHighlight(schedule.highlights_slider))
            .size();
    Upload("Local tone samples",
           samples * vulkan::local_tone_kernels::kSampleFloats * sizeof(float));
    for (int level = 0; level < decision.pyramid_level_count; ++level) {
      const Extent2D area{static_cast<unsigned>(decision.widths[level]),
                          static_cast<unsigned>(decision.heights[level])};
      scratch_.Plane("Local tone layers", area, (level ? samples + 1 : 1) * sizeof(float));
      scratch_.Plane("Local tone result", area, sizeof(float));
    }
    if (decision.persist_canonical) {
      textures_.Take("Local tone source", R32f, decision.mask_extent);
      textures_.Take("Local tone reference", R32f, decision.mask_extent);
    }
    scratch_.Rewind();
  }

  void Lut(const ColorGradeNodeModel& grade) {
    t_.owner       = "Grade LUT";
    const auto lut = InspectGradeLut(grade, resources_);
    if (!lut.bytes) {
      if (!dummy_lut_) dummy_lut_ = t_.Allocate("Unused LUT binding", 16);
      return;
    }
    const auto found = std::ranges::find(luts_, lut.key, &LutEntry::key);
    if (found != luts_.end()) {
      t_.Event(Read, found->id);
      std::rotate(found, found + 1, luts_.end());
      return;
    }
    const auto bytes = lut.bytes;
    while (!luts_.empty() && Add(lut_bytes_, bytes) > VulkanBackend::kDefaultLutByteBudget) {
      const auto id = luts_.front().id;
      lut_bytes_ -= t_.plan.ranges[id].allocation.bytes;
      t_.Retire(id);
      luts_.erase(luts_.begin());
    }
    const auto id = t_.Cache("Grade LUT", bytes);
    t_.Stage(bytes);
    luts_.push_back({lut.key, id});
    lut_bytes_ = Add(lut_bytes_, bytes);
    t_.Event(Read, id);
  }

  void Grade(const GpuPassDesc& pass, const WorkStep& step) {
    const auto& schedule  = bound_.Grade(pass.owner);
    const auto& histogram = request_.curve_input_histogram;
    const auto& point     = request_.pipeline_point_sample;
    const bool  curve     = histogram && histogram->grade_id == pass.owner;
    const bool  hls       = point && point->grade_id == pass.owner &&
                     point->stage == PipelineSampleStage::GradeHlsInput;
    const auto observe = [&] {
      Bytes basic = 0, curves = 0;
      for (const auto& op : plan_.FindGrade(pass.owner)->adjustments) {
        if (op.type == type_ids::Curve()) ++curves;
        if (ColorGradeCompileGroupOf(op.type) == ColorGradeCompileGroup::BasicTone) ++basic;
      }
      if (!schedule.alias_to_input && schedule.local_tone_active) basic = 0;
      if (curve) {
        t_.Allocate("Histogram order", std::max<Bytes>(1, basic) * sizeof(std::uint32_t));
        if (basic) t_.Stage(basic * sizeof(std::uint32_t));
        Upload("Histogram counts", kCurveInputHistogramValueCount * sizeof(std::uint32_t));
        if (histogram->with_map)
          t_.Allocate("Curve map",
                      CurveInputMapBytes(CurveInputMapShapeOf(extent_.width, extent_.height)));
      }
      if (hls) Sample(basic + curves);
    };
    Id after = 0;
    if (!schedule.alias_to_input)
      for (Id i = 0; i < schedule.ops.size(); ++i)
        if (schedule.ops[i].kind != CompiledGradeStageKind::Pointwise) after = i + 1;
    if ((curve || hls) && !after) observe();
    if (schedule.alias_to_input) return;
    Bytes commands = 0;
    for (const auto& op : schedule.ops) commands = Add(commands, op.fused_offsets.size());
    if (commands) Upload("Grade order", commands * sizeof(std::uint32_t));
    Lut(GradeModel(pass.owner));
    WriteMembers(step);
    DummyImages();
    for (Id i = 0; i < schedule.ops.size(); ++i) {
      const auto& op = schedule.ops[i];
      if (op.kind == CompiledGradeStageKind::LocalLaplacian) LocalTone(schedule);
      if (op.kind == CompiledGradeStageKind::Neighborhood) {
        const auto behavior = static_cast<AdjustmentBehavior>(op.neighbor.behavior);
        if (behavior == AdjustmentBehavior::Clarity)
          Clarity(op.neighbor);
        else {
          Upload("Detail parameters", sizeof(GradeNeighborParams));
          if (behavior == AdjustmentBehavior::Sharpen) {
            scratch_.Plane("Sharpen rows", extent_, vulkan::sharpen_kernels::kRowBytes);
            scratch_.Rewind();
          } else
            textures_.Return(textures_.Take("Horizontal blur", Rgba32f, extent_));
        }
      }
      if ((curve || hls) && i + 1 == after) observe();
    }
  }

  void Diffusion() {
    const auto strength = doc_.Drt()->Params().DiffusionStrength();
    if (!IsDiffusionFilterActive(strength)) return;
    const auto& g        = plan_.geometry;
    const auto  layout   = MakeDiffusionFilterLayout(DiffusionCanvasExtent(g.full_reference_extent),
                                                     ResolveDiffusionFilterShape(strength));
    const auto  decision = DecideDiffusionScatter(persist_, false, CoversFullEditSpace(g),
                                                  std::max(extent_.width, extent_.height));
    const auto  target   = textures_.Take("Scatter", Rgba16f, layout.extents[0]);
    std::vector<Id> scratch;
    if (layout.level_count > 1) {
      for (unsigned i = 0; i < layout.level_count; ++i) {
        scratch.push_back(textures_.Take("Scatter level", Rgba16f, layout.extents[i]));
        if (i && i + 1 < layout.level_count)
          scratch.push_back(textures_.Take("Scatter sum", Rgba16f, layout.extents[i]));
      }
    }
    for (auto id : scratch) textures_.Return(id);
    if (!decision.persist_canonical) textures_.Return(target);
  }

  InputTrace&                    t_;
  const ExecutionPlan&           plan_;
  const BoundScene&              bound_;
  const FrameWork&               work_;
  const PipelineDocument&        doc_;
  const PipelineApplyRequest&    request_;
  const LutResourceResolver&     resources_;
  Extent2D                       extent_;
  const MaskAssetReader*         masks_ = nullptr;
  bool                           exact_, persist_;
  Textures                       textures_;
  GradeScratch                   scratch_;
  std::vector<std::optional<Id>> values_, members_;
  std::optional<Id>              dummy_lut_, dummy_color_, dummy_mask_, status_, download_;
  bool                           pending_ = false;
  std::set<std::string>          coverage_;
  std::map<std::tuple<unsigned, unsigned, InputStorage, unsigned>, Id> edge_;
  struct LutEntry {
    ContentKey key;
    Id         id;
  };
  std::vector<LutEntry> luts_;
  Bytes                 lut_bytes_ = 0;
};
}  // namespace

void TraceScene(InputTrace& trace, const ExecutionPlan& plan, const BoundScene& bound,
                const PipelineDocument& document, const PipelineApplyRequest& request,
                const LutResourceResolver& resources, const SceneMemoryBindings& bindings) {
  SceneTrace(trace, plan, bound, document, request, resources).Run(bindings);
}
}  // namespace altraw::memory

namespace altraw {
auto DescribeSceneMemory(const ExecutionPlan& plan, const PipelineDocument& document,
                         const PipelineApplyRequest& request, const InputRequirementQuery& query,
                         const SceneMemoryBindings& bindings, const LutResourceResolver& resources)
    -> InputMemoryResult {
  const bool         exact = request.role == ExecutorRole::Batch;
  memory::InputTrace trace(query,
                           exact && request.geometry.resolution.quality == RenderQuality::Export);
  trace.stage = "Scene input";
  trace.owner = "Scene bindings";
  try {
    trace.plan.render = plan.geometry.render_extent;
    trace.plan.output = plan.output_geometry.render_extent;
    memory::ParameterStorage                 storage{trace};
    ParameterArena                           arena(storage);
    std::optional<CurveInputHistogramRecord> histogram;
    std::optional<PipelinePointSampleRecord> point;
    if (auto& h = request.curve_input_histogram)
      histogram.emplace(CurveInputHistogramRecord{h->grade_id, h->with_map});
    if (auto& p = request.pipeline_point_sample) point = PipelinePointSampleRecord::Of(*p);
    const auto& probe   = request.mask_coverage_probe;
    const auto  scope   = ResultPersistenceScopeForRole(request.submission.metadata.frame_role);
    const bool  persist = scope == ResultPersistenceScope::AllCurrentResults;
    const bool  fused   = CombineGeometryAndCamera(
        plan.Contains(GpuPassKind::DisplayToAp1), plan.encode_geometry_resample, exact,
        PersistsGraphValue(scope, plan.geometry_output, plan.sensor_linear_output),
        point && point->stage == PipelineSampleStage::DevelopCameraRgb);
    std::map<GraphValueId, memory::Bytes> leases;
    const BoundScene                      bound(
        arena, plan, document, histogram ? &*histogram : nullptr, point ? &*point : nullptr,
        probe ? &*probe : nullptr, !exact && persist,
        VulkanDrtSceneEncoding(document) == SceneEncoding::AcesccAp1,
        [&](const CompiledPassOutput& output) {
          if (!bindings.lease || !BoundScene::CanBind(plan, output, fused) ||
              !PersistsGraphValue(scope, output.value, plan.sensor_linear_output))
            return false;
          const auto handle = bindings.lease(output);
          if (!handle) return false;
          leases.emplace(output.value, *handle);
          return true;
        });
    if (bound.Writes(plan.develop_output)) trace.plan.ap1 = trace.Image("AP1", trace.plan.render);
    memory::ParameterStorage::CommandContext context;
    arena.UploadDirty(context);
    memory::SceneTrace scene(trace, plan, bound, document, request, resources);
    scene.Run(bindings, leases);
    return {.plan = std::move(trace.plan)};
  } catch (const std::exception& error) {
    return {.stage = trace.stage, .owner = trace.owner, .reason = error.what()};
  }
}
}  // namespace altraw
