//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <future>
#include <memory>
#include <opencv2/core.hpp>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

#include "app/editor_mini_git_materializer.hpp"
#include "app/editor_session_bootstrap.hpp"
#include "app/project_service.hpp"
#include "edit/graph/color_grade_node_model.hpp"
#include "edit/history/mini_git_working_history.hpp"
#include "edit/mask/brush_state.hpp"
#include "edit/operators/models/builtin_type_ids.hpp"
#include "edit/pipeline/pipeline_executor.hpp"
#include "edit/runtime/ai_mask_raster_test_support.hpp"
#include "edit/runtime/pipeline_apply_request.hpp"
#include "edit/runtime/vulkan_workspace_test_support.hpp"
#include "image/image.hpp"
#include "image/image_buffer.hpp"
#include "image/metadata_extractor.hpp"
#include "io/image/image_loader.hpp"
#include "support/editor_history_port_test_reads.hpp"
#include "support/editor_session_test_ports.hpp"
#include "support/test_temp_directory.hpp"
#include "ui/alcedo_main/album_backend/editor_session_history_port.hpp"
#include "ui/alcedo_main/album_backend/editor_session_mask_asset_port.hpp"
#include "ui/alcedo_main/album_backend/editor_session_pipeline_port.hpp"
#include "utils/clock/time_provider.hpp"

namespace altraw::ui {
namespace {
using Kind                   = BrushInput::Kind;
constexpr auto         erase = BrushStrokeMode::Erase;
constexpr auto         paint = BrushStrokeMode::Paint;

/// Hold the first production write until the test has submitted the following strokes.
class ControlledWrites final : public IEditorMaskAssetPort {
 public:
  explicit ControlledWrites(std::shared_ptr<PipelineMgmtService> project)
      : port([project] { return project; }) {}
  auto OpenBrushProject() -> BrushProject override {
    auto project = port.OpenBrushProject();
    return {project.reader,
            [this, put = std::move(project.put)](auto parent, auto reference, const auto& stroke,
                                                 auto tiles, auto side) {
              if (++calls == 1) {
                started.set_value(std::this_thread::get_id());
                if (hold) resume.get_future().wait();
                if (fail) throw std::runtime_error("First write refused");
              }
              return put(parent, reference, stroke, tiles, side);
            },
            std::move(project.coverage_root)};
  }
  auto PutMaskAsset(const MaskAsset& asset, std::string* error) -> bool override {
    return port.PutMaskAsset(asset, error);
  }
  auto ReadMaskAsset(const MaskAssetKey& key, MaskAsset* out, std::string* error) -> bool override {
    return port.ReadMaskAsset(key, out, error);
  }
  EditorSessionMaskAssetPort    port;
  std::atomic<int>              calls{0};
  bool                          hold = false, fail = false;
  std::promise<std::thread::id> started;
  std::promise<void>            resume;
};

class BrushSessionTest : public vulkan_workspace_test::VulkanWorkspaceFixture {
 protected:
  void SetUp() override {
    VulkanWorkspaceFixture::SetUp();
    TimeProvider::Refresh();
    project_ = std::make_unique<ProjectService>(dir_ / "photo.db", dir_ / "photo.json");
    service_ = std::make_shared<PipelineMgmtService>(project_->GetStorage());
    writes_  = std::make_shared<ControlledWrites>(service_);
    ASSERT_NO_FATAL_FAILURE(InitializePhoto());
    BindHistory();
    scheduler      = std::make_shared<EditorSessionBootstrapSchedulerPort>();
    runtime_       = EditorSessionRuntime::CreateWithPorts(
        pipeline_, history_, std::make_shared<test::FakeEditorTaskPort>(), scheduler, checkpoints_,
        std::make_shared<test::FakeEditorThumbnailPort>(), nullptr, nullptr, nullptr, writes_);
    auto& editor = *runtime_->service;
    editor.SetPresentationSinkId(1);
    editor.SetPresentationSize(640, 480);
    editor.Open(52, 520);
    editor.DrainCommandQueueForTests();
    CompleteFrames();
    ASSERT_EQ(editor.state(), EditorSessionState::Interactive);
    Send(Kind::Open);
  }

  void BindHistory() {
    pipeline_ = std::make_shared<EditorSessionPipelinePort>();
    pipeline_->SetServices({[this] { return service_; }, {}});
    history_ = std::make_shared<EditorSessionHistoryPort>();
    history_->SetServices(
        {[this](sl_element_id_t id) { return id == 52 ? path_ : dir_ / "other.wal"; }});
    history_->SetPipelinePort(pipeline_);
  }

  virtual void InitializePhoto() {
    service_->InitializeImageRoot(52, CreateDefaultPipelineDocument(), nullptr);
  }

  void         CompleteFrames() {
    auto& editor = *runtime_->service;
    editor.DrainCommandQueueForTests();
    while (completed_ < scheduler->scheduled().size()) {
      const auto i = completed_++;
      runtime_->coordinator->NotifySchedulerCompleted(scheduler->scheduled()[i].request_id, true);
      editor.DrainCommandQueueForTests();
    }
  }

  float initial_feather_ = 0;

  void Arm() {
    Send(Kind::Close);
    EditorMaskCreationCommand command;
    command.source_kind = MaskSourceKind::Brush;
    command.node_id     = NodeId{"grade.primary"};
    ASSERT_EQ(runtime_->service->EnqueueMaskCreation(command).kind,
              EditorSessionResultKind::Accepted);
  }

