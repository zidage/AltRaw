//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "scene_memory.hpp"

#include <algorithm>
#include <bit>
#include <map>
#include <optional>
#include <set>
#include <string_view>
#include <tuple>
#include <variant>

#include "display_memory.hpp"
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
#include "edit/runtime/skin_retouch_cache.hpp"
#include "edit/runtime/vulkan/vulkan_drt_pass.hpp"
#include "gpu/transient_buffer_arena.hpp"
#include "vulkan/vulkan_local_tone_kernels.hpp"
#include "vulkan/vulkan_repair_kernels.hpp"
#include "vulkan/vulkan_sharpen_kernels.hpp"
#include "vulkan/vulkan_skin_retouch_kernels.hpp"

namespace altraw::memory {
namespace {
using Pass = GpuPassKind;

/// Allocation events for the active encoders. Physical ranges are independent of logical
/// FrameWork values, which can alias a lease or successively use the same member.
class SceneTrace {
 public:
  SceneTrace(InputTrace& trace, const ExecutionPlan& plan, const BoundScene& bound,
             const PipelineDocument& document, const PipelineApplyRequest& request,
             const LutResourceResolver& resources, ParameterArena<ParameterStorage>& arena)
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
        storage_(trace, arena, exact_, extent_),
        values_(work_.values.size()),
        members_(bound.SlotCount() + 1) {}

  void Run(const SceneMemoryBindings& bindings, const std::map<GraphValueId, Bytes>& leases = {}) {
    bindings_        = &bindings;
    storage_.references = bindings.references;
    t_.stage         = "Scene input";
    if (!bound_.Writes(plan_.sensor_linear_output))
      storage_.scratch.BindRetained(bindings.slab_capacity);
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
        storage_.textures.Adopt(it->second);
        values_[i] = it->second;
        if (value.id == plan_.display_output) display_ = it->second;
        if (value.id == plan_.develop_output) t_.plan.ap1 = it->second;
        t_.Event(Bind, values_[i], i);
      } else if (value.id == plan_.develop_output) {
        values_[i] = t_.plan.ap1;
        storage_.textures.Adopt(t_.plan.ap1);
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
          storage_.textures.ReleaseIdle();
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
        storage_.DummyImages();
        WriteMembers(step);
        if (!status_) status_ = t_.Allocate("Mixer status", sizeof(std::uint32_t));
        t_.Event(Bind, status_);
        pending_ = true;
      } else if (kind == Pass::Drt) {
        const auto live   = bound_.DisplayInputs(position);
        const auto member = static_cast<Id>(std::ranges::find(live, false) - live.begin());
        auto&      target = members_.at(member);
        const auto input  = std::ranges::find_if(step.reads, [&](const auto& read) {
          return pass.inputs.at(read.input).port.Value() == "image";
        });
        if (input == step.reads.end()) throw std::logic_error("Missing DRT input");
        display_ = TraceDisplay(
            storage_, plan_, doc_, bound_.Scene(input->value), values_.at(input->value).value(),
            SceneWorkMember{member},
            [&] {
              if (!target) AcquireMember(member, "Post work", bytes, false);
              return *target;
            },
            persist_);
        t_.stage = GpuPassKindName(kind);
      } else {
        t_.owner = "Scene encoder";
        throw std::runtime_error("Missing scene allocation description");
      }
      for (auto index : step.last_reads) {
        const auto& v = work_.values[index];
        if (!values_[index]) continue;
        t_.Event(LastUse, values_[index], index);
        if (v.resource.storage == WorkStorage::Image && !v.leased && (exact_ || !persist_))
          storage_.textures.Return(*values_[index]);
      }
    }
    Observe();
    if (exact_ || pending_) Complete();
    if (exact_) {
      RetireMembers({});
      storage_.textures.ReleaseIdle();
    }
    const auto output = t_.plan.output;
    if (request_.sink && (request_.sink->GetWidth() != static_cast<int>(output.width) ||
                          request_.sink->GetHeight() != static_cast<int>(output.height))) {
      t_.step.reset();
      t_.stage = "Presentation";
      t_.Allocate("Display frame", Size(output, 8), Rgba16f, output);
    }
    // RegionTexture also crops a padded detail frame for the viewport, without a host copy.
    if (request_.require_host_output || (request_.sink && extent_ != t_.plan.output)) {
      t_.step.reset();
      t_.plan.boundaries.readback = t_.plan.events.size();
      t_.stage                    = request_.require_host_output ? "Download" : "Presentation";
      t_.owner = "Display";
      if (!display_) throw std::runtime_error("No display image for output");
      storage_.Output(*display_, plan_, request_.require_host_output);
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
      t_.plan.events.back().movable = true;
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
      t_.Event(Read, status_);
      storage_.Readback("Mixer readback", sizeof(std::uint32_t));
      pending_ = false;
    }
    t_.Finish();
  }

