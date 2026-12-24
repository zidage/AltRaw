//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "app/brush_edit_session.hpp"

#include <QUuid>
#include <chrono>
#include <cmath>
#include <deque>
#include <exception>
#include <future>
#include <stdexcept>
#include <utility>
#include <vector>

#include "app/editor_session_command_queue.hpp"
#include "edit/mask/ai_mask_recipe.hpp"
#include "edit/mask/brush_canonical_sampler.hpp"
#include "edit/runtime/brush_draft.hpp"
#include "edit/runtime/vulkan/vulkan_render_device.hpp"

namespace altraw {
namespace {
struct ReleasedTiles {
  std::vector<BrushTile> tiles;
  std::uint32_t          side;
};

/// Only the render executor touches this workspace. Keep a failed submission visible to Seal.
class BrushRenderer {
 public:
  void Append(const std::shared_ptr<const MaskAssetReader>& reader, Extent2D reference,
              const std::string& parent, BrushStrokeMode mode,
              std::span<const BrushCanonicalSample> samples) {
    if (failure_ || samples.empty()) return;
    try {
      if (!device_) {
        device_ = std::make_unique<VulkanRenderDevice>();
        device_->Workspace().SetMaskAssets(reader);
      }
      auto& workspace = device_->Workspace();
      auto& context   = device_->CommandContext();
      device_->BeginCoverageWork();
      auto* draft = workspace.CurrentBrushDraft();
      if (!draft) draft = &workspace.BeginBrushDraft(reference, parent, context);
      if (!draft->Append(context, mode, samples))
        throw std::runtime_error("Brush draft has no writable grid");
      device_->EndCoverageWork();
    } catch (...) {
      failure_ = std::current_exception();
      if (device_) device_->CancelCoverageWork();
    }
  }

  auto Seal() -> ReleasedTiles {
    if (failure_) std::rethrow_exception(failure_);
    try {
      device_->BeginCoverageWork();
      auto& draft  = *device_->Workspace().CurrentBrushDraft();
      auto  sealed = draft.Seal(device_->CommandContext());
      device_->EndCoverageWork();
      device_->WaitIdle();
      return {sealed.Tiles(), draft.TileSide()};
    } catch (...) {
      failure_ = std::current_exception();
      device_->CancelCoverageWork();
      throw;
    }
  }

  void Reset() {
    device_.reset();
    failure_ = nullptr;
  }

 private:
  std::unique_ptr<VulkanRenderDevice> device_;
  std::exception_ptr                  failure_;
};

struct Release {
  BrushStroke                stroke;
  std::uint64_t              operation;
  std::future<ReleasedTiles> sealed;
};
}  // namespace

struct BrushEditSession::Impl {
  BrushProject                            project;
  Extent2D                                reference;
  std::optional<MaskId>                   mask;
  BrushMaskSource                         source;
  Publish                                 publish;
  std::function<void()>                   notify;
  BrushCanonicalSampler                   sampler;
  std::size_t                             sent = 0;
  bool                                    show_preview = false;
  std::shared_ptr<const BrushPreviewDabs> preview;
  std::string                             preview_parent;
  BrushRenderer                           renderer;
  EditorSessionThreadedCommandExecutor    render;
  EditorSessionThreadedCommandExecutor    writer;
  std::deque<Release>                     pending;
  std::future<std::optional<std::string>> writing;
  std::string                             failure;
  bool                                    restart = false;

  ~Impl() {
    render.Post([this] { renderer.Reset(); });
    render.Shutdown();
    writer.Shutdown();
  }

  /// New samples outlive the sampler's next reallocation on the editor thread.
  void Send(BrushStrokeMode mode, std::span<const BrushCanonicalSample> samples) {
    if (samples.empty()) return;
    auto span = std::make_shared<BrushPreviewDabs>(
        preview, mode, std::vector<BrushCanonicalSample>(samples.begin(), samples.end()));
    if (show_preview) {
      if (!preview) preview_parent = source.state_key;
      preview = span;
    }
    render.Post([this, span, parent = source.state_key] {
      renderer.Append(project.reader, reference, parent, span->mode, span->samples);
    });
    sent += samples.size();
  }

  /// Save the release boundary independently of the next overlapping stroke.
  void Seal(Release& release) {
    auto task =
        std::make_shared<std::packaged_task<ReleasedTiles()>>([this] { return renderer.Seal(); });
    release.sealed = task->get_future();
    render.Post([task] { (*task)(); });
  }

  /// No child can reach storage before its parent has a journal record.
  void WriteNext() {
    if (writing.valid() || pending.empty()) return;
    auto& next = pending.front();
    auto  task = std::make_shared<std::packaged_task<std::optional<std::string>()>>(
        [this, parent = source.state_key, stroke = next.stroke,
         sealed = std::move(next.sealed)]() mutable {
          auto raw = sealed.get();
          return project.put(parent, reference, stroke, raw.tiles, raw.side);
        });
    writing = task->get_future();
    writer.Post([this, task] {
      (*task)();
      notify();
    });
  }

  /// Reset the draft after all earlier readbacks finish.
  void Cancel() {
    if (!sampler.IsOpen()) return;
    sampler.CancelStroke();
    preview.reset();
    render.Post([this] { renderer.Reset(); });
    restart = true;
  }