  void TearDown() override {
    if (writes_ && writes_->hold) writes_->resume.set_value();
    runtime_.reset();
    VulkanWorkspaceFixture::TearDown();
  }

  auto Input(Kind kind, float x = 16, BrushStrokeMode mode = paint, float strength = 1)
      -> EditorSessionResult {
    BrushInput input{kind, {52, 520}, NodeId{"grade.primary"}, {}, {640, 480}, {x, y_}, mode,
                     5,    strength};
    input.initial_feather = initial_feather_;
    return runtime_->service->SubmitBrushInput(input);
  }
  void Send(Kind kind, float x = 16, BrushStrokeMode mode = paint, float strength = 1) {
    auto result = Input(kind, x, mode, strength);
    ASSERT_EQ(result.kind, EditorSessionResultKind::Accepted) << result.message;
  }
  void Click(float strength = 1, BrushStrokeMode mode = paint) {
    Send(Kind::Begin, 16, mode, strength);
    Send(Kind::Finish);
  }
  void ThreeWhileWriting(bool fail = false) {
    writes_->hold = true;
    writes_->fail = fail;
    auto started  = writes_->started.get_future();
    Click(0.4f);
    ASSERT_EQ(started.wait_for(std::chrono::seconds(15)), std::future_status::ready);
    EXPECT_NE(started.get(), std::this_thread::get_id());
    Click(1);
    Click(1, erase);
    EXPECT_FALSE(Head());
    EXPECT_FALSE(std::filesystem::exists(path_) && std::filesystem::file_size(path_));
    EXPECT_EQ(writes_->calls, 1);
    writes_->resume.set_value();
    writes_->hold = false;
  }
  void MaskCommand(EditorMaskCreationCommandKind kind, MaskId mask = {}) {
    EditorMaskCreationCommand command;
    command.kind    = kind;
    command.node_id = NodeId{"grade.primary"};
    command.mask_id = std::move(mask);
    ASSERT_EQ(runtime_->service->EnqueueMaskCreation(command).kind,
              EditorSessionResultKind::Accepted);
    CompleteFrames();
  }

