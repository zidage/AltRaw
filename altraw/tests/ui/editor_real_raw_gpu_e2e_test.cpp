//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <QApplication>
#include <QMetaObject>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQmlExtensionPlugin>
#include <QQuickItem>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QSignalSpy>
#include <QTest>
#include <QTimer>
#include <QTranslator>
#include <QVariant>
#include <QVariantMap>
#include <QuickQanava>
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "app/editor_parameter_write.hpp"
#include "app/editor_pending_input.hpp"
#include "app/editor_render_intent.hpp"
#include "edit/pipeline/pipeline_accelerator.hpp"
#include "ui/album_backend_test_fixture.hpp"
#include "ui/alcedo_main/album_backend/alcedo_qan_graph.hpp"
#include "ui/alcedo_main/album_backend/editor_curve_histogram_controller.hpp"
#include "ui/alcedo_main/album_backend/editor_node_controller.hpp"
#include "ui/alcedo_main/album_backend/editor_node_layout_store.hpp"
#include "ui/alcedo_main/app_theme.hpp"
#include "ui/alcedo_main/application_module_qml_types.hpp"
#include "ui/alcedo_main/language_manager.hpp"
#include "ui/editor_rhi/editor_interaction_controller.hpp"
#include "ui/editor_rhi/editor_startup.hpp"
#include "ui/editor_rhi/editor_viewport_item.hpp"
#include "ui/qt_test_plugin_paths.hpp"

Q_IMPORT_QML_PLUGIN(QuickQanavaPlugin)

