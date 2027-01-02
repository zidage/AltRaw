//  Copyright 2027 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <QBuffer>
#include <QImage>
#include <QString>
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "../edit/input/prepared_raw_test_support.hpp"
#include "../vulkan/vulkan_test_device.hpp"
#include "app/editor_mini_git_materializer.hpp"
#include "app/editor_session_bootstrap.hpp"
#include "app/pipeline_document_history.hpp"
#include "app/pipeline_history_applier.hpp"
#include "app/pipeline_service.hpp"
#include "app/project_package_backend.hpp"
#include "app/project_service.hpp"
#include "app/repair_edit_session.hpp"
#include "edit/graph/pipeline_document.hpp"
#include "edit/graph/repair_operation.hpp"
#include "edit/history/mini_git_working_history.hpp"
#include "edit/history/pipeline_document_checkpoint.hpp"
#include "edit/history/pipeline_edit_batch.hpp"
#include "edit/history/pipeline_history_format.hpp"
#include "edit/input/raw_input_loader.hpp"
#include "edit/runtime/graph_compiler.hpp"
#include "edit/runtime/vulkan/vulkan_develop_pass.hpp"
#include "image/image_buffer.hpp"
#include "image/raster_color_description.hpp"
#include "json.hpp"
#include "resources/compat/project_version_reader_012.hpp"
#include "storage/store/storage_maintenance.hpp"
#include "storage/store/storage_session.hpp"
#include "support/default_document_render_backend.hpp"
#include "support/editor_history_port_test_reads.hpp"
#include "support/editor_session_test_ports.hpp"
#include "support/test_temp_directory.hpp"
#include "ui/alcedo_main/album_backend/editor_session_history_port.hpp"
#include "ui/alcedo_main/album_backend/editor_session_pipeline_port.hpp"
#include "utils/clock/time_provider.hpp"
#include "vulkan/vulkan_context.hpp"