  void BindMask(Id value, std::optional<Id> alias = {}) {
    if (alias) {
      storage_.textures.Adopt(*alias);
      t_.Event(Alias, alias, value);
      values_[value] = alias;
    } else
      values_[value] = storage_.textures.Take("Mask coverage", R8, extent_);
    t_.Event(Bind, values_[value], value);
    t_.plan.events.back().movable = !alias && (exact_ || !persist_);
  }
  void Coverage(std::string key, const AiMaskCoverageWork& work, bool resident = false) {
    t_.owner          = "Mask raster";
    const auto source = work.source.extent;
    if (!resident && coverage_.insert(key).second) {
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
    storage_.DummyColor();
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
      if (bindings_->brush_draft) {
        if (const auto extent = bindings_->brush_draft(brush->state_key)) {
          Coverage("draft/" + brush->state_key,
                   MakeAiMaskCoverageWork(AiMaskCandidateDescriptor(*extent), *extent,
                                          {brush->feather_radius, 0}),
                   !exact_);
          return;
        }
      }
      if (!bindings_->masks) throw std::runtime_error("Missing stored Brush raster extent");
      const auto raster = bindings_->masks->ReadBrush(brush->state_key);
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
        node.scratch = storage_.textures.Take("Mask expression", R8, extent_);
      for (auto child : {node.left, node.right}) {
        auto& id = nodes[child].scratch;
        if (!id) continue;
        t_.Event(Read, id);
        if (child != expression.selected && child != expression.previous) {
          storage_.textures.Return(*id);
          id.reset();
        }
      }
    }
    if (expression.selected) {
      DisplayProbe();
      for (auto i : {expression.selected, expression.previous})
        if (nodes[i].scratch) {
          t_.Event(Read, nodes[i].scratch);
          storage_.textures.Return(*nodes[i].scratch);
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
      if (exact_ && value.id == plan_.develop_output) storage_.textures.Return(*values_[i]);
    }
  }

  void LocalTone(const NodeId& owner, const GradeSchedule& schedule) {
    const auto& g = plan_.geometry;
    const auto* refs     = bindings_->references;
    const auto  decision = refs && refs->tone.contains(owner)
                               ? refs->tone.at(owner)
                               : DecideLocalTone(true, {}, CoversFullEditSpace(g),
                                                 std::max(extent_.width, extent_.height),
                                                 extent_.width, extent_.height, g);
    const auto samples =
        local_tone_mapping::BuildSamples(ClampedLocalToneShadow(schedule.shadows_slider),
                                         ClampedLocalToneHighlight(schedule.highlights_slider))
            .size();
    storage_.Upload("Local tone samples",
                    samples * vulkan::local_tone_kernels::kSampleFloats * sizeof(float));
    const Extent2D grid{decision.mask_extent.width, decision.mask_extent.height};
    const auto     read = [&](std::string_view name) {
      const auto id = t_.Allocate(name, Size(grid, 4), R32f, grid, true);
      t_.Event(Read, id);
    };
    if (decision.action == LocalToneAction::SampleCanonical) {
      read("Local tone source");
      read("Local tone reference");
      storage_.scratch.Plane("Local tone source copy", grid, sizeof(float));
      storage_.scratch.Plane("Local tone result copy", grid, sizeof(float));
    }
    if (decision.reuse_source) read("Local tone source");
    for (int level = 0; level < decision.pyramid_level_count; ++level) {
      const Extent2D area{static_cast<unsigned>(decision.widths[level]),
                          static_cast<unsigned>(decision.heights[level])};
      storage_.scratch.Plane("Local tone layers", area, (level ? samples + 1 : 1) * sizeof(float));
      storage_.scratch.Plane("Local tone result", area, sizeof(float));
    }
    if (decision.persist_canonical && decision.action != LocalToneAction::SampleCanonical) {
      if (!decision.reuse_source)
        storage_.textures.Take("Local tone source", R32f, decision.mask_extent);
      storage_.textures.Take("Local tone reference", R32f, decision.mask_extent);
    }
    storage_.scratch.Rewind();
  }

  void Lut(const ColorGradeNodeModel& grade) {
    t_.owner       = "Grade LUT";
    const auto lut = InspectGradeLut(grade, resources_);
    if (!lut.bytes) {
      storage_.DummyLut();
      return;
    }
    storage_.Table("Grade LUT", lut.bytes, lut.key);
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
        storage_.Upload("Histogram counts", kCurveInputHistogramValueCount * sizeof(std::uint32_t));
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
    if (commands) storage_.Upload("Grade order", commands * sizeof(std::uint32_t));
    Lut(GradeModel(pass.owner));
    WriteMembers(step);
    storage_.DummyImages();
    for (Id i = 0; i < schedule.ops.size(); ++i) {
      const auto& op = schedule.ops[i];
      if (op.kind == CompiledGradeStageKind::LocalLaplacian) LocalTone(pass.owner, schedule);
      if (op.kind == CompiledGradeStageKind::Neighborhood) {
        const auto behavior = static_cast<AdjustmentBehavior>(op.neighbor.behavior);
        if (behavior == AdjustmentBehavior::SkinRetouch) {
          namespace skin = vulkan::skin_retouch;
          const auto action = bindings_->references ? bindings_->references->Skin(pass.owner).action
                                                    : SkinReuse::None;
          if (action != SkinReuse::Read) {
            if (action == SkinReuse::Build) {
              storage_.textures.Take("Skin low", Rgba32f, extent_);
              storage_.textures.Take("Skin broad", Rgba32f, extent_);
            }
            if (action != SkinReuse::None)
              storage_.textures.Take("Skin adjusted", Rgba32f, extent_);
            auto& scratch = storage_.scratch;
            skin::Run(
                scratch,
                [&](std::string_view name) {
                  return scratch.Plane(name, extent_, skin::kPixelBytes);
                },
                [](skin::Pass, skin::Scales, skin::Scales) {},
                [&](const auto& mark) { scratch.RewindToMark(mark); }, action != SkinReuse::None,
                action == SkinReuse::Apply);
          }
        } else if (behavior == AdjustmentBehavior::Clarity) {
          storage_.Clarity(pass.owner, op.neighbor);
          storage_.scratch.Rewind();
        } else {
          storage_.Upload("Detail parameters", sizeof(GradeNeighborParams));
          if (behavior == AdjustmentBehavior::Sharpen) {
            storage_.scratch.Plane("Sharpen rows", extent_, vulkan::sharpen_kernels::kRowBytes);
            storage_.scratch.Rewind();
          } else
            storage_.textures.Return(storage_.textures.Take("Horizontal blur", Rgba32f, extent_));
        }
      }
      if ((curve || hls) && i + 1 == after) observe();
    }
  }

  void Diffusion() {
    const auto strength = doc_.Drt()->Params().DiffusionStrength();
    storage_.DummyColor();
    if (!IsDiffusionFilterActive(strength)) return;
    const auto& g        = plan_.geometry;
    const auto  layout   = MakeDiffusionFilterLayout(DiffusionCanvasExtent(g.full_reference_extent),
                                                     ResolveDiffusionFilterShape(strength));
    const auto  decision = DecideDiffusionScatter(persist_, false, CoversFullEditSpace(g),
                                                  std::max(extent_.width, extent_.height));
    const auto      target   = storage_.textures.Take("Scatter", Rgba16f, layout.extents[0]);
    std::vector<Id> scratch;
    if (layout.level_count > 1) {
      for (unsigned i = 0; i < layout.level_count; ++i) {
        scratch.push_back(storage_.textures.Take("Scatter level", Rgba16f, layout.extents[i]));
        if (i && i + 1 < layout.level_count)
          scratch.push_back(storage_.textures.Take("Scatter sum", Rgba16f, layout.extents[i]));
      }
    }
    for (auto id : scratch) storage_.textures.Return(id);
    if (!decision.persist_canonical) storage_.textures.Return(target);
  }

  InputTrace&                    t_;
  const ExecutionPlan&           plan_;
  const BoundScene&              bound_;
  const FrameWork&               work_;
  const PipelineDocument&        doc_;
  const PipelineApplyRequest&    request_;
  const LutResourceResolver&     resources_;
  Extent2D                       extent_;
  const SceneMemoryBindings*                                           bindings_ = nullptr;
  bool                           exact_, persist_;
  SceneStorage                                                         storage_;
  std::optional<Id>                                                    display_;
  std::vector<std::optional<Id>> values_, members_;
  std::optional<Id>                                                    status_;
  bool                           pending_ = false;
  std::set<std::string>          coverage_;
  std::map<std::tuple<unsigned, unsigned, InputStorage, unsigned>, Id> edge_;
};
}  // namespace

