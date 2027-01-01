//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "edit/geometry/render_request.hpp"
#include "edit/geometry/resolved_render_geometry.hpp"
#include "edit/geometry/types.hpp"
#include "edit/graph/graph_ids.hpp"
#include "edit/mask/mask_id.hpp"
#include "edit/operators/models/operator_type_id.hpp"
#include "edit/runtime/compiled_mask_stack.hpp"
#include "edit/runtime/content_key.hpp"
#include "edit/runtime/develop_compile_source.hpp"
#include "edit/runtime/parameter_binding.hpp"
#include "edit/runtime/pass_kind.hpp"
#include "io/image/export_color_profile_config.hpp"

namespace altraw {

/**
 * @brief Unique compiled-pass identity. Distinguishes repeated kinds within and across nodes.
 *
 * @ref ordinal is the 0-based index among passes with the same @ref kind in the plan.
 */
struct PassInstanceId {
  NodeId        owner;
  GpuPassKind   kind    = GpuPassKind::UploadRaw;
  std::uint32_t ordinal = 0;
  MaskId        mask_id;

  friend auto   operator==(const PassInstanceId& lhs, const PassInstanceId& rhs) -> bool {
    return lhs.owner == rhs.owner && lhs.kind == rhs.kind && lhs.ordinal == rhs.ordinal &&
           lhs.mask_id == rhs.mask_id;
  }
  friend auto operator!=(const PassInstanceId& lhs, const PassInstanceId& rhs) -> bool {
    return !(lhs == rhs);
  }
  friend auto operator<(const PassInstanceId& lhs, const PassInstanceId& rhs) -> bool {
    if (lhs.owner != rhs.owner) {
      return lhs.owner < rhs.owner;
    }
    if (lhs.kind != rhs.kind) {
      return static_cast<std::uint8_t>(lhs.kind) < static_cast<std::uint8_t>(rhs.kind);
    }
    if (lhs.mask_id != rhs.mask_id) {
      return lhs.mask_id < rhs.mask_id;
    }
    return lhs.ordinal < rhs.ordinal;
  }
};

/** @brief Logical type of a compiled value. Used to reject invalid pass input bindings. */
enum class CompiledValueKind : std::uint8_t {
  SceneImage   = 0,  ///< ACEScc AP1.
  Mask         = 1,
  DisplayImage = 2,
  DevelopIntermediate,
  SourceRgb,      ///< Before the Develop color transform.
  LinearAp1,      ///< After diffusion decodes the ACEScc scene.
  AdjustedGrade,  ///< ACEScc AP1 after adjustments and before Mix or mask coverage.
  Contribution,   ///< Weighted change relative to a split in RGB, coverage in the fourth channel.
};

/** @brief One consumer input port bound to a producer value. */
struct CompiledPassInput {
  PortId            port;
  GraphValueId      source;
  CompiledValueKind expected_kind = CompiledValueKind::SceneImage;
};

/** @brief One produced graph value. */
struct CompiledPassOutput {
  GraphValueId      value;
  CompiledValueKind kind = CompiledValueKind::SceneImage;
};

/// A pass writes distinct results. Scratch size is unknown until the operation supplies a bound.
struct GpuPassDesc {
  std::optional<std::size_t>          scratch_bytes;
  /// No destructive input reuse unless the operation explicitly permits the port.
  std::optional<PortId>               in_place_input;
  GpuPassKind                         kind = GpuPassKind::UploadRaw;
  PassInstanceId                      instance;
  NodeId                              owner;
  std::optional<AdjustmentInstanceId> adjustment;
  std::vector<AdjustmentInstanceId>   parameters;
  std::vector<CompiledPassInput>      inputs;
  std::vector<CompiledPassOutput>     outputs;
};

/**
 * @brief Build a compiled pass with identity, owner, and explicit bindings.
 *
 * @param kind GPU operation.
 * @param owner Document node that owns the work.
 * @param ordinal 0-based index among passes of @p kind already in the plan.
 * @param inputs Consumer ports and producer values.
 * @param outputs Produced values.
 * @param adjustment Adjustment instance when the pass is one adjustment; empty otherwise.
 * @param parameters Stable parameter slot ids read by this pass; no GPU addresses.
 * @param mask_id Owning Mask for MaskEvaluate. Empty for other kinds and Union.
 */
[[nodiscard]] inline auto MakeGpuPass(GpuPassKind kind, NodeId owner, std::uint32_t ordinal,
                                      std::vector<CompiledPassInput>      inputs,
                                      std::vector<CompiledPassOutput>     outputs,
                                      std::optional<AdjustmentInstanceId> adjustment = {},
                                      std::vector<AdjustmentInstanceId>   parameters = {},
                                      MaskId mask_id = {}) -> GpuPassDesc {
  GpuPassDesc pass;
  pass.kind       = kind;
  pass.owner      = std::move(owner);
  pass.instance   = PassInstanceId{pass.owner, kind, ordinal, std::move(mask_id)};
  pass.adjustment = std::move(adjustment);
  pass.parameters = std::move(parameters);
  pass.inputs     = std::move(inputs);
  pass.outputs    = std::move(outputs);
  return pass;
}

/** @brief Backend algorithm selected at graph compile time for one grade adjustment. */
enum class CompiledAdjustmentAlgorithm : std::uint8_t {
  Pointwise,
  LocalLaplacian,
  Neighborhood,
};

struct CompiledAdjustment {
  AdjustmentInstanceId        instance_id;
  OperatorTypeId              type;
  CompiledAdjustmentAlgorithm algorithm = CompiledAdjustmentAlgorithm::Pointwise;
};

/** @brief Fused or standalone Grade work produced from the Model list. */
enum class CompiledGradeStageKind : std::uint8_t {
  Pointwise,
  LocalLaplacian,
  Neighborhood,
};

struct CompiledGradeStage {
  CompiledGradeStageKind kind  = CompiledGradeStageKind::Pointwise;
  std::uint32_t          begin = 0;
  std::uint32_t          count = 0;
};

/**
 * @brief Compiled Color Grade node: adjustments, mix/mask bindings, and scene I/O.
 *
 * @ref scene_input is the connected producer value (edge order), not a container index.
 * @ref mask_stack is omitted when the Mask list is empty. @ref mask_output is the Union
 * value when a stack is present.
 */
struct CompiledGradeNode {
  NodeId                           node_id;
  GraphValueId                     scene_input{NodeId{""}, PortId{"image"}};
  GraphValueId                     scene_output{NodeId{""}, PortId{"image"}};
  /// Separate pre-Mix output shared by all references of a participating Grade.
  std::optional<GraphValueId>      adjusted_output;
  std::vector<CompiledAdjustment>  adjustments;
  std::vector<CompiledGradeStage>  stages;
  std::optional<CompiledMaskStack> mask_stack;
  GraphValueId                     mask_output{NodeId{""}, PortId{"mask.union"}};
};

/** @brief One DRT/Post neighborhood adjustment or the display transform. */
enum class CompiledDrtStepKind : std::uint8_t {
  Neighborhood     = 0,
  DisplayTransform = 1,
};

struct CompiledDrtStep {
  CompiledDrtStepKind                 kind = CompiledDrtStepKind::DisplayTransform;
  std::optional<AdjustmentInstanceId> instance_id;
  OperatorTypeId                      type;
  GraphValueId                        input{NodeId{""}, PortId{"image"}};
  GraphValueId                        output{NodeId{""}, PortId{"image"}};
};

/**
 * @brief Compiled DRT/Post node: diffusion filter, display transform, then neighborhood steps.
 *
 * @ref scene_input is the ACEScc AP1 Develop output when the backbone has no Color Grade.
 * The DiffusionFilter pass always decodes @ref scene_input to linear AP1 in @ref scene_linear
 * (and applies the filter when its strength is not 0). The display transform reads only
 * @ref scene_linear.
 */
struct CompiledDrtNode {
  NodeId                          node_id{NodeId{"drt"}};
  GraphValueId                    scene_input{NodeId{"develop"}, PortId{"image"}};
  GraphValueId                    scene_linear{NodeId{"drt"}, PortId{"runtime.scene_linear"}};
  GraphValueId                    scene_output{NodeId{"drt"}, PortId{"runtime.display_base"}};
  GraphValueId                    display_output{NodeId{"drt"}, PortId{"display"}};
  std::vector<CompiledAdjustment> post_adjustments;
  std::vector<CompiledDrtStep>    steps;
};

/**
 * @brief Compiled grade stage-order and fusion rules carried by every static plan.
 *
 * Bumped when the compiled Color Grade stage order or pass fusion rules change so a
 * plan compiled under earlier rules never matches a new lookup. Version 1 compiled
 * Basic Tone + Color as one Pointwise stage before the Local Laplacian stage. Version 2
 * compiles Basic Tone as a Pointwise stage, then the Local Laplacian stage, then Color as
 * a second Pointwise stage (issue #900). Serial Grades keep Mix in their final write.
 * A Grade on a Mixer branch exposes its adjustment once and mixes it separately.
 * Version 3 compiles Skin Retouch before Clarity and Sharpen on each Color Grade.
 */
inline constexpr std::uint32_t kGradeCompileAlgorithmVersion = 3;

/**
 * @brief Identity of a static compiled plan. Parameter values and viewport are omitted.
 *
 * Source layout is the decoded host/develop extents, not ResolvedRenderGeometry.
 */
struct StaticPlanKey {
  std::uint64_t        topology_hash = 0;
  DevelopCompileSource source_layout{};
  std::uint32_t        backend_capability_version = 0;
  std::uint32_t        compile_algorithm_version  = 0;
};

inline auto operator==(const StaticPlanKey& a, const StaticPlanKey& b) -> bool {
  return a.topology_hash == b.topology_hash && a.source_layout == b.source_layout &&
         a.backend_capability_version == b.backend_capability_version &&
         a.compile_algorithm_version == b.compile_algorithm_version;
}

inline auto operator!=(const StaticPlanKey& a, const StaticPlanKey& b) -> bool { return !(a == b); }

inline auto operator<(const StaticPlanKey& a, const StaticPlanKey& b) -> bool {
  if (a.topology_hash != b.topology_hash) {
    return a.topology_hash < b.topology_hash;
  }
  if (a.backend_capability_version != b.backend_capability_version) {
    return a.backend_capability_version < b.backend_capability_version;
  }
  if (a.compile_algorithm_version != b.compile_algorithm_version) {
    return a.compile_algorithm_version < b.compile_algorithm_version;
  }
  if (a.source_layout.kind != b.source_layout.kind) {
    return a.source_layout.kind < b.source_layout.kind;
  }
  if (a.source_layout.host_extent.width != b.source_layout.host_extent.width) {
    return a.source_layout.host_extent.width < b.source_layout.host_extent.width;
  }
  if (a.source_layout.host_extent.height != b.source_layout.host_extent.height) {
    return a.source_layout.host_extent.height < b.source_layout.host_extent.height;
  }
  if (a.source_layout.develop_output_extent.width != b.source_layout.develop_output_extent.width) {
    return a.source_layout.develop_output_extent.width <
           b.source_layout.develop_output_extent.width;
  }
  if (a.source_layout.develop_output_extent.height !=
      b.source_layout.develop_output_extent.height) {
    return a.source_layout.develop_output_extent.height <
           b.source_layout.develop_output_extent.height;
  }
  if (a.source_layout.full_reference_extent.width != b.source_layout.full_reference_extent.width) {
    return a.source_layout.full_reference_extent.width <
           b.source_layout.full_reference_extent.width;
  }
  if (a.source_layout.full_reference_extent.height !=
      b.source_layout.full_reference_extent.height) {
    return a.source_layout.full_reference_extent.height <
           b.source_layout.full_reference_extent.height;
  }
  if (a.source_layout.neural_output_extent.width != b.source_layout.neural_output_extent.width) {
    return a.source_layout.neural_output_extent.width < b.source_layout.neural_output_extent.width;
  }
  if (a.source_layout.neural_output_extent.height != b.source_layout.neural_output_extent.height) {
    return a.source_layout.neural_output_extent.height <
           b.source_layout.neural_output_extent.height;
  }
  if (a.source_layout.neural_full_reference_extent.width !=
      b.source_layout.neural_full_reference_extent.width) {
    return a.source_layout.neural_full_reference_extent.width <
           b.source_layout.neural_full_reference_extent.width;
  }
  if (a.source_layout.neural_full_reference_extent.height !=
      b.source_layout.neural_full_reference_extent.height) {
    return a.source_layout.neural_full_reference_extent.height <
           b.source_layout.neural_full_reference_extent.height;
  }
  if (a.source_layout.downsample_passes != b.source_layout.downsample_passes) {
    return a.source_layout.downsample_passes < b.source_layout.downsample_passes;
  }
  if (a.source_layout.sensor_active_area.x != b.source_layout.sensor_active_area.x) {
    return a.source_layout.sensor_active_area.x < b.source_layout.sensor_active_area.x;
  }
  if (a.source_layout.sensor_active_area.y != b.source_layout.sensor_active_area.y) {
    return a.source_layout.sensor_active_area.y < b.source_layout.sensor_active_area.y;
  }
  if (a.source_layout.sensor_active_area.width != b.source_layout.sensor_active_area.width) {
    return a.source_layout.sensor_active_area.width < b.source_layout.sensor_active_area.width;
  }
  return a.source_layout.sensor_active_area.height < b.source_layout.sensor_active_area.height;
}

/// One observation of a frame. Curve and HLS inputs name a point inside the owning Grade.
enum class FrameReadKind : std::uint8_t {
  Display,
  CameraRgb,
  GradeInput,
  CurveInput,
  HlsInput,
  MaskLeaf,
  MaskRelation,
  MaskUnion,
  MaskCandidate,
  Thumbnail
};

struct FrameRead {
  FrameReadKind kind;
  GraphValueId  source;
  NodeId        owner;
};

/// Decoded texels for one operation in the frame document. Target includes its exterior
/// neighbors. Source includes both taps on each axis with a fractional translation.
struct RepairRead {
  std::size_t operation_index;
  RectI       target;
  RectI       source;
  /// Offset from the first source texel center to the sample for the first target texel.
  Vector2     source_fraction;
  /// Operation and all preceding writes to its two inputs, independent of the viewport.
  ContentKey  content{};
  /// First index of a consecutive group whose operations can run together.
  std::size_t batch_begin = 0;
};

/// Indices and observations for one request only. The static cache holds neither.
struct FrameReads {
  std::vector<FrameRead>   roots;
  std::vector<std::size_t> required_passes;
  /// Grades that run only to observe an intermediate stage. They skip the mask and final write.
  std::vector<std::size_t> observation_only;
  /// An observed Detail or Local Laplacian stage writes a temporary image before sampling.
  std::vector<std::size_t>             observation_writes;
  /// Output to input for zero Mix and identity resampling. No work image belongs to an alias.
  std::map<GraphValueId, GraphValueId> aliases;
  /// Reads backed by a published lease for the duration of this request.
  std::vector<GraphValueId>            held;
  /// Disabled mask leaves are absent from the expression and have no physical binding.
  std::vector<GraphValueId>            disabled_masks;
  /// A relation still evaluates intermediate operands when its final union is cached.
  bool                                 cached_relation = false;
  /// The first display dispatch decodes ACEScc directly from the connected scene.
  bool                                 decode_in_drt = false;
  /// Largest accumulated support on a requested path, before rounding and border clipping.
  std::uint32_t                        margin    = 0;
  std::uint32_t                        alignment = 1;
};

/**
 * @brief Compiled backend work for one graph. Does not own GPU memory.
 *
 * Always includes GeometryResample so a viewport change does not recompile.
 * @ref geometry and @ref encode_geometry_resample are per-frame and are filled by
 * GraphCompiler::BindFrameGeometry. When @ref encode_geometry_resample is false the
 * encoder aliases `geometry.scene_source` onto `develop.sensor_linear` instead of
 * copying a second full-resolution texture.
 *
 * Color Grades are @ref grade_nodes in producer order for lookup. DRT/Post is @ref drt.
 * @ref peak_transient_bytes is a compiler exclusive-stage upper bound for tests.
 * SensorDevelop does not pre-reserve from this field or from prior slab capacity.
 * Finished full-frame planes are released after GPU last-use.
 */
struct ExecutionPlan {
  StaticPlanKey                  static_key{};
  FrameReads                     frame_reads;
  /// Post-Lens reads for the padded view, in document order. Empty on a static plan.
  std::vector<RepairRead>        repair_reads;
  /// Number of 32-bit words for the tile heads and their patch records. Checked before allocation.
  [[nodiscard]] auto             RepairIndexWords() const -> std::size_t;
  static constexpr int           kRepairTileSize = 64;
  std::vector<GpuPassDesc>       passes;
  GraphValueId                   sensor_linear_output{NodeId{"develop"}, PortId{"sensor_linear"}};
  GraphValueId                   geometry_output{NodeId{"geometry"}, PortId{"scene_source"}};
  GraphValueId                   develop_output{NodeId{"develop"}, PortId{"image"}};
  DevelopCompileSource           source{};
  /// The geometry that the passes render: @ref output_geometry, enlarged around a region by the
  /// support of its neighborhood operations (GraphCompiler::BindFrameGeometry, #1492).
  ResolvedRenderGeometry         geometry{};
  bool                           full_edit         = true;
  DocumentGeometryUse            document_geometry = DocumentGeometryUse::ApplyCropAndRotation;
  /// The geometry of the requested render, which the frame presents and returns.
  ResolvedRenderGeometry         output_geometry{};
  /// @ref output_geometry in render pixels of @ref geometry: the part of the display output that
  /// the frame presents and returns. The whole render when @ref geometry is not enlarged.
  RectI                          output_region{};
  bool                           encode_geometry_resample = false;
  /// Bytes per work image on the padded grid. One mask byte and four float channels per scene.
  std::size_t                    mask_bytes               = 0;
  std::size_t                    scene_bytes              = 0;
  std::size_t                    peak_transient_bytes     = 0;
  std::vector<CompiledGradeNode> grade_nodes;
  CompiledDrtNode                drt;
  GraphValueId                   display_output{NodeId{"drt"}, PortId{"display"}};
  std::optional<ExportColorProfileConfig> output_color_override;
  /// Tests only: print material Negative Scan writes its linear AP1 before the display transform
  /// (step 5 of the form) to the display output, so a test can compare the form with the lab
  /// values, which are linear AP1. A render never sets it.
  bool                                    film_scan_linear_output = false;
  /// Tests only: print material Negative Scan reads the scan as the lab, with the terms of rule
  /// 'medium_light_cast' at 0 (`film_negative_scan::WithoutMediumLightCast`), so a test can
  /// compare a scene light other than the balance light with the lab values. A render never sets
  /// it.
  bool                                    film_scan_lab_reading   = false;