namespace altraw::ui {
namespace {
using Direction = PipelineEditApplyDirection;

auto Spot(std::string id, float source = 42, bool enabled = true) -> RepairOperation {
  return {std::move(id), {{20, 30}, {22, 31}}, 3, {source, 50}, RepairMode::Heal, enabled};
}

auto Insert(std::uint32_t position, std::string id) -> RepairChange {
  return {position, {}, Spot(std::move(id))};
}

auto Batch(std::vector<PipelineEditChange> changes) -> PipelineEditBatch {
  return PipelineEditBatch::Make(PipelineEditOperationKind::EditRepairs, std::move(changes),
                                 "history.operation.edit_repairs");
}

TEST(RepairReplay, RejectsStaleValuesWrongPositionsAndIntermediateDuplicatesAtomically) {
  auto        doc = CreateDefaultPipelineDocument();
  std::string error;
  ASSERT_TRUE(ApplyPipelineEditBatch(doc, Batch({Insert(0, "a")}), Direction::Forward, &error));
  const auto original = doc.Freeze();
  const auto verify   = [&] {
    EXPECT_EQ(doc.Repairs().data(), original->Repairs().data());
    ASSERT_EQ(doc.Repairs().size(), 1u);
    EXPECT_EQ(doc.Repairs()[0], Spot("a"));
  };
  for (const auto& invalid : {RepairChange{0, Spot("a", 50), {}}, RepairChange{1, Spot("a"), {}},
                              Insert(3, "c"), Insert(0, "a")}) {
    EXPECT_FALSE(
        ApplyPipelineEditBatch(doc, Batch({Insert(1, "b"), invalid}), Direction::Forward, &error));
    EXPECT_FALSE(error.empty());
    verify();
  }
  auto duplicate = Batch({Insert(1, "a"), RepairChange{0, Spot("a"), {}}});
  EXPECT_FALSE(ApplyPipelineEditBatch(doc, duplicate, Direction::Forward, &error));
  verify();
  EXPECT_FALSE(ApplyPipelineEditBatch(doc, Batch({Insert(0, "b"), Insert(0, "a")}),
                                      Direction::Inverse, &error));
  verify();
  PipelineHistoryApplyContext inject;
  inject.after_successful_change = [](std::size_t n) {
    if (n == 2) throw std::runtime_error("stop");
  };
  EXPECT_FALSE(ApplyPipelineEditBatch(doc, Batch({Insert(1, "b"), Insert(2, "c")}),
                                      Direction::Forward, &error, inject));
  EXPECT_EQ(error, "stop");
  verify();
}

TEST(RepairReplay, RejectsAmbiguousChangesMalformedValuesAndOrdinaryPaste) {
  auto       batch = Batch({Insert(0, "a"), RepairChange{0, Spot("a"), Spot("a", 62, false)}});
  const auto json  = batch.CanonicalJSON();
  EXPECT_EQ(PipelineEditBatch::FromJSON(json).changes, batch.changes);
  EXPECT_EQ(RenderReasonForBatch(batch), EditorRenderReason::SettledAdjustment);
  EXPECT_EQ(ProjectPipelineEditHistory(batch).presentation_key, "history.operation.edit_repairs");
  EXPECT_THROW((void)MakePasteBatch(batch.changes), std::runtime_error);
  EXPECT_THROW(Batch({RepairChange{}}), std::runtime_error);
  EXPECT_THROW(Batch({RepairChange{0, Spot("a"), Spot("a")}}), std::runtime_error);
  EXPECT_THROW(Batch({RepairChange{0, Spot("a"), Spot("b")}}), std::runtime_error);
  for (const auto& patch : {nlohmann::json{{"position", -1}}, nlohmann::json{{"position", 65536}},
                            nlohmann::json{{"unknown", true}}, nlohmann::json{{"after", false}},
                            nlohmann::json{{"kind", "bad"}}}) {
    auto invalid = json;
    invalid["changes"][1].update(patch);
    EXPECT_THROW(PipelineEditBatch::FromJSON(invalid), std::runtime_error);
  }
  auto malformed                             = json;
  malformed["changes"][1]["after"]["source"] = {-1, 3};
  EXPECT_THROW(PipelineEditBatch::FromJSON(malformed), std::runtime_error);
}

class RepairSession : public ::testing::Test {
 protected:
  void SetUp() override {
    TimeProvider::Refresh();
    pipeline_->SetServices({[this] { return service_; }, {}});
    history_.SetServices(
        {[this](sl_element_id_t id) { return id == 52 ? wal_ : dir_ / "other.wal"; }});
    history_.SetPipelinePort(pipeline_);
    Open(true);
  }
  void TearDown() override { history_.Release(guard_); }
  void Open(bool create = false) {
    history_.Release(guard_);
    service_.reset();
    project_.reset();
    project_ = std::make_unique<ProjectService>(
        dir_ / "project.db", meta_,
        create ? ProjectOpenMode::kCreateNew : ProjectOpenMode::kLoadExisting);
    service_ = std::make_shared<PipelineMgmtService>(project_->GetStorage(),
                                                     AcceleratorBackendPreference::Vulkan);
    if (create) {
      service_->InitializeImageRoot(52, CreateDefaultPipelineDocument(), nullptr);
      project_->SaveProject(meta_);
    }
    guard_ = history_.Acquire(52, &error_);
    ASSERT_TRUE(guard_.valid) << error_;
  }
  auto Head() { return test::EditorWorkingHead(history_, 52); }
  auto Preview() { return test::EditorWorkingPreview(*pipeline_, 52); }
  auto Version() { return test::EditorHistoryGraph(history_, 52)->GetActiveVersionId(); }
  auto Metadata() { return nlohmann::json::parse(std::ifstream(meta_)); }
  void ExpectRepairs(const std::vector<RepairOperation>& repairs) {
    const auto preview    = Preview();
    const auto operations = preview->Document().Repairs();
    ASSERT_EQ(operations.size(), repairs.size());
    for (std::size_t i = 0; i < repairs.size(); ++i) EXPECT_EQ(operations[i], repairs[i]);
  }
  void CommitSpot() {
    RepairEditSession session(history_, guard_);
    ASSERT_TRUE(session.Apply(Insert(0, "a")));
    ASSERT_TRUE(session.Finish());
  }
  test::TestTempDirectory                    dir_;
  std::filesystem::path                      meta_ = dir_ / "project.json";
  std::filesystem::path                      wal_  = dir_ / "52.mini-git.wal";
  std::unique_ptr<ProjectService>            project_;
  std::shared_ptr<PipelineMgmtService>       service_;
  std::shared_ptr<EditorSessionPipelinePort> pipeline_ =
      std::make_shared<EditorSessionPipelinePort>();
  EditorSessionHistoryPort history_;
  EditorHistoryGuardHandle guard_;
  std::string              error_;
};

class RepairSourceSession : public RepairSession {
 protected:
  void SetUp() override {
    RepairSession::SetUp();
    validation_errors_ = vulkan::VulkanContext::ValidationErrorCount();
    vulkan::VulkanContext::Create(vulkan::test_support::OptionsOfThisRun());
  }
  void TearDown() override {
    RepairSession::TearDown();
    vulkan::VulkanContext::Destroy();
    EXPECT_EQ(vulkan::VulkanContext::ValidationErrorCount(), validation_errors_);
  }
  std::uint64_t validation_errors_ = 0;
};

/// Keep the render job queued until the test has sent a release to the editor owner.
class HeldRepairWorker final : public IEditorImageRenderPort {
 public:
  std::function<void(PipelineExecutor&)> work;
  bool ScheduleRepair(std::function<void(PipelineExecutor&)> job) override {
    work = std::move(job);
    return true;
  }
  std::uint64_t ScheduleImages(EditorImageRenderRequest, EditorImageRenderCompletion,
                               std::string*) override {
    return 0;
  }
  void CancelImages(std::uint64_t) override {}
  bool HasImageJob() const override { return false; }
};

class RepairEditor : public RepairSourceSession {
 protected:
  using Kind                                              = EditorRepairInput::Kind;
  std::shared_ptr<HeldRepairWorker>                worker = std::make_shared<HeldRepairWorker>();
  std::shared_ptr<test::FakeEditorCheckpointStore> checkpoints =
      std::make_shared<test::FakeEditorCheckpointStore>();
  std::shared_ptr<EditorSessionBootstrapSchedulerPort> scheduler =
      std::make_shared<EditorSessionBootstrapSchedulerPort>();
  std::unique_ptr<EditorSessionRuntime> runtime;
  std::shared_ptr<ImageBuffer>          image;
  RepairNotice                          notice;
  void                                  SetUp() override {
    RepairSourceSession::SetUp();
    QImage pixels(192, 128, QImage::Format_RGB32);
    pixels.fill(qRgb(160, 100, 60));
    QBuffer buffer;
    ASSERT_TRUE(buffer.open(QIODevice::WriteOnly) && pixels.save(&buffer, "PNG"));
    const auto& bytes = buffer.data();
    image = std::make_shared<ImageBuffer>(std::vector<std::uint8_t>(bytes.begin(), bytes.end()));
    service_->InitializeImageRoot(
        53,
        CreateDefaultRasterPipelineDocument(ResolveRasterColorDescription(
            std::as_bytes(std::span(image->GetBuffer())), RasterFileKind::Png)),
        nullptr);
    auto history = std::make_shared<EditorSessionHistoryPort>();
    history->SetServices(
        {[this](sl_element_id_t id) { return dir_ / (std::to_string(id) + ".wal"); }});
    history->SetPipelinePort(pipeline_);
    runtime = EditorSessionRuntime::CreateWithPorts(
        pipeline_, history, std::make_shared<test::FakeEditorTaskPort>(), scheduler, checkpoints,
        std::make_shared<test::FakeEditorThumbnailPort>(), nullptr, nullptr, worker);
    auto& editor = *runtime->service;
    editor.SetPresentationSinkId(1);
    editor.SetPresentationSize(640, 480);
    editor.Open(53, 530);
    Drain();
    ASSERT_EQ(editor.state(), EditorSessionState::Interactive);
    Send(Kind::Open);
    ASSERT_TRUE(notice.open) << notice.error;
  }
  void TearDown() override {
    runtime.reset();
    RepairSourceSession::TearDown();
  }
  size_t completed = 0;
  void   Drain() {
    runtime->service->DrainCommandQueueForTests();
    while (completed < scheduler->scheduled().size()) {
      const auto id = scheduler->scheduled()[completed++].request_id;
      runtime->coordinator->NotifySchedulerCompleted(id, true);
      runtime->service->DrainCommandQueueForTests();
    }
  }
  void Send(Kind kind, RepairChange change = {}) {
    EditorRepairInput input{kind, {53, 530}};
    if (kind == Kind::Open) input.observe = [this](RepairNotice n) { notice = std::move(n); };
    if (kind == Kind::Spot)
      input.draft = std::make_shared<RepairDraft>(RepairDraft{"dot", {{80, 60}}, 4});
    input.change      = std::move(change);
    const auto result = runtime->service->SubmitRepair(std::move(input));
    ASSERT_NE(result.kind, EditorSessionResultKind::Rejected) << result.message;
    Drain();
  }
};

TEST_F(RepairEditor, PhotoSwitchFinishesBeforeLeaving) {
  service_->InitializeImageRoot(54, CreateDefaultPipelineDocument(), nullptr);
  auto& editor   = *runtime->service;
  auto  executor = test::MakeDefaultDocumentRenderExecutor(ExecutorRole::Interactive);
  PipelineApplyRequest request;
  request.require_host_output  = true;
  auto& meta                   = request.submission.metadata;
  meta.image_identity          = 530;
  meta.session_epoch           = editor.active_image_load_request().value;
  meta.presentation_request_id = 1;
  const auto frame =
      executor->ApplyImage(*test::EditorWorkingPreview(*pipeline_, 53), image, request);
  ASSERT_TRUE(frame.pixels);
  Send(Kind::Spot);
  ASSERT_TRUE(notice.waiting && worker->work) << notice.error;
  auto       job    = std::async(std::launch::async, [&] { worker->work(*executor); });
  const auto result = editor.Switch(54, 540);
  job.get();
  Drain();
  ASSERT_NE(result.kind, EditorSessionResultKind::Rejected) << result.message;
  ASSERT_FALSE(notice.open) << notice.error;
  ASSERT_TRUE(checkpoints->last_capture);
  EXPECT_EQ(checkpoints->last_capture->element_id, 53);
  EXPECT_EQ(checkpoints->last_capture->journal_records.size(), 1u);
  EXPECT_EQ(checkpoints->last_capture->materialization.commits.size(), 1u);
  ASSERT_EQ(editor.identity().element_id, 54);
  EXPECT_TRUE(editor.pipeline_document()->Repairs().empty());
}

TEST_F(RepairEditor, MissingFrameKeepsDraftAndBlocksPhotoSwitchUntilDiscard) {
  service_->InitializeImageRoot(54, CreateDefaultPipelineDocument(), nullptr);
  auto& editor = *runtime->service;
  Send(Kind::Spot);
  ASSERT_TRUE(notice.waiting && worker->work);
  auto executor = test::MakeDefaultDocumentRenderExecutor(ExecutorRole::Interactive);
  worker->work(*executor);
  Drain();
  ASSERT_TRUE(notice.open && notice.waiting && notice.draft);
  EXPECT_EQ(notice.draft->id, "dot");
  EXPECT_NE(notice.error.find("No completed frame"), std::string::npos);
  editor.Switch(54, 540);
  Drain();
  EXPECT_EQ(editor.identity().element_id, 53);
  ASSERT_TRUE(notice.open && notice.waiting);
  Send(Kind::Discard);
  EXPECT_FALSE(notice.waiting);
  Send(Kind::Finish);
  EXPECT_FALSE(notice.open);
  EXPECT_TRUE(editor.pipeline_document()->Repairs().empty());
}

TEST_F(RepairEditor, CancelRestoresOpeningRepairs) {
  Send(Kind::Change, Insert(0, "a"));
  Send(Kind::Finish);
  Send(Kind::Open);
  Send(Kind::Change, {0, Spot("a"), {}});
  auto& editor = *runtime->service;
  EXPECT_TRUE(editor.pipeline_document()->Repairs().empty());
  editor.Undo();
  Drain();
  EXPECT_EQ(editor.pipeline_document()->Repairs().size(), 1u);
  editor.Redo();
  Drain();
  EXPECT_TRUE(editor.pipeline_document()->Repairs().empty());
  Send(Kind::Cancel);
  ASSERT_FALSE(notice.open);
  const auto doc = editor.pipeline_document();
  ASSERT_EQ(doc->Repairs().size(), 1u);
  EXPECT_EQ(doc->Repairs().front(), Spot("a"));
}

TEST_F(RepairSourceSession, OnlyCreationAndExplicitSearchRequestAnAnchorThroughReopen) {
  const auto         input = RawInputLoader::FromDirectRgb(gpu_dag_test::MakeF32RgbaPlane(96, 64),
                                                           gpu_dag_test::FullSensor(96, 64));
  VulkanRenderDevice worker;
  worker.BeginRender();
  const auto preview = Preview();
  const auto plan    = GraphCompiler::Compile(preview->Document(), input.CompileSource(), {});
  ExecuteVulkanDevelop(worker, plan, input, preview->Document());
  const auto submit = [&](RepairEditSession::Search job) {
    std::packaged_task<RepairChange()> task([&] { return job(worker, input); });
    auto                               future = task.get_future();
    task();
    return future;
  };
  RepairEditSession session(history_, guard_);
  const auto draft = std::make_shared<const RepairDraft>(RepairDraft{"a", {{20, 30}, {22, 31}}, 3});
  session.EnqueueSpot(draft, submit);
  ASSERT_EQ(Preview()->Document().Repairs().size(), 1u);
  const auto accepted = Preview()->Document().Repairs().front();
  EXPECT_EQ(accepted.Mode(), RepairMode::Heal);
  EXPECT_NE(accepted.Source(), draft->path.front());
  EXPECT_EQ(worker.PassStats().repair_searches, 1u);
  const RepairOperation manual{"a", draft->path, 3, {74, 42}, RepairMode::Clone, false};
  ASSERT_TRUE(session.Apply({0, accepted, manual}));
  EXPECT_EQ(worker.PassStats().repair_searches, 1u);
  session.EnqueueFindSource("a", submit);
  const RepairOperation changed{"a", draft->path, 3, accepted.Source(), RepairMode::Clone, false};
  ExpectRepairs({changed});
  ASSERT_TRUE(session.Step(true));
  ExpectRepairs({manual});
  ASSERT_TRUE(session.Step(false));
  ASSERT_TRUE(session.Finish());
  worker.EndRender();
  worker.WaitIdle();
  Open();
  ExpectRepairs({changed});
  ASSERT_TRUE(history_.Undo(guard_, &error_));
  ExpectRepairs({});
  ASSERT_TRUE(history_.Redo(guard_, &error_));
  ExpectRepairs({changed});
  EXPECT_EQ(worker.PassStats().repair_searches, 2u);
}

TEST_F(RepairSourceSession, FailedSearchRetainsDraftAndPreviousSourceForManualCorrection) {
  const auto input  = RawInputLoader::FromDirectRgb(gpu_dag_test::MakeF32RgbaPlane(64, 64),
                                                    gpu_dag_test::FullSensor(64, 64));
  const auto submit = [&](RepairEditSession::Search job) {
    const auto                         preview = Preview();
    std::packaged_task<RepairChange()> task([&]() -> RepairChange {
      VulkanRenderDevice worker;
      worker.BeginRender();
      const auto plan = GraphCompiler::CompileStatic(preview->Document(), input.CompileSource());
      ExecuteVulkanDevelop(worker, plan, input, preview->Document());
      try {
        return job(worker, input);
      } catch (...) {
        worker.CancelRender();
        throw;
      }
    });
    auto                               future = task.get_future();
    task();
    return future;
  };
  RepairEditSession session(history_, guard_);
  const auto draft = std::make_shared<const RepairDraft>(RepairDraft{"wide", {{32, 32}}, 20});
  EXPECT_THROW(session.EnqueueSpot(draft, submit), std::runtime_error);
  ExpectRepairs({});
  EXPECT_FALSE(session.CanUndo());
  session.DiscardPending();
  const RepairOperation manual{draft->id, draft->path,      draft->radius,
                               {42, 32},  RepairMode::Heal, true};
  ASSERT_TRUE(session.Apply({0, {}, manual}));
  EXPECT_THROW(session.EnqueueFindSource("wide", submit), std::runtime_error);
  EXPECT_THROW(session.Finish(), std::runtime_error);
  ExpectRepairs({manual});
  EXPECT_FALSE(Head());
  session.DiscardPending();
  ASSERT_TRUE(session.Finish());
  Open();
  ExpectRepairs({manual});
}

TEST_F(RepairSession, RepairUndoRestoresSourceAndOrder) {
  RepairEditSession session(history_, guard_);
  const auto        opening = Preview();
  ASSERT_TRUE(session.Apply(Insert(0, "a")));
  ASSERT_TRUE(session.Apply(Insert(1, "b")));
  ASSERT_TRUE(session.Apply(Insert(2, "c")));
  EXPECT_TRUE(opening->Document().Repairs().empty());
  EXPECT_TRUE(service_->AcquireCommittedSnapshot(52)->Document().Repairs().empty());
  EXPECT_FALSE(history_.CaptureSaveCheckpoint(guard_, &error_));
  ASSERT_TRUE(session.Step(true));
  ExpectRepairs({Spot("a"), Spot("b")});
  ASSERT_TRUE(session.Finish());
  EXPECT_FALSE(session.Open());
  EXPECT_EQ(service_->AcquireCommittedSnapshot(52)->Document().Repairs().size(), 2u);
  auto graph = test::EditorHistoryGraph(history_, 52);
  ASSERT_EQ(graph->CommitCount(), 1u);
  ASSERT_TRUE(Head());
  EXPECT_EQ(graph->GetCommit(*Head()).GetPayloadJSON(),
            Batch({Insert(0, "a"), Insert(1, "b")}).CanonicalJSON());
  ASSERT_TRUE(history_.Undo(guard_, &error_)) << error_;
  ExpectRepairs({});
  ASSERT_TRUE(history_.Redo(guard_, &error_)) << error_;
  const RepairOperation clone{"a", {{90, 20}}, 8, {40, 80}, RepairMode::Clone, false};
  RepairEditSession     next(history_, guard_);
  EXPECT_FALSE(next.Step(true));
  ASSERT_TRUE(next.Apply({0, Spot("a"), clone}));
  ASSERT_TRUE(next.Apply({1, Spot("b"), {}}));
  ASSERT_TRUE(next.Apply(Insert(0, "b")));
  ASSERT_TRUE(next.Finish());
  ExpectRepairs({Spot("b"), clone});
  ASSERT_TRUE(history_.Undo(guard_, &error_)) << error_;
  ExpectRepairs({Spot("a"), Spot("b")});
  ASSERT_TRUE(history_.Redo(guard_, &error_)) << error_;
  ExpectRepairs({Spot("b"), clone});
}

TEST_F(RepairSession, UndoThenNewStrokeDropsRedo) {
  RepairEditSession session(history_, guard_);
  EXPECT_FALSE(session.Step(true));
  session.Apply(Insert(0, "a"));
  session.Apply(Insert(1, "b"));
  ASSERT_TRUE(session.Step(true));
  EXPECT_FALSE(session.Apply({0, Spot("a"), Spot("a")}));
  EXPECT_THROW(session.Apply(Insert(1, "a")), std::runtime_error);
  EXPECT_TRUE(session.CanRedo());
  ASSERT_TRUE(session.Step(false));
  ExpectRepairs({Spot("a"), Spot("b")});
  ASSERT_TRUE(session.Step(true));
  session.Apply(Insert(1, "c"));
  EXPECT_FALSE(session.CanRedo());
  EXPECT_FALSE(session.Step(false));
  ASSERT_TRUE(session.Finish());
  ExpectRepairs({Spot("a"), Spot("c")});
}

TEST_F(RepairSession, CancelAndNetZeroPreservePhotoHeadJournalAndOrder) {
  CommitSpot();
  const auto        head  = Head();
  const auto        bytes = std::filesystem::file_size(wal_);
  RepairEditSession session(history_, guard_);
  session.Apply(Insert(0, "b"));
  session.Apply({1, Spot("a"), Spot("a", 67)});
  session.Apply({0, Spot("b"), {}});
  session.Cancel();
  ExpectRepairs({Spot("a")});
  RepairEditSession next(history_, guard_);
  next.Apply({0, Spot("a"), {}});
  next.Apply(Insert(0, "a"));
  next.Apply({0, Spot("a"), Spot("a", 67)});
  next.Apply({0, Spot("a", 67), Spot("a")});
  EXPECT_FALSE(next.Finish());
  RepairEditSession empty(history_, guard_);
  EXPECT_FALSE(empty.Step(true));
  EXPECT_FALSE(empty.Finish());
  ExpectRepairs({Spot("a")});
  EXPECT_EQ(Head(), head);
  EXPECT_EQ(std::filesystem::file_size(wal_), bytes);
  EXPECT_TRUE(history_.CaptureSaveCheckpoint(guard_, &error_)) << error_;
}

TEST_F(RepairSession, StepAndFinishDrainReleasesInPreviewOrder) {
  RepairEditSession          session(history_, guard_);
  std::promise<RepairChange> first, second, third;
  session.Enqueue([&] { return first.get_future(); });
  bool started = false;
  session.Enqueue([&] {
    started = true;
    ExpectRepairs({Spot("a")});
    return second.get_future();
  });
  EXPECT_FALSE(started);
  second.set_value(Insert(1, "b"));
  first.set_value(Insert(0, "a"));
  ASSERT_TRUE(session.Step(true));
  EXPECT_TRUE(started);
  ExpectRepairs({Spot("a")});
  session.Enqueue([&] { return third.get_future(); });
  third.set_value(Insert(1, "c"));
  ASSERT_TRUE(session.Finish());
  ExpectRepairs({Spot("a"), Spot("c")});
  EXPECT_EQ(test::EditorHistoryGraph(history_, 52)->CommitCount(), 1u);
}

TEST_F(RepairSession, FailedReleaseStopsDependentInputUntilDiscard) {
  RepairEditSession session(history_, guard_);
  session.Apply(Insert(0, "a"));
  std::promise<RepairChange> first;
  session.Enqueue([&] { return first.get_future(); });
  bool started = false;
  session.Enqueue([&] {
    started = true;
    return std::future<RepairChange>{};
  });
  first.set_exception(std::make_exception_ptr(std::runtime_error("source unavailable")));
  EXPECT_THROW(session.Step(true), std::runtime_error);
  EXPECT_THROW(session.Finish(), std::runtime_error);
  EXPECT_FALSE(started);
  EXPECT_FALSE(Head());
  ExpectRepairs({Spot("a")});
  session.DiscardPending();
  EXPECT_TRUE(session.Step(true));
  EXPECT_FALSE(session.Finish());
  EXPECT_FALSE(std::filesystem::exists(wal_));
}

TEST_F(RepairSession, CancelIgnoresLateResultOnAnotherPhoto) {
  RepairEditSession session(history_, guard_);
  session.Apply(Insert(0, "a"));
  std::promise<RepairChange> late;
  session.Enqueue([&] { return late.get_future(); });
  session.Cancel();
  ExpectRepairs({});
  history_.Release(guard_);
  service_->InitializeImageRoot(53, CreateDefaultPipelineDocument(), nullptr);
  guard_ = history_.Acquire(53, &error_);
  ASSERT_TRUE(guard_.valid) << error_;
  late.set_value(Insert(1, "b"));
  EXPECT_THROW(session.Poll(), std::logic_error);
  EXPECT_TRUE(test::EditorWorkingPreview(*pipeline_, 53)->Document().Repairs().empty());
  EXPECT_FALSE(test::EditorWorkingHead(history_, 53));
  EXPECT_FALSE(std::filesystem::exists(wal_));
}

TEST_F(RepairSession, FailedWriteBlocksVersionSwitchUntilRetry) {
  const auto       original = Version();
  version_ref_id_t branch;
  ASSERT_TRUE(history_.CreateRootVersionAndCheckout(guard_, "Clean", &branch, &error_)) << error_;
  RepairEditSession edit(history_, guard_);
  EXPECT_THROW(RepairEditSession(history_, guard_), std::runtime_error);
  edit.Apply(Insert(0, "a"));
  auto checkout = [&] {
    ASSERT_TRUE(history_.CheckoutVersion(guard_, original, &error_)) << error_;
  };
  const auto old = dir_ / "old.json";
  std::filesystem::rename(meta_, old);
  EXPECT_THROW(edit.FinishAndSwitch(checkout), std::runtime_error);
  EXPECT_EQ(Version(), branch);
  EXPECT_TRUE(edit.CanUndo());
  ExpectRepairs({Spot("a")});
  std::filesystem::rename(old, meta_);
  edit.FinishAndSwitch(checkout);
  EXPECT_EQ(Version(), original);
  ExpectRepairs({});
  ASSERT_TRUE(history_.CheckoutVersion(guard_, branch, &error_)) << error_;
  ExpectRepairs({Spot("a")});
}

#ifdef _WIN32
TEST_F(RepairSession, LockedMetadataStopsReplacementBeforeJournalAppend) {
  RepairEditSession session(history_, guard_);
  session.Apply(Insert(0, "a"));
  const auto before = Metadata();
  {
    // MSVC opens this file for shared reads and writes without sharing deletion.
    std::ifstream lock(meta_);
    ASSERT_TRUE(lock.good());
    try {
      session.Finish();
      FAIL() << "Windows replaced locked project metadata";
    } catch (const std::runtime_error& failure) {
      EXPECT_NE(std::string(failure.what()).find("Failed to write project metadata"),
                std::string::npos);
    }
  }
  EXPECT_EQ(Metadata(), before);
  EXPECT_FALSE(std::filesystem::exists(wal_));
  EXPECT_FALSE(Head());
  EXPECT_TRUE(session.CanUndo());
  ASSERT_TRUE(session.Finish());
  EXPECT_EQ(Metadata().at("project_file_version"), "0.20.0");
}
#endif

TEST_F(RepairSession, InactiveRepairCommitRequiresMetadataWithoutACheckpoint) {
  const auto storage = project_->GetStorage();
  auto       graph   = std::make_shared<CommitGraph>(
      storage->OpenSession().CommitGraph().CreateRootPipelinePersisted(
          53, CreateDefaultPipelineDocument()));
  MiniGitWorkingHistory memory(graph, std::make_shared<MiniGitJournal>());
  ASSERT_TRUE(memory.AppendEdit(Batch({Insert(0, "a")})).committed);
  ASSERT_TRUE(memory.Undo().moved);
  ASSERT_FALSE(memory.working_head());
  const auto capture = graph->CaptureMaterializationClearingSerializedPipelineState();
  const auto old     = dir_ / "old.json";
  std::filesystem::rename(meta_, old);
  EXPECT_THROW(storage->OpenSession().CommitGraph().Materialize(capture), std::runtime_error);
  EXPECT_EQ(storage->OpenSession().CommitGraph().CountCommits(), 0u);
  std::filesystem::rename(old, meta_);
  storage->OpenSession().CommitGraph().Materialize(capture);
  EXPECT_EQ(Metadata().at("project_file_version"), "0.20.0");
  EXPECT_EQ(storage->OpenSession().CommitGraph().CountCommits(), 1u);
}

TEST_F(RepairSession, FailedFinishRetriesOnce) {
  RepairEditSession session(history_, guard_);
  session.Apply(Insert(0, "a"));
  const auto prior   = Head();
  const auto version = Version();
  const auto old     = dir_ / "old.json";
  std::filesystem::rename(meta_, old);
  EXPECT_THROW(session.Finish(), std::runtime_error);
  EXPECT_TRUE(session.Open());
  EXPECT_TRUE(session.CanUndo());
  EXPECT_EQ(Head(), prior);
  EXPECT_FALSE(std::filesystem::exists(wal_));
  ASSERT_TRUE(session.Step(true));
  ExpectRepairs({});
  ASSERT_TRUE(session.Step(false));
  std::filesystem::rename(old, meta_);
  std::filesystem::create_directory(wal_);
  EXPECT_THROW(session.Finish(), std::runtime_error);
  EXPECT_EQ(Metadata().at("project_file_version"), "0.20.0");
  EXPECT_TRUE(session.Open());
  EXPECT_TRUE(session.CanUndo());
  EXPECT_EQ(Version(), version);
  EXPECT_EQ(Head(), prior);
  ExpectRepairs({Spot("a")});
  EXPECT_TRUE(service_->AcquireCommittedSnapshot(52)->Document().Repairs().empty());
  EXPECT_FALSE(history_.CaptureSaveCheckpoint(guard_, &error_));
  project_->SaveProject(meta_);
  EXPECT_EQ(Metadata().at("project_file_version"), "0.20.0");
  std::filesystem::remove(wal_);
  ASSERT_TRUE(session.Finish());
  EXPECT_THROW(session.Finish(), std::logic_error);
  MiniGitJournal journal(wal_);
  ASSERT_TRUE(journal.Load(&error_)) << error_;
  const auto records = journal.records();
  ASSERT_EQ(records.size(), 1u);
  EXPECT_EQ(records.front().sequence, 1u);
  EXPECT_EQ(records.front().target_head, Head());
  EXPECT_EQ(test::EditorHistoryGraph(history_, 52)->CommitCount(), 1u);
}

TEST_F(RepairSession, RepairJournalSurvivesRestart) {
  RepairEditSession session(history_, guard_);
  session.Apply(Insert(0, "a"));
  session.Apply(Insert(1, "b"));
  session.Apply({0, Spot("a"), Spot("a", 64, false)});
  ASSERT_TRUE(session.Finish());
  const auto head = Head();
  ASSERT_TRUE(head);
  EXPECT_GT(std::filesystem::file_size(wal_), 0u);
  EXPECT_EQ(project_->GetStorage()->OpenSession().CommitGraph().CountCommits(), 0u);
  Open();
  EXPECT_EQ(Head(), head);
  ExpectRepairs({Spot("a", 64, false), Spot("b")});
  EXPECT_EQ(std::filesystem::file_size(wal_), 0u);
  {
    auto graph = project_->GetStorage()->OpenSession().CommitGraph().LoadGraph(52);
    ASSERT_TRUE(graph);
    ASSERT_EQ(graph->CommitCount(), 1u);
    const auto& saved = graph->GetImageEditState().serialized_pipeline_state;
    ASSERT_TRUE(saved);
    const auto checkpoint = DecodePipelineDocumentCheckpoint(*saved);
    EXPECT_EQ(checkpoint.head_commit_hash, head);
    EXPECT_EQ(checkpoint.document.ToJson(), Preview()->Document().ToJson());
  }
  Open();
  EXPECT_EQ(Head(), head);
  ExpectRepairs({Spot("a", 64, false), Spot("b")});
  ASSERT_TRUE(history_.Undo(guard_, &error_)) << error_;
  ExpectRepairs({});
  ASSERT_TRUE(history_.Redo(guard_, &error_)) << error_;
  ExpectRepairs({Spot("a", 64, false), Spot("b")});
}

TEST_F(RepairSession, VersionsKeepIndependentSourcesThroughCheckoutAndReopen) {
  CommitSpot();
  Open();
  const auto original = Version();
  const auto base     = Head();
  ASSERT_TRUE(base);
  version_ref_id_t branch;
  ASSERT_TRUE(history_.BranchFromCommitAndCheckout(guard_, *base, "Copy", &branch, &error_))
      << error_;
  RepairEditSession edit(history_, guard_);
  edit.Apply({0, Spot("a"), Spot("a", 80)});
  ASSERT_TRUE(edit.Finish());
  const auto branch_head = Head();
  ASSERT_NE(branch_head, base);
  Open();
  ASSERT_EQ(Version(), branch);
  ASSERT_TRUE(history_.CheckoutVersion(guard_, original, &error_)) << error_;
  EXPECT_EQ(Head(), base);
  ExpectRepairs({Spot("a")});
  ASSERT_TRUE(history_.CheckoutVersion(guard_, branch, &error_)) << error_;
  EXPECT_EQ(Head(), branch_head);
  ExpectRepairs({Spot("a", 80)});
}

TEST_F(RepairSession, OlderReaderRefusesBeforeRecovery) {
  CommitSpot();
  const auto bytes = std::filesystem::file_size(wal_);
  ASSERT_GT(bytes, 0u);
  const auto metadata = Metadata();
  ASSERT_TRUE(project_pack::ProjectMetadataIsSupported(metadata));
  // Use the historical parser with the last pre-repair reader bounds at 0a8e21bf4.
  const auto accepts = [](std::string_view version) {
    std::array<int, 3> parsed{};
    return test::version_012::ParseSemVer(version, &parsed) && parsed >= std::array{0, 10, 0} &&
           parsed <= std::array{0, 19, 0};
  };
  EXPECT_TRUE(accepts("0.19.0"));
  EXPECT_FALSE(accepts(metadata.at("project_file_version").get<std::string>()));
  EXPECT_EQ(std::filesystem::file_size(wal_), bytes);
  EXPECT_EQ(project_->GetStorage()->OpenSession().CommitGraph().CountCommits(), 0u);
}

TEST_F(RepairSession, RepairRootKeepsHighestReaderThroughMixerSaveAndPackageReopen) {
  service_->RequireProjectFeature(ProjectFeature::Mixer);
  EXPECT_EQ(Metadata().at("project_file_version"), "0.19.0");
  auto doc = CreateDefaultPipelineDocument();
  ASSERT_TRUE(ApplyPipelineEditBatch(doc, Batch({Insert(0, "a")}), Direction::Forward, &error_));
  service_->InitializeImageRoot(53, std::move(doc), nullptr);
  EXPECT_EQ(Metadata().at("project_file_version"), "0.20.0");
  Open();
  service_->RequireProjectFeature(ProjectFeature::Mixer);
  project_->SaveProject(meta_);
  EXPECT_EQ(Metadata().at("project_file_version"), "0.20.0");
  EXPECT_EQ(Metadata().at("project_file_max_supported_version"), "0.20.0");
  const auto snapshot = dir_ / "snapshot.db";
  const auto staged   = dir_ / "staged.json";
  project_->GetStorage()->Maintenance().WriteSnapshot(snapshot);
  project_->WritePackageMetadata(staged, snapshot);
  const auto package = dir_ / "photo.alcd";
  QString    error;
  ASSERT_TRUE(project_pack::WritePackedProject(package, staged, snapshot, &error))
      << error.toStdString();
  std::filesystem::path db, meta;
  ASSERT_TRUE(project_pack::UnpackProjectToWorkspace(package, dir_ / "opened",
                                                     QStringLiteral("Repairs"), &db, &meta, &error))
      << error.toStdString();
  EXPECT_EQ(nlohmann::json::parse(std::ifstream(meta)).at("project_file_version"), "0.20.0");
  ProjectService      reopened(db, meta, ProjectOpenMode::kLoadExisting);
  PipelineMgmtService service(reopened.GetStorage(), AcceleratorBackendPreference::Vulkan);
  const auto          photo = service.AcquireCommittedSnapshot(53);
  ASSERT_EQ(photo->Document().Repairs().size(), 1u);
  EXPECT_EQ(photo->Document().Repairs().front(), Spot("a"));
}

}  // namespace
}  // namespace altraw::ui