void TraceRepairs(InputTrace& t, const ExecutionPlan& plan, const PipelineDocument& document,
                  const SceneMemoryBindings& bindings) {
  if (plan.repair_reads.empty()) return;
  namespace kernels = vulkan::repair_kernels;
  t.stage           = "Spot Healing";
  const auto bytes  = plan.RepairIndexWords() * sizeof(std::uint32_t);
  const auto index  = t.Allocate("Repair tile index", bytes);
  t.Stage(bytes);
  const auto extent = [](RectI r) {
    return Extent2D{std::uint32_t(r.width), std::uint32_t(r.height)};
  };
  const auto&       reads = plan.repair_reads;
  std::vector<bool> missing;
  for (const auto& read : reads) {
    const bool hit = bindings.resident_repair && bindings.resident_repair(read);
    missing.push_back(!hit);
    const auto result = t.Allocate("Repair RGB and coverage", Size(extent(read.target), 16), Buffer,
                                   {}, hit, 1, true);
    t.Event(Retain, result);
  }
  bool download = false;
  for (Id first = 0; first < reads.size();) {
    Id count = 0, heal = 0;
    do {
      const auto i = first++;
      if (!missing[i]) continue;
      ++count;
      const auto& read = reads[i];
      const auto& op   = document.Repairs()[read.operation_index];
      const auto  size = extent(read.target);
      // The texture pool can retain these images until after color conversion.
      t.Image("Repair target", size);
      t.Image("Repair source", extent(read.source));
      t.Image("Repair composite", size);
      t.Retire(t.Allocate("Repair path", op.Target().size_bytes()));
      t.Stage(op.Target().size_bytes());
      t.Retire(t.Allocate("Repair coverage", Size(size, 4)));
      if (op.Mode() == RepairMode::Heal) {
        ++heal;
        t.Retire(t.Allocate("Poisson correction", Size(size, 16)));
      }
    } while (first < reads.size() && reads[first].batch_begin != first);
    if (!count) continue;
    t.Retire(t.Allocate("Repair status", count * sizeof(kernels::Status)));
    if (heal) {
      t.Retire(t.Allocate("Poisson grids", heal * sizeof(kernels::Grid)));
      t.Stage(heal * sizeof(kernels::Grid));
    }
    // One synchronized read at a time. The largest legal batch fits in a single chunk.
    static_assert(65535 * sizeof(kernels::Status) <= VulkanStagingBuffers::kMinChunkBytes);
    if (!download) t.Allocate("Repair reductions", VulkanStagingBuffers::kMinChunkBytes, Download);
    download = true;
    t.Finish();
  }
  t.stage = "Geometry";
  t.Event(Read, index);
  t.Retire(index);
}

