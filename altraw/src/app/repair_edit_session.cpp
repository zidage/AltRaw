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
#include "edit/history/mini_git_working_history.hpp"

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
  pending_.push_back(std::move(release));
  Poll();
}

void RepairEditSession::Poll() { Drain(false); }

void RepairEditSession::Drain(bool wait) {
  CheckOpen();
  if (failure_) std::rethrow_exception(failure_);
  try {
    while (!pending_.empty()) {
      if (!running_.valid()) running_ = pending_.front()();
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