  auto Count() { return test::EditorHistoryGraph(*history_, 52)->CommitCount(); }
  auto Head() { return test::EditorWorkingHead(*history_, 52); }
  auto Key() {
    const auto  preview = test::EditorWorkingPreview(*pipeline_, 52);
    const auto& grade   = dynamic_cast<const ColorGradeNodeModel&>(
        *preview->Document().Graph().FindNode(NodeId{"grade.primary"}));
    EXPECT_LE(grade.MaskCount(), 1u);
    return grade.MaskCount() ? std::get<BrushMaskSource>(grade.MaskAt(0).source).state_key
                             : std::string{};
  }
  auto Read() { return project_->GetStorage()->OpenSession().Brushes().ReadRaster(Key()); }
  float       y_         = 16;
  std::size_t completed_ = 0;
  std::shared_ptr<EditorSessionBootstrapSchedulerPort> scheduler;
  std::shared_ptr<test::FakeEditorCheckpointStore>     checkpoints_ =
      std::make_shared<test::FakeEditorCheckpointStore>();
  test::TestTempDirectory                    dir_;
  std::filesystem::path                      path_ = dir_ / "editor.wal";
  std::unique_ptr<ProjectService>            project_;
  std::shared_ptr<PipelineMgmtService>       service_;
  std::shared_ptr<ControlledWrites>          writes_;
  std::shared_ptr<EditorSessionPipelinePort> pipeline_;
  std::shared_ptr<EditorSessionHistoryPort>  history_;
  std::unique_ptr<EditorSessionRuntime>      runtime_;
};

TEST_F(BrushSessionTest, ThreeSelectedReleasesProduceThreeUndosWithoutReopeningTheTool) {
  Arm();
  auto& editor = *runtime_->service;
  for (float x : {16.f, 48.f, 80.f}) {
    Send(Kind::BeginSelected, x);
    Send(Kind::Finish, x);
  }
  Send(Kind::Flush);
  ASSERT_EQ(writes_->calls, 3);
  EXPECT_FALSE(editor.mask_creation_mask_id().Empty());
  for (int x : {80, 48, 16}) {
    const auto pixels = BrushRasterPixels(Read());
    EXPECT_NE(pixels.at(16 * 640 + x), 0);
    EXPECT_EQ(pixels.at(16 * 640 + x + 32), 0);
    ASSERT_EQ(editor.Undo().kind, EditorSessionResultKind::Accepted);
  }
  EXPECT_TRUE(Key().empty());
  EXPECT_FALSE(Head());
}

TEST_F(BrushSessionTest, MoveAndFeatherKeepTheRasterAndUndoIndependently) {
  Arm();
  Send(Kind::BeginSelected);
  Send(Kind::Finish);
  Send(Kind::Flush);
  CompleteFrames();
  auto&      editor = *runtime_->service;
  const auto key    = Key();
  const auto stored = [&] {
    const auto photo = test::EditorWorkingPreview(*pipeline_, 52);
    return std::get<BrushMaskSource>(photo->Document().PrimaryGrade()->MaskAt(0).source);
  };
  using Command = EditorMaskCreationCommandKind;
  auto drag     = [&](AnalyticMaskHandle handle, bool cancel) {
    EditorMaskCreationCommand input;
    input.node_id                 = NodeId{"grade.primary"};
    input.mask_id                 = editor.mask_creation_mask_id();
    input.source_kind             = MaskSourceKind::Brush;
    input.handle                  = handle;
    input.sample.reference_pixels = {137, 39};
    for (auto kind :
         {Command::BeginMove, Command::Append, cancel ? Command::Cancel : Command::Finish}) {
      if (kind == Command::Append) {
        input.sample.reference_pixels = {149, 29};
        input.sample.brush_feather_px = 4.5f;
      }
      input.kind = kind;
      ASSERT_EQ(editor.EnqueueMaskCreation(input).kind, EditorSessionResultKind::Accepted);
      if (kind == Command::Append && cancel) {
        EXPECT_EQ(editor.Undo().kind, EditorSessionResultKind::Rejected);
      }
    }
    CompleteFrames();
  };
  const auto first = Head();
  drag(AnalyticMaskHandle::BrushPlacement, true);
  EXPECT_EQ(Head(), first);
  drag(AnalyticMaskHandle::BrushPlacement, false);
  const auto moved = stored();
  EXPECT_EQ(moved.placement_translation, (Vector2{12, -10}));
  EXPECT_EQ(moved.state_key, key);
  drag(AnalyticMaskHandle::BrushFeather, false);
  EXPECT_EQ(Count(), 0u);
  EXPECT_EQ(stored().feather_radius, 4.5f);
  EXPECT_EQ(stored().placement_translation, moved.placement_translation);
  EXPECT_EQ(stored().state_key, key);
  ASSERT_EQ(editor.Undo().kind, EditorSessionResultKind::Accepted);
  EXPECT_EQ(stored(), moved);
  ASSERT_EQ(editor.Undo().kind, EditorSessionResultKind::Accepted);
  EXPECT_EQ(Head(), first);
  ASSERT_EQ(editor.Redo().kind, EditorSessionResultKind::Accepted);
  ASSERT_EQ(editor.Redo().kind, EditorSessionResultKind::Accepted);
  EXPECT_EQ(stored().feather_radius, 4.5f);
  EXPECT_EQ(stored().placement_translation, moved.placement_translation);
  EXPECT_EQ(Count(), 0u);
  MaskCommand(Command::FinishMode);
  EXPECT_EQ(Count(), 1u);
  ASSERT_EQ(editor.Undo().kind, EditorSessionResultKind::Accepted);
  EXPECT_TRUE(Key().empty());
  ASSERT_EQ(editor.Redo().kind, EditorSessionResultKind::Accepted);
  EXPECT_EQ(stored().feather_radius, 4.5f);
  EXPECT_EQ(stored().placement_translation, moved.placement_translation);
  EXPECT_EQ(writes_->calls, 1);
}

TEST_F(BrushSessionTest, UnreleasedSpansReachThePhotoAndCancelLeavesNoRow) {
  Arm();
  Send(Kind::BeginSelected, 16);
  Send(Kind::Append, 32);
  CompleteFrames();
  const auto& frame = scheduler->scheduled().back().intent;
  ASSERT_TRUE(frame.mask_coverage_probe);
  EXPECT_EQ(frame.mask_coverage_probe->mask_id, BrushPreview::DraftId());
  EXPECT_EQ(frame.mask_coverage_probe->target, MaskCoverageTarget::Relation);
  const auto preview = frame.brush_preview;
  ASSERT_TRUE(preview);
  ASSERT_TRUE(preview->last);
  ASSERT_TRUE(preview->last->previous);
  EXPECT_FALSE(preview->mask);
  EXPECT_EQ(preview->photo->Document().PrimaryGrade()->MaskCount(), 0u);
  EXPECT_TRUE(Key().empty());
  Send(Kind::Cancel);
  CompleteFrames();
  EXPECT_FALSE(scheduler->scheduled().back().intent.brush_preview);
  EXPECT_FALSE(scheduler->scheduled().back().intent.mask_coverage_probe);
  EXPECT_FALSE(runtime_->service->mask_coverage_preview_state().range_probe);
  EXPECT_FALSE(Head());
  EXPECT_EQ(writes_->calls, 0);
}

TEST_F(BrushSessionTest, FirstPressShowsFeatherAndSwitchingAwayEndsCoverageUntilReselection) {
  Arm();
  auto& editor     = *runtime_->service;
  initial_feather_ = 3.5f;
  Send(Kind::BeginSelected);
  CompleteFrames();
  const auto& frame = scheduler->scheduled().back().intent;
  ASSERT_TRUE(frame.mask_coverage_probe);
  ASSERT_TRUE(frame.brush_preview);
  EXPECT_EQ(frame.brush_preview->initial_feather, 3.5f);
  EXPECT_TRUE(Key().empty());
  Send(Kind::Finish);
  Send(Kind::Flush);
  CompleteFrames();
  const auto id = editor.mask_creation_mask_id();
  ASSERT_FALSE(id.Empty());
  const auto probe = editor.mask_coverage_preview_state().range_probe;
  ASSERT_TRUE(probe);
  EXPECT_EQ(probe->mask_id, id);
  const auto  saved  = test::EditorWorkingPreview(*pipeline_, 52);
  const auto& source = saved->Document().PrimaryGrade()->MaskAt(0).source;
  EXPECT_EQ(std::get<BrushMaskSource>(source).feather_radius, 3.5f);
  EditorMaskCreationCommand finish;
  finish.kind    = EditorMaskCreationCommandKind::FinishMode;
  finish.node_id = NodeId{"grade.primary"};
  finish.mask_id = id;
  ASSERT_EQ(editor.EnqueueMaskCreation(finish).kind, EditorSessionResultKind::Accepted);
  ASSERT_EQ(editor.SetAdjustmentProjectionNode(NodeId{"develop"}).kind,
            EditorSessionResultKind::Accepted);
  CompleteFrames();
  ASSERT_EQ(editor.SetAdjustmentProjectionNode(finish.node_id).kind,
            EditorSessionResultKind::Accepted);
  CompleteFrames();
  EXPECT_FALSE(editor.mask_coverage_preview_state().range_probe);
  EXPECT_EQ(editor.mask_creation_state(), EditorMaskCreationState::Inactive);
  EXPECT_EQ(writes_->calls, 1);
}

class RawBrushTest : public BrushSessionTest {
 protected:
  const std::filesystem::path raw_ =
      std::filesystem::path(TEST_IMG_PATH) / "raw/street/_DSC0155.NEF";

