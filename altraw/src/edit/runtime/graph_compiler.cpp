//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "edit/runtime/graph_compiler.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "compiler/scene_lowering.hpp"
#include "edit/graph/adjustment_ownership.hpp"
#include "edit/graph/color_grade_node_model.hpp"
#include "edit/graph/drt_node_model.hpp"
#include "edit/graph/i_node_model.hpp"
#include "edit/graph/pipeline_graph.hpp"
#include "edit/mask/mask_model.hpp"
#include "edit/operators/models/operator_type_id.hpp"
#include "edit/runtime/develop_demosaic.hpp"
#include "edit/runtime/local_tone_mapping.hpp"

namespace altraw {
namespace {

constexpr std::size_t kAlign = 256;

auto                  AlignUp(std::size_t value, std::size_t alignment) -> std::size_t {
  return (value + alignment - 1) & ~(alignment - 1);
}

auto PlaneBytes(std::size_t pixels, std::size_t bytes_per_pixel) -> std::size_t {
  return AlignUp(pixels * bytes_per_pixel, kAlign);
}

auto EstimateDevelopTransientBytes(const DevelopCompileSource& source) -> std::size_t {
  if (source.kind == DevelopInputKind::DirectRgb || source.kind == DevelopInputKind::Raster ||
      source.kind == DevelopInputKind::DenoisedRgb) {
    // Raster: uploaded RGBA (at most 16 bytes) + linearized RGB, then the packed copy.
    const auto pixels =
        static_cast<std::size_t>(source.host_extent.width) * source.host_extent.height;
    // Uploaded RGBA + linear RGB + HLR RGB and aligned reduction scalars.
    return PlaneBytes(pixels, 16) + 2 * PlaneBytes(pixels, 12) + 4 * kAlign;
  }
  const std::size_t pixels =
      static_cast<std::size_t>(source.host_extent.width) * source.host_extent.height;
  const std::size_t cfa_u16 = PlaneBytes(pixels, 2);
  const std::size_t cfa_f32 = PlaneBytes(pixels, 4);
  const std::size_t stats   = AlignUp(4 + 16 + 16, kAlign);
  const std::size_t pad     = 64 * kAlign;
  if (source.kind == DevelopInputKind::XTransCfa) {
    // U16 CFA + F32 CFA + green + RGB + HLR RGB. HLR coexists with the RGB plane.
    return cfa_u16 + cfa_f32 + PlaneBytes(pixels, 4) + PlaneBytes(pixels, 12) +
           PlaneBytes(pixels, 12) + stats + pad;
  }
  // Bayer: the larger of the two Bayer methods, Neural Engine with HLR: U16 CFA + F32 CFA + the
  // RGBA canvas + HLR RGB. LMMSE holds less: the CFA code, the difference words (a quarter of a
  // plane), and the three planes of HLR.
  return cfa_u16 + cfa_f32 + PlaneBytes(pixels, 16) + PlaneBytes(pixels, 12) + stats + pad;
}

auto EstimatePeakTransientBytes(const DevelopCompileSource& source) -> std::size_t {
  const std::size_t llf = local_tone_mapping::EstimateLlfTransientBytes(
      static_cast<int>(source.full_reference_extent.width),
      static_cast<int>(source.full_reference_extent.height), kAlign);
  return (std::max)(EstimateDevelopTransientBytes(source), llf);
}

auto MixU64(std::uint64_t hash, std::uint64_t value) -> std::uint64_t {
  hash ^= value;
  hash *= 1099511628211ull;
  return hash;
}

auto MixText(std::uint64_t hash, std::string_view text) -> std::uint64_t {
  hash = MixU64(hash, Fnv1a64(text));
  return MixU64(hash, 0xFFull);
}

auto HashGraphTopology(const PipelineDocument& document) -> std::uint64_t {
  std::uint64_t                  hash = MixU64(14695981039346656037ull, 1);

  std::vector<const INodeModel*> nodes;
  nodes.reserve(document.Graph().Nodes().size());
  for (const auto& node : document.Graph().Nodes()) {
    nodes.push_back(node.get());
  }
  std::sort(nodes.begin(), nodes.end(),
            [](const INodeModel* a, const INodeModel* b) { return a->Id() < b->Id(); });
  for (const auto* node : nodes) {
    hash              = MixText(hash, node->Id().Value());
    hash              = MixText(hash, node->Type().Text());
    // Declared order sets input priority. Storage order of the connections has no meaning.
    for (const auto ports : {node->InputPorts(), node->OutputPorts()}) {
      hash = MixU64(hash, ports.size());
      for (const auto& port : ports) {
        hash = MixText(hash, port.id.Value());
        hash = MixU64(hash, static_cast<std::uint64_t>(port.data_type));
        hash = MixU64(hash, port.required);
      }
    }
    const auto* grade = dynamic_cast<const ColorGradeNodeModel*>(node);
    if (grade != nullptr) {
      // Hidden Color Grades leave the plan, so visibility is plan structure.
      hash = MixU64(hash, grade->Enabled() ? 1 : 0);
      hash = MixU64(hash, grade->AdjustmentCount());
      std::vector<OperatorTypeId> grade_types;
      grade_types.reserve(grade->AdjustmentCount());
      for (std::size_t index = 0; index < grade->AdjustmentCount(); ++index) {
        grade_types.push_back(grade->AdjustmentAt(index).Type());
      }
      for (const auto index : ColorGradeCompileIndexOrder(grade_types)) {
        hash = MixText(hash, grade->AdjustmentIdAt(index).Value());
        hash = MixText(hash, grade->AdjustmentAt(index).Type().Text());
      }
      std::vector<const MaskModel*> masks;
      masks.reserve(grade->MaskCount());
      for (const auto& mask : grade->Masks()) {
        masks.push_back(&mask);
      }
      std::sort(masks.begin(), masks.end(),
                [](const MaskModel* a, const MaskModel* b) { return a->id < b->id; });
      hash = MixU64(hash, masks.size());
      for (const auto* mask : masks) {
        hash = MixText(hash, mask->id.Value());
        hash = MixText(hash, MaskSourceKindText(GetMaskSourceKind(mask->source)));
        // Range presence is plan structure; range values are parameters and enter the Mask
        // result key (result_content_key.cpp), so a range drag keeps the plan.
        hash = MixU64(hash, mask->color_range.has_value() ? 1 : 0);
        hash = MixU64(hash, mask->luminance_range.has_value() ? 1 : 0);
      }
      continue;
    }
    const auto* drt = dynamic_cast<const DrtNodeModel*>(node);
    if (drt == nullptr) {
      continue;
    }
    hash = MixU64(hash, drt->AdjustmentCount());
    for (std::size_t index = 0; index < drt->AdjustmentCount(); ++index) {
      hash = MixText(hash, drt->AdjustmentIdAt(index).Value());
      hash = MixText(hash, drt->AdjustmentAt(index).Type().Text());
    }
  }

  std::vector<const GraphEdge*> edges;
  edges.reserve(document.Graph().Edges().size());
  for (const auto& edge : document.Graph().Edges()) edges.push_back(&edge);
  std::sort(edges.begin(), edges.end(), [](const GraphEdge* a, const GraphEdge* b) {
    return std::tie(a->to_node, a->to_port, a->from_node, a->from_port) <
           std::tie(b->to_node, b->to_port, b->from_node, b->from_port);
  });
  for (const auto* edge : edges) {
    hash = MixText(hash, edge->from_node.Value());
    hash = MixText(hash, edge->from_port.Value());
    hash = MixText(hash, edge->to_node.Value());
    hash = MixText(hash, edge->to_port.Value());
  }
  return hash;
}

void CompileDevelopPasses(ExecutionPlan& plan, const NodeId& develop_id,
                          const DevelopCompileSource& source) {
  using compiler::PushPass;
  // Each Develop step defines a distinct logical value. The encoder owns its private storage.
  std::vector<CompiledPassInput> reads;
  const auto                     step = [&](GpuPassKind kind) {
    const GraphValueId value{develop_id, PortId{"runtime." + std::string{GpuPassKindName(kind)}}};
    PushPass(plan, kind, develop_id, std::move(reads),
                                 {{value, CompiledValueKind::DevelopIntermediate}});
    reads = {{PortId{"input"}, value, CompiledValueKind::DevelopIntermediate}};
  };
  if (source.kind == DevelopInputKind::BayerCfa || source.kind == DevelopInputKind::XTransCfa) {
    step(GpuPassKind::UploadRaw);
    step(GpuPassKind::Linearize);
    step(GpuPassKind::CfaClamp);
    step(GpuPassKind::Demosaic);
  } else {
    step(GpuPassKind::UploadRgb);
  }
  if (source.kind != DevelopInputKind::DirectRgb && source.kind != DevelopInputKind::Raster) {
    step(GpuPassKind::HighlightRecover);
    step(GpuPassKind::InverseCamMulPack);
  }
  PushPass(plan, GpuPassKind::Lens, develop_id, std::move(reads),
           {{plan.sensor_linear_output, CompiledValueKind::SourceRgb}});
  PushPass(plan, GpuPassKind::GeometryResample, NodeId{"geometry"},
           {{PortId{"sensor_linear"}, plan.sensor_linear_output, CompiledValueKind::SourceRgb}},
           {{plan.geometry_output, CompiledValueKind::SourceRgb}});
  // Raster input never uses the camera color transform; DisplayToAp1 writes develop_output.
  PushPass(plan,
           source.kind == DevelopInputKind::Raster ? GpuPassKind::DisplayToAp1
                                                   : GpuPassKind::CameraToAp1,
           develop_id,
           {{PortId{"scene_source"}, plan.geometry_output, CompiledValueKind::SourceRgb}},
           {{plan.develop_output, CompiledValueKind::SceneImage}});
}

auto ResolveDevelopSourceLayout(const PipelineDocument& document, DevelopCompileSource source)
    -> DevelopCompileSource {
  const auto* develop = document.Develop();
  if (develop == nullptr || source.neural_output_extent.Empty()) {
    return source;
  }
  const auto method = develop->Params().Read(
      [&](const DevelopPayload& params) { return ResolveDevelopDemosaicMethod(params, source); });
  if (method != RawDemosaicMethod::NeuralEngine) {
    return source;
  }
  source.develop_output_extent = source.neural_output_extent;
  if (!source.neural_full_reference_extent.Empty()) {
    source.full_reference_extent = source.neural_full_reference_extent;
  }
  return source;
}

}  // namespace

auto GraphCompiler::MakeStaticPlanKey(const PipelineDocument&     document,
                                      const DevelopCompileSource& source,
                                      std::uint32_t backend_capability_version) -> StaticPlanKey {
  StaticPlanKey key;
  // Geometry binds sparse input per frame. Adding or removing a repair keeps this static plan.
  key.topology_hash              = HashGraphTopology(document);
  key.source_layout              = ResolveDevelopSourceLayout(document, source);
  key.backend_capability_version = backend_capability_version;
  key.compile_algorithm_version  = kGradeCompileAlgorithmVersion;
  return key;
}

auto GraphCompiler::CompileStatic(const PipelineDocument&         document,
                                  const DevelopCompileSource&     source,
                                  std::uint32_t                   backend_capability_version,
                                  std::span<const SceneOperation> operations) -> ExecutionPlan {
  return compiler::CompilePlan(
      document, MakeStaticPlanKey(document, source, backend_capability_version), operations);
}

auto compiler::CompilePlan(const PipelineDocument& document, const StaticPlanKey& key,
                           std::span<const SceneOperation> operations) -> ExecutionPlan {
  const auto& source = key.source_layout;
  const auto  scene  = compiler::SceneOrder(document);
  if (source.host_extent.Empty() || source.develop_output_extent.Empty() ||
      source.full_reference_extent.Empty()) {
    throw std::runtime_error("GraphCompiler: source extents must be positive");
  }

  for (const auto extent :
       {source.host_extent, source.develop_output_extent, source.full_reference_extent}) {
    const auto pixels = static_cast<std::uint64_t>(extent.width) * extent.height;
    if (extent.width > INT32_MAX || extent.height > INT32_MAX ||
        pixels > (std::numeric_limits<std::size_t>::max() - 128 * kAlign) / 40) {
      throw std::overflow_error("GraphCompiler: source exceeds working capacity");
    }
  }
  ExecutionPlan plan;
  plan.static_key           = key;
  plan.source               = plan.static_key.source_layout;
  const auto* develop       = document.Develop();
  plan.sensor_linear_output = GraphValueId{develop->Id(), PortId{"sensor_linear"}};
  plan.geometry_output      = GraphValueId{NodeId{"geometry"}, PortId{"scene_source"}};
  plan.develop_output       = GraphValueId{develop->Id(), PortId{"image"}};
  plan.peak_transient_bytes = EstimatePeakTransientBytes(plan.source);

  CompileDevelopPasses(plan, develop->Id(), plan.source);

  compiler::LowerScene(document, plan, scene, operations);
  ValidateExecutionPlan(plan);
  return plan;
}

auto GraphCompiler::Compile(const PipelineDocument& document, const DevelopCompileSource& source,
                            const RenderRequest& request) -> ExecutionPlan {
  auto plan = CompileStatic(document, source);
  BindFrameGeometry(plan, document, request);
  return plan;
}

auto GraphCompiler::NeedsRecompile(const ExecutionPlan& previous, const PipelineDocument& document,
                                   const DevelopCompileSource& source) -> bool {
  return previous.static_key !=
         MakeStaticPlanKey(document, source, previous.static_key.backend_capability_version);
}

}  // namespace altraw