  [[nodiscard]] auto                      Contains(GpuPassKind kind) const -> bool {
    for (const auto& pass : passes) {
      if (pass.kind == kind) {
        return true;
      }
    }
    return false;
  }

  /**
   * @brief First pass of @p kind, or -1.
   *
   * Prefer @ref FindPass or @ref PassesOfKind when the kind can repeat.
   */
  [[nodiscard]] auto IndexOf(GpuPassKind kind) const -> int {
    for (int i = 0; i < static_cast<int>(passes.size()); ++i) {
      if (passes[static_cast<std::size_t>(i)].kind == kind) {
        return i;
      }
    }
    return -1;
  }

  /** @brief Every pass of @p kind, in plan order. Empty when the kind is absent. */
  [[nodiscard]] auto PassesOfKind(GpuPassKind kind) const -> std::vector<const GpuPassDesc*> {
    std::vector<const GpuPassDesc*> found;
    for (const auto& pass : passes) {
      if (pass.kind == kind) {
        found.push_back(&pass);
      }
    }
    return found;
  }

  /** @brief Pass with @p id, or null. */
  [[nodiscard]] auto FindPass(const PassInstanceId& id) const -> const GpuPassDesc* {
    for (const auto& pass : passes) {
      if (pass.instance == id) {
        return &pass;
      }
    }
    return nullptr;
  }

