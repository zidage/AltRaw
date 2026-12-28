//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "app/adjustment_transfer_service.hpp"
#include "app/project_package_service.hpp"
#include "storage/mapper/duckorm/duckdb_orm.hpp"
#include "support/brush_session_fixture.hpp"
#include "support/default_document_render_backend.hpp"
#include "support/mixer_edit_support.hpp"
#include "support/storage_test_access.hpp"

namespace altraw::ui::brush_test {
namespace {
using Transfer = AdjustmentTransferService;

TEST_F(RawBrushTest, PasteSharesCoverageAcrossPhotosAndSurvivesProjectReopen) {
  Arm();
  auto original = Export();
  ASSERT_GT(original.cols, 3000);
  ASSERT_GT(original.rows, 1500);
  const Extent2D extent{static_cast<unsigned>(original.cols), static_cast<unsigned>(original.rows)};
  const auto     stroke = [&](float x, float radius, float hardness) {
    BrushInput input{Kind::BeginSelected,
                         {52, 520},
                     NodeId{"grade.primary"},
                         {},
                     extent,
                         {x, extent.height / 2.f},
                     paint,
                     radius,
                     1,
                     hardness};
    ASSERT_EQ(runtime_->service->SubmitBrushInput(input).kind, EditorSessionResultKind::Accepted);
    CompleteFrames();
    const auto preview = scheduler->scheduled().back().intent.brush_preview;
    ASSERT_TRUE(preview && preview->last);
    ASSERT_EQ(preview->last->samples.size(), 1u);
    EXPECT_EQ(preview->last->samples.front().hardness, hardness);
    EXPECT_EQ(preview->initial_feather, 0);
    input.kind = Kind::Finish;
    ASSERT_EQ(runtime_->service->SubmitBrushInput(input).kind, EditorSessionResultKind::Accepted);
    Send(Kind::Flush);
    CompleteFrames();
  };
  ASSERT_NO_FATAL_FAILURE(stroke(extent.width * .25f, 750, .2f));
  ASSERT_NO_FATAL_FAILURE(stroke(extent.width * .75f, 50, 1));
  Send(Kind::Close);
  auto expected = Export();
  EXPECT_GT(cv::norm(original, expected, cv::NORM_INF), .001);
  original.release();
  const auto key     = Key();
  const auto source  = Read();
  const auto package = Transfer::Capture(test::EditorWorkingPreview(*pipeline_, 52)->Document());
  const auto original_id = package.color_grades_.front().masks->front().id;
  Image      target(521, raw_, ImageType::DEFAULT);
  MetadataExtractor::ExtractEXIF_ToImage(raw_, target);
  ASSERT_TRUE(target.HasRawColorContext());
  service_->InitializeImageRoot(53, CreateDefaultPipelineDocument(), &target.GetRawColorContext());
  const auto packed = dir_ / "photo.alcd";
  QString    error;
  {
    auto        base  = service_->LoadHistorySnapshot(53);
    CommitGraph graph = *base.graph_;
    auto        paste = Transfer::PasteAsRootRelativeVersion(graph, base.root_->document, package,
                                                             "Soft brush", {.project = service_.get()});
    ASSERT_TRUE(paste.pasted) << paste.error;
    auto saved = service_->PersistHistory(base, graph);
    ASSERT_EQ(saved->Head(), paste.new_head);
    EXPECT_EQ(Key(), key);
    project_->SaveProject(dir_ / "photo.json");
    const auto                      owner    = project_->GetProjectPackageService();
    const auto                      database = dir_ / "compressed.db";
    std::shared_ptr<ProjectService> project  = std::move(project_);
    ASSERT_TRUE(owner->CreateLiveDbSnapshot(project, database, &error)) << error.toStdString();
    ASSERT_TRUE(owner->SaveProjectPackage(packed, dir_ / "photo.json", database, &error))
        << error.toStdString();
  }
  CloseSource();
  ProjectPackageService packages;
  const auto            workspace = dir_ / "extracted";
  std::filesystem::create_directory(workspace);
  std::filesystem::path db, meta;
  std::uint64_t         checksum = 0;
  ASSERT_TRUE(packages.UnpackProjectToWorkspace(packed, workspace, QStringLiteral("extracted"), &db,
                                                &meta, &error, &checksum))
      << error.toStdString();
  project_          = std::make_unique<ProjectService>(db, meta, ProjectOpenMode::kLoadExisting);
  service_          = std::make_shared<PipelineMgmtService>(project_->GetStorage(),
                                                            test::kDefaultDocumentRenderBackend);
  const auto  photo = service_->AcquireCommittedSnapshot(53);
  const auto* grade = photo->Document().PrimaryGrade();
  ASSERT_EQ(grade->MaskCount(), 1u);
  EXPECT_NE(grade->MaskAt(0).id, original_id);
  const auto& brush = std::get<BrushMaskSource>(grade->MaskAt(0).source);
  EXPECT_EQ(brush.state_key, key);
  {
    auto       session = project_->GetStorage()->OpenSession();
    auto&      store   = session.Brushes();
    const auto read    = store.ReadRaster(brush.state_key);
    EXPECT_EQ(read.state.reference, extent);
    EXPECT_EQ(read.state.root, source.state.root);
    EXPECT_EQ(BrushRasterPixels(read), BrushRasterPixels(source));
    EXPECT_EQ(read.state.tip, source.state.tip);
    auto       last  = store.ReadStroke(read.state.tip);
    const auto first = store.ReadStroke(last.previous);
    EXPECT_TRUE(first.previous.empty());
    EXPECT_EQ(first.stroke.samples->front().hardness, .2f);
    EXPECT_EQ(first.stroke.samples->front().radius, 750);
  }
  const auto rendered = ExportPhoto(*photo);
  ASSERT_EQ(rendered.size(), expected.size());
  EXPECT_LT(cv::norm(rendered, expected, cv::NORM_INF), 1e-5);
}

TEST_F(BrushSessionTest, PortraitInputEditsLandscapeCoverageInItsOriginalBasis) {
  Click();
  Send(Kind::Close);
  auto&      editor = *runtime_->service;
  const auto mask =
      test::EditorWorkingPreview(*pipeline_, 52)->Document().PrimaryGrade()->MaskAt(0).id;
  MaskCommand(EditorMaskCreationCommandKind::SelectMask, mask);
  const Extent2D            portrait{320, 960};
  EditorMaskCreationCommand move;
  move.source_kind              = MaskSourceKind::Brush;
  move.node_id                  = NodeId{"grade.primary"};
  move.mask_id                  = mask;
  move.handle                   = AnalyticMaskHandle::BrushPlacement;
  move.sample.brush_view_extent = portrait;
  using Command                 = EditorMaskCreationCommandKind;
  for (auto kind : {Command::BeginMove, Command::Append, Command::Finish}) {
    move.kind                    = kind;
    move.sample.reference_pixels = kind == Command::BeginMove ? Vector2{10, 20} : Vector2{42, 116};
    ASSERT_EQ(editor.EnqueueMaskCreation(move).kind, EditorSessionResultKind::Accepted);
  }
  CompleteFrames();
  const auto after = test::EditorWorkingPreview(*pipeline_, 52);
  EXPECT_EQ(std::get<BrushMaskSource>(after->Document().PrimaryGrade()->MaskAt(0).source)
                .placement_translation,
            (Vector2{64, 48}));
  BrushInput input{Kind::BeginSelected,
                   {52, 520},
                   NodeId{"grade.primary"},
                   mask,
                   portrait,
                   {160, 480},
                   paint,
                   12,
                   1,
                   .2f};
  for (auto kind : {Kind::BeginSelected, Kind::Finish, Kind::Flush, Kind::Close}) {
    input.kind  = kind;
    auto result = editor.SubmitBrushInput(input);
    ASSERT_EQ(result.kind, EditorSessionResultKind::Accepted) << result.message;
  }
  const auto raster = Read();
  EXPECT_EQ(raster.state.reference, (Extent2D{640, 480}));
  const auto pixels = BrushRasterPixels(raster);
  EXPECT_GT(pixels.at(192 * 640 + 256), 0);
  EXPECT_GT(pixels.at(16 * 640 + 16), 0);
  EXPECT_EQ(Count(), 2u);
}

TEST_F(BrushSessionTest, GraphPasteReusesBrushAssetsAndRejectsMissingTilesBeforeCreatingVersion) {
  project_->SaveProject(dir_ / "photo.json");
  Click();
  Send(Kind::Close);
  const auto key    = Key();
  const auto count  = Count();
  const auto writes = writes_->calls.load();
  auto       source = ClonePipelineDocument(test::EditorWorkingPreview(*pipeline_, 52)->Document());
  test::EditGroup(source, test::CreateGroup());
  const auto package = Transfer::CaptureGraph(source);
  const auto root    = CreateDefaultPipelineDocument();
  EXPECT_THROW((void)DocumentTransferPlanner::Plan(package, root), std::runtime_error);
  service_->InitializeImageRoot(53, CreateDefaultPipelineDocument(), nullptr);
  const auto  base  = service_->LoadHistorySnapshot(53);
  CommitGraph graph = *base.graph_;
  const auto  paste = [&] {
    return Transfer::PasteAsRootRelativeVersion(graph, base.root_->document, package, "Brush",
                                                 {.project = service_.get()});
  };
  const auto result = paste();
  ASSERT_TRUE(result.pasted) << result.error;
  const auto photo = service_->PersistHistory(base, graph);
  ASSERT_EQ(photo->Head(), result.new_head);
  const auto& doc = photo->Document();
  EXPECT_EQ(doc.Graph().Edges().size(), source.Graph().Edges().size());
  ASSERT_EQ(doc.PrimaryGrade()->MaskCount(), 1u);
  const auto& mask = doc.PrimaryGrade()->MaskAt(0);
  EXPECT_NE(mask.id, source.PrimaryGrade()->MaskAt(0).id);
  EXPECT_EQ(std::get<BrushMaskSource>(mask.source).state_key, key);
  EXPECT_EQ(Count(), count);
  EXPECT_EQ(writes_->calls.load(), writes);
  {
    auto guard = StorageTestAccess::GetDatabase(*project_->GetStorage()).GetConnectionGuard();
    auto lock  = guard.Lock();
    duckorm::execute(guard.conn_, duckorm::expr::raw("DELETE FROM MaskAsset"));
  }
  const auto rejected = paste();
  EXPECT_FALSE(rejected.pasted);
  EXPECT_EQ(writes_->calls.load(), writes);
  EXPECT_FALSE(rejected.error.empty());
  EXPECT_EQ(graph.GetActiveVersionId(), result.new_version_id);
  EXPECT_EQ(graph.GetActiveVersionRef().head_commit_hash, result.new_head);
  EXPECT_EQ(graph.GetAllVersionRefs().size(), 2u);
  EXPECT_EQ(graph.CommitCount(), 1u);
}

TEST_F(BrushSessionTest, MissingTileLeavesDestinationUnchanged) {
  Click();
  Send(Kind::Close);
  const auto photo   = test::EditorWorkingPreview(*pipeline_, 52);
  const auto package = Transfer::Capture(photo->Document());
  // The renderer may already have the pixels. Paste must check the backing store.
  ASSERT_TRUE(service_->MaskAssets()->ReadBrush(Key()));
  {
    auto guard = StorageTestAccess::GetDatabase(*project_->GetStorage()).GetConnectionGuard();
    auto lock  = guard.Lock();
    duckorm::execute(guard.conn_, duckorm::expr::raw("DELETE FROM MaskAsset"));
  }
  service_->InitializeImageRoot(53, CreateDefaultPipelineDocument(), nullptr);
  auto        base   = service_->LoadHistorySnapshot(53);
  CommitGraph graph  = *base.graph_;
  const auto  result = Transfer::PasteAsRootRelativeVersion(
      graph, base.root_->document, package, "Incomplete", {.project = service_.get()});
  EXPECT_FALSE(result.pasted);
  EXPECT_FALSE(result.error.empty());
  EXPECT_EQ(graph.GetActiveVersionId(), base.graph_->GetActiveVersionId());
  EXPECT_EQ(graph.GetActiveVersionRef().head_commit_hash,
            base.graph_->GetActiveVersionRef().head_commit_hash);
  EXPECT_EQ(graph.GetAllVersionRefs().size(), base.graph_->GetAllVersionRefs().size());
  EXPECT_EQ(graph.CommitCount(), 0u);
}

TEST_F(BrushSessionTest, ProjectBrushReferencesCannotEnterPresetFiles) {
  Click();
  Send(Kind::Close);
  const auto photo   = test::EditorWorkingPreview(*pipeline_, 52);
  const auto package = Transfer::Capture(photo->Document());
  EXPECT_THROW((void)Transfer::ExportPackage(package), std::runtime_error);
  EXPECT_THROW((void)DocumentTransferPlanner::Plan(package, CreateDefaultPipelineDocument()),
               std::runtime_error);
  auto portable                                        = package;
  portable.color_grades_.front().masks->front().source = RadialMaskSource{};
  portable.fingerprint_.clear();
  auto json = Transfer::ExportPackage(portable);
  json.erase("fingerprint");
  auto& masks = json.at("color_grades").at(0).at("masks");
  (masks.is_array() ? masks : masks.at("items")).at(0).at("source") =
      MaskSourceToJson(package.color_grades_.front().masks->front().source);
  EXPECT_THROW((void)Transfer::ImportPackage(json), std::runtime_error);
}

TEST_F(BrushSessionTest, ImplicitAddOmitsAiButSubtractionRequiresItsSubject) {
  Click();
  Send(Kind::Close);
  auto       doc   = CreateDefaultPipelineDocument();
  auto*      grade = doc.PrimaryGrade();
  const auto asset = ai_mask_test::MakeEllipseAsset({640, 480}, {0, 0, 640, 480});
  auto       ai    = ai_mask_test::MakeAiMask(asset, {640, 480}, "subject");
  grade->AddMask(ai, 0);
  MaskModel mask;
  mask.id     = MaskId{"correction"};
  mask.source = BrushMaskSource{Key(), {64, -48}, 4};
  grade->AddMask(mask, 1);
  auto package = Transfer::Capture(doc);
  ASSERT_EQ(package.color_grades_.front().masks->size(), 1u);
  const auto  planned = DocumentTransferPlanner::Plan(package, CreateDefaultPipelineDocument(),
                                                      {.project = service_.get()});
  const auto& copied =
      std::get<BrushMaskSource>(planned.package.color_grades_.front().masks->front().source);
  EXPECT_EQ(copied.placement_translation, (Vector2{64, -48}));
  EXPECT_EQ(copied.feather_radius, 4);
  grade->SetMaskExpression({{MaskOp::Leaf, ai.id}, {MaskOp::Leaf, mask.id}, {MaskOp::Subtract}});
  EXPECT_THROW((void)Transfer::Capture(doc), std::runtime_error);
}
}  // namespace
}  // namespace altraw::ui::brush_test
