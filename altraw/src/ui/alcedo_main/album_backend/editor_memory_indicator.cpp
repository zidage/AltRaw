//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "ui/alcedo_main/album_backend/editor_memory_indicator.hpp"

#include <QCoreApplication>
#include <QLocale>
#include <QPointer>
#include <QStringList>
#include <algorithm>
#include <limits>
#include <utility>

namespace altraw::ui {
using enum RenderPlacement;

EditorMemoryIndicator::EditorMemoryIndicator(Submit submit) : submit_(std::move(submit)) {
  settle_.setSingleShot(true);
  settle_.setInterval(160);
  sample_.setInterval(80);
  connect(&settle_, &QTimer::timeout, this, &EditorMemoryIndicator::Refresh);
  connect(&sample_, &QTimer::timeout, this, &EditorMemoryIndicator::Sample);
}

void EditorMemoryIndicator::Bind(EditorSessionController&          session,
                                 EditorSessionRenderSchedulerPort& port, WorkspaceRouter& router,
                                 BackgroundTaskController& tasks) {
  sync_ = [this, &session, &port, &router] {
    if (!submit_) return;
    const bool active =
        router.workspace() == "editor" && session.has_image() && !session.close_in_flight();
    Observe(active ? session.viewport_identity_key() : QString{},
            active ? port.MemoryPreview(session.image_id()) : nullptr,
            active && session.render_busy(), active && session.first_frame_time_ms() >= 0);
  };
  live_ = [&session, &port] { return port.RunningMemory(session.image_id()); };
  connect(&session, &EditorSessionController::StateChanged, this, sync_);
  connect(&session, &EditorSessionController::RenderBusyChanged, this, sync_);
  connect(&session, &EditorSessionController::AdjustmentSnapshotChanged, this, sync_);
  connect(&router, &WorkspaceRouter::RouteChanged, this, sync_);
  connect(&tasks, &BackgroundTaskController::TasksChanged, this,
          [this, &tasks, count = tasks.RunningCount()]() mutable {
            const int next = tasks.RunningCount();
            if (next < count && ready_ && !busy_) settle_.start();
            count = next;
          });
  sync_();
}

void EditorMemoryIndicator::Observe(QString key, Preview preview, bool busy, bool ready) {
  if (!submit_) return;
  const bool photo   = key_ != key;
  const bool changed = photo || preview_.owner_before(preview) || preview.owner_before(preview_);
  ready              = ready && !key.isEmpty() && preview;
  if (!changed && ready == ready_ && busy == busy_) return;
  key_     = std::move(key);
  preview_ = preview;
  busy_    = busy;
  ready_   = ready;
  settle_.stop();
  sample_.stop();
  device_ = swap_ = 0;
  if (changed || !ready_) {
    report_.reset();
    withdrawn_ = pending_;
    again_     = false;
  }
  if (photo) emit PhotoChanged();
  if (busy_ && live_) sample_.start();
  if (ready_ && !busy_) settle_.start();
  emit Changed();
}

void EditorMemoryIndicator::Sample() {
  const auto running = live_();
  const auto swap    = running ? running->swap.load(std::memory_order_relaxed) : 0;
  const auto device  = running ? running->device.load(std::memory_order_relaxed) : 0;
  if (swap == swap_ && device == device_) return;
  swap_   = swap;
  device_ = device;
  emit Changed();
}

void EditorMemoryIndicator::Shutdown() {
  Observe({}, {}, false, false);
  submit_ = {};
  sync_   = {};
  live_   = {};
}

void EditorMemoryIndicator::inspect(bool open) {
  if (open_ == open) return;
  open_ = open;
  if (open && !pending_) Refresh();
  emit Changed();
}

void EditorMemoryIndicator::SwapLimitChanged() {
  withdrawn_ = pending_;
  report_.reset();
  Refresh();
  emit Changed();
}

void EditorMemoryIndicator::Refresh() {
  settle_.stop();
  if (!submit_ || !ready_ || busy_) return;
  if (pending_) {
    again_ = true;
    return;
  }
  pending_ = true;
  if (!submit_([receiver = QPointer(this)](std::optional<EditorMemoryReport> result) {
        QMetaObject::invokeMethod(
            QCoreApplication::instance(),
            [receiver, result = std::move(result)]() mutable {
              if (receiver) receiver->Receive(std::move(result));
            },
            Qt::QueuedConnection);
      }))
    Receive({});
}

void EditorMemoryIndicator::Receive(std::optional<EditorMemoryReport> report) {
  if (sync_) sync_();
  pending_ = false;
  if (!std::exchange(withdrawn_, false) && ready_) report_ = std::move(report);
  if (std::exchange(again_, false) && ready_ && !busy_) settle_.start();
  emit Changed();
}

int EditorMemoryIndicator::Severity() const {
  if (report_ && !busy_) {
    const auto& r      = *report_;
    const auto  status = r.full.status;
    if (status == HostLimit || status == SwapLimit) return 2;
    if (status == UsesSwap || (r.interactive && (r.interactive->current_swap_bytes ||
                                                 (r.interactive->matches_preview &&
                                                  r.interactive->last_frame_swap_peak))))
      return 1;
  }
  return swap_ ? 1 : 0;
}

QString EditorMemoryIndicator::Reason() const {
  if (busy_) return swap_ ? tr("Editing is using swap") : tr("Checking memory");
  if (report_ && report_->full.status == DeviceLimit)
    return tr("Export may exceed the current GPU budget. Memory is checked again at export.");
  if (Severity() == 2) {
    switch (report_->full.status) {
      case HostLimit:
        return tr("Full export exceeds system RAM");
      default:
        return tr("Full export exceeds the swap limit");
    }
  }
  if (swap_ || (report_ && report_->interactive && report_->interactive->current_swap_bytes))
    return tr("Editing is using swap");
  if (!report_)
    return busy_ || pending_ || settle_.isActive() ? tr("Checking memory")
                                                   : tr("Estimate unavailable");
  if (Severity())
    return report_->full.status == UsesSwap ? tr("Export needs swap") : tr("Last frame used swap");
  if (report_->full.status == Fits) return tr("No swap expected");
  return report_->full.status == Busy ? tr("Memory temporarily reserved")
                                      : tr("Estimate unavailable");
}

/// Format the device readings and diagnostics only while the report is open.
QVariantMap EditorMemoryIndicator::Reading() const {
  if (!open_) return {};
  const QLocale locale;
  const auto    size = [&](std::uint64_t n) {
    if (std::cmp_greater(n, (std::numeric_limits<qint64>::max)()))
      return tr("%1 MiB").arg(locale.toString(static_cast<qulonglong>(n >> 20)));
    return locale.formattedDataSize(static_cast<qint64>(n), 1, QLocale::DataSizeIecFormat);
  };
  const auto  text = [](const std::string& s) { return QString::fromStdString(s); };
  QVariantMap out;
  QStringList notes;
  double      scale = 0;
  const auto  bar   = [&](const char* key, std::uint64_t device, std::uint64_t swap,
                       std::uint64_t last) {
    scale = std::max(scale, double(device));
    out.insert(key, QVariantMap{{"device", double(device)},
                                {"deviceText", size(device)},
                                {"swap", double(swap)},
                                {"swapText", size(swap)},
                                {"last", double(last)},
                                {"lastText", size(last)}});
  };
  const bool live = device_ || swap_;
  out["pending"]  = busy_;
  if (live) bar("edit", device_, swap_, 0);
  if (report_) {
    const auto& r = *report_;
    const auto& f = r.full;
    if (r.local_heap < r.heaps.size()) {
      const auto& heap = r.heaps[r.local_heap];
      scale            = std::max(scale, double(heap.heap.size));
      // A separate inference device has its own budget. Never draw its limit on this heap.
      if (heap.headroom && (!f.provider_heap || *f.provider_heap == r.local_heap))
        out["headroom"] = double(*heap.headroom);
    }
    if (r.interactive) {
      const auto& m = *r.interactive;
      if (!live)
        bar("edit", m.device_bytes, m.current_swap_bytes,
            m.matches_preview ? m.last_frame_swap_peak : 0);
      out["earlier"] = !live && !m.matches_preview;
    }
    if (f.peak && !busy_) {
      const auto& p = *f.peak;
      if (p.planned && (f.status == Fits || f.status == UsesSwap)) {
        bar("full", p.planned->device.bytes, p.planned->swap.bytes, 0);
      } else if ((f.status == DeviceLimit || f.status == HostLimit || f.status == SwapLimit) &&
                 p.without_swap.bytes) {
        bar("full", p.without_swap.bytes, 0, 0);
        out["withoutSwap"] = true;
      }
    }
  }
  out["scale"]   = report_ && report_->local_heap < report_->heaps.size() ? scale : 0;
  const auto top = [&](const auto& items) {
    const auto it = std::ranges::max_element(items, {}, &MemoryContributor::bytes);
    if (it != items.end())
      notes << tr("Largest allocation: %1 (%2)").arg(text(it->owner), size(it->bytes));
  };
  const auto stage = [&](const std::string& name, const std::optional<NodeId>& node) {
    if (!name.empty()) notes << tr("Stage: %1").arg(text(name));
    if (node) notes << tr("Node: %1").arg(text(std::string(node->Value())));
  };
  if (!report_) {
    out["problem"] = tr("Estimate unavailable");
  } else {
    const auto& r = *report_;
    const auto& f = r.full;
    if (r.local_heap < r.heaps.size()) {
      const auto& heap = r.heaps[r.local_heap];
      notes << tr("Device capacity: %1").arg(size(heap.heap.size));
      if (heap.headroom) {
        out["available"] = tr("Available GPU memory: %1").arg(size(*heap.headroom));
        notes << out["available"].toString();
      }
      if (heap.host_headroom) notes << tr("Available RAM: %1").arg(size(*heap.host_headroom));
      if (heap.configured_swap)
        notes << tr("Swap limit: %1").arg(size(*heap.configured_swap));
      else if (!heap.unified && heap.swap_policy && heap.swap_policy > heap.held_swap)
        notes << tr("Swap limit: Automatic (%1)").arg(size(heap.swap_policy));
      else
        notes << tr("Swap limit: Automatic");
      if (heap.held_swap) notes << tr("Swap in use: %1").arg(size(heap.held_swap));
      if (heap.pending_swap) notes << tr("Swap reserved: %1").arg(size(heap.pending_swap));
      if (heap.unified)
        notes << tr("Available swap: 0 MiB (unified memory)");
      else if (heap.swap_headroom)
        notes << tr("Available swap: %1").arg(size(*heap.swap_headroom));
      if (f.provider_heap && *f.provider_heap != r.local_heap &&
          *f.provider_heap < r.heaps.size()) {
        const auto& other = r.heaps[*f.provider_heap];
        if (other.headroom)
          notes << tr("%1 available: %2").arg(text(f.provider_device), size(*other.headroom));
      }
    }
    if (r.interactive) {
      const auto& m = *r.interactive;
      notes << tr("Retained in measured use: %1").arg(size(m.retained_bytes))
            << tr("Last frame peak: %1").arg(size(m.last_frame_peak))
            << tr("Last frame swap: %1").arg(size(m.last_frame_swap_peak));
      top(m.contributors);
    } else
      out["measurement"] = text(r.measurement_error);
    out["pending"] = r.pending_request.has_value() || busy_;
    if (f.extent)
      out["extent"] =
          tr("%1 × %2").arg(locale.toString(f.extent->width), locale.toString(f.extent->height));
    if (f.peak) {
      const auto& p = *f.peak;
      notes << tr("Without swap: %1").arg(size(p.without_swap.bytes));
      if (p.planned && (f.status == Fits || f.status == UsesSwap)) {
        const auto& plan = *p.planned;
        notes << tr("Swap peak: %1").arg(size(plan.swap.bytes))
              << tr("Device peak: %1").arg(size(plan.device.bytes));
      } else
        notes << tr("Required device memory, at least %1").arg(size(p.mandatory.bytes));
      stage(p.stage, p.peak_node);
      top(p.contributors);
    }
    QStringList problem;
    if (Severity() == 2 || f.status == DeviceLimit) {
      if (f.deficit) problem << tr("Short by %1").arg(size(*f.deficit));
      if (!f.stage.empty()) problem << text(f.stage);
      if (!f.owner.empty()) problem << text(f.owner);
      if (f.limiting_node) problem << text(std::string(f.limiting_node->Value()));
    }
    if (!f.holder.empty()) problem << tr("Reserved by %1").arg(text(f.holder));
    if (!f.reason.empty()) problem << text(f.reason);
    if (f.swap_witness) notes << tr("Feasible with %1 of swap").arg(size(*f.swap_witness));
    if (out.contains("withoutSwap")) notes.append(problem);
    out["problem"] = problem.isEmpty() ? tr("Estimate unavailable") : problem.join('\n');
  }
  if (scale > 0) out["range"] = tr("0 – %1").arg(size(static_cast<std::uint64_t>(scale)));
  out["details"] = notes.join('\n');
  return out;
}
}  // namespace altraw::ui
