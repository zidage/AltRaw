//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "app/repair_edit_session.hpp"

#include <algorithm>
#include <chrono>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "app/pipeline_document_history.hpp"
#include "app/pipeline_history_applier.hpp"
#include "edit/graph/pipeline_document.hpp"
#include "edit/graph/repair_operation.hpp"
#include "edit/history/mini_git_working_history.hpp"
#include "edit/runtime/renderer.hpp"
#include "edit/runtime/vulkan/vulkan_repair_pass.hpp"

namespace altraw {
namespace {
using Direction = PipelineEditApplyDirection;
using Settle    = IEditorHistoryPort::MaskSettle;

auto RepairBatch(std::vector<PipelineEditChange> changes) -> PipelineEditBatch {
  constexpr auto kind = PipelineEditOperationKind::EditRepairs;
  return PipelineEditBatch::Make(kind, std::move(changes), PresentationKeyForOperation(kind));
}
}  // namespace

RepairEditSession::RepairEditSession(IEditorHistoryPort& history, EditorHistoryGuardHandle guard)
    : history_(history), guard_(guard) {
  if (!guard.valid) throw std::invalid_argument("Repair requires an open photo");
  std::string error;
  if (!history_.WithWorkingDocument(
          guard_,
          [&](PipelineDocument&, MiniGitWorkingHistory& working, const Settle&, bool* input_open,
              std::string* detail) {
            if (*input_open) {
              *detail = "Finish the active tool before starting repairs";
              return false;
            }
            version_    = working.graph()->GetActiveVersionId();
            *input_open = true;
            return true;
          },
          &error))
    throw std::runtime_error(error);
}

void RepairEditSession::CheckOpen() const {
  if (!open_) throw std::logic_error("Repair session is closed");
}

void RepairEditSession::Edit(const IEditorHistoryPort::MaskDocumentOp& operation) {
  CheckOpen();
  std::string error;
  const bool  ok = history_.WithWorkingDocument(
      guard_,
      [&](PipelineDocument& document, MiniGitWorkingHistory& working, const Settle& settle,
          bool* input_open, std::string* detail) {
        if (working.graph()->GetActiveVersionId() != version_)
          throw std::logic_error("Repair belongs to a different Version");
        return operation(document, working, settle, input_open, detail);
      },
      &error);
  if (!ok) throw std::runtime_error(error);
}

void RepairEditSession::Enqueue(Release release) {
  CheckOpen();
  if (failure_) std::rethrow_exception(failure_);
  pending_.push_back({std::move(release), {}, {}});
  Poll();
}

auto RepairEditSession::Worker(IEditorImageRenderPort* port, image_id_t image,
                               ImageLoadRequestId request, std::function<void()> ready)
    -> SubmitSearch {
  return [port, image, request, ready = std::move(ready)](Search job) {
    auto promise = std::make_shared<std::promise<RepairChange>>();
    auto result  = promise->get_future();
    if (!port || !port->ScheduleRepair([=, job = std::move(job)](PipelineExecutor& executor) {
          try {
            auto* renderer = executor.InteractiveRenderer();
            if (!renderer || !renderer->LastFrameMemory() ||
                renderer->LastFrameMemory()->image != image ||
                renderer->LastFrameMemory()->session != request.value)
              throw std::runtime_error("No completed frame for this photo");
            const auto* input =
                renderer->SourceCache().FindPrepared(renderer->LastFrameMemory()->source);
            if (!input) throw std::runtime_error("Prepared input is missing for this photo");
            auto& device = renderer->Device();
            device.BeginRender();
            try {
              auto change = job(device, *input);
              device.EndRender();
              device.WaitIdle();
              device.PublishResults();
              promise->set_value(std::move(change));
            } catch (...) {
              device.CancelRender();
              throw;
            }
          } catch (...) {
            promise->set_exception(std::current_exception());
          }
          ready();
        }))
      throw std::runtime_error("The editor render worker is unavailable");
    return result;
  };
}

void RepairEditSession::EnqueueSpot(std::shared_ptr<const RepairDraft> draft, SubmitSearch submit) {
  if (!draft || draft->id.empty()) throw std::invalid_argument("Missing repair draft");
  QueueSearch(std::move(draft), {}, std::move(submit));
}

void RepairEditSession::EnqueueFindSource(std::string id, SubmitSearch submit) {
  QueueSearch({}, std::move(id), std::move(submit));
}

/// Freeze only when the job reaches the front. The worker needs the previous preview
/// through completion, even if the owner cancels or closes the photo in the meantime.
void RepairEditSession::QueueSearch(std::shared_ptr<const RepairDraft> draft, std::string id,
                                    SubmitSearch submit) {
  CheckOpen();
  if (failure_) std::rethrow_exception(failure_);
  Release job = [this, draft, id, submit = std::move(submit)] {
    std::shared_ptr<const PipelineDocument> photo;
    Edit([&](PipelineDocument& document, MiniGitWorkingHistory&, const Settle&, bool*,
             std::string*) {
      photo = document.Freeze();
      return true;
    });
    const auto repairs = photo->Repairs();
    const auto found   = std::ranges::find(repairs, draft ? draft->id : id, &RepairOperation::Id);
    if (bool(draft) != (found == repairs.end()))
      throw std::invalid_argument(draft ? "Duplicate repair ID" : "Selected repair is missing");
    const auto position = static_cast<std::uint32_t>(found - repairs.begin());
    return submit([photo = std::move(photo), draft, position](VulkanRenderDevice&     device,
                                                              const PreparedRawInput& input) {
      if (draft) {
        const auto match =
            FindRepairSource(device, input, *photo, position, draft->path, draft->radius);
        return RepairChange{position,
                            {},
                            RepairOperation{draft->id, draft->path, draft->radius, match.source,
                                            RepairMode::Heal, true}};
      }
      const auto& old = photo->Repairs()[position];
      const auto  match =
          FindRepairSource(device, input, *photo, position, old.Target(), old.Radius());
      return RepairChange{position, old,
                          RepairOperation{std::string(old.Id()),
                                          {old.Target().begin(), old.Target().end()},
                                          old.Radius(),
                                          match.source,
                                          old.Mode(),
                                          old.Enabled()}};
    });
  };
  pending_.push_back({std::move(job), std::move(draft), std::move(id)});
  Poll();
}

auto RepairEditSession::Notice(std::string error) const -> RepairNotice {
  RepairNotice result{open_, Pending(), {}, {}, std::move(error)};
  if (Pending()) {
    result.draft   = pending_.front().draft;
    result.find_id = pending_.front().find_id;
  }
  return result;
}

void RepairEditSession::Poll() { Drain(false); }

void RepairEditSession::Drain(bool wait) {
  CheckOpen();
  if (failure_) std::rethrow_exception(failure_);
  try {
    while (!pending_.empty()) {
      if (!running_.valid()) running_ = pending_.front().run();
      if (!running_.valid()) throw std::runtime_error("Missing repair result");
      if (!wait && running_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
      Preview(running_.get());
      pending_.pop_front();
    }
  } catch (...) {
    failure_ = std::current_exception();
    throw;
  }
}

void RepairEditSession::DiscardPending() {
  pending_.clear();
  running_ = {};
  failure_ = nullptr;
}

auto RepairEditSession::Apply(RepairChange change) -> bool {
  Drain(true);
  return Preview(std::move(change));
}

auto RepairEditSession::Preview(RepairChange change) -> bool {
  bool changed = false;
  Edit([&](PipelineDocument& document, MiniGitWorkingHistory&, const Settle&, bool* input_open,
           std::string* error) {
    if (change.before && change.before == change.after &&
        change.position < document.Repairs().size() &&
        document.Repairs()[change.position] == *change.before)
      return true;
    auto batch = RepairBatch({std::move(change)});
    if (!ApplyPipelineEditBatch(document, batch, Direction::Forward, error)) return false;
    steps_.Push(std::move(batch));
    changed     = true;
    *input_open = true;
    return true;
  });
  return changed;
}

auto RepairEditSession::Step(bool undo) -> bool {
  Drain(true);
  return steps_.Step(undo, [&](const auto& from, const auto& to) {
    Edit([&](PipelineDocument& document, MiniGitWorkingHistory&, const Settle&, bool*,
             std::string*      error) {
      return ApplyPipelineEditBatch(document, *(undo ? from : to),
                                    undo ? Direction::Inverse : Direction::Forward, error);
    });
  });
}

auto RepairEditSession::Finish() -> bool {
  Drain(true);
  return Close(false);
}

void RepairEditSession::FinishAndSwitch(const std::function<void()>& transition) {
  Finish();
  transition();
}

void RepairEditSession::Cancel() {
  DiscardPending();
  Close(true);
}

auto RepairEditSession::Close(bool cancel) -> bool {
  bool committed = false;
  Edit([&](PipelineDocument& document, MiniGitWorkingHistory&, const Settle& settle,
           bool* input_open, std::string* error) {
    if (steps_.CanUndo()) {
      std::vector<PipelineEditChange> changes;
      for (const auto& step : steps_.Applied())
        changes.insert(changes.end(), step->changes.begin(), step->changes.end());
      const auto batch   = RepairBatch(std::move(changes));
      // Reconstruct only the order of references. Compare the actual opening values even
      // when the same ID was removed, reinserted or moved through several positions.
      const auto opening = ResolveRepairOrder(document, batch, Direction::Inverse);
      if (cancel) {
        document.SetRepairs(opening);
      } else if (!std::ranges::equal(opening, document.Repairs(), {},
                                     [](const auto* repair) -> const auto& { return *repair; })) {
        if (!settle(batch, error)) return false;
        committed = true;
      }
    }
    *input_open = false;
    return true;
  });
  open_ = false;
  return committed;
}
}  // namespace altraw
