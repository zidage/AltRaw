//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

/// @file editor_adjustment_transfer_real_project_e2e_test.cpp
/// @brief Replays Copy/Paste through production Main.qml on a packed project.

#include <gtest/gtest.h>

#include <QAbstractItemModel>
#include <QImage>
#include <QPoint>
#include <QQuickItem>
#include <QQuickWindow>
#include <QTest>
#include <QVariantList>
#include <QVariantMap>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <functional>
#include <span>
#include <string>

#include "app/adjustment_transfer_service.hpp"
#include "app/pipeline_history_applier.hpp"
#include "app/pipeline_service.hpp"
#include "edit/graph/color_grade_node_model.hpp"
#include "edit/graph/pipeline_document.hpp"
#include "edit/graph/repair_operation.hpp"
#include "edit/history/commit_graph.hpp"
#include "edit/history/pipeline_edit_batch.hpp"
#include "edit/mask/mask_expression.hpp"
#include "edit/mask/mask_model.hpp"
#include "image/raster_color_description.hpp"
#include "io/image/image_loader.hpp"
#include "support/default_document_render_backend.hpp"
#include "support/editor_mini_git_project_fixture.hpp"
#include "support/harness_completing_pipeline_scheduler_port.hpp"
#include "ui/alcedo_main/album_backend/adjustment_transfer_dialog_model.hpp"
#include "ui/alcedo_main/album_backend/adjustment_transfer_list_models.hpp"
#include "ui/main_qml_test_fixture.hpp"
#include "vulkan/vulkan_test_device.hpp"

namespace altraw::ui::test {
namespace {

auto WaitUntil(const std::function<bool()>& predicate, int timeout_ms) -> bool {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate()) {
      return true;
    }
    ProcessEvents(50);
  }
  return predicate();
}

auto ProjectPathFromEnvironment() -> std::filesystem::path {
  const auto value = qEnvironmentVariable("ALCEDO_REAL_ADJUSTMENT_PROJECT");
  if (value.isEmpty()) {
    return {};
  }
  return std::filesystem::path(value.toStdWString());
}

auto FindCheckedKeys(const QVariantList& rows) -> QVariantList {
  QVariantList keys;
  for (const auto& value : rows) {
    const auto row = value.toMap();
    if (row.value(QStringLiteral("checked")).toBool()) {
      keys.push_back(row.value(QStringLiteral("key")).toString());
    }
  }
  return keys;
}

auto RowForKey(const QVariantList& rows, const QString& key) -> QVariantMap {
  for (const auto& value : rows) {
    const auto row = value.toMap();
    if (row.value(QStringLiteral("key")).toString() == key) {
      return row;
    }
  }
  return {};
}

/// Project the focused node's item list model into the same row-map shape the
/// summary helpers consume: {key, label, value, checked, enabled}.
auto ItemRowsAsMaps(const QAbstractItemModel* model) -> QVariantList {
  QVariantList rows;
  if (model == nullptr) {
    return rows;
  }
  for (int row = 0; row < model->rowCount(); ++row) {
    const auto index = model->index(row, 0);
    rows.push_back(QVariantMap{
        {"key", model->data(index, AdjustmentTransferItemListModel::ItemKeyRole)},
        {"label", model->data(index, AdjustmentTransferItemListModel::DisplayNameRole)},
        {"value", model->data(index, AdjustmentTransferItemListModel::DisplayValueRole)},
        {"checked", model->data(index, AdjustmentTransferItemListModel::CheckedRole)},
        {"enabled", model->data(index, AdjustmentTransferItemListModel::EnabledRole)},
    });
  }
  return rows;
}

auto ThumbnailPoint(const QQuickItem& thumbnail_grid, int index) -> QPoint {
  const auto columns    = std::max(1, thumbnail_grid.property("columns").toInt());
  const auto cell_width = std::max(72, static_cast<int>(thumbnail_grid.width() / columns));
  const auto column     = index % columns;
  const auto row        = index / columns;
  return thumbnail_grid.mapToScene(QPointF(cell_width * column + 48, 48 + row * 96)).toPoint();
}