  void InitializePhoto() override {
    Image image(520, raw_, ImageType::DEFAULT);
    MetadataExtractor::ExtractEXIF_ToImage(raw_, image);
    ASSERT_TRUE(image.HasRawColorContext());
    auto  photo    = CreateDefaultPipelineDocument();
    auto* exposure = photo.PrimaryGrade()->FindAdjustmentByType(type_ids::Exposure());
    ASSERT_TRUE(exposure);
    exposure->LoadJson({{"exposure_ev", 1.0}});
    service_->InitializeImageRoot(52, std::move(photo), &image.GetRawColorContext());
  }

  auto Export() {
    PipelineExecutor     executor(ExecutorRole::Batch, nullptr, service_->MaskAssets());
    PipelineApplyRequest request;
    request.role                         = ExecutorRole::Batch;
    request.decode_res                   = DecodeRes::FULL;
    request.geometry.resolution.max_edge = 0;
    request.geometry.resolution.quality  = RenderQuality::Export;
    request.require_host_output          = true;
    auto encoded = std::make_shared<ImageBuffer>(ByteBufferLoader::LoadByteBufferFromPath(raw_));
    auto result =
        executor.ApplyImage(*test::EditorWorkingPreview(*pipeline_, 52), encoded, request);
    const auto& pixels = result.pixels->GetCPUData();
    EXPECT_EQ(pixels.type(), CV_32FC4);
    EXPECT_TRUE(cv::checkRange(pixels));
    return pixels;
  }
};

TEST_F(RawBrushTest, ResizingPreservesTheFirstSoftEdgeThroughReopenAndFullExport) {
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
  const auto first = BrushRasterPixels(Read());
  ASSERT_FALSE(first.empty());
  ASSERT_NO_FATAL_FAILURE(stroke(extent.width * .75f, 50, 1));
  const auto saved = Read();
  const auto both  = BrushRasterPixels(saved);
  const auto width = saved.state.raster.width;
  ASSERT_EQ(first.size(), both.size());
  const auto middle     = width * (saved.state.raster.height / 2);
  const auto transition = middle + width / 4 + width * 450 / extent.width;
  EXPECT_NEAR(first.at(transition) / 255.f, .5f, .01f);
  EXPECT_GT(both.at(middle + 3 * width / 4), first.at(middle + 3 * width / 4));
  for (unsigned y = 0; y < saved.state.raster.height; ++y) {
    const auto offset = y * width;
    ASSERT_TRUE(std::equal(first.begin() + offset, first.begin() + offset + width / 2,
                           both.begin() + offset));
  }
  EXPECT_EQ(Count(), 0u);
  Send(Kind::Close);
  EXPECT_EQ(Count(), 1u);
  const auto painted = Export();
  ASSERT_EQ(painted.size(), original.size());
  // The original grade affects the entire frame. The mask retains it in the core only.
  const cv::Rect core(original.cols / 4 - 50, original.rows / 2 - 50, 100, 100);
  EXPECT_LT(cv::norm(original(core), painted(core), cv::NORM_INF), 1e-5);
  EXPECT_GT(cv::norm(original, painted, cv::NORM_INF), .001);
  original.release();
  const auto key = Key();
  {
    auto       session      = project_->GetStorage()->OpenSession();
    const auto second       = session.Brushes().ReadStroke(saved.state.tip);
    const auto first_stroke = session.Brushes().ReadStroke(second.previous);
    EXPECT_EQ(first_stroke.stroke.samples->at(0).hardness, .2f);
    EXPECT_EQ(second.stroke.samples->at(0).hardness, 1);
  }
  project_->SaveProject(dir_ / "photo.json");
  runtime_.reset();
  writes_.reset();
  history_.reset();
  pipeline_.reset();
  service_.reset();
  project_.reset();
  project_ = std::make_unique<ProjectService>(dir_ / "photo.db", dir_ / "photo.json",
                                              ProjectOpenMode::kLoadExisting);
  service_ = std::make_shared<PipelineMgmtService>(project_->GetStorage());
  BindHistory();
  std::string error;
  auto        guard = history_->Acquire(52, &error);
  ASSERT_TRUE(guard.valid) << error;
  EXPECT_EQ(Key(), key);
  EXPECT_EQ(BrushRasterPixels(Read()), both);
  const auto reopened = Export();
  history_->Release(guard);
  ASSERT_EQ(reopened.size(), painted.size());
  EXPECT_LT(cv::norm(painted, reopened, cv::NORM_INF), 1e-5);
}

class SubjectBrushTest : public BrushSessionTest {
 protected:
  void InitializePhoto() override {
    auto        photo = CreateDefaultPipelineDocument();
    std::string error;
    if (!writes_->PutMaskAsset(asset, &error)) throw std::runtime_error(error);
    photo.PrimaryGrade()->AddMask(subject, 0);
    service_->InitializeImageRoot(52, std::move(photo), nullptr);
  }

