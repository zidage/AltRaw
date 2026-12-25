//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include <iostream>
#include <vector>

#include "edit/runtime/brush_draft.hpp"
#include "support/brush_session_fixture.hpp"
#include "support/default_document_render_backend.hpp"

namespace altraw::ui::brush_test {
namespace {
using Clock = std::chrono::steady_clock;
auto Micros(Clock::time_point start) {
  return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count();
}

struct Times {
  std::vector<long long> us;
  void                   Add(Clock::time_point start) { us.push_back(Micros(start)); }
  void                   Report(const char* operation) {
    if (us.empty()) return;
    std::sort(us.begin(), us.end());
    std::cout << "Brush " << operation << " n=" << us.size() << " us=" << us[(us.size() - 1) / 2]
              << "/" << us[(95 * us.size() - 1) / 100] << "/" << us.back() << "\n";
  }
};

TEST_F(BrushSessionTest, NextPressPrecedesFlushAndSessionCloseWritesBothStrokesOnce) {
  Click();
  Send(Kind::Close);
  const auto mask =
      test::EditorWorkingPreview(*pipeline_, 52)->Document().PrimaryGrade()->MaskAt(0).id;
  Times next_press, journal;
  for (int i = 0; i < 31; ++i) {
    MaskCommand(EditorMaskCreationCommandKind::SelectMask, mask);
    const auto before = Head();
    const auto bytes  = std::filesystem::file_size(path_);
    const auto x      = 32.f + 18 * i;
    ASSERT_NO_FATAL_FAILURE(Send(Kind::BeginSelected, x));
    auto start = Clock::now();
    ASSERT_NO_FATAL_FAILURE(Send(Kind::Finish, x));
    ASSERT_NO_FATAL_FAILURE(Send(Kind::BeginSelected, x + 9));
    next_press.Add(start);
    EXPECT_EQ(Head(), before);
    EXPECT_EQ(std::filesystem::file_size(path_), bytes);
    start = Clock::now();
    ASSERT_NO_FATAL_FAILURE(Send(Kind::Finish, x + 9));
    ASSERT_NO_FATAL_FAILURE(Send(Kind::Close));
    journal.Add(start);
    ASSERT_NE(Head(), before);
    ASSERT_GT(std::filesystem::file_size(path_), bytes);
    ASSERT_EQ(Count(), i + 2);
    ASSERT_EQ(writes_->calls, 1 + 2 * (i + 1));
    CompleteFrames();
  }
  next_press.Report("next_press");
  journal.Report("close_to_journal");
}

class BrushDepthTest : public RawBrushTest,
                       public testing::WithParamInterface<std::pair<int, int>> {
 protected:
  auto Bytes() const -> std::int64_t {
    std::int64_t bytes = 0;
    for (const auto& file : std::filesystem::directory_iterator(dir_.Path()))
      if (file.is_regular_file()) bytes += file.file_size();
    return bytes;
  }

  void Probe(Extent2D extent, const std::string& key) {
    VulkanRenderDevice device;
    auto&              workspace = device.Workspace();
    workspace.SetMaskAssets(service_->MaskAssets());
    device.BeginCoverageWork();
    auto& context = device.CommandContext();
    auto& draft   = workspace.BeginBrushDraft(extent, key, context);
    device.EndCoverageWork();
    device.WaitIdle();
    Times                      coverage;
    const BrushCanonicalSample sample{144, 144, 5, 1, 1};
    for (int i = 0; i < 31; ++i) {
      const auto start = Clock::now();
      device.BeginCoverageWork();
      ASSERT_TRUE(draft.Append(context, i % 2 ? erase : paint, {&sample, 1}));
      device.EndCoverageWork();
      device.WaitIdle();
      coverage.Add(start);
    }
    device.BeginCoverageWork();
    auto release = draft.Seal(context);
    device.EndCoverageWork();
    device.WaitIdle();
    const auto& counts = draft.Counts();
    ASSERT_EQ(counts.samples, 31u);
    EXPECT_EQ(counts.stamp_dispatches, counts.samples);
    EXPECT_EQ(counts.bins, counts.samples);
    EXPECT_EQ(counts.readback_bytes, 256u * 256);
    EXPECT_EQ(release.Tiles().size(), 1u);
    EXPECT_LT(counts.upload_bytes, counts.samples * 64);
    coverage.Report("stamp_wait");
    std::cout << "Brush upload=" << counts.upload_bytes / counts.samples
              << " readback=" << counts.readback_bytes
              << " gpu=" << workspace.Device().AllocationTotals().live_bytes << "\n";
  }
};

TEST_P(BrushDepthTest, SmallUpdateWorkStaysLocalAfterReopen) {
  const auto [masks, strokes] = GetParam();
  std::cout << "Brush masks=" << masks << " strokes=" << strokes << "\n";
  auto           original = Export();
  const Extent2D extent{static_cast<unsigned>(original.cols), static_cast<unsigned>(original.rows)};
  ASSERT_GT(extent.width, 3000u);
  ASSERT_GT(extent.height, 1600u);
  original.release();
  Send(Kind::Close);
  project_->SaveProject(dir_ / "photo.json");
  const auto bytes  = Bytes();
  auto&      editor = *runtime_->service;
  Times      begin, release, finish, local_undo, local_redo, undo, redo;
  for (int m = 0; m < masks; ++m) {
    BrushInput input{Kind::Open, {52, 520}, NodeId{"grade.primary"}, {}, extent, {}, paint, 5,
                     1,          .2f};
    auto       send = [&](Kind kind) {
      input.kind  = kind;
      auto result = editor.SubmitBrushInput(input);
      ASSERT_EQ(result.kind, EditorSessionResultKind::Accepted) << result.message;
    };
    ASSERT_NO_FATAL_FAILURE(send(Kind::Open));
    for (int i = 0; i < strokes; ++i) {
      input.point = {256.f + 24 * (i % 40), 256.f + 24 * (i / 40) + m * 110.f};
      auto start  = Clock::now();
      ASSERT_NO_FATAL_FAILURE(send(Kind::Begin));
      begin.Add(start);
      start = Clock::now();
      ASSERT_NO_FATAL_FAILURE(send(Kind::Finish));
      ASSERT_NO_FATAL_FAILURE(send(Kind::Flush));
      release.Add(start);
      CompleteFrames();
    }
    EXPECT_EQ(Count(), m);
    const auto selected = editor.mask_creation_mask_id();
    ASSERT_FALSE(selected.Empty());
    if (!m) {
      for (int i = 0; i < strokes; ++i) {
        auto start = Clock::now();
        ASSERT_EQ(editor.Undo().kind, EditorSessionResultKind::Accepted);
        local_undo.Add(start);
        CompleteFrames();
      }
      EXPECT_FALSE(editor.action_availability().For(EditorAction::Undo).allowed);
      for (int i = 0; i < strokes; ++i) {
        auto start = Clock::now();
        ASSERT_EQ(editor.Redo().kind, EditorSessionResultKind::Accepted);
        local_redo.Add(start);
        CompleteFrames();
      }
      ASSERT_EQ(editor.mask_creation_mask_id(), selected);
    }
    auto start = Clock::now();
    ASSERT_NO_FATAL_FAILURE(send(Kind::Close));
    finish.Add(start);
    CompleteFrames();
    ASSERT_EQ(Count(), m + 1);
  }
  ASSERT_EQ(writes_->calls, masks * strokes);
  const auto head = Head();
  ASSERT_TRUE(head);
  std::cout << "Brush growth=" << Bytes() - bytes
            << " journal=" << std::filesystem::file_size(path_) << "\n";
  if (strokes == 1000) {
    for (int i = 0; i < 1000; ++i) {
      auto start = Clock::now();
      ASSERT_EQ(editor.Undo().kind, EditorSessionResultKind::Accepted);
      undo.Add(start);
      EXPECT_NE(Head(), head);
      CompleteFrames();
      start = Clock::now();
      ASSERT_EQ(editor.Redo().kind, EditorSessionResultKind::Accepted);
      redo.Add(start);
      ASSERT_EQ(Head(), head);
      CompleteFrames();
    }
  }
  begin.Report("begin");
  release.Report("release");
  finish.Report("finish");
  local_undo.Report("local_undo");
  local_redo.Report("local_redo");
  undo.Report("photo_undo");
  redo.Report("photo_redo");
  project_->SaveProject(dir_ / "photo.json");
  CloseSource();
  std::cout << "Brush closed_growth=" << Bytes() - bytes << "\n";
  const auto start = Clock::now();
  project_         = std::make_unique<ProjectService>(dir_ / "photo.db", dir_ / "photo.json",
                                                      ProjectOpenMode::kLoadExisting);
  service_         = std::make_shared<PipelineMgmtService>(project_->GetStorage(),
                                                           test::kDefaultDocumentRenderBackend);
  BindHistory();
  std::string error;
  auto        guard = history_->Acquire(52, &error);
  ASSERT_TRUE(guard.valid) << error;
  EXPECT_EQ(Head(), head);
  const auto  photo = test::EditorWorkingPreview(*pipeline_, 52);
  const auto& grade = *photo->Document().PrimaryGrade();
  ASSERT_EQ(grade.MaskCount(), masks);
  const auto cold   = Micros(start);
  const auto output = ExportPhoto(*photo);
  ASSERT_EQ(output.cols, extent.width);
  EXPECT_EQ(output.rows, extent.height);
  std::cout << "Brush cold_us=" << cold << " reopen_export_us=" << Micros(start) << "\n";
  const auto& key = std::get<BrushMaskSource>(grade.MaskAt(0).source).state_key;
  Probe(extent, key);
  history_->Release(guard);
}

INSTANTIATE_TEST_SUITE_P(History, BrushDepthTest,
                         testing::Values(std::pair{1, 1}, std::pair{1, 100}, std::pair{1, 1000},
                                         std::pair{5, 1}, std::pair{5, 100}, std::pair{5, 1000}));
}  // namespace
}  // namespace altraw::ui::brush_test