auto CenterOfItem(const QQuickItem& item) -> QPoint {
  return item.mapToScene(QPointF(item.width() * 0.5, item.height() * 0.5)).toPoint();
}

auto FindVisibleThumbnailGrid(QQuickWindow* window, int timeout_ms) -> QQuickItem* {
  QQuickItem* thumbnail_grid = nullptr;
  const auto  found          = WaitUntil(
      [&] {
        thumbnail_grid = window->findChild<QQuickItem*>(QStringLiteral("libraryThumbnailGridView"));
        return thumbnail_grid != nullptr && thumbnail_grid->isVisible() &&
               thumbnail_grid->width() > 0 && thumbnail_grid->height() > 0;
      },
      timeout_ms);
  return found ? thumbnail_grid : nullptr;
}

auto ClickEnabledItem(QQuickWindow* window, const QString& object_name) -> bool {
  auto* item = window->findChild<QQuickItem*>(object_name);
  if (item == nullptr || !item->isVisible() || !item->property("enabled").toBool()) {
    return false;
  }
  QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, CenterOfItem(*item));
  return true;
}

class RangeTransferTest : public ::testing::Test {
 protected:
  void                                      SetUp() override { project_.SetUp(); }
  void                                      TearDown() override { project_.TearDown(); }
  altraw::test::EditorMiniGitProjectFixture project_;
};

class SpotTransferTest : public vulkan::test_support::VulkanContextTestBase {
 protected:
  using Transfer = AdjustmentTransferService;
  using Planner  = DocumentTransferPlanner;
  altraw::test::EditorMiniGitProjectFixture project;
  std::unique_ptr<PipelineMgmtService>      service;
  void                                      SetUp() override {
    VulkanContextTestBase::SetUp();
    vulkan::VulkanContext::Create(vulkan::test_support::OptionsOfThisRun());
    project.SetUp();
    project.project().SaveProject(project.meta_path());
    service = std::make_unique<PipelineMgmtService>(project.storage(),
                                                                                         altraw::test::kDefaultDocumentRenderBackend);
  }
  void TearDown() override {
    service.reset();
    project.TearDown();
    VulkanContextTestBase::TearDown();
  }

  /// Import equal grids with either flat sky or a horizontal roof edge under the spot.
  auto Photo(unsigned id, bool roof = false) -> std::filesystem::path {
    auto   path = project.root_dir() / (std::to_string(id) + ".png");
    QImage image(129, 129, QImage::Format_RGB32);
    image.fill(qRgb(128, 128, 128));
    if (roof)
      for (int y = 0; y < 63; ++y)
        for (int x = 0; x < 129; ++x) image.setPixel(x, y, qRgb(240, 240, 240));
    image.setPixel(64, 64, qRgb(0, 0, 0));
    EXPECT_TRUE(image.save(QString::fromStdWString(path.wstring())));
    const auto bytes = ByteBufferLoader::LoadByteBufferFromPath(path);
    auto       doc   = CreateDefaultRasterPipelineDocument(
        ResolveRasterColorDescription(std::as_bytes(std::span(bytes)), RasterFileKind::Png));
    if (roof) doc.Geometry().SetCropRect({0.2f, 0.2f, 0.6f, 0.6f});
    service->InitializeImageRoot(id, std::move(doc), nullptr);
    return path;
  }
};