  const MaskAsset asset   = ai_mask_test::MakeEllipseAsset({640, 480}, {0, 0, 640, 480});
  const MaskModel subject = ai_mask_test::MakeAiMask(asset, {640, 480}, "mask.ai.1");
};

TEST_F(SubjectBrushTest, ErasingASubtractionKeepsTheSubjectItsRasterAndTheEarlierPaint) {
  Arm();
  y_ = 240;
  Send(Kind::BeginSelected, 300);
  Send(Kind::Finish, 350);
  Send(Kind::Flush);
  auto& editor = *runtime_->service;
  CompleteFrames();
  const auto  before = test::EditorWorkingPreview(*pipeline_, 52);
  const auto* grade  = before->Document().PrimaryGrade();
  ASSERT_EQ(grade->MaskCount(), 2u);
  const auto                id    = grade->MaskAt(1).id;
  const auto                first = std::get<BrushMaskSource>(grade->MaskAt(1).source).state_key;
  EditorMaskCreationCommand command;
  command.kind    = EditorMaskCreationCommandKind::SetMaskExpression;
  command.node_id = grade->Id();
  const MaskTerm ai{MaskOp::Leaf, subject.id}, brush{MaskOp::Leaf, id};
  command.expression_edit = {0, {ai, brush, {MaskOp::Add}}, {ai, brush, {MaskOp::Subtract}}};
  ASSERT_EQ(editor.EnqueueMaskCreation(command).kind, EditorSessionResultKind::Accepted);
  CompleteFrames();
  ASSERT_EQ(test::EditorWorkingPreview(*pipeline_, 52)->Document().PrimaryGrade()->Expression(),
            command.expression_edit.replacement);
  Send(Kind::BeginSelected, 320, erase);
  Send(Kind::Finish, 320, erase);
  Send(Kind::Flush);
  CompleteFrames();
  EXPECT_EQ(editor.mask_creation_mask_id(), id);
  const auto after = test::EditorWorkingPreview(*pipeline_, 52);
  grade            = after->Document().PrimaryGrade();
  ASSERT_EQ(grade->MaskCount(), 2u);
  EXPECT_EQ(grade->Expression(), command.expression_edit.replacement);
  EXPECT_EQ(MaskModelToJson(grade->MaskAt(0)), MaskModelToJson(subject));
  const auto second  = std::get<BrushMaskSource>(grade->MaskAt(1).source).state_key;
  {
    auto       session = project_->GetStorage()->OpenSession();
    const auto painted = session.Brushes().ReadRaster(first);
    const auto erased  = session.Brushes().ReadRaster(second);
    EXPECT_EQ(session.Brushes().ReadStroke(erased.state.tip).previous, painted.state.tip);
    EXPECT_GT(BrushRasterPixels(painted).at(240 * 640 + 320), 0);
    EXPECT_EQ(BrushRasterPixels(erased).at(240 * 640 + 320), 0);
    EXPECT_GT(BrushRasterPixels(erased).at(240 * 640 + 300), 0);
  }
  EXPECT_EQ(Count(), 0u);
  Send(Kind::Close);
  ASSERT_EQ(Count(), 1u);
  ASSERT_EQ(editor.Undo().kind, EditorSessionResultKind::Accepted);
  const auto undone = test::EditorWorkingPreview(*pipeline_, 52);
  ASSERT_EQ(undone->Document().PrimaryGrade()->MaskCount(), 1u);
  EXPECT_EQ(MaskModelToJson(undone->Document().PrimaryGrade()->MaskAt(0)),
            MaskModelToJson(subject));
  ASSERT_EQ(editor.Redo().kind, EditorSessionResultKind::Accepted);
  const auto redone = test::EditorWorkingPreview(*pipeline_, 52);
  grade             = redone->Document().PrimaryGrade();
  ASSERT_EQ(grade->MaskCount(), 2u);
  EXPECT_EQ(grade->Expression(), command.expression_edit.replacement);
  EXPECT_EQ(std::get<BrushMaskSource>(grade->MaskAt(1).source).state_key, second);
  MaskAsset   read;
  std::string error;
  ASSERT_TRUE(writes_->ReadMaskAsset(asset.key, &read, &error)) << error;
  EXPECT_EQ(read.pixels, asset.pixels);
}

TEST_F(BrushSessionTest, ClickCreatesExactlyOneDab) {
  Click();
  Send(Kind::Flush);
  EXPECT_FALSE(Head());
  Send(Kind::Close);
  ASSERT_TRUE(Head());
  const auto raster = Read();
  const auto stored = project_->GetStorage()->OpenSession().Brushes().ReadStroke(raster.state.tip);
  EXPECT_EQ(stored.stroke.samples->size(), 1u);
  EXPECT_TRUE(stored.previous.empty());
  EXPECT_EQ(writes_->calls, 1);
}

TEST_F(BrushSessionTest, EmptyEraseCreatesNoHistory) {
  Click(1, erase);
  Send(Kind::Flush);
  EXPECT_FALSE(Head());
  EXPECT_TRUE(Key().empty());
  Click();
  Send(Kind::Flush);
  EXPECT_FALSE(Head());
  Click();
  Send(Kind::Flush);
  EXPECT_FALSE(Head());
  ASSERT_EQ(runtime_->service->Undo().kind, EditorSessionResultKind::Accepted);
  EXPECT_TRUE(Key().empty());
  Send(Kind::Close);
  EXPECT_EQ(Count(), 0u);
}

TEST_F(BrushSessionTest, CancelRemovesUnfinishedDabsAndKeepsThePreviousRelease) {
  Click();
  Send(Kind::Begin, 270);
  Send(Kind::Append, 320);
  Send(Kind::Cancel);
  Send(Kind::Begin, 50);
  Send(Kind::Finish, 70);
  Send(Kind::Flush);
  EXPECT_EQ(writes_->calls, 2);
  const auto raster = Read();
  ASSERT_EQ(raster.rows.at(0).size(), 1u);
  const auto pixels = BrushRasterPixels(raster);
  EXPECT_GT(pixels.at(16 * 640 + 16), 0);
  EXPECT_GT(pixels.at(16 * 640 + 70), 0);
  EXPECT_EQ(pixels.at(16 * 640 + 270), 0);
}

TEST_F(BrushSessionTest, TwoReleasesBeforeFirstWriteKeepTwoUndos) {
  ThreeWhileWriting();
  auto& editor = *runtime_->service;
  ASSERT_EQ(editor.Undo().kind, EditorSessionResultKind::Accepted);
  const auto second = Key();
  ASSERT_FALSE(second.empty());
  const auto strong = BrushRasterPixels(Read()).at(16 * 640 + 16);
  ASSERT_EQ(editor.Undo().kind, EditorSessionResultKind::Accepted);
  const auto first = Key();
  EXPECT_NE(first, second);
  const auto weak = BrushRasterPixels(Read()).at(16 * 640 + 16);
  EXPECT_LT(weak, strong);
  EXPECT_GT(weak, 0);
  ASSERT_EQ(editor.Undo().kind, EditorSessionResultKind::Accepted);
  EXPECT_TRUE(Key().empty());
  EXPECT_FALSE(Head());
  ASSERT_EQ(editor.Redo().kind, EditorSessionResultKind::Accepted);
  EXPECT_EQ(Key(), first);
  ASSERT_EQ(editor.Redo().kind, EditorSessionResultKind::Accepted);
  EXPECT_EQ(Key(), second);
  ASSERT_EQ(editor.Redo().kind, EditorSessionResultKind::Accepted);
  EXPECT_TRUE(Read().tiles.empty());
  EXPECT_EQ(writes_->calls, 3);
}

TEST_F(BrushSessionTest, FailedParentCannotPublishChild) {
  ThreeWhileWriting(true);
  const auto failed = Input(Kind::Flush);
  ASSERT_EQ(failed.kind, EditorSessionResultKind::Rejected);
  EXPECT_NE(failed.message.find("First write refused"), std::string::npos);
  EXPECT_NE(failed.message.find("pending retry: 2"), std::string::npos);
  EXPECT_EQ(writes_->calls, 1);
  EXPECT_FALSE(Head());
  EXPECT_TRUE(Key().empty());
  Send(Kind::Retry);
  Send(Kind::Flush);
  EXPECT_EQ(writes_->calls, 4);
  EXPECT_FALSE(Head());
  EXPECT_TRUE(Read().tiles.empty());
}

TEST_F(BrushSessionTest, OwnerCompletionShowsCoverageWithoutChangingThePhotoHistory) {
  auto&      editor   = *runtime_->service;
  const auto revision = editor.history_revision();
  auto       executor =
      std::dynamic_pointer_cast<EditorSessionManualCommandExecutor>(editor.command_executor());
  ASSERT_TRUE(executor);
  Click();
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
  while (Key().empty() && std::chrono::steady_clock::now() < deadline) {
    if (!executor->DrainOne()) std::this_thread::yield();
  }
  EXPECT_EQ(editor.history_revision(), revision);
  EXPECT_FALSE(Head());
  EXPECT_FALSE(Key().empty());
}

TEST_F(BrushSessionTest, UnchangedEraseAfterUndoPreservesRedo) {
  Click();
  Send(Kind::Flush);
  auto&      editor = *runtime_->service;
  const auto key    = Key();
  ASSERT_EQ(editor.Undo().kind, EditorSessionResultKind::Accepted);
  Click(1, erase);
  ASSERT_EQ(editor.Redo().kind, EditorSessionResultKind::Accepted);
  EXPECT_EQ(Key(), key);
}

TEST_F(BrushSessionTest, DiscardFailedReleasesAllowsANewIndependentStroke) {
  ThreeWhileWriting(true);
  EXPECT_EQ(Input(Kind::Flush).kind, EditorSessionResultKind::Rejected);
  Send(Kind::DiscardFailed);
  Click();
  Send(Kind::Flush);
  EXPECT_EQ(writes_->calls, 2);
  EXPECT_FALSE(Head());
  Send(Kind::Close);
  EXPECT_TRUE(Head());
  ASSERT_EQ(runtime_->service->Undo().kind, EditorSessionResultKind::Accepted);
  EXPECT_FALSE(Head());
}

TEST_F(BrushSessionTest, LocalStepsBranchAndFinishAsOneReversiblePhotoEdit) {
  Arm();
  auto& editor = *runtime_->service;
  CompleteFrames();
  const auto revision = editor.history_revision();
  auto       stroke   = [&](float x, BrushStrokeMode mode = paint) {
    Send(Kind::BeginSelected, x, mode);
    Send(Kind::Finish, x, mode);
    Send(Kind::Flush);
    CompleteFrames();
    EXPECT_EQ(Count(), 0u);
    EXPECT_EQ(editor.history_revision(), revision);
  };
  stroke(16);
  const auto first = Key();
  stroke(48);
  const auto both = Key();
  stroke(16, erase);
  const auto erased = Key();
  EXPECT_EQ(BrushRasterPixels(Read()).at(16 * 640 + 16), 0);
  EXPECT_TRUE(editor.action_availability().For(EditorAction::Undo).allowed);
  for (const auto& expected : {both, first, std::string{}}) {
    ASSERT_EQ(editor.Undo().kind, EditorSessionResultKind::Accepted);
    CompleteFrames();
    EXPECT_EQ(Key(), expected);
    EXPECT_EQ(Count(), 0u);
    EXPECT_EQ(bool(scheduler->scheduled().back().intent.mask_coverage_probe), !expected.empty());
  }
  EXPECT_FALSE(editor.action_availability().For(EditorAction::Undo).allowed);
  EXPECT_TRUE(editor.action_availability().For(EditorAction::Redo).allowed);
  EXPECT_EQ(editor.mask_creation_state(), EditorMaskCreationState::Creating);
  for (const auto& expected : {first, both, erased}) {
    ASSERT_EQ(editor.Redo().kind, EditorSessionResultKind::Accepted);
    CompleteFrames();
    EXPECT_EQ(Key(), expected);
    EXPECT_EQ(Count(), 0u);
    ASSERT_TRUE(scheduler->scheduled().back().intent.mask_coverage_probe);
    EXPECT_EQ(scheduler->scheduled().back().intent.mask_coverage_probe->mask_id,
              editor.mask_creation_mask_id());
  }
  ASSERT_EQ(editor.Undo().kind, EditorSessionResultKind::Accepted);
  stroke(80);
  const auto final_key = Key();
  EXPECT_FALSE(editor.action_availability().For(EditorAction::Redo).allowed);
  EXPECT_EQ(editor.Redo().kind, EditorSessionResultKind::Rejected);
  const auto pixels = BrushRasterPixels(Read());
  for (auto x : {16, 48, 80}) EXPECT_GT(pixels.at(16 * 640 + x), 0);
  MaskCommand(EditorMaskCreationCommandKind::FinishMode);
  EXPECT_EQ(Count(), 1u);
  EXPECT_EQ(editor.history_revision(), revision + 1);
  EXPECT_FALSE(editor.mask_coverage_preview_state().range_probe);
  ASSERT_EQ(editor.Undo().kind, EditorSessionResultKind::Accepted);
  EXPECT_TRUE(Key().empty());
  ASSERT_EQ(editor.Redo().kind, EditorSessionResultKind::Accepted);
  EXPECT_EQ(Key(), final_key);
  EXPECT_EQ(writes_->calls, 4);
}

TEST_F(BrushSessionTest, SavedMaskProtectsEarlierHistoryAndCombinesFieldsWithStrokes) {
  Click();
  Send(Kind::Close);
  auto&      editor = *runtime_->service;
  const auto before = Head();
  const auto key    = Key();
  const auto id =
      test::EditorWorkingPreview(*pipeline_, 52)->Document().PrimaryGrade()->MaskAt(0).id;
  const auto inverted = [&] {
    return test::EditorWorkingPreview(*pipeline_, 52)->Document().PrimaryGrade()->MaskAt(0).invert;
  };
  using Command = EditorMaskCreationCommandKind;
  MaskCommand(Command::SelectMask, id);
  EXPECT_FALSE(editor.action_availability().For(EditorAction::Undo).allowed);
  EXPECT_EQ(editor.Undo().kind, EditorSessionResultKind::Rejected);
  EXPECT_EQ(Head(), before);
  MaskCommand(Command::ToggleMaskInvert, id);
  EXPECT_TRUE(inverted());
  EXPECT_EQ(Head(), before);
  ASSERT_EQ(editor.Undo().kind, EditorSessionResultKind::Accepted);
  EXPECT_FALSE(inverted());
  ASSERT_EQ(editor.Redo().kind, EditorSessionResultKind::Accepted);
  EXPECT_TRUE(inverted());
  Send(Kind::BeginSelected, 64);
  Send(Kind::Finish, 64);
  Send(Kind::Flush);
  const auto after = Key();
  EXPECT_NE(key, after);
  EXPECT_EQ(Count(), 1u);
  MaskCommand(Command::FinishMode, id);
  ASSERT_EQ(Count(), 2u);
  ASSERT_EQ(editor.Undo().kind, EditorSessionResultKind::Accepted);
  EXPECT_EQ(Head(), before);
  EXPECT_EQ(Key(), key);
  EXPECT_FALSE(inverted());
  ASSERT_EQ(editor.Redo().kind, EditorSessionResultKind::Accepted);
  EXPECT_EQ(Key(), after);
  EXPECT_TRUE(inverted());
  MaskCommand(Command::SelectMask, id);
  MaskCommand(Command::ToggleMaskInvert, id);
  Send(Kind::BeginSelected, 100);
  Send(Kind::Finish, 100);
  Send(Kind::Flush);
  MaskCommand(Command::CancelMode, id);
  EXPECT_EQ(Key(), after);
  EXPECT_TRUE(inverted());
  EXPECT_EQ(Count(), 2u);
}

TEST_F(BrushSessionTest, EqualCoverageAtFinishLeavesNoEmptyRowOrNewTip) {
  Click();
  Click(1, erase);
  Send(Kind::Close);
  EXPECT_TRUE(Key().empty());
  EXPECT_EQ(Count(), 0u);
  Send(Kind::Open);
  Click();
  Send(Kind::Close);
  const auto key = Key();
  const auto id =
      test::EditorWorkingPreview(*pipeline_, 52)->Document().PrimaryGrade()->MaskAt(0).id;
  MaskCommand(EditorMaskCreationCommandKind::SelectMask, id);
  Send(Kind::BeginSelected, 80);
  Send(Kind::Finish, 80);
  Send(Kind::BeginSelected, 80, erase);
  Send(Kind::Finish, 80);
  Send(Kind::Close);
  EXPECT_EQ(Key(), key);
  EXPECT_EQ(Count(), 1u);
}

TEST_F(BrushSessionTest, JournalFailureKeepsLocalUndoAndRetryCommitsOnlyOnce) {
  Arm();
  Send(Kind::BeginSelected);
  Send(Kind::Finish);
  Send(Kind::Flush);
  const auto key = Key();
  ASSERT_TRUE(std::filesystem::create_directory(path_));
  MaskCommand(EditorMaskCreationCommandKind::FinishMode);
  EXPECT_EQ(Count(), 0u);
  EXPECT_EQ(Key(), key);
  auto& editor = *runtime_->service;
  EXPECT_EQ(editor.mask_creation_state(), EditorMaskCreationState::Selected);
  ASSERT_EQ(editor.Undo().kind, EditorSessionResultKind::Accepted);
  EXPECT_TRUE(Key().empty());
  ASSERT_EQ(editor.Redo().kind, EditorSessionResultKind::Accepted);
  EXPECT_EQ(Key(), key);
  ASSERT_TRUE(std::filesystem::remove(path_));
  MaskCommand(EditorMaskCreationCommandKind::FinishMode);
  EXPECT_EQ(Count(), 1u);
  EXPECT_EQ(Key(), key);
}

TEST_F(BrushSessionTest, NodeChangeFinishesOnceAndAbandonsLocalRedo) {
  Arm();
  auto& editor = *runtime_->service;
  Send(Kind::BeginSelected);
  Send(Kind::Finish);
  Send(Kind::Flush);
  const auto key = Key();
  Send(Kind::BeginSelected, 48);
  Send(Kind::Finish, 48);
  ASSERT_EQ(editor.Undo().kind, EditorSessionResultKind::Accepted);
  EXPECT_EQ(Key(), key);
  ASSERT_EQ(editor.SetAdjustmentProjectionNode(NodeId{"develop"}).kind,
            EditorSessionResultKind::Accepted);
  CompleteFrames();
  EXPECT_EQ(Key(), key);
  EXPECT_EQ(Count(), 1u);
  EXPECT_EQ(editor.mask_creation_state(), EditorMaskCreationState::Inactive);
  EXPECT_FALSE(editor.action_availability().For(EditorAction::Redo).allowed);
  EXPECT_FALSE(editor.mask_coverage_preview_state().range_probe);
  ASSERT_EQ(editor.Undo().kind, EditorSessionResultKind::Accepted);
  EXPECT_TRUE(Key().empty());
}

TEST_F(BrushSessionTest, CancellingNewMaskRestoresTheOpeningPhotoAfterQueuedWrites) {
  Arm();
  Send(Kind::BeginSelected);
  Send(Kind::Finish);
  Send(Kind::Flush);
  Send(Kind::BeginSelected, 90);
  Send(Kind::Finish, 90);
  MaskCommand(EditorMaskCreationCommandKind::CancelMode);
  EXPECT_TRUE(Key().empty());
  EXPECT_EQ(Count(), 0u);
  EXPECT_FALSE(runtime_->service->mask_coverage_preview_state().range_probe);
  EXPECT_FALSE(runtime_->service->action_availability().For(EditorAction::Redo).allowed);
}

TEST_F(BrushSessionTest, SwitchingPhotosFinishesPendingPaintAndLeavesTheNextPhotoClean) {
  service_->InitializeImageRoot(53, CreateDefaultPipelineDocument(), nullptr);
  auto& editor = *runtime_->service;
  Click();
  Click(.5f, erase);
  const auto result = editor.Switch(53, 530);
  ASSERT_NE(result.kind, EditorSessionResultKind::Rejected) << result.message;
  CompleteFrames();
  ASSERT_TRUE(checkpoints_->last_capture);
  EXPECT_EQ(checkpoints_->last_capture->element_id, 52);
  EXPECT_EQ(checkpoints_->last_capture->materialization.commits.size(), 1u);
  EXPECT_EQ(checkpoints_->last_capture->journal_records.size(), 1u);
  EXPECT_EQ(editor.identity().element_id, 53);
  EXPECT_EQ(editor.mask_creation_state(), EditorMaskCreationState::Inactive);
  EXPECT_FALSE(editor.action_availability().For(EditorAction::Undo).allowed);
  EXPECT_EQ(test::EditorWorkingPreview(*pipeline_, 53)->Document().PrimaryGrade()->MaskCount(), 0u);
  EXPECT_EQ(test::EditorHistoryGraph(*history_, 53)->CommitCount(), 0u);
}

TEST_F(BrushSessionTest, EraseUndoRestoresOverlappingPaint) {
  Click(0.8f);
  Send(Kind::Flush);
  const auto key   = Key();
  const auto bytes = BrushRasterPixels(Read());
  Click(0.6f, erase);
  Send(Kind::Flush);
  EXPECT_NE(key, Key());
  EXPECT_LT(BrushRasterPixels(Read()).at(16 * 640 + 16), bytes.at(16 * 640 + 16));
  ASSERT_EQ(runtime_->service->Undo().kind, EditorSessionResultKind::Accepted);
  EXPECT_EQ(Key(), key);
  EXPECT_EQ(BrushRasterPixels(Read()), bytes);
}
}  // namespace
}  // namespace altraw::ui
