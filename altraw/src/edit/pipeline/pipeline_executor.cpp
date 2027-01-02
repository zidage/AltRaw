//  Copyright 2025 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "edit/pipeline/pipeline_executor.hpp"

#include <cstddef>
#include <initializer_list>
#include <memory>
#include <optional>
#include <stdexcept>
#include <utility>

#ifdef ALCEDO_ENABLE_BRUSH_MASK
#include <vector>

#include "edit/graph/color_grade_node_model.hpp"
#include "edit/graph/pipeline_document.hpp"
#include "edit/runtime/brush_draft.hpp"
#endif
#include "edit/runtime/mask_coverage_display.hpp"
#include "edit/runtime/mask_coverage_presentation.hpp"
#include "image/image_buffer.hpp"
#ifdef HAVE_VULKAN
#include "edit/runtime/vulkan/vulkan_mask_pass.hpp"
#include "edit/runtime/vulkan/vulkan_renderer.hpp"
#endif

namespace altraw {

namespace {

#ifdef HAVE_VULKAN
/** @brief Renderer of the request role; created on first use. */
template <class RendererType, class Renderers>
auto RoleRenderer(Renderers& renderers, const PipelineApplyRequest& request,
                  const std::shared_ptr<const LutResourceResolver>& lut_resources,
                  const std::shared_ptr<const MaskAssetReader>&     mask_assets,
                  const std::shared_ptr<DenoiseModelSession>&       ai_denoise) -> RendererType& {
  auto& renderer =
      request.role == ExecutorRole::Interactive ? renderers.interactive : renderers.batch;
  if (!renderer) {
    renderer = std::make_shared<RendererType>(request.role, PreparedSourceCache::UnpackFn{},
                                              lut_resources, mask_assets, ai_denoise);
  }
  return *renderer;
}

template <class Renderers>
void ReleaseRoleRenderers(Renderers& renderers) {
  if (renderers.interactive) {
    renderers.interactive->ReleaseBinding();
  }
  if (renderers.batch) {
    renderers.batch->ReleaseBinding();
  }
}

/** @brief Coverage-only presentation on the device of the interactive @p renderer. */
template <class RendererType>
auto PresentInteractiveMaskCoverage(const std::shared_ptr<RendererType>& renderer,
                                    const MaskCoverageSelection&         selection,
                                    MaskCoverageInvertOpacity            mask,
                                    const MaskCoverageFrameIdentity&     identity,
                                    IMaskCoverageSink& sink) -> MaskCoveragePublication {
  if (!renderer || !renderer->PresentedFrameGeometry().has_value()) {
    throw std::runtime_error(
        "Mask coverage display: the editor has not presented a photo frame of the image");
  }
  const MaskCoverageDisplayRequest request{.geometry = *renderer->PresentedFrameGeometry(),
                                           .invert   = mask.invert,
                                           .opacity  = mask.opacity};
  return altraw::PresentMaskCoverage(renderer->Device(), selection, request, identity, sink);
}

template <class Renderers>
auto RoleRendererDeviceBytes(const Renderers& renderers) -> std::size_t {
  std::size_t bytes = 0;
  for (const auto* renderer : {renderers.interactive.get(), renderers.batch.get()}) {
    if (renderer == nullptr) {
      continue;
    }
    const auto resources = renderer->Resources();
    bytes += resources.texture_pool_used_bytes + resources.transient_capacity_bytes +
             resources.parameter_capacity_bytes;
  }
  return bytes;
}
#endif

}  // namespace

PipelineExecutor::PipelineExecutor(ExecutorRole                               role,
                                   std::shared_ptr<const LutResourceResolver> lut_resources,
                                   std::shared_ptr<const MaskAssetReader>     mask_assets,
                                   std::shared_ptr<DenoiseModelSession>       ai_denoise)
    : serves_interactive_(role == ExecutorRole::Interactive),
      serves_batch_(role == ExecutorRole::Batch),
      resolved_accelerator_backend_(altraw::ResolveAcceleratorBackend(accelerator_preference_)),
      lut_resources_(lut_resources ? std::move(lut_resources) : DefaultLutResourceResolver()),
      mask_assets_(mask_assets ? std::move(mask_assets) : DefaultMaskAssetReader()),
      ai_denoise_(ai_denoise ? std::move(ai_denoise) : ProcessAiDenoiseSession()) {}

auto PipelineExecutor::ProcessAiDenoiseSession() -> const std::shared_ptr<DenoiseModelSession>& {
  return ProcessDenoiseModelSession();
}

auto PipelineExecutor::Apply(const PipelineGraphSnapshot& snapshot,
                             std::shared_ptr<ImageBuffer> input,
                             const PipelineApplyRequest&  request) -> std::shared_ptr<ImageBuffer> {
  return Render(snapshot, input, request).pixels;
}

auto PipelineExecutor::ApplyImage(const PipelineGraphSnapshot& snapshot,
                                  std::shared_ptr<ImageBuffer> input,
                                  const PipelineApplyRequest&  request) -> RenderedPipelineImage {
  if (!request.require_host_output) {
    throw std::invalid_argument("PipelineExecutor: an image render requires host output");
  }
  return Render(snapshot, input, request);
}

auto PipelineExecutor::Render(const PipelineGraphSnapshot&        snapshot,
                              const std::shared_ptr<ImageBuffer>& input,
                              const PipelineApplyRequest& request) -> RenderedPipelineImage {
  if (!Serves(request.role)) {
    throw std::invalid_argument("PipelineExecutor: this executor does not serve the request role");
  }
#ifdef HAVE_VULKAN
  if (resolved_accelerator_backend_ == GpuBackendKind::Vulkan) {
    return RoleRenderer<VulkanRenderer>(vulkan_renderers_, request, lut_resources_, mask_assets_,
                                        ai_denoise_)
        .RenderImage(snapshot, input, request);
  }
#endif
  (void)snapshot;
  (void)input;
  throw std::runtime_error("PipelineExecutor: product rendering requires a supported GPU backend");
}

#ifdef ALCEDO_ENABLE_BRUSH_MASK
void PipelineExecutor::PrepareBrushPreview(const std::shared_ptr<const BrushPreview>&    preview,
                                           std::shared_ptr<const PipelineGraphSnapshot>& photo) {
  const auto& renderer = vulkan_renderers_.interactive;
  if (!preview) {
    if (renderer && renderer->DebugDeviceIdentity())
      renderer->Device().Workspace().DiscardBrushDraft();
    displayed_dabs_.reset();
    return;
  }
  if (!renderer || !preview->photo || !preview->last || !photo ||
      preview->photo->ElementId() != photo->ElementId())
    throw std::runtime_error("Brush preview needs the displayed photograph");
  auto&                                device    = renderer->Device();
  auto&                                workspace = device.Workspace();
  auto&                                context   = device.CommandContext();
  auto*                                draft     = workspace.CurrentBrushDraft();
  const auto                           last      = draft ? displayed_dabs_.lock() : nullptr;
  std::vector<const BrushPreviewDabs*> spans;
  auto                                 current = preview->last.get();
  while (current && current != last.get()) {
    spans.push_back(current);
    current = current->previous.get();
  }
  if (!current) {
    workspace.DiscardBrushDraft();
    draft = nullptr;
  }
  if (!spans.empty()) {
    device.BeginCoverageWork();
    try {
      if (!draft) draft = &workspace.BeginBrushDraft(preview->reference, preview->parent, context);
      for (auto it = spans.rbegin(); it != spans.rend(); ++it) {
        if ((*it)->starts_stroke && (*it)->previous) draft->EndStroke();
        if (!draft->Append(context, (*it)->mode, (*it)->samples))
          throw std::runtime_error("Brush preview has no writable grid");
      }
      device.EndCoverageWork();
      displayed_dabs_ = preview->last;
    } catch (...) {
      device.CancelCoverageWork();
      workspace.DiscardBrushDraft();
      throw;
    }
  }
  // The draft key resolves only on this device. It must never enter history or project storage.
  auto document =
      std::make_shared<PipelineDocument>(ClonePipelineDocument(preview->photo->Document()));
  auto* grade = dynamic_cast<ColorGradeNodeModel*>(document->Graph().FindNode(preview->grade));
  if (!grade) throw std::runtime_error("Missing Brush preview grade");
  if (preview->mask) {
    const auto* mask = grade->FindMask(*preview->mask);
    if (!mask) throw std::runtime_error("Missing Brush preview mask");
    auto source      = std::get<BrushMaskSource>(mask->source);
    source.state_key = draft->Key();
    grade->ReplaceMaskSource(*preview->mask, std::move(source));
  } else {
    MaskModel mask;
    mask.id           = BrushPreview::DraftId();
    mask.display_name = "Brush";
    mask.source       = BrushMaskSource{draft->Key(), {}, preview->initial_feather};
    grade->AddMask(std::move(mask), grade->MaskCount());
  }
  photo = PipelineGraphSnapshot::Preview(std::move(document), preview->photo->ElementId(),
                                         preview->photo->Lineage(), preview->photo->Chain());
}
#endif

auto PipelineExecutor::PresentMaskCoverage(const MaskCoverageSelection&     selection,
                                           MaskCoverageInvertOpacity        mask,
                                           const MaskCoverageFrameIdentity& identity,
                                           IMaskCoverageSink& sink) -> MaskCoveragePublication {
  if (!serves_interactive_) {
    throw std::invalid_argument(
        "PipelineExecutor: coverage presentation needs the Interactive role");
  }
#ifdef HAVE_VULKAN
  if (resolved_accelerator_backend_ == GpuBackendKind::Vulkan) {
    return PresentInteractiveMaskCoverage(vulkan_renderers_.interactive, selection, mask, identity,
                                          sink);
  }
#endif
  (void)selection;
  (void)mask;
  (void)identity;
  (void)sink;
  throw std::runtime_error(
      "PipelineExecutor: coverage presentation requires a supported GPU backend");
}

void PipelineExecutor::SetAcceleratorBackendPreference(
    const AcceleratorBackendPreference preference) {
  // Resolve first: an unavailable backend throws and leaves the prior selection in place.
  const auto resolved           = altraw::ResolveAcceleratorBackend(preference);
  accelerator_preference_       = preference;
  resolved_accelerator_backend_ = resolved;
}

auto PipelineExecutor::GetViewportRenderRegion() const -> std::optional<ViewportRenderRegion> {
  if (!frame_sink_) {
    return std::nullopt;
  }
  return frame_sink_->GetViewportRenderRegion();
}

void PipelineExecutor::ReleaseBinding() {
#ifdef HAVE_VULKAN
  ReleaseRoleRenderers(vulkan_renderers_);
#endif
}

void PipelineExecutor::ReleaseInteractiveGpuCaches() {
#ifdef HAVE_VULKAN
  if (vulkan_renderers_.interactive) {
    vulkan_renderers_.interactive->ReleaseDeviceResources();
  }
#endif
}

void PipelineExecutor::ReleaseAiDenoiseSession() { ai_denoise_->Release(); }

auto PipelineExecutor::DeviceResourceBytes() const -> std::size_t {
  std::size_t bytes = 0;
#ifdef HAVE_VULKAN
  bytes += RoleRendererDeviceBytes(vulkan_renderers_);
#endif
  return bytes;
}

};  // namespace altraw