TEST_F(SpotTransferTest, SameSpotUsesDifferentTextureOnRoofAndSky) {
  const auto            sky = Photo(61), roof = Photo(62, true);
  const auto            original = service->AcquireCommittedSnapshot(62);
  const auto            mapping  = Transfer::InspectSpots(original->Document(), roof);
  auto                  source   = CreateDefaultPipelineDocument();
  const RepairOperation a{"a", {{64.5f, 64.5f}}, 3, {42, 42}, RepairMode::Heal, true};
  const RepairOperation b{"b", {{32, 32}}, 2, {12, 12}, RepairMode::Heal, true};
  const RepairOperation c{"c", {{28, 28}}, 2, {10, 10}, RepairMode::Clone, true};
  const RepairOperation d{"d", {{80, 80}, {81, 81}}, 2, {33, 33}, RepairMode::Heal, true};
  source.SetRepairs(std::array{&a, &c, &d, &b});
  for (const auto& invalid : {"c", "d", "unknown"})
    EXPECT_THROW((void)Planner::SelectSpots(source, std::array{std::string(invalid)}),
                 std::runtime_error);
  const auto spots  = Planner::SelectSpots(source, std::array{std::string("b"), std::string("a")});
  const auto first  = Transfer::SyncSpots(*service, 61, sky, mapping, spots);
  const auto second = Transfer::SyncSpots(*service, 62, roof, mapping, spots);
  const auto flat = first->Document().Repairs(), edge = second->Document().Repairs();
  ASSERT_EQ(flat.size(), 2u);
  ASSERT_EQ(edge.size(), 2u);
  EXPECT_NE(flat[0].Source(), edge[0].Source());
  EXPECT_NE(edge[0].Source(), a.Source());
  EXPECT_NE(edge[0].Id(), flat[0].Id());
  EXPECT_NE(edge[0].Id(), a.Id());
  EXPECT_EQ(edge[0].Target().front(), a.Target().front());
  EXPECT_EQ(edge[1].Target().front(), b.Target().front());
  EXPECT_EQ(edge[1].Radius(), b.Radius());
  const auto stored = service->LoadHistorySnapshot(62);
  ASSERT_EQ(stored.graph_->CommitCount(), 1u);
  const auto& commit = stored.graph_->GetCommit(*second->Head());
  const auto  batch  = PipelineEditBatch::FromJSON(commit.GetPayloadJSON());
  ASSERT_EQ(batch.changes.size(), 2u);
  auto        undone = ClonePipelineDocument(second->Document());
  std::string error;
  ASSERT_TRUE(ApplyPipelineEditBatch(undone, batch, PipelineEditApplyDirection::Inverse, &error))
      << error;
  EXPECT_EQ(undone.ToJson(), original->Document().ToJson());
}

TEST_F(SpotTransferTest, FailedSecondSpotLeavesPhotoUnchanged) {
  const auto       photo   = Photo(61);
  const auto       before  = service->AcquireCommittedSnapshot(61);
  const auto       mapping = Transfer::InspectSpots(before->Document(), photo);
  const std::array spots{Planner::Spot{{64.5f, 64.5f}, 3}, Planner::Spot{{64.5f, 64.5f}, 60}};
  EXPECT_THROW(Transfer::SyncSpots(*service, 61, photo, mapping, spots), std::runtime_error);
  const auto package  = Transfer::Capture(before->Document());
  const auto versions = service->LoadHistorySnapshot(61).graph_->GetAllVersionRefs().size();
  EXPECT_THROW(Transfer::SyncSpots(*service, 61, photo, mapping, spots, {}, &package),
               std::runtime_error);
  EXPECT_EQ(service->LoadHistorySnapshot(61).graph_->GetAllVersionRefs().size(), versions);
  EXPECT_EQ(service->LoadHistorySnapshot(61).graph_->CommitCount(), 0u);
  EXPECT_EQ(service->AcquireCommittedSnapshot(61)->Document().ToJson(),
            before->Document().ToJson());
  auto wrong = mapping;
  wrong.flip = 3;
  EXPECT_THROW(Transfer::SyncSpots(*service, 61, photo, wrong, spots), std::runtime_error);
  wrong        = mapping;
  wrong.serial = {1};
  EXPECT_FALSE(mapping.Difference(wrong).empty());
  wrong = mapping;
  wrong.warp++;
  EXPECT_FALSE(mapping.Difference(wrong).empty());
  EXPECT_EQ(service->LoadHistorySnapshot(61).graph_->CommitCount(), 0u);
  ASSERT_EQ(Transfer::SyncSpots(*service, 61, photo, mapping, std::span(spots).first(1))
                ->Document()
                .Repairs()
                .size(),
            1u);
}