void TraceCameraSample(InputTrace& t, const ExecutionPlan& plan) {
  if (!plan.repair_reads.empty() && !IsIdentityResample(plan.geometry))
    t.Image("Original camera sample", t.plan.render);
  t.Allocate("Sample order", sizeof(std::uint32_t));
  t.Allocate("Sample sums", kPipelinePointSampleSumCount * sizeof(float));
}

void TraceScene(InputTrace& trace, const ExecutionPlan& plan, const BoundScene& bound,
                const PipelineDocument& document, const PipelineApplyRequest& request,
                const LutResourceResolver& resources, const SceneMemoryBindings& bindings,
                ParameterArena<ParameterStorage>& arena) {
  SceneTrace(trace, plan, bound, document, request, resources, arena).Run(bindings);
}
}  // namespace altraw::memory

namespace altraw {
auto DescribeSceneMemory(const ExecutionPlan& plan, const PipelineDocument& document,
                         const PipelineApplyRequest& request, const InputRequirementQuery& query,
                         const SceneMemoryBindings& bindings, const LutResourceResolver& resources,
                         RenderAllocationMode mode) -> InputMemoryResult {
  const bool         exact = request.role == ExecutorRole::Batch;
  const bool         banded = exact && request.geometry.resolution.quality == RenderQuality::Export;
  memory::InputTrace trace(query, banded && mode == RenderAllocationMode::QueueReuse, banded);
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
        },
        nullptr, bindings.references);
    trace.stage = "Geometry";
    if (fused ? bound.Writes(plan.develop_output)
              : bound.Runs(plan, GpuPassKind::GeometryResample)) {
      memory::TraceRepairs(trace, plan, document, bindings);
      if (!fused && plan.encode_geometry_resample) trace.Image("Geometry", trace.plan.render);
    }
    if (point && point->stage == PipelineSampleStage::DevelopCameraRgb)
      memory::TraceCameraSample(trace, plan);
    trace.stage = "Scene input";
    if (bound.Writes(plan.develop_output)) trace.plan.ap1 = trace.Image("AP1", trace.plan.render);
    memory::ParameterStorage::CommandContext context;
    arena.UploadDirty(context);
    storage.recording = !exact;
    memory::SceneTrace scene(trace, plan, bound, document, request, resources, arena);
    scene.Run(bindings, leases);
    return {.plan = std::move(trace.plan)};
  } catch (const std::exception& error) {
    return {.stage = trace.stage, .owner = trace.owner, .reason = error.what()};
  }
}
}  // namespace altraw