  /** @brief Compiled Color Grade with @p id, or null. */
  [[nodiscard]] auto FindGrade(const NodeId& id) const -> const CompiledGradeNode* {
    for (const auto& grade : grade_nodes) {
      if (grade.node_id == id) {
        return &grade;
      }
    }
    return nullptr;
  }

  /// Borrow the frame's patches only when uncached scene geometry needs its sensor input.
  [[nodiscard]] auto RequiredRepairReads(const FrameReads& reads) const
      -> std::span<const RepairRead>;

  /// The ACEScc input selected by the DRT edge, including any disabled Grade aliases.
  [[nodiscard]] auto SceneInputForDrt() const -> GraphValueId { return drt.scene_input; }

  /// First compiled Grade for callers that request a default Grade.
  [[nodiscard]] auto FirstGrade() const -> const CompiledGradeNode* {
    return grade_nodes.empty() ? nullptr : &grade_nodes.front();
  }
};

/**
 * @brief Reject missing producers, duplicate outputs, type mismatches, out-of-order consumers,
 *        and invalid Mask source/Union bindings.
 *
 * @param plan Compiled plan. Does not allocate GPU memory or read parameter values.
 * @throws std::runtime_error when a binding is invalid.
 */
void               ValidateExecutionPlan(const ExecutionPlan& plan);

/**
 * @brief Parameter slots for every compiled Color Grade adjustment and DRT/Post adjustment.
 *
 * Order is compiled Grade order, then DRT/Post. Does not include Develop camera-color.
 * Duplicate (node, instance) pairs are not expected; the compiler assigns unique instance ids.
 */
[[nodiscard]] auto CollectParameterSlotKeys(const ExecutionPlan& plan)
    -> std::vector<ParameterSlotKey>;

/**
 * @brief Remaining pass-input consumers for each produced value.
 *
 * Built from @ref ExecutionPlan::passes inputs. Branch-and-join fixtures and
 * ExactRelease callers consume one remaining count per pass-input reader.
 * Releasing storage is valid only after Remaining() reaches zero and GPU
 * last-use of that value has finished. PlanExecutor ExactRelease follows
 * backbone Grade order and releases each Grade's scene input after that Grade.
 */
class RemainingValueConsumers {
 public:
  /**
   * @brief Count consumers from pass inputs. Values with no consumers are omitted.
   */
  explicit RemainingValueConsumers(const ExecutionPlan& plan);

  /**
   * @brief Decrement the remaining consumer count for @p id.
   * @throws std::runtime_error when @p id has no remaining consumer.
   */
  void               Consume(const GraphValueId& id);

  /** @brief Remaining readers of @p id, or zero when it had none. */
  [[nodiscard]] auto Remaining(const GraphValueId& id) const -> std::uint32_t;

  /** @brief True when @p id had consumers and none remain. */
  [[nodiscard]] auto Exhausted(const GraphValueId& id) const -> bool;

 private:
  std::map<GraphValueId, std::uint32_t> remaining_;
};

}  // namespace altraw