TEST_F(SpotTransferTest, PasteKeepsDestinationRepairs) {
  const auto photo = Photo(61);
  const auto mapping =
      Transfer::InspectSpots(service->AcquireCommittedSnapshot(61)->Document(), photo);
  const auto            edited = Transfer::SyncSpots(*service, 61, photo, mapping,
                                                     std::array{Planner::Spot{{64.5f, 64.5f}, 3}});
  auto                  source = CreateDefaultPipelineDocument();
  const RepairOperation foreign{"foreign", {{32, 32}}, 2, {12, 12}, RepairMode::Heal, true};
  source.SetRepairs(std::array{&foreign});
  const auto  base   = service->LoadHistorySnapshot(61);
  CommitGraph graph  = *base.graph_;
  const auto  result = Transfer::PasteAsRootRelativeVersion(graph, base.root_->document,
                                                            Transfer::Capture(source), "New look");
  ASSERT_TRUE(result.pasted) << result.error;
  const auto pasted = service->PersistHistory(base, graph);
  ASSERT_EQ(pasted->Document().Repairs().size(), 1u);
  EXPECT_EQ(pasted->Document().Repairs()[0], edited->Document().Repairs()[0]);
}

TEST_F(RangeTransferTest, PastedExpressionRetainsRangeModes) {
  using Project          = altraw::test::EditorMiniGitProjectFixture;
  using Transfer         = AdjustmentTransferService;
  constexpr auto backend = altraw::test::kDefaultDocumentRenderBackend;
  auto           service = std::make_unique<PipelineMgmtService>(project_.storage(), backend);
  auto           source  = CreateDefaultPipelineDocument();
  auto&          grade   = *source.PrimaryGrade();
  MaskModel      face;
  face.id              = MaskId{"face"};
  face.range_mode      = MaskRangeMode::ExcludeEach;
  face.luminance_range = LuminanceRangeModel{0.68f, 1, 0.06f};
  face.color_range     = ColorRangeModel{340, 20, 10, 0.05f};
  grade.AddMask(face, 0);
  MaskModel eye;
  eye.id          = MaskId{"eye"};
  eye.range_mode  = MaskRangeMode::ExcludeHue;
  eye.color_range = ColorRangeModel{80, 120, 8};
  grade.AddMask(eye, 1);
  grade.SetMaskExpression({{MaskOp::Leaf, face.id}, {MaskOp::Leaf, eye.id}, {MaskOp::Subtract}});
  source.MarkTopologyChanged();

  const auto paste = [&](auto element, const PipelineDocument& document) {
    const auto  base    = service->LoadHistorySnapshot(element);
    CommitGraph updated = *base.graph_;
    const auto  package =
        Transfer::ImportPackage(Transfer::ExportPackage(Transfer::Capture(document)));
    const auto result =
        Transfer::PasteAsRootRelativeVersion(updated, base.root_->document, package, "Portrait");
    EXPECT_TRUE(result.pasted) << result.error;
    return service->PersistHistory(base, updated);
  };
  const auto first = paste(Project::kElementA, source);
  ASSERT_NE(first, nullptr);
  const auto prior  = service->LoadHistorySnapshot(Project::kElementB).graph_->GetActiveVersionId();
  const auto second = paste(Project::kElementB, first->Document());
  ASSERT_NE(second, nullptr);
  const auto version =
      service->LoadHistorySnapshot(Project::kElementB).graph_->GetActiveVersionId();
  ASSERT_NE(prior, version);
  const auto activate = [&](auto id) {
    const auto  base    = service->LoadHistorySnapshot(Project::kElementB);
    CommitGraph updated = *base.graph_;
    updated.SetActiveVersionId(id);
    return service->PersistHistory(base, updated);
  };
  const auto original = activate(prior);
  ASSERT_NE(original, nullptr);
  EXPECT_EQ(original->Document().PrimaryGrade()->MaskCount(), 0u);
  ASSERT_NE(activate(version), nullptr);
  service.reset();
  project_.CloseAndReopenProject();
  PipelineMgmtService reopened(project_.storage(), backend);
  const auto          restored = reopened.AcquireCommittedSnapshot(Project::kElementB);
  ASSERT_NE(restored, nullptr);
  EXPECT_EQ(restored->Document().ToJson(), second->Document().ToJson());
  const auto& dest = *restored->Document().PrimaryGrade();
  ASSERT_EQ(dest.MaskCount(), 2u);
  for (const auto& operand : first->Document().PrimaryGrade()->Masks()) {
    EXPECT_EQ(dest.FindMask(operand.id), nullptr);
  }
  EXPECT_EQ(dest.MaskAt(0).range_mode, face.range_mode);
  EXPECT_EQ(dest.MaskAt(0).color_range, face.color_range);
  EXPECT_EQ(dest.MaskAt(0).luminance_range, face.luminance_range);
  EXPECT_EQ(dest.MaskAt(1).range_mode, eye.range_mode);
  EXPECT_EQ(dest.MaskAt(1).color_range, eye.color_range);
  EXPECT_EQ(dest.Expression(), (MaskExpression{{MaskOp::Leaf, dest.MaskAt(0).id},
                                               {MaskOp::Leaf, dest.MaskAt(1).id},
                                               {MaskOp::Subtract}}));
}