  /// Repaint only unpublished releases, starting at the last committed source.
  void Retry() {
    if (failure.empty()) throw std::runtime_error("No failed Brush release");
    failure.clear();
    for (auto& release : pending) {
      Send(release.stroke.mode, BrushStrokeSamples(release.stroke));
      Seal(release);
    }
    WriteNext();
  }
};

BrushEditSession::BrushEditSession(BrushProject project, Extent2D reference,
                                   std::optional<MaskId> mask, BrushMaskSource source,
                                   Publish publish, std::function<void()> notify)
    : impl_(std::make_unique<Impl>()) {
  if (!project.reader || !project.put || reference.Empty())
    throw std::invalid_argument("Brush requires project storage and a reference size");
  impl_->project   = std::move(project);
  impl_->reference = reference;
  impl_->mask      = std::move(mask);
  impl_->source    = std::move(source);
  impl_->publish   = std::move(publish);
  impl_->notify    = std::move(notify);
}

BrushEditSession::~BrushEditSession() = default;

auto BrushEditSession::Failed() const -> bool { return !impl_->failure.empty(); }

void BrushEditSession::Poll(bool wait) {
  auto& s = *impl_;
  if (wait && !s.failure.empty()) throw std::runtime_error(s.failure);
  while (s.writing.valid()) {
    if (!wait && s.writing.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    auto& next = s.pending.front();
    try {
      if (auto key = s.writing.get()) {
        BrushMaskSource after{std::move(*key), s.source.placement_translation,
                              s.source.feather_radius};
        s.mask   = s.publish(s.mask, after, next.operation);
        s.source = std::move(after);
      }
    } catch (const std::exception& ex) {
      s.sampler.CancelStroke();
      s.preview.reset();
      s.render.Post([&s] { s.renderer.Reset(); });
      for (auto& item : s.pending) item.sealed = {};
      s.failure = "Brush stroke " + std::to_string(next.operation) + " failed (" + ex.what() +
                  "). Dependent strokes pending retry: " + std::to_string(s.pending.size() - 1);
      throw std::runtime_error(s.failure);
    }
    s.pending.pop_front();
    if (s.pending.empty() && !s.sampler.IsOpen()) s.preview.reset();
    s.WriteNext();
  }
}

auto BrushEditSession::Preview() const -> std::shared_ptr<const BrushPreviewDabs> {
  return impl_->preview;
}

auto BrushEditSession::PreviewFrame(std::shared_ptr<const PipelineGraphSnapshot> photo,
                                    NodeId grade) const -> std::shared_ptr<const BrushPreview> {
  const auto& s = *impl_;
  if (!s.preview) return {};
  return std::make_shared<BrushPreview>(std::move(photo), std::move(grade), s.mask, s.reference,
                                        s.preview_parent, s.preview, s.source.feather_radius);
}

void BrushEditSession::Apply(const BrushInput& input, std::uint64_t operation) {
  auto& s    = *impl_;
  using Kind = BrushInput::Kind;
  if (input.kind == Kind::Retry) return s.Retry();
  if (input.kind == Kind::DiscardFailed) {
    if (!Failed()) throw std::runtime_error("No failed Brush release");
    s.pending.clear();
    s.failure.clear();
    return;
  }
  if (input.kind == Kind::Cancel) return s.Cancel();
  if (Failed()) throw std::runtime_error(s.failure);
  switch (input.kind) {
    case Kind::BeginSelected:
    case Kind::Begin:
      // Bound outstanding downloads. A cancelled draft restarts at the last published key.
      if (s.restart || s.pending.size() >= 3) Poll(true);
      s.restart = false;
      s.show_preview = input.kind == Kind::BeginSelected;
      if (s.show_preview && !s.mask && s.pending.empty()) {
        if (!std::isfinite(input.initial_feather) || input.initial_feather < 0 ||
            input.initial_feather > kAiMaskMaximumFeatherPx)
          throw std::invalid_argument("Invalid Brush feather");
        s.source.feather_radius = input.initial_feather;
      }
      s.sampler.BeginStroke(input.mode, input.point, s.source.placement_translation, input.radius,
                            input.strength, input.hardness);
      s.sent = 0;
      s.Send(input.mode, s.sampler.DraftSamples());
      break;
    case Kind::Resume:
    case Kind::Append:
      if (input.kind == Kind::Resume)
        s.sampler.ResumeReference(input.point);
      else
        s.sampler.AppendReference(input.point);
      s.Send(s.sampler.Mode(), s.sampler.DraftSamples().subspan(s.sent));
      break;
    case Kind::Finish: {
      s.sampler.AppendReference(input.point);
      const auto mode   = s.sampler.Mode();
      auto       stroke = MakeBrushStroke(
          StrokeId{QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString()}, mode,
          s.sampler.FinishStroke());
      s.Send(mode, BrushStrokeSamples(stroke).subspan(s.sent));
      s.pending.push_back({std::move(stroke), operation, {}});
      s.Seal(s.pending.back());
      s.WriteNext();
      break;
    }
    case Kind::Flush:
      Poll(true);
      break;
    default:
      throw std::invalid_argument("Unexpected Brush input");
  }
}
}  // namespace altraw
