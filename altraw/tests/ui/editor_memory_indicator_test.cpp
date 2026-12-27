//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "ui/alcedo_main/album_backend/editor_memory_indicator.hpp"

#include <gtest/gtest.h>

#include <QCoreApplication>
#include <QPointer>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QTest>
#include <memory>
#include <thread>
#include <utility>

#include "edit/graph/pipeline_document.hpp"
#include "ui/alcedo_main/app_theme.hpp"
#include "ui/alcedo_main/shortcut_registry.hpp"

namespace altraw::ui::test {
namespace {
using enum RenderPlacement;
constexpr std::uint64_t mib = 1ULL << 20;

auto                    Preview() {
  return PipelineGraphSnapshot::Preview(std::make_shared<PipelineDocument>(), 22,
                                                           PipelineLineageId::Next(), {});
}

auto Report(RenderPlacement status) {
  EditorMemoryReport r{22, 11, 7};
  r.full.status = status;
  r.heaps.resize(2);
  r.local_heap         = 1;
  r.heaps[1].heap.size = 12 * 1024 * mib;
  r.interactive        = InteractiveMemoryUsage{.device_bytes         = 3600 * mib,
                                                .current_swap_bytes   = 1200 * mib,
                                                .last_frame_swap_peak = 3200 * mib,
                                                .matches_preview      = true};
  if (status == UsesSwap || status == Fits) {
    r.full.extent = Extent2D{8256, 5504};
    auto& p       = r.full.peak.emplace();
    p.planned     = PlannedMemoryPeaks{.device   = {6600 * mib},
                                       .swap     = {status == Fits ? 0 : 4000 * mib},
                                       .combined = {status == Fits ? 6600 * mib : 10200 * mib},
                                       .device_at_combined = status == Fits ? 6600 * mib : 6200 * mib};
  }
  return r;
}

TEST(EditorMemoryIndicatorTest, LimitOverridesSwapAndBusyDoesNotClaimFailure) {
  auto                   preview = Preview();
  EditorMemoryCompletion finish;
  EditorMemoryIndicator  model([&](EditorMemoryCompletion cb) {
    finish = std::move(cb);
    return true;
  });
  model.Observe("photo", preview, false, true);
  auto publish = [&](EditorMemoryReport r) {
    model.inspect(false);
    EXPECT_TRUE(model.Reading().isEmpty());
    model.inspect(true);
    finish(std::move(r));
    QCoreApplication::processEvents();
  };
  for (auto status : {DeviceLimit, HostLimit, SwapLimit}) {
    auto report         = Report(status);
    report.full.deficit = 64 * mib;
    publish(std::move(report));
    EXPECT_EQ(model.Severity(), status == DeviceLimit ? 1 : 2);
    EXPECT_FALSE(model.Reading().contains("full"));
    EXPECT_TRUE(model.Reading()["problem"].toString().contains("64"));
  }
  for (auto status : {Busy, Unresolved, Fits, UsesSwap}) {
    auto r                            = Report(status);
    r.full.reason                     = "source unavailable";
    r.heaps[1].headroom               = 876 * mib;
    r.interactive->current_swap_bytes = 0;
    publish(r);
    EXPECT_EQ(model.Severity(), 1);
    r.interactive->matches_preview = false;
    publish(r);
    EXPECT_EQ(model.Severity(), status == UsesSwap ? 1 : 0);
    EXPECT_EQ(model.Reading()["edit"].toMap()["last"].toDouble(), 0);
    EXPECT_TRUE(model.Reading()["available"].toString().contains("876"));
    r.interactive.reset();
    publish(r);
    EXPECT_FALSE(model.Reading().contains("edit"));
    if (status == Busy || status == Unresolved) {
      EXPECT_FALSE(model.Reading().contains("full"));
      EXPECT_TRUE(model.Reading()["problem"].toString().contains("source unavailable"));
    }
  }
  auto r = Report(UsesSwap);
  publish(r);
  const auto data = model.Reading();
  EXPECT_EQ(data["scale"].toDouble(), 12288 * mib);
  EXPECT_EQ(data["full"].toMap()["device"].toDouble(), 6600 * mib);
  EXPECT_EQ(data["full"].toMap()["swap"].toDouble(), 4000 * mib);
  EXPECT_EQ(data["edit"].toMap()["last"].toDouble(), 3200 * mib);
  r.full.status                       = Busy;
  r.interactive->last_frame_swap_peak = 0;
  publish(r);
  EXPECT_EQ(model.Severity(), 1);
}

TEST(EditorMemoryIndicatorTest, HigherBudgetChangesOnlyTheForecastAndPreservesTheEdit) {
  auto                   preview = Preview();
  EditorMemoryCompletion finish;
  EditorMemoryIndicator  model([&](EditorMemoryCompletion cb) {
    finish = std::move(cb);
    return true;
  });
  model.Observe("photo", preview, false, true);
  for (auto status : {DeviceLimit, Fits}) {
    model.inspect(true);
    auto report                              = Report(status);
    report.interactive->current_swap_bytes   = 0;
    report.interactive->last_frame_swap_peak = 0;
    report.heaps[1].headroom                 = (status == DeviceLimit ? 6000 : 8000) * mib;
    if (status == DeviceLimit) {
      report.full.peak.emplace().without_swap.bytes = 6600 * mib;
      report.full.deficit                           = 600 * mib;
    }
    finish(std::move(report));
    QCoreApplication::processEvents();
    const auto data = model.Reading();
    model.inspect(false);
    EXPECT_EQ(model.Severity(), 0);
    EXPECT_EQ(model.Reason().contains("current GPU budget"), status == DeviceLimit);
    EXPECT_EQ(data["withoutSwap"].toBool(), status == DeviceLimit);
    EXPECT_EQ(data["edit"].toMap()["device"].toDouble(), 3600 * mib);
    EXPECT_EQ(data["full"].toMap()["device"].toDouble(), 6600 * mib);
    EXPECT_EQ(data["headroom"].toDouble(), (status == DeviceLimit ? 6000 : 8000) * mib);
    EXPECT_TRUE(model.Reading().isEmpty());
  }
}

TEST(EditorMemoryIndicatorTest, UnifiedHeapReportsNoUsefulSwap) {
  EditorMemoryCompletion finish;
  EditorMemoryIndicator  model([&](EditorMemoryCompletion cb) {
    finish = std::move(cb);
    return true;
  });
  const auto             preview = Preview();
  model.Observe("A", preview, false, true);
  model.inspect(true);
  ASSERT_TRUE(finish);
  auto  report         = Report(Fits);
  auto& heap           = report.heaps[report.local_heap];
  heap.unified         = true;
  heap.configured_swap = 512 * mib;
  heap.swap_headroom   = 0;
  report.interactive.reset();
  finish(std::move(report));
  QCoreApplication::processEvents();
  const auto details = model.Reading()["details"].toString();
  EXPECT_TRUE(details.contains("Swap limit: 512"));
  EXPECT_TRUE(details.contains("Available swap: 0 MiB (unified memory)"));
  EXPECT_EQ(model.Severity(), 0);
}

TEST(EditorMemoryIndicatorTest, ChangingLimitDuringInspectionDiscardsOldAdviceAndInspectsAgain) {
  EditorMemoryCompletion finish;
  int                    requests = 0;
  EditorMemoryIndicator  model([&](EditorMemoryCompletion cb) {
    ++requests;
    finish = std::move(cb);
    return true;
  });
  const auto             preview = Preview();
  model.Observe("A", preview, false, true);
  model.inspect(true);
  ASSERT_TRUE(finish);
  finish(Report(SwapLimit));
  model.SwapLimitChanged();
  model.SwapLimitChanged();
  EXPECT_EQ(requests, 1);
  QCoreApplication::processEvents();
  EXPECT_EQ(model.Severity(), 0);
  ASSERT_TRUE(QTest::qWaitFor([&] { return requests == 2; }));
  auto report = Report(Fits);
  report.interactive.reset();
  auto& heap           = report.heaps[report.local_heap];
  heap.configured_swap = 32 * mib;
  heap.held_swap       = 48 * mib;
  heap.pending_swap    = 8 * mib;
  heap.swap_headroom   = 0;
  finish(std::move(report));
  QCoreApplication::processEvents();
  const auto details = model.Reading()["details"].toString();
  EXPECT_TRUE(details.contains("Swap limit: 32"));
  EXPECT_TRUE(details.contains("Swap in use: 48"));
  EXPECT_TRUE(details.contains("Swap reserved: 8"));
  EXPECT_TRUE(details.contains("Available swap: 0"));
  model.SwapLimitChanged();
  EXPECT_EQ(requests, 3);
  EXPECT_FALSE(model.Reading()["details"].toString().contains("Swap limit: 32"));
}

TEST(EditorMemoryIndicatorTest, ReplacementBeforeGuiDeliveryDropsTheOldReport) {
  EditorMemoryCompletion finish;
  EditorMemoryIndicator  model([&](EditorMemoryCompletion cb) {
    finish = std::move(cb);
    return true;
  });
  auto                   preview = Preview();
  for (const QString cause : {"photo", "same-image edit", "Version", "close", "shutdown"}) {
    SCOPED_TRACE(cause.toStdString());
    model.Observe("A", preview, false, true);
    model.inspect(true);
    ASSERT_TRUE(finish);
    std::thread worker([cb = std::move(finish)] { cb(Report(DeviceLimit)); });
    worker.join();
    preview = Preview();
    if (cause == "shutdown")
      model.Shutdown();
    else if (cause == "close")
      model.Observe({}, {}, false, false);
    else
      model.Observe(cause == "photo" ? "B" : "A", preview, false, true);
    QCoreApplication::processEvents();
    EXPECT_EQ(model.Severity(), 0);
    EXPECT_FALSE(model.Reading().contains("edit"));
    model.inspect(false);
  }
}

TEST(EditorMemoryIndicatorTest, RefusalAndEmptyDeliveryReleaseThePendingSlotAndKeepTheLatestFrame) {
  int                    count = 0;
  EditorMemoryCompletion finish;
  auto                   preview = Preview();
  EditorMemoryIndicator  model([&](EditorMemoryCompletion cb) {
    finish = std::move(cb);
    return ++count > 1;
  });
  model.Observe("A", preview, false, true);
  model.inspect(true);
  EXPECT_EQ(count, 1);
  model.inspect(false);
  model.inspect(true);
  EXPECT_EQ(count, 2);
  model.Observe("A", preview, true, true);
  model.Observe("A", preview, false, true);
  QTest::qWait(220);
  EXPECT_EQ(count, 2);
  finish({});
  QTest::qWait(240);
  ASSERT_EQ(count, 3);
  finish(Report(SwapLimit));
  QCoreApplication::processEvents();
  EXPECT_EQ(model.Severity(), 2);
}

TEST(EditorMemoryIndicatorTest, WorkerCanFinishAfterTheReadoutIsDestroyed) {
  EditorMemoryCompletion          finish;
  auto                            preview = Preview();
  QPointer<EditorMemoryIndicator> owner;
  {
    EditorMemoryIndicator model([&](EditorMemoryCompletion cb) {
      finish = std::move(cb);
      return true;
    });
    owner = &model;
    model.Observe("A", preview, false, true);
    model.inspect(true);
    ASSERT_TRUE(finish);
  }
  ASSERT_TRUE(owner.isNull());
  std::thread worker([cb = std::move(finish)] { cb(Report(DeviceLimit)); });
  worker.join();
  QCoreApplication::processEvents();
}

TEST(EditorMemoryIndicatorTest, TaskExpansionKeepsTheIndicatorFixed) {
  auto                  preview = Preview();
  int                   count   = 0;
  EditorMemoryIndicator model([&](EditorMemoryCompletion cb) {
    ++count;
    cb(Report(UsesSwap));
    return true;
  });
  model.Observe("A", preview, false, true);
  AppTheme::RegisterFonts();
  QQuickStyle::setStyle("Basic");
  RegisterShortcutRegistryQmlType();
  QQmlEngine engine;
  engine.rootContext()->setContextProperty("appTheme", &AppTheme::Instance());
  engine.rootContext()->setContextProperty("memoryOwner", &model);
  QQmlComponent component(&engine);
  component.setData(R"(
import QtQuick
Window {
  width: 940; height: 530; visible: true; color: "#111111"
  property QtObject appModules: QtObject {
    property var editorMemory: memoryOwner
    property var editorSession: ({hasImage:true})
    property var workspaceRouter: ({workspace:"editor"})
    property var interactionPolicy: ({canSwitchWorkspace:true})
    property var project: ({serviceReady:true})
    property var backgroundTasks: null
    property var updates: null
  }
  TopToolbar {width: parent.width; height: 48}
})",
                    QUrl::fromLocalFile(
                        QStringLiteral(ALCEDO_TEST_SRC_DIR "/ui/alcedo_main/qml/MemoryHost.qml")));
  std::unique_ptr<QObject> owner(component.create());
  ASSERT_TRUE(owner) << component.errorString().toStdString();
  auto* window = qobject_cast<QQuickWindow*>(owner.get());
  ASSERT_TRUE(window);
  auto* icon  = window->findChild<QQuickItem*>("editorMemoryIndicator");
  auto* task  = window->findChild<QQuickItem*>("backgroundTaskBar");
  auto* popup = window->findChild<QObject*>("memoryReport");
  ASSERT_TRUE(icon && task && popup);
  QTest::qWait(100);
  ASSERT_TRUE(icon->isVisible());
  const auto& theme = AppTheme::Instance();
  auto*       glyph = icon->findChild<QQuickItem*>("memoryGlyph");
  ASSERT_TRUE(glyph && glyph->isVisible());
  EXPECT_EQ(glyph->width(), theme.spaceLg());
  EXPECT_EQ(icon->width(), theme.spaceLg() + theme.spaceMd());
  EXPECT_EQ(icon->height(), icon->width());
  EXPECT_TRUE(icon->isAncestorOf(glyph));
  auto* edit = window->findChild<QQuickItem*>("editMemoryBar");
  auto* full = window->findChild<QQuickItem*>("exportMemoryBar");
  ASSERT_TRUE(edit && full);
  EXPECT_FALSE(edit->window() && edit->isVisible());
  EXPECT_FALSE(full->window() && full->isVisible());
  EXPECT_FALSE(popup->property("visible").toBool());
  EXPECT_TRUE(model.Reading().isEmpty());
  const auto pos       = icon->mapToScene(QPointF{});
  const auto taskWidth = task->width();
  EXPECT_GE(pos.x(), task->mapToScene(QPointF{}).x() + taskWidth);
  if (qEnvironmentVariableIsSet("ALTRAW_MEMORY_CAPTURE"))
    EXPECT_TRUE(
        window->grabWindow().save(qEnvironmentVariable("ALTRAW_MEMORY_CAPTURE") + ".idle.png"));
  ASSERT_TRUE(QMetaObject::invokeMethod(icon, "showReport"));
  QTest::qWait(100);
  ASSERT_TRUE(QTest::qWaitFor([&] { return full->property("used").toDouble() > 0; }));
  EXPECT_TRUE(edit->isVisible() && full->isVisible());
  EXPECT_LT(edit->mapToScene(QPointF{}).y(), full->mapToScene(QPointF{}).y());
  EXPECT_EQ(edit->width(), full->width());
  EXPECT_NEAR(edit->property("used").toDouble() / full->property("used").toDouble(), 3600. / 6600,
              0.001);
  const int inspections = count;
  task->setProperty("reveal", 1.);
  QTest::qWait(100);
  EXPECT_GT(task->width(), taskWidth);
  EXPECT_EQ(icon->mapToScene(QPointF{}), pos);
  EXPECT_TRUE(popup->property("visible").toBool());
  EXPECT_EQ(count, inspections);
  EXPECT_EQ(model.Reading()["edit"].toMap()["swap"].toDouble(), 1200 * mib);
  EXPECT_EQ(model.Reading()["edit"].toMap()["last"].toDouble(), 3200 * mib);
  if (qEnvironmentVariableIsSet("ALTRAW_MEMORY_CAPTURE"))
    EXPECT_TRUE(window->grabWindow().save(qEnvironmentVariable("ALTRAW_MEMORY_CAPTURE")));
  model.Observe("B", Preview(), false, true);
  QCoreApplication::processEvents();
  EXPECT_FALSE(popup->property("visible").toBool());
  EXPECT_TRUE(model.Reading().isEmpty());
  EXPECT_FALSE(edit->window() && edit->isVisible());
  EXPECT_FALSE(full->window() && full->isVisible());
}
}  // namespace
}  // namespace altraw::ui::test