TEST_F(MainQmlTestFixture, RealPackedProjectCopyPasteReloadsToneSnapshot) {
  const auto source_path = ProjectPathFromEnvironment();
  if (source_path.empty() || !std::filesystem::is_regular_file(source_path)) {
    GTEST_SKIP() << "Set ALCEDO_REAL_ADJUSTMENT_PROJECT to the packed project used for this flow";
  }

  auto loaded = LoadMainWindowWithPackedProject(source_path);
  ASSERT_NE(loaded, nullptr);
  ASSERT_NE(loaded->window, nullptr);
  ASSERT_GE(loaded->host.library()->Thumbnails().size(), 2);

  // This regression exercises persisted adjustment state through the production
  // QML workflow. Frame contents are covered by the dedicated GPU E2E tests;
  // provide a lightweight presentation frame here so session close cannot wait
  // on an unrelated RAW decode after the panel assertions have completed.
  auto* coordinator = loaded->host.editor_render_coordinator();
  ASSERT_NE(coordinator, nullptr);
  auto harness = std::make_shared<altraw::test::HarnessCompletingPipelineSchedulerPort>();
  harness->SetSinkResolver([&loaded]() -> altraw::IFrameSink* {
    return loaded->host.editor_session() ? loaded->host.editor_session()->presentation_frame_sink()
                                         : nullptr;
  });
  harness->SetFrameProducer([](altraw::IFrameSink* sink, const altraw::EditorRenderRequest&) {
    if (sink == nullptr) {
      return false;
    }
    const auto mapping = sink->MapResourceForWrite(altraw::FrameMemoryDomain::HostVisible);
    if (mapping) {
      sink->UnmapResource();
    }
    sink->NotifyFrameReady(altraw::FrameCompletionSubmission{});
    return true;
  });
  // Forward completion: coordinator installs on_complete at Schedule.
  coordinator->SetPipelineSchedulerPort(std::move(harness));

  const auto first          = loaded->host.library()->Thumbnails().at(0).toMap();
  const auto second         = loaded->host.library()->Thumbnails().at(1).toMap();
  const uint source_element = first.value(QStringLiteral("elementId")).toUInt();
  const uint source_image   = first.value(QStringLiteral("imageId")).toUInt();
  const uint target_element = second.value(QStringLiteral("elementId")).toUInt();
  const uint target_image   = second.value(QStringLiteral("imageId")).toUInt();
  ASSERT_GT(source_element, 0u);
  ASSERT_GT(source_image, 0u);
  ASSERT_GT(target_element, 0u);
  ASSERT_GT(target_image, 0u);
  ASSERT_NE(source_element, target_element);

  auto* window       = loaded->window;
  auto* session      = loaded->host.editor_session();
  auto* context_menu = window->findChild<QObject*>(QStringLiteral("imageContextMenu"));
  ASSERT_NE(session, nullptr);
  ASSERT_NE(context_menu, nullptr);

  // Open the first image in the editor, then use the production Copy dialog.
  auto* source_grid = FindVisibleThumbnailGrid(window, 30000);
  ASSERT_NE(source_grid, nullptr);
  ProcessEvents(100);  // Let GridView lay out the first two real project delegates.
  QTest::mouseDClick(window, Qt::LeftButton, Qt::NoModifier, ThumbnailPoint(*source_grid, 0));
  ASSERT_TRUE(WaitUntil(
      [&] { return session->has_image() && session->element_id() == source_element; }, 30000));
  QObject* source_exposure_model   = nullptr;
  QObject* source_shadows_model    = nullptr;
  QObject* source_highlights_model = nullptr;
  ASSERT_TRUE(WaitUntil(
      [&] {
        source_exposure_model = window->findChild<QObject*>(QStringLiteral("toneExposureModel"));
        source_shadows_model  = window->findChild<QObject*>(QStringLiteral("toneShadowsModel"));
        source_highlights_model =
            window->findChild<QObject*>(QStringLiteral("toneHighlightsModel"));
        return !session->adjustment_snapshot().isEmpty() && source_exposure_model != nullptr &&
               source_shadows_model != nullptr && source_highlights_model != nullptr;
      },
      30000));
  const double source_panel_exposure   = source_exposure_model->property("value").toDouble();
  const double source_panel_shadows    = source_shadows_model->property("value").toDouble();
  const double source_panel_highlights = source_highlights_model->property("value").toDouble();

  // The transfer menu is owned by the library grid. Finish the source editor
  // session before replaying the grid's Copy/Paste context-menu workflow.
  auto*        library_nav = window->findChild<QQuickItem*>(QStringLiteral("libraryNavButton"));
  ASSERT_NE(library_nav, nullptr);
  QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, CenterOfItem(*library_nav));
  ASSERT_TRUE(WaitUntil([&] { return !session->has_image(); }, 30000));

  ASSERT_TRUE(window->property("backendInteractive").toBool());
  auto* thumbnail_grid = FindVisibleThumbnailGrid(window, 30000);
  ASSERT_NE(thumbnail_grid, nullptr);
  QTest::mouseClick(window, Qt::RightButton, Qt::NoModifier, ThumbnailPoint(*thumbnail_grid, 0));
  ASSERT_TRUE(WaitUntil(
      [&] {
        return window->property("pendingAdjustmentSource").toMap().value("elementId").toUInt() ==
               source_element;
      },
      5000));
  ASSERT_TRUE(ClickEnabledItem(window, QStringLiteral("imageContextAction_copy-adjustments")));

  auto* dialog = window->findChild<QObject*>(QStringLiteral("adjustmentTransferDialog"));
  ASSERT_NE(dialog, nullptr);
  ASSERT_TRUE(dialog->property("visible").toBool() || dialog->property("opened").toBool());
  auto* dialog_model = qobject_cast<AdjustmentTransferDialogModel*>(
      dialog->property("dialogModel").value<QObject*>());
  ASSERT_NE(dialog_model, nullptr);
  ASSERT_GT(dialog_model->versions()->rowCount(), 0);
  EXPECT_FALSE(dialog->property("selectedSourceVersionId").toString().isEmpty());

  const auto source_rows     = ItemRowsAsMaps(dialog_model->items());
  const auto source_exposure = RowForKey(source_rows, QStringLiteral("adj:grade.primary.exposure"));
  const auto source_shadows  = RowForKey(source_rows, QStringLiteral("adj:grade.primary.shadows"));
  const auto source_highlights =
      RowForKey(source_rows, QStringLiteral("adj:grade.primary.highlights"));
  ASSERT_FALSE(source_exposure.isEmpty());
  ASSERT_FALSE(source_shadows.isEmpty());
  ASSERT_FALSE(source_highlights.isEmpty());
  EXPECT_NE(source_exposure.value(QStringLiteral("value")).toString(), QStringLiteral("0.00"));
  EXPECT_NEAR(source_panel_exposure, source_exposure.value(QStringLiteral("value")).toDouble(),
              0.02);
  EXPECT_DOUBLE_EQ(source_panel_shadows, source_shadows.value(QStringLiteral("value")).toDouble());
  EXPECT_DOUBLE_EQ(source_panel_highlights,
                   source_highlights.value(QStringLiteral("value")).toDouble());

  ASSERT_FALSE(FindCheckedKeys(source_rows).isEmpty());
  ASSERT_TRUE(ClickEnabledItem(window, QStringLiteral("adjustmentTransferAcceptButton")));
  ASSERT_TRUE(WaitUntil(
      [&] { return !dialog->property("visible").toBool() && !dialog->property("opened").toBool(); },
      5000));

  auto* transfer = loaded->host.adjustment_transfer();
  ASSERT_NE(transfer, nullptr);
  ASSERT_TRUE(transfer->package_available());
  const auto copied_rows     = transfer->package_summary();
  const auto copied_exposure = RowForKey(copied_rows, QStringLiteral("adj:grade.primary.exposure"));
  ASSERT_FALSE(copied_exposure.isEmpty());
  EXPECT_EQ(copied_exposure.value(QStringLiteral("value")),
            source_exposure.value(QStringLiteral("value")));

  // Use the second image's actual context-menu path for Paste as well.
  QTest::mouseClick(window, Qt::RightButton, Qt::NoModifier, ThumbnailPoint(*thumbnail_grid, 1));
  ASSERT_TRUE(WaitUntil(
      [&] {
        return window->property("pendingAdjustmentSource").toMap().value("elementId").toUInt() ==
               target_element;
      },
      5000));
  ASSERT_TRUE(ClickEnabledItem(window, QStringLiteral("imageContextAction_paste-adjustments")));
  ASSERT_TRUE(dialog->property("visible").toBool() || dialog->property("opened").toBool());
  EXPECT_EQ(dialog->property("mode").toString(), QStringLiteral("paste"));
  EXPECT_EQ(dialog->property("adjustmentRows").toList(), copied_rows);
  ASSERT_TRUE(ClickEnabledItem(window, QStringLiteral("adjustmentTransferAcceptButton")));
  ASSERT_TRUE(WaitUntil(
      [&] { return !dialog->property("visible").toBool() && !dialog->property("opened").toBool(); },
      5000));

  // Open the pasted target, then close it so the next open reads the persisted
  // target pipeline through the same history/session path as a user reopening it.
  ProcessEvents(100);
  QTest::mouseDClick(window, Qt::LeftButton, Qt::NoModifier, ThumbnailPoint(*thumbnail_grid, 1));
  ASSERT_TRUE(WaitUntil(
      [&] { return session->has_image() && session->element_id() == target_element; }, 30000));
  ASSERT_TRUE(WaitUntil(
      [&] {
        const auto history = session->history_snapshot();
        return std::ranges::any_of(history.versions, [](const auto& version) {
          return version.active && version.display_name == "Pasted Adjustments";
        });
      },
      5000))
      << "Library Paste did not publish its root-relative Version to the reopened editor";

  auto* target_exposure_model = window->findChild<QObject*>(QStringLiteral("toneExposureModel"));
  auto* target_shadows_model  = window->findChild<QObject*>(QStringLiteral("toneShadowsModel"));
  auto* target_highlights_model =
      window->findChild<QObject*>(QStringLiteral("toneHighlightsModel"));
  ASSERT_NE(target_exposure_model, nullptr);
  ASSERT_NE(target_shadows_model, nullptr);
  ASSERT_NE(target_highlights_model, nullptr);
  ASSERT_TRUE(WaitUntil(
      [&] {
        return std::abs(target_exposure_model->property("value").toDouble() -
                        source_panel_exposure) < 0.02 &&
               target_shadows_model->property("value").toDouble() == source_panel_shadows &&
               target_highlights_model->property("value").toDouble() == source_panel_highlights;
      },
      30000));
  library_nav = window->findChild<QQuickItem*>(QStringLiteral("libraryNavButton"));
  ASSERT_NE(library_nav, nullptr);
  QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, CenterOfItem(*library_nav));
  ASSERT_TRUE(WaitUntil([&] { return !session->has_image(); }, 30000));
  auto* reopened_grid = FindVisibleThumbnailGrid(window, 30000);
  ASSERT_NE(reopened_grid, nullptr);
  ProcessEvents(100);
  QTest::mouseDClick(window, Qt::LeftButton, Qt::NoModifier, ThumbnailPoint(*reopened_grid, 1));
  ASSERT_TRUE(WaitUntil(
      [&] { return session->has_image() && session->element_id() == target_element; }, 30000));

  auto* exposure_model   = window->findChild<QObject*>(QStringLiteral("toneExposureModel"));
  auto* shadows_model    = window->findChild<QObject*>(QStringLiteral("toneShadowsModel"));
  auto* highlights_model = window->findChild<QObject*>(QStringLiteral("toneHighlightsModel"));
  ASSERT_NE(exposure_model, nullptr);
  ASSERT_NE(shadows_model, nullptr);
  ASSERT_NE(highlights_model, nullptr);

  ASSERT_TRUE(WaitUntil([&] { return !session->adjustment_snapshot().isEmpty(); }, 5000));
  const auto reopened_snapshot = session->adjustment_snapshot();
  ASSERT_FALSE(reopened_snapshot.isEmpty())
      << "The reopened session published no adjustment snapshot";
  ASSERT_TRUE(reopened_snapshot.contains(QStringLiteral("exposure")));
  ASSERT_TRUE(reopened_snapshot.contains(QStringLiteral("shadows")));
  ASSERT_TRUE(reopened_snapshot.contains(QStringLiteral("highlights")));
  EXPECT_DOUBLE_EQ(
      reopened_snapshot.value(QStringLiteral("exposure")).toMap().value("exposure").toDouble(),
      exposure_model->property("value").toDouble());
  EXPECT_DOUBLE_EQ(
      reopened_snapshot.value(QStringLiteral("shadows")).toMap().value("shadows").toDouble(),
      shadows_model->property("value").toDouble());
  EXPECT_DOUBLE_EQ(
      reopened_snapshot.value(QStringLiteral("highlights")).toMap().value("highlights").toDouble(),
      highlights_model->property("value").toDouble());
  EXPECT_NEAR(exposure_model->property("value").toDouble(),
              source_exposure.value(QStringLiteral("value")).toDouble(), 0.02);
  EXPECT_DOUBLE_EQ(shadows_model->property("value").toDouble(),
                   source_shadows.value(QStringLiteral("value")).toDouble());
  EXPECT_DOUBLE_EQ(highlights_model->property("value").toDouble(),
                   source_highlights.value(QStringLiteral("value")).toDouble());

  const auto version_count_before_editor_paste = session->history_snapshot().versions.size();
  const auto editor_paste                      = transfer->PasteIntoEditor(session);
  ASSERT_TRUE(editor_paste.value(QStringLiteral("success")).toBool())
      << editor_paste.value(QStringLiteral("message")).toString().toStdString();
  ASSERT_TRUE(WaitUntil(
      [&] {
        return session->can_edit() &&
               session->history_snapshot().versions.size() == version_count_before_editor_paste + 1;
      },
      30000));
  EXPECT_FALSE(session->last_history_failed()) << session->last_history_message().toStdString();
  EXPECT_FALSE(
      session->last_error().contains(QStringLiteral("mini-Git journal fold does not match")));
}

}  // namespace
}  // namespace altraw::ui::test