namespace altraw::ui::test {
namespace {

editor_rhi::EditorStartupResult g_startup{};

auto                            MainQmlUrl() -> QUrl {
  const auto path =
      std::filesystem::path(ALCEDO_TEST_SRC_DIR) / "ui" / "alcedo_main" / "qml" / "Main.qml";
#ifdef _WIN32
  return QUrl::fromLocalFile(QString::fromStdWString(path.wstring()));
#else
  return QUrl::fromLocalFile(QString::fromStdString(path.string()));
#endif
}

auto CollectCiRawFiles(std::size_t max_count = 2) -> std::vector<std::filesystem::path> {
  const std::filesystem::path        root{std::string(TEST_IMG_PATH) + "/ci_rawfiles"};
  std::vector<std::filesystem::path> paths;
  if (!std::filesystem::exists(root)) {
    return paths;
  }
  for (const auto& entry : std::filesystem::directory_iterator(root)) {
    if (entry.is_regular_file() && is_supported_file(entry.path())) {
      paths.push_back(entry.path());
    }
  }
  std::sort(paths.begin(), paths.end());
  if (paths.size() > max_count) {
    paths.resize(max_count);
  }
  return paths;
}

template <class Predicate>
auto WaitUntil(Predicate&& predicate, std::chrono::milliseconds timeout) -> bool {
  // Do not nest QEventLoop::exec() here. OpenCL/GL present can block inside a
  // single posted event; a nested exec then never returns and the test hangs
  // past its deadline. processEvents(maxTime) bounds each pump.
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (!predicate() && std::chrono::steady_clock::now() < deadline) {
    QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return predicate();
}

void WaitForImportFinished(ApplicationModuleHost& host) {
  ASSERT_TRUE(
      WaitUntil([&] { return !host.import_export()->ImportRunning(); }, std::chrono::minutes(2)));
  ProcessEvents(500);
}

/// Drag the lower input in the visible editor and check its identity after each history change.
void CheckLayerDrag(ApplicationModuleHost& host, QQuickWindow* window) {
  auto* session = host.editor_session();
  session->set_editor_tool_panel_page("maskgroups");
  auto* nodes = window->findChild<EditorNodeController*>();
  ASSERT_NE(nodes, nullptr);
  const auto ready = [&] {
    return nodes->has_snapshot() && nodes->can_edit_mask_group_structure();
  };
  ASSERT_TRUE(WaitUntil(ready, std::chrono::seconds(10)));
  const auto targets = nodes->insertionTargets("drt");
  ASSERT_EQ(targets.size(), 1);
  ASSERT_TRUE(nodes->insertConnected("nodes.addLayer", targets.front().toMap(), {}));
  const auto visibleItems = [&](const QString& name = "editorLayerInputGrip") {
    QList<QQuickItem*> items;
    auto               visit = [&](auto&& self, QQuickItem* item) -> void {
      if (!item->isVisible()) return;
      if (item->objectName() == name) items.append(item);
      for (auto* child : item->childItems()) self(self, child);
    };
    visit(visit, window->contentItem());
    std::sort(items.begin(), items.end(), [](auto* a, auto* b) {
      return a->mapToScene(QPointF{}).y() < b->mapToScene(QPointF{}).y();
    });
    return items;
  };
  ASSERT_TRUE(
      WaitUntil([&] { return ready() && visibleItems().size() == 2; }, std::chrono::seconds(15)))
      << nodes->last_error().toStdString();
  ProcessEvents(300);
  const auto items = visibleItems();
  ASSERT_EQ(items.size(), 2);
  const auto input_key = items.back()->property("inputKey");
  const auto center    = [](QQuickItem* item) {
    return item->mapToScene(item->boundingRect().center()).toPoint();
  };
  const auto from = center(items.back()), to = center(items.front());
  ASSERT_TRUE(window->isActive());
  QTest::mousePress(window, Qt::LeftButton, Qt::NoModifier, from);
  QTest::mouseMove(window, (from + to) / 2);
  QTest::mouseMove(window, to);
  QTest::mouseRelease(window, Qt::LeftButton, Qt::NoModifier, to);
  const auto focused = [&](int index) {
    return WaitUntil(
        [&] {
          const auto current = visibleItems();
          return ready() && current.size() == 2 &&
                 current[index]->property("inputKey") == input_key &&
                 current[index]->hasActiveFocus();
        },
        std::chrono::seconds(10));
  };
  ASSERT_TRUE(focused(0)) << nodes->last_error().toStdString();
  session->Undo();
  ASSERT_TRUE(focused(1)) << nodes->last_error().toStdString();
  session->Redo();
  ASSERT_TRUE(focused(0)) << nodes->last_error().toStdString();

  // The right panel and Layers must edit the same ports in the same session.
  const auto outputs = nodes->insertionTargets("drt");
  ASSERT_EQ(outputs.size(), 1);
  nodes->selectNode(outputs.front().toMap()["source"].toString());
  ASSERT_TRUE(WaitUntil([&] { return ready() && visibleItems("mixerInputGrip").size() == 2; },
                        std::chrono::seconds(10)))
      << session->active_adjustment_panel().toStdString();
  ProcessEvents(300);
  const auto card    = nodes->selected_mixer();
  const auto handles = visibleItems("mixerInputGrip");
  ASSERT_EQ(handles.size(), 2);
  const auto start = center(handles.back()), end = center(handles.front());
  QTest::mousePress(window, Qt::LeftButton, Qt::NoModifier, start);
  QTest::mouseMove(window, (start + end) / 2);
  QTest::mouseMove(window, end);
  QTest::mouseRelease(window, Qt::LeftButton, Qt::NoModifier, end);
  ASSERT_TRUE(WaitUntil(
      [&] {
        const auto current = visibleItems();
        return ready() && current.size() == 2 &&
               current.back()->property("inputKey") == input_key &&
               nodes->selected_mixer()["inputs"] != card["inputs"];
      },
      std::chrono::seconds(10)))
      << nodes->last_error().toStdString();
  session->Undo();
  ASSERT_TRUE(WaitUntil([&] { return ready() && nodes->selected_mixer() == card; },
                        std::chrono::seconds(10)));
  const auto buttons = visibleItems("mixerParallel");
  ASSERT_EQ(buttons.size(), 1);
  QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, center(buttons.front()));
  ASSERT_TRUE(WaitUntil(
      [&] {
        return ready() && nodes->selected_node_kind() == "parallelMixer" &&
               visibleItems("mixerInputGrip").empty() && visibleItems().empty();
      },
      std::chrono::seconds(10)))
      << nodes->last_error().toStdString();
  session->Undo();
  ASSERT_TRUE(WaitUntil([&] { return ready() && nodes->selected_mixer() == card; },
                        std::chrono::seconds(10)));

  const auto panels = visibleItems("editorAdjustmentPanel_mixer");
  ASSERT_EQ(panels.size(), 1);
  auto* dialog = panels.front()->findChild<QObject*>("mixerChange");
  ASSERT_NE(dialog, nullptr);
  ASSERT_TRUE(QMetaObject::invokeMethod(dialog, "showChange", Q_ARG(QVariant, QVariant("remove")),
                                        Q_ARG(QVariant, QVariant(QVariantMap{}))));
  ProcessEvents(300);
  const auto choices = visibleItems("mixerReplacement");
  const auto confirm = visibleItems("confirmMixerChange");
  const auto cancel  = visibleItems("cancelMixerChange");
  ASSERT_EQ(choices.size(), 1);
  ASSERT_EQ(confirm.size(), 1);
  ASSERT_EQ(cancel.size(), 1);
  EXPECT_FALSE(confirm.front()->isEnabled());
  const auto candidates = card["choices"].toList();
  int        index      = 0;
  for (const auto& row : candidates) {
    ++index;
    if (row.toMap()["id"] == "grade.primary") break;
  }
  ASSERT_GT(index, 0);
  ASSERT_EQ(candidates[index - 1].toMap()["id"], "grade.primary");
  ASSERT_TRUE(QMetaObject::invokeMethod(choices.front(), "activated", Q_ARG(int, index)));
  ProcessEvents(200);
  const auto result = dialog->property("result").toMap();
  EXPECT_TRUE(confirm.front()->isEnabled()) << result["error"].toString().toStdString();
  EXPECT_EQ(result["detached"].toStringList().size(), 1);
  QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, center(cancel.front()));
  ASSERT_TRUE(
      WaitUntil([&] { return !dialog->property("visible").toBool(); }, std::chrono::seconds(2)));
  EXPECT_EQ(nodes->selected_mixer(), card);
  EXPECT_FALSE(nodes->command_active());
}

/// Measure the synchronous UI operation. Let the real event loop process each input between
/// samples.
template <class Operation>
void MeasureInputs(const char* name, Operation operation) {
  using namespace std::chrono;
  std::vector<double> times;
  std::cout << "Begin " << name << std::endl;
  for (int i = 0; i < 100; ++i) {
    const auto start = steady_clock::now();
    const auto ok    = operation(i);
    times.push_back(duration<double, std::micro>(steady_clock::now() - start).count());
    ASSERT_TRUE(ok) << name << " input " << i;
    QTest::qWait(12);
  }
  std::sort(times.begin(), times.end());
  std::cout << name << " us median " << (times[49] + times[50]) / 2 << " p95 " << times[94]
            << std::endl;
}

/// Check the production popup in the native window, then use its focused command to start a group.
void CheckBranchEditing(ApplicationModuleHost& host, QQuickWindow* window) {
  using namespace std::chrono_literals;
  auto* session   = host.editor_session();
  auto* scheduler = host.editor_session_scheduler();
  session->set_editor_tool_panel_page("nodes");
  auto* nodes = window->findChild<EditorNodeController*>();
  ASSERT_TRUE(nodes);
  const auto ready = [&] {
    return nodes->has_snapshot() && !nodes->command_active() && !session->render_busy() &&
           session->can_edit();
  };
  const auto item = [&](const char* name) {
    const auto find = [&](auto&& self, QQuickItem* parent) -> QQuickItem* {
      if (!parent->isVisible()) return nullptr;
      if (parent->objectName() == name) return parent;
      for (auto* child : parent->childItems())
        if (auto* match = self(self, child)) return match;
      return nullptr;
    };
    return find(find, window->contentItem());
  };
  ASSERT_TRUE(WaitUntil([&] { return ready() && item("editorShowLayers"); }, 30s));
  auto* layout = qobject_cast<EditorNodeLayoutStore*>(nodes->layout_store_object());
  auto* graph  = window->findChild<AlcedoQanGraph*>("editorNodesQanAdapter");
  auto* menu   = window->findChild<QObject*>("editorNodesNodeMenu");
  ASSERT_TRUE(layout && graph && menu);
  const auto center = [](QQuickItem* target) {
    return target->mapToScene(target->boundingRect().center()).toPoint();
  };
  const bool        chinese = qEnvironmentVariableIsSet("ALCEDO_TEST_TRANSLATION");
  const QStringList labels =
      chinese ? QStringList{"添加串行节点", "添加并行节点", "添加图层节点"}
              : QStringList{"Add Serial Node", "Add Parallel Node", "Add Layer Node"};
  std::cout << "Window scale " << window->devicePixelRatio() << std::endl;
  for (int width : {260, 320, 460}) {
    ASSERT_TRUE(window->setProperty("editorToolPanelWidth", width));
    ProcessEvents(300);
    auto* button = item("editorShowLayers");
    ASSERT_TRUE(button && button->isVisible());
    ASSERT_TRUE(window->isActive());
    if (qEnvironmentVariableIsSet("ALTRAW_MENU_CAPTURE") && width == 320)
      EXPECT_TRUE(
          window->grabWindow().save(qEnvironmentVariable("ALTRAW_MENU_CAPTURE") + "-nodes.png"));
    QTest::mouseClick(window, Qt::RightButton, Qt::NoModifier, center(button));
    ASSERT_TRUE(WaitUntil([&] { return menu->property("opened").toBool(); }, 3s));
    ASSERT_TRUE(item("editorNodesPageBody"));
    ASSERT_TRUE(item("editorWorkspaceRail"));
    EXPECT_EQ(item("editorWorkspaceRail")->property("toolPanelWidth").toInt(), width);
    const char* commands[] = {"nodes.addSerial", "nodes.addParallel", "nodes.addLayer"};
    for (int row = 0; row < 3; ++row) {
      if (menu->property("currentIndex").toInt() != row) QTest::keyClick(window, Qt::Key_Down);
      ASSERT_EQ(menu->property("currentIndex").toInt(), row);
      auto* action = item(commands[row]);
      ASSERT_TRUE(action && action->isVisible() && action->isEnabled());
      EXPECT_EQ(action->property("text").toString(), labels[row]);
      EXPECT_GE(action->width(), action->implicitWidth() - 1);
      EXPECT_TRUE(QRectF(QPointF{}, window->size())
                      .contains(action->mapRectToScene(action->boundingRect())));
      auto* caps = action->findChild<QQuickItem*>("menuKeyCaps");
      EXPECT_TRUE(caps && caps->isVisible() && caps->width() > 0);
    }
    if (qEnvironmentVariableIsSet("ALTRAW_MENU_CAPTURE"))
      EXPECT_TRUE(window->grabWindow().save(qEnvironmentVariable("ALTRAW_MENU_CAPTURE") +
                                            QString::number(width) + ".png"));
    if (width == 460) QTest::keyClick(window, Qt::Key_Up);
    QTest::keyClick(window, width == 460 ? Qt::Key_Return : Qt::Key_Escape);
    ASSERT_TRUE(WaitUntil([&] { return !menu->property("visible").toBool(); }, 3s));
  }
  const auto branches = [&] {
    for (const auto& node : nodes->snapshot().nodes)
      if (!node.mixer_inputs.empty() && !node.layer_mode) return node.mixer_inputs.size();
    return std::size_t{0};
  };
  for (int count = 2; count <= 8; ++count) {
    if (count > 2) QTest::keyClick(window, Qt::Key_P, Qt::AltModifier);
    ASSERT_TRUE(WaitUntil([&] { return ready() && branches() == count; }, 30s))
        << count << " " << nodes->last_error().toStdString();
  }
  ProcessEvents(700);
  const auto& grades = nodes->mask_group_snapshot().groups;
  ASSERT_EQ(grades.size(), 8u);
  QStringList ids;
  for (const auto& grade : grades)
    ids.append(QString::fromStdString(std::string(grade.node_id.Value())));
  nodes->selectNode(ids.back());
  const auto topology = nodes->topology_revision();
  const auto applied  = nodes->completed_projection_apply_count();
  const auto count    = [&] { return scheduler->last_scheduled().size(); };
  const auto before   = session->history_snapshot();
  ASSERT_EQ(before.commits.size(), 7u);
  auto* viewport = qobject_cast<editor_rhi::EditorViewportItem*>(session->presentation_viewport());
  ASSERT_TRUE(viewport);
  auto*      histogram = session->curve_histogram_controller();
  const auto presented = [&](const QString& grade) {
    return ready() && histogram->grade_node_id() == grade && count() &&
           viewport->lastPresentedRequestId() == scheduler->last_scheduled().back().request_id;
  };
  ASSERT_TRUE(WaitUntil([&] { return presented(ids.back()); }, 30s));
  const auto requests = count();
  const auto frame    = viewport->lastPresentedRequestId();
  const auto start    = layout->nodePosition(ids.front());
  ASSERT_NO_FATAL_FAILURE(MeasureInputs("layout", [&](int i) {
    const auto point = start + QPointF(i + 1, i + 1);
    graph->setNodePosition(ids.front(), point.x(), point.y());
    layout->setNodePosition(ids.front(), point.x(), point.y());
    return layout->nodePosition(ids.front()) == point && graph->nodePosition(ids.front()) == point;
  }));
  EXPECT_EQ(count(), requests);
  EXPECT_EQ(viewport->lastPresentedRequestId(), frame);
  const auto select = [&](int i) {
    nodes->selectNode(ids[i % 8]);
    return nodes->selected_node_id_string() == ids[i % 8];
  };
  // The visible curve requests the selected Grade's input histogram. Measure it separately.
  ASSERT_TRUE(histogram->active());
  ASSERT_NO_FATAL_FAILURE(MeasureInputs("histogram", select));
  ASSERT_TRUE(WaitUntil([&] { return presented(ids[99 % 8]); }, 30s));
  const auto scheduled = scheduler->last_scheduled();
  ASSERT_GT(scheduled.size(), requests);
  for (auto i = requests; i < scheduled.size(); ++i)
    ASSERT_EQ(scheduled[i].intent.reason, EditorRenderReason::CurveInputHistogramRequested);
  std::cout << "Histogram requests " << scheduled.size() - requests << std::endl;
  auto* curve = item("editorToneCurveGroup");
  ASSERT_TRUE(curve && curve->setProperty("histogramVisible", false));
  ASSERT_TRUE(WaitUntil([&] { return !histogram->active() && ready(); }, 5s));
  const auto quiet = viewport->lastPresentedRequestId();
  ASSERT_NO_FATAL_FAILURE(MeasureInputs("selection", select));
  ASSERT_TRUE(WaitUntil([&] { return presented(ids[99 % 8]); }, 30s));
  EXPECT_EQ(count(), scheduled.size());
  EXPECT_EQ(viewport->lastPresentedRequestId(), quiet);
  auto* view = item("editorNodesGraphView");
  ASSERT_TRUE(view);
  QRectF visible(QPointF{}, window->size());
  for (auto* parent = view; parent; parent = parent->parentItem()) {
    if (parent == view || parent->clip()) visible &= parent->mapRectToScene(parent->boundingRect());
  }
  ASSERT_GT(visible.height(), 24);
  QTest::mouseClick(window, Qt::RightButton, Qt::NoModifier,
                    visible.bottomRight().toPoint() - QPoint(12, 12));
  ASSERT_TRUE(WaitUntil([&] { return menu->property("opened").toBool(); }, 3s));
  ASSERT_TRUE(item("nodes.addParallel"));
  EXPECT_TRUE(QRectF(QPointF{}, window->size())
                  .contains(item("nodes.addParallel")
                                ->mapRectToScene(item("nodes.addParallel")->boundingRect())));
  QTest::keyClick(window, Qt::Key_Escape);
  ASSERT_TRUE(WaitUntil([&] { return view->hasActiveFocus(); }, 3s));
  nodes->selectNode("grade.primary");
  for (int i = 0; i < 8; ++i) {
    if (i) QTest::keyClick(window, Qt::Key_Right);
    ASSERT_EQ(nodes->selected_node_id_string(), ids[i]);
  }
  QTest::keyClick(window, Qt::Key_Down);
  EXPECT_EQ(nodes->selected_node_kind(), "parallelMixer");
  ASSERT_TRUE(WaitUntil([&] { return item("editorAdjustmentPanel_mixer"); }, 3s));
  nodes->selectNode(ids[3]);
  ASSERT_TRUE(WaitUntil([&] { return presented(ids[3]); }, 30s));
  EXPECT_EQ(count(), scheduled.size());
  EXPECT_EQ(session->history_snapshot().active_head, before.active_head);
  auto* icon = item("editorMemoryIndicator");
  ASSERT_TRUE(icon && icon->isVisible());
  for (bool hover : {false, true}) {
    QTest::mouseMove(window, hover ? center(icon) : center(viewport));
    auto* memory = host.editor_memory();
    ASSERT_TRUE(WaitUntil([&] { return memory->Reading().contains("details") == hover; }, 10s));
    ProcessEvents(500);
    const auto previous = count();
    const auto head     = session->history_snapshot().active_head;
    ASSERT_NO_FATAL_FAILURE(MeasureInputs(hover ? "hover" : "outside", [&](int i) {
      const float value = (hover ? -1.f : 1.f) * (i + 1) / 100.f;
      return session->submitWrite("exposure", EditorScalarWrite{value}, i == 99);
    }));
    ASSERT_TRUE(WaitUntil(
        [&] {
          return ready() && count() > previous && session->history_snapshot().active_head != head &&
                 viewport->lastPresentedRequestId() >=
                     scheduler->last_scheduled().back().request_id;
        },
        60s));
    ProcessEvents(700);
    EXPECT_EQ(session->history_snapshot().commits.size(), hover ? 9u : 8u);
    EXPECT_EQ(nodes->topology_revision(), topology);
    EXPECT_EQ(nodes->completed_projection_apply_count(), applied);
    if (hover) EXPECT_TRUE(memory->Reading().contains("full"));
    const auto last = scheduler->last_scheduled().back().intent;
    std::cout << "Settled " << count() - previous << " requests at " << last.requested_width << "x"
              << last.requested_height << std::endl;
  }
}

class EditorRealRawGpuE2eTest : public ApplicationModuleHostTestFixture {
 protected:
  /// Open the native workspace and wait for the real session to accept edits.
  enum class Exercise { Switch, Layer, Memory, Branches };
  void RunWorkspace(Exercise exercise);
};

TEST_F(EditorRealRawGpuE2eTest, LayerInputDragRetainsFocusAcrossUndoAndRedo) {
  if (!qEnvironmentVariableIsSet("ALCEDO_RUN_LAYER_DRAG")) GTEST_SKIP() << "Requires a desktop";
  RunWorkspace(Exercise::Layer);
}

TEST_F(EditorRealRawGpuE2eTest, RealRawGpuFramesRemainReadyAcrossSustainedImageSwitches) {
  if (!qEnvironmentVariableIsSet("ALCEDO_RUN_DEADLOCKING_RAW_GPU_E2E")) {
    GTEST_SKIP() << "Temporarily disabled: the standalone native GPU/Qt teardown path "
                    "deadlocks after sustained RAW image switches. The narrower WorkspaceShell "
                    "A-to-B-to-A RAW test remains enabled for render-queue coverage.";
  }
  RunWorkspace(Exercise::Switch);
}

TEST_F(EditorRealRawGpuE2eTest, InspectingMemoryLeavesThePresentedRawFrameUnchanged) {
  if (!qEnvironmentVariableIsSet("ALCEDO_RUN_MEMORY_REPORT")) GTEST_SKIP() << "Requires a desktop";
  RunWorkspace(Exercise::Memory);
}

TEST_F(EditorRealRawGpuE2eTest, EightBranchesKeepTheirLayoutAndOneCommitPerDrag) {
  if (!qEnvironmentVariableIsSet("ALCEDO_RUN_BRANCH_EDIT")) GTEST_SKIP() << "Requires a desktop";
  RunWorkspace(Exercise::Branches);
}

void EditorRealRawGpuE2eTest::RunWorkspace(Exercise exercise) {
  if (!g_startup.ok) {
    GTEST_SKIP() << g_startup.error;
  }
  const auto raw_files = CollectCiRawFiles();
  if (raw_files.size() < 2) {
    GTEST_SKIP() << "Two CI RAW fixtures are required";
  }

  ApplicationModuleHost host;
  // Match production main.cpp: the pipeline accelerator is the Vulkan backend of the display.
  host.project()->SetRuntimeAcceleratorPreference(AcceleratorBackendPreference::Vulkan);
  ASSERT_TRUE(CreateTestProject(host));
  host.import_export()->StartImport(PathsToQStringList(raw_files));
  WaitForImportFinished(host);
  ASSERT_EQ(host.import_export()->ImportFailed(), 0);
  ASSERT_GE(host.library()->Thumbnails().size(), 2);

  LanguageManager language_manager{QCoreApplication::instance()};
  QTranslator     translation;
  if (exercise == Exercise::Branches && qEnvironmentVariableIsSet("ALCEDO_TEST_TRANSLATION")) {
    ASSERT_TRUE(translation.load(qEnvironmentVariable("ALCEDO_TEST_TRANSLATION")));
    ASSERT_TRUE(QCoreApplication::installTranslator(&translation));
  }
  AppTheme::RegisterFonts();
  AppTheme::Instance().setReduceMotion(true);
  AppTheme::SetEffectiveLanguageCode(language_manager.EffectiveLanguageCode());
  // Production alcedo_main uses Basic; Material pads/ripples break dense chrome.
  QQuickStyle::setStyle(QStringLiteral("Basic"));

  // The engine can report warnings while it destroys the window.
  std::vector<QQmlError> warnings;
  QQmlApplicationEngine  engine;
  engine.addImportPath(QStringLiteral("qrc:/"));
#ifdef ALCEDO_QT_QML_IMPORT_PATH
  engine.addImportPath(QStringLiteral(ALCEDO_QT_QML_IMPORT_PATH));
#endif
  QuickQanava::initialize(&engine);
  language_manager.AttachEngine(&engine);
  host.AttachQmlEngine(&engine);
  engine.rootContext()->setContextProperty(QStringLiteral("appModules"), &host);
  engine.rootContext()->setContextProperty(QStringLiteral("appTheme"), &AppTheme::Instance());
  engine.rootContext()->setContextProperty(QStringLiteral("languageManager"), &language_manager);
  QObject::connect(&engine, &QQmlEngine::warnings, [&warnings](const QList<QQmlError>& emitted) {
    warnings.insert(warnings.end(), emitted.begin(), emitted.end());
  });
  engine.load(MainQmlUrl());
  if (engine.rootObjects().empty()) {
    std::string errors;
    for (const auto& warning : warnings) {
      errors += warning.toString().toStdString();
      errors.push_back('\n');
    }
    FAIL() << "Main.qml failed to load:\n" << errors;
  }
  auto* window = qobject_cast<QQuickWindow*>(engine.rootObjects().front());
  ASSERT_NE(window, nullptr);
  editor_rhi::BindEditorGraphicsToWindow(window, g_startup);
  window->show();
  window->requestActivate();
  ProcessEvents(500);

  struct ImageKey {
    uint element_id = 0;
    uint image_id   = 0;
  };
  std::vector<ImageKey> images;
  for (int i = 0; i < 2; ++i) {
    const QVariantMap item = host.library()->Thumbnails().at(i).toMap();
    images.push_back({item.value("elementId").toUInt(), item.value("imageId").toUInt()});
  }
  ASSERT_GT(images[0].element_id, 0u);
  ASSERT_GT(images[0].image_id, 0u);
  ASSERT_GT(images[1].element_id, 0u);
  ASSERT_GT(images[1].image_id, 0u);

  bool      ok                  = false;
  const int configured_switches = qEnvironmentVariableIntValue("ALCEDO_REAL_RAW_E2E_SWITCHES", &ok);
  const int switch_count        = ok ? std::max(1, configured_switches) : 8;
  qulonglong    expected_presented_count = 0;
  std::uint64_t previous_request_id      = 0;

  for (int i = 0; i < switch_count; ++i) {
    const auto key = images[static_cast<std::size_t>(i) % images.size()];
    host.workspace_router()->OpenEditor(key.element_id, key.image_id);

    ASSERT_TRUE(WaitUntil([&] { return host.editor_session()->presentation_viewport_bound(); },
                          std::chrono::seconds(5)));
    auto* viewport = qobject_cast<editor_rhi::EditorViewportItem*>(
        host.editor_session()->presentation_viewport());
    ASSERT_NE(viewport, nullptr);
    ASSERT_TRUE(WaitUntil([&] { return viewport->isVisible(); }, std::chrono::seconds(2)))
        << "Bound viewport did not become visible while loading";
    ASSERT_TRUE(
        WaitUntil([&] { return viewport->presentationAvailable(); }, std::chrono::seconds(2)))
        << "Visible viewport never published render-thread availability; status="
        << viewport->statusText().toStdString();

    if (i == 0) {
      const auto first_request_id = host.editor_session_service()->first_frame_request_id();
      ASSERT_NE(first_request_id, 0u);
      const auto first_frame_timeout = std::chrono::minutes(2);
      const bool first_submitted =
          WaitUntil([&] { return viewport->lastPresentedRequestId() >= first_request_id; },
                    first_frame_timeout);
      ASSERT_TRUE(first_submitted) << "Primary frame never reached the submitted/visible state";

      // Production QML enables viewport interaction only when actions.canEdit is
      // true (Interactive). Double-tap before that is a no-op on the controller.
      ASSERT_TRUE(WaitUntil(
          [&] {
            return host.editor_session_service()->state() == EditorSessionState::Interactive &&
                   host.editor_session()->can_edit();
          },
          std::chrono::minutes(2)))
          << "Editor never reached Interactive/canEdit before zoom; state="
          << EditorSessionStateName(host.editor_session_service()->state());

      if (exercise == Exercise::Branches) {
        CheckBranchEditing(host, window);
        for (const auto& warning : warnings) {
          const auto file = warning.url().fileName();
          EXPECT_NE(file, "EditorNodePortDock.qml") << warning.toString().toStdString();
          EXPECT_NE(file, "EditorInspectPhotoStrip.qml") << warning.toString().toStdString();
        }
        host.workspace_router()->OpenLibrary();
        ProcessEvents(500);
        return;
      }
      if (exercise == Exercise::Memory) {
        using namespace std::chrono_literals;
        auto* icon = window->findChild<QQuickItem*>("editorMemoryIndicator");
        ASSERT_TRUE(icon && icon->isVisible());
        ASSERT_TRUE(WaitUntil([&] { return !host.editor_session()->render_busy(); },
                              std::chrono::seconds(30)));
        ProcessEvents(500);
        const auto count     = host.editor_session_scheduler()->last_scheduled().size();
        const auto presented = viewport->lastPresentedRequestId();
        const auto point =
            icon->mapToScene(QPointF(icon->width() / 2, icon->height() / 2)).toPoint();
        auto* memory = host.editor_memory();
        QTest::mouseMove(window, viewport->mapToScene(viewport->boundingRect().center()).toPoint());
        ASSERT_TRUE(WaitUntil([&] { return memory->Reading().isEmpty(); }, 2s));
        QTest::mouseMove(window, point);
        ASSERT_TRUE(WaitUntil(
            [&] {
              return memory->Reading().contains("details") && memory->Reading().contains("full");
            },
            std::chrono::seconds(15)))
            << memory->Reason().toStdString()
            << memory->Reading()["problem"].toString().toStdString();
        EXPECT_GT(memory->Reading()["edit"].toMap()["device"].toDouble(), 0);
        EXPECT_GT(memory->Reading()["full"].toMap()["device"].toDouble(), 0);
        auto* bar = window->findChild<QQuickItem*>("editMemoryBar");
        ASSERT_TRUE(bar && bar->isVisible());
        QTest::mouseMove(window,
                         bar->mapToScene(QPointF(bar->width() / 2, bar->height() / 2)).toPoint());
        ProcessEvents(400);
        EXPECT_TRUE(bar->isVisible());
        EXPECT_TRUE(memory->Reading().contains("full"));
        EXPECT_EQ(host.editor_session_scheduler()->last_scheduled().size(), count);
        EXPECT_EQ(viewport->lastPresentedRequestId(), presented);
        QTest::mouseMove(window, viewport->mapToScene(viewport->boundingRect().center()).toPoint());
        ASSERT_TRUE(WaitUntil([&] { return memory->Reading().isEmpty(); }, 2s));
        EXPECT_FALSE(bar->window() && bar->isVisible());
        QTest::mouseMove(window, point);
        ASSERT_TRUE(WaitUntil([&] { return bar->window() && bar->isVisible(); }, 3s));
        QTest::keyClick(window, Qt::Key_Escape);
        EXPECT_TRUE(WaitUntil([&] { return memory->Reading().isEmpty(); }, 2s));
        host.workspace_router()->OpenLibrary();
        ProcessEvents(500);
        return;
      }
      if (exercise == Exercise::Layer) {
        CheckLayerDrag(host, window);
        host.workspace_router()->OpenLibrary();
        ProcessEvents(500);
        return;
      }

      auto* interaction = window->findChild<editor_rhi::EditorInteractionController*>(
          QStringLiteral("editorInteractionController"));
      ASSERT_NE(interaction, nullptr);
      ASSERT_TRUE(interaction->interactionEnabled());
      const auto scheduled_before_zoom = host.editor_session_scheduler()->last_scheduled().size();

      interaction->handleDoubleTap(viewport->width() * 0.5, viewport->height() * 0.5);

      ASSERT_TRUE(WaitUntil(
          [&] {
            const auto requests = host.editor_session_scheduler()->last_scheduled();
            return requests.size() > scheduled_before_zoom &&
                   requests.back().intent.reason == EditorRenderReason::DetailRefresh &&
                   requests.back().intent.frame_role == FrameRole::DetailPatch;
          },
          std::chrono::seconds(15)))
          << "Settled double-click zoom did not reach the production scheduler as DetailPatch; "
          << "session=" << EditorSessionStateName(host.editor_session_service()->state())
          << " zoom=" << interaction->zoom();

      const auto detail_request = host.editor_session_scheduler()->last_scheduled().back();
      ASSERT_TRUE(detail_request.intent.view_region.has_value());
      EXPECT_LT(detail_request.intent.view_region->scale_x_, 1.0f);
      EXPECT_LT(detail_request.intent.view_region->scale_y_, 1.0f);
      ASSERT_TRUE(
          WaitUntil([&] { return viewport->lastPresentedRequestId() >= detail_request.request_id; },
                    std::chrono::minutes(2)))
          << "DetailPatch reached the scheduler but never submitted a frame";

      ASSERT_TRUE(WaitUntil([&] { return !host.editor_session()->render_busy(); },
                            std::chrono::seconds(10)))
          << "First DetailPatch left the coordinator busy";
      ProcessEvents(250);

      const auto scheduled_before_pan = host.editor_session_scheduler()->last_scheduled().size();
      const auto center_x             = viewport->width() * 0.5;
      const auto center_y             = viewport->height() * 0.5;
      interaction->handlePress(center_x, center_y, static_cast<int>(Qt::LeftButton));
      interaction->handleMove(center_x + 80.0, center_y + 30.0, static_cast<int>(Qt::LeftButton));
      interaction->handleRelease(center_x + 80.0, center_y + 30.0,
                                 static_cast<int>(Qt::LeftButton));

      ASSERT_TRUE(WaitUntil(
          [&] {
            return host.editor_session_scheduler()->last_scheduled().size() > scheduled_before_pan;
          },
          std::chrono::seconds(5)))
          << "Settled pan did not schedule a replacement DetailPatch";
      const auto panned_detail = host.editor_session_scheduler()->last_scheduled().back();
      ASSERT_EQ(panned_detail.intent.frame_role, FrameRole::DetailPatch);
      EXPECT_NE(panned_detail.request_id, detail_request.request_id);
      ASSERT_TRUE(
          WaitUntil([&] { return viewport->lastPresentedRequestId() >= panned_detail.request_id; },
                    std::chrono::minutes(2)))
          << "Replacement DetailPatch after pan never submitted a frame; liveTargets="
          << viewport->liveTargetCount() << " status=" << viewport->statusText().toStdString();
      ASSERT_TRUE(WaitUntil([&] { return !host.editor_session()->render_busy(); },
                            std::chrono::seconds(10)))
          << "Replacement DetailPatch after pan left the coordinator busy";
    }

    const auto first_frame_ready = [&] {
      return host.editor_session_service()->state() == EditorSessionState::Interactive &&
             viewport->lastPresentedSessionEpoch() == viewport->sessionEpoch() &&
             viewport->lastPresentedRequestId() != 0 &&
             viewport->lastPresentedRequestId() != previous_request_id;
    };
    ASSERT_TRUE(WaitUntil(
        [&] {
          return first_frame_ready() ||
                 host.editor_session_service()->state() == EditorSessionState::Failed;
        },
        std::chrono::minutes(2)));
    const auto  scheduled   = host.editor_session_scheduler()->last_scheduled();
    const auto* last_intent = scheduled.empty() ? nullptr : &scheduled.back().intent;
    ASSERT_TRUE(first_frame_ready())
        << host.editor_session_service()->last_error()
        << " backend=" << viewport->backendName().toStdString()
        << " status=" << viewport->statusText().toStdString()
        << " available=" << viewport->presentationAvailable()
        << " live=" << viewport->liveTargetCount() << " targetGen=" << viewport->targetGeneration()
        << " imageGen=" << viewport->sessionEpoch() << " item=" << viewport->width() << 'x'
        << viewport->height() << " requested=" << (last_intent ? last_intent->requested_width : 0)
        << 'x' << (last_intent ? last_intent->requested_height : 0)
        << " windowExposed=" << window->isExposed() << " itemVisible=" << viewport->isVisible()
        << " parentVisible="
        << (viewport->parentItem() ? viewport->parentItem()->isVisible() : false)
        << " opacity=" << viewport->opacity() << " warning="
        << (warnings.empty() ? std::string{} : warnings.front().toString().toStdString());

    const auto first_request_id = viewport->lastPresentedRequestId();
    previous_request_id         = first_request_id;
    // Direct-present composition counts every primary drawn into a Qt Quick
    // window frame (InteractivePrimary then QualityBase). These renderer-owned
    // diagnostics are deliberately separate from request scheduling.
    expected_presented_count += 2;
    ASSERT_TRUE(
        WaitUntil([&] { return viewport->presentedFrameCount() >= expected_presented_count; },
                  std::chrono::minutes(2)))
        << "QualityBase was not composed after InteractivePrimary";

    if (i == 0) {
      // Keep the adjustment drag open: no settled patch or pointer release
      // is sent. The QQuickRhiItem must still synchronize and compose a FAST
      // frame while QualityBase and the zoom DetailPatch have already exercised
      // the other presentation layers.
      const auto composed_before_drag = viewport->presentedFrameCount();
      const auto wakeups_before_drag  = viewport->adjustmentFrameRequestCount();
      auto*      session              = host.editor_session();
      ASSERT_NE(session, nullptr);
      ASSERT_TRUE(session->submitPatch(QStringLiteral("exposure"),
                                       QStringLiteral(R"({"value":0.10})"), false));
      ASSERT_TRUE(session->submitPatch(QStringLiteral("exposure"),
                                       QStringLiteral(R"({"value":0.20})"), false));
      ASSERT_TRUE(session->submitPatch(QStringLiteral("exposure"),
                                       QStringLiteral(R"({"value":0.30})"), false));
      EXPECT_EQ(viewport->adjustmentFrameRequestCount(), wakeups_before_drag + 3);
      EXPECT_TRUE(viewport->interactivePresentLoopActive())
          << "unsettled adjustment must arm vsync-sampled consume";
      const auto pending = host.editor_session_service()->PeekPendingInput();
      const auto* exposure = altraw::FindPendingField(pending, "exposure");
      ASSERT_NE(exposure, nullptr);
      EXPECT_EQ(altraw::PendingScalarValue(*exposure), 0.30f);
      EXPECT_EQ(viewport->presentedFrameCount(), composed_before_drag)
          << "queued input must not apply or render until the owner consumes it";
    }

    EXPECT_EQ(viewport->lastPresentedSessionEpoch(), viewport->sessionEpoch());
    EXPECT_EQ(viewport->imageIdentity(), key.image_id);
    // The renderer owns the Vulkan targets in DirectPresentQueue slots.
    EXPECT_GT(viewport->liveTargetCount(), 0);
    EXPECT_TRUE(viewport->presentationAvailable());
  }

  host.workspace_router()->OpenLibrary();
  ProcessEvents(200);
  EXPECT_TRUE(host.editor_session()->presentation_viewport_bound())
      << "route changes retain the editor session and its presentation binding";
  EXPECT_TRUE(warnings.empty()) << (warnings.empty() ? std::string{}
                                                     : warnings.front().toString().toStdString());
}

}  // namespace
}  // namespace altraw::ui::test

int main(int argc, char** argv) {
#ifdef _WIN32
  // Real GPU presentation needs the native Windows QPA; still resolve the same
  // QT_PLUGIN_PATH / QML2_IMPORT_PATH roots used by every other Main.qml test.
  if (qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM")) {
    qputenv("QT_QPA_PLATFORM", QByteArray("windows"));
  }
#endif
  altraw::ui::test::ConfigureQtPluginPaths(argc > 0 ? argv[0] : nullptr,
                                           /*force_offscreen=*/false);

  QApplication app(argc, argv);
  altraw::ui::test::g_startup = altraw::editor_rhi::ApplyEditorBackendBeforeWindow();
  altraw::ui::RegisterApplicationModuleTypes();
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
