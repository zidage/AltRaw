//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "app/adjustment_transfer_service.hpp"

#include <gtest/gtest.h>

#include <stdexcept>
#include <string>
#include <vector>

#include "app/adjustment_transfer_package_builder.hpp"
#include "app/document_transfer_planner.hpp"
#include "app/pipeline_history_applier.hpp"
#include "edit/graph/color_grade_node_model.hpp"
#include "edit/graph/drt_node_model.hpp"
#include "edit/graph/grade_owned_mask_support.hpp"
#include "edit/graph/pipeline_document.hpp"
#include "edit/history/commit_graph.hpp"
#include "edit/history/commit_types.hpp"
#include "edit/history/edit_commit.hpp"
#include "edit/history/edit_commit_attribution.hpp"
#include "edit/history/pipeline_document_checkpoint.hpp"
#include "edit/history/pipeline_edit_batch.hpp"
#include "edit/history/pipeline_history_format.hpp"
#include "edit/mask/mask_model.hpp"
#include "json.hpp"
#include "support/document_transfer_test_support.hpp"
#include "support/editor_mini_git_project_fixture.hpp"
#include "support/mixer_edit_support.hpp"

namespace altraw {
namespace {

TEST(AdjustmentTransferServiceTest, CaptureExportImportRoundTripKeepsDevelopAndGeometry) {
  auto source = test::DocumentWithExposureEv(1.5);
  source.Geometry().SetRotationDegrees(12.0f);
  const auto package  = AdjustmentTransferService::Capture(source);
  const auto exported = AdjustmentTransferService::ExportPackage(package);
  EXPECT_FALSE(exported.contains("operators"));
  ASSERT_TRUE(exported.contains("develop"));
  EXPECT_FLOAT_EQ(exported.at("develop").at("geometry").at("rotation_degrees").get<float>(), 12.0f);
  EXPECT_FALSE(exported.at("develop").at("raw_decode").contains("camera_profile"));
  const auto imported = AdjustmentTransferService::ImportPackage(exported);
  EXPECT_EQ(imported.fingerprint_, package.fingerprint_);
  EXPECT_FALSE(imported.Empty());
}

/// Default document whose primary Grade holds the Masks named by @p radial and @p ai, in order.
auto DocumentWithMasks(bool radial, bool ai) -> PipelineDocument {
  auto document = CreateDefaultPipelineDocument();
  if (radial) {
    (void)grade_mask_test::AddRadialMask(document, MaskId{"mask.radial.1"});
  }
  if (ai) {
    (void)grade_mask_test::AddMask(*document.PrimaryGrade(),
                                   grade_mask_test::MakeAiSegmentationMask(MaskId{"mask.ai.1"}));
    document.MarkTopologyChanged();
  }
  return document;
}

auto PrimaryGradeEntry(const AdjustmentTransferPackage& package, const PipelineDocument& document)
    -> const TransferColorGradeValue* {
  for (const auto& entry : package.color_grades_) {
    if (entry.source_node_id == document.PrimaryGrade()->Id()) {
      return &entry;
    }
  }
  return nullptr;
}

TEST(AdjustmentTransferServiceTest, GraphCopyListsExcludedAiAndRefusesAnIncompleteExpression) {
  auto doc = DocumentWithMasks(true, true);
  test::EditGroup(doc, test::CreateGroup());
  const auto* grade   = doc.PrimaryGrade();
  const auto  ai      = grade->MaskAt(1).id;
  const auto  radial  = grade->MaskAt(0).id;
  auto        support = AdjustmentTransferService::CopySupport(doc);
  EXPECT_TRUE(support.graph_error.empty());
  ASSERT_EQ(support.excluded.size(), 1u);
  EXPECT_EQ(support.excluded[0].node_id, grade->Id());
  EXPECT_EQ(support.excluded[0].mask_id, ai);
  const auto package = AdjustmentTransferService::CaptureGraph(doc);
  ASSERT_EQ(package.color_grades_.size(), 1u);
  const auto& masks = package.color_grades_.front().masks;
  ASSERT_TRUE(masks);
  ASSERT_EQ(masks->size(), 1u);
  EXPECT_EQ(masks->front().id, radial);
  doc.PrimaryGrade()->SetMaskExpression(
      {{MaskOp::Leaf, radial}, {MaskOp::Leaf, ai}, {MaskOp::Subtract}});
  const auto before = doc.ToJson();
  support           = AdjustmentTransferService::CopySupport(doc);
  EXPECT_NE(support.graph_error.find(ai.Value()), std::string::npos);
  EXPECT_NE(support.graph_error.find(grade->Id().Value()), std::string::npos);
  EXPECT_THROW((void)AdjustmentTransferService::CaptureGraph(doc), std::runtime_error);
  EXPECT_EQ(doc.ToJson(), before);
}

TEST(AdjustmentTransferServiceTest, CapturedBranchRetainsGradeValuesAndGroupedMaskGeometry) {
  auto doc = DocumentWithMasks(true, false);
  grade_mask_test::AddLinearGradientMask(doc, MaskId{"gradient"});
  auto* grade = doc.PrimaryGrade();
  grade->SetMix(0.36f);
  grade->SetEnabled(false);
  grade->SetMaskExpression({{MaskOp::Leaf, grade->MaskAt(1).id},
                            {MaskOp::Leaf, grade->MaskAt(0).id},
                            {MaskOp::Group},
                            {MaskOp::Subtract}});
  test::EditGroup(doc, test::CreateGroup(MixerKind::Layer));
  const auto before  = doc.Freeze();
  const auto package = AdjustmentTransferService::CaptureGraph(doc);
  doc.PrimaryGrade()->SetMix(0.7f);
  doc.PrimaryGrade()->SetMaskOpacity(MaskId{"gradient"}, 0.25f);
  const auto& original = *before->PrimaryGrade();
  const auto* copy     = PrimaryGradeEntry(package, *before);
  ASSERT_NE(copy, nullptr);
  EXPECT_EQ(copy->enabled, false);
  EXPECT_EQ(copy->mix, 0.36f);
  EXPECT_EQ(copy->deletion_protected, original.DeletionProtected());
  ASSERT_EQ(copy->adjustments.size(), original.AdjustmentCount());
  for (std::size_t i = 0; i < original.AdjustmentCount(); ++i) {
    EXPECT_EQ(copy->adjustments[i].source_id, original.AdjustmentIdAt(i));
    EXPECT_EQ(copy->adjustments[i].params, original.AdjustmentAt(i).ToJson());
  }
  ASSERT_TRUE(copy->masks);
  ASSERT_EQ(copy->masks->size(), 2u);
  for (std::size_t i = 0; i < 2; ++i)
    EXPECT_EQ(MaskModelToJson(copy->masks->at(i)), MaskModelToJson(original.MaskAt(i)));
  EXPECT_EQ(copy->expression, original.Expression());
  ASSERT_TRUE(package.develop_.raw_decode);
  EXPECT_FALSE(package.develop_.raw_decode->contains("camera_profile"));
  EXPECT_EQ(AdjustmentTransferService::PackageFingerprint(package), package.fingerprint_);
}

TEST(AdjustmentTransferServiceTest, PasteRemapsEachOperandOnce) {
  auto           source = DocumentWithMasks(true, false);
  const MaskTerm a{MaskOp::Leaf, MaskId{"mask.radial.1"}}, b{MaskOp::Leaf, MaskId{"second"}};
  grade_mask_test::AddLinearGradientMask(source, b.mask);
  const MaskExpression expression{b, a, {MaskOp::Group}, {MaskOp::Subtract}};
  source.PrimaryGrade()->SetMaskExpression(expression);
  const auto json =
      AdjustmentTransferService::ExportPackage(AdjustmentTransferService::Capture(source));
  const auto                     package = AdjustmentTransferService::ImportPackage(json);
  CountingTransferIdentitySource ids;
  std::vector<MaskId>            assigned;
  for (int i = 0; i < 2; ++i) {
    auto        target = CreateDefaultPipelineDocument();
    const auto  paste  = DocumentTransferPlanner::Plan(package, target, {&ids});
    std::string error;
    ASSERT_TRUE(
        ApplyPipelineEditBatch(target, paste.batch, PipelineEditApplyDirection::Forward, &error))
        << error;
    const auto* grade = target.PrimaryGrade();
    ASSERT_NE(grade, nullptr);
    ASSERT_EQ(grade->MaskCount(), 2u);
    for (const auto& mask : grade->Masks()) {
      EXPECT_NE(mask.id, a.mask);
      EXPECT_NE(mask.id, b.mask);
      for (const auto& previous : assigned) EXPECT_NE(previous, mask.id);
      assigned.push_back(mask.id);
    }
    const MaskExpression expected{{MaskOp::Leaf, grade->MaskAt(1).id},
                                  {MaskOp::Leaf, grade->MaskAt(0).id},
                                  {MaskOp::Group},
                                  {MaskOp::Subtract}};
    EXPECT_EQ(grade->Expression(), expected);
    ASSERT_EQ(paste.package.color_grades_.size(), 1u);
    EXPECT_EQ(paste.package.color_grades_.front().expression, expected);
  }
  EXPECT_EQ(source.PrimaryGrade()->Expression(), expression);
  auto mixed = DocumentWithMasks(true, true);
  mixed.PrimaryGrade()->SetMaskExpression(
      {a, {MaskOp::Leaf, MaskId{"mask.ai.1"}}, {MaskOp::Subtract}});
  auto selection = SelectAllTransferableItems(mixed);
  try {
    (void)AdjustmentTransferPackageBuilder::Build(mixed, selection);
    FAIL() << "Copied incomplete subtraction";
  } catch (const std::runtime_error& ex) {
    EXPECT_NE(std::string{ex.what()}.find("mask.ai.1"), std::string::npos);
    EXPECT_NE(std::string{ex.what()}.find(mixed.PrimaryGrade()->Id().Value()), std::string::npos);
  }
  for (auto& node : selection.nodes) {
    std::erase_if(node.items,
                  [](const auto& item) { return item.kind == AdjustmentTransferItemKind::Masks; });
  }
  const auto adjustments = AdjustmentTransferPackageBuilder::Build(mixed, selection);
  ASSERT_FALSE(adjustments.color_grades_.empty());
  EXPECT_FALSE(adjustments.color_grades_.front().masks);
  EXPECT_TRUE(adjustments.color_grades_.front().expression.empty());
}

TEST(AdjustmentTransferServiceTest, ReopenedProjectKeepsImplicitAddAndGroupedSubtraction) {
  for (bool grouped : {false, true}) {
    SCOPED_TRACE(grouped);
    test::EditorMiniGitProjectFixture project;
    project.SetUp();
    const auto element = project.kElementA;
    auto       source  = DocumentWithMasks(true, false);
    grade_mask_test::AddLinearGradientMask(source, MaskId{"gradient"});
    if (grouped) {
      source.PrimaryGrade()->SetMaskExpression({{MaskOp::Leaf, MaskId{"gradient"}},
                                                {MaskOp::Leaf, MaskId{"mask.radial.1"}},
                                                {MaskOp::Group},
                                                {MaskOp::Subtract}});
    }
    auto       document = CreateDefaultPipelineDocument();
    const auto paste =
        DocumentTransferPlanner::Plan(AdjustmentTransferService::Capture(source), document);
    std::string error;
    ASSERT_TRUE(
        ApplyPipelineEditBatch(document, paste.batch, PipelineEditApplyDirection::Forward, &error))
        << error;
    ASSERT_TRUE(project.working_history(element).AppendEdit(paste.batch).committed);
    auto       capture    = project.CaptureWorkingState(element, 0.0f);
    const auto serialized = MakeEditorSerializedPipelineState(
        capture.root_id, capture.working_head, capture.transaction_chain_hash, document);
    capture.materialization =
        project.graph(element)->CaptureMaterializationWithSerializedPipelineState(serialized);
    ASSERT_TRUE(project.MaterializeUnderSaveLock(capture, &error).materialized) << error;
    project.CloseAndReopenProject();
    const auto graph = project.LoadStoredGraph(element);
    ASSERT_TRUE(graph);
    const auto& state = graph->GetImageEditState();
    ASSERT_TRUE(state.serialized_pipeline_state);
    const auto restored = DecodePipelineDocumentCheckpoint(*state.serialized_pipeline_state);
    EXPECT_EQ(restored.document.ToJson().dump(), document.ToJson().dump());
    EXPECT_EQ(restored.document.PrimaryGrade()->ToJson().at("masks").is_object(), grouped);
    EXPECT_EQ(restored.document.PrimaryGrade()->MaskCount(), 2u);
    EXPECT_EQ(restored.document.PrimaryGrade()->Expression().size(), grouped ? 4u : 0u);
    project.TearDown();
  }
}

TEST(AdjustmentTransferServiceTest, PasteBuildSkipsAiMasks) {
  const auto  source    = DocumentWithMasks(true, true);
  const auto  selection = SelectAllTransferableItems(source);
  const auto  package   = AdjustmentTransferPackageBuilder::Build(source, selection);
  const auto* entry     = PrimaryGradeEntry(package, source);
  ASSERT_NE(entry, nullptr);
  ASSERT_TRUE(entry->masks.has_value());
  ASSERT_EQ(entry->masks->size(), 1u);
  EXPECT_EQ(entry->masks->front().id, MaskId{"mask.radial.1"});
  EXPECT_EQ(AdjustmentTransferService::ExportPackage(package).dump().find("ai_segmentation"),
            std::string::npos);
  const std::vector<AiMaskTransferExclusion> expected = {
      {source.PrimaryGrade()->Id(), MaskId{"mask.ai.1"}, "AI Mask 1"}};
  EXPECT_EQ(ListAiMasksExcludedFromTransfer(source, selection), expected);

  // A Grade with only AI Masks keeps its entry without a Mask set.
  const auto  only_ai       = DocumentWithMasks(false, true);
  const auto  only_selected = SelectAllTransferableItems(only_ai);
  const auto  only_package  = AdjustmentTransferPackageBuilder::Build(only_ai, only_selected);
  const auto* only_entry    = PrimaryGradeEntry(only_package, only_ai);
  ASSERT_NE(only_entry, nullptr);
  EXPECT_FALSE(only_entry->masks.has_value());
  EXPECT_EQ(ListAiMasksExcludedFromTransfer(only_ai, only_selected).size(), 1u);

  // Without the Masks item no Mask is copied, so none is named as skipped.
  auto without_masks = selection;
  for (auto& node : without_masks.nodes) {
    std::erase_if(node.items, [](const AdjustmentTransferItemSelection& item) {
      return item.kind == AdjustmentTransferItemKind::Masks;
    });
  }
  EXPECT_TRUE(ListAiMasksExcludedFromTransfer(source, without_masks).empty());
}

TEST(AdjustmentTransferServiceTest, ImportPackageRejectsAiMaskKind) {
  const auto source = DocumentWithMasks(true, false);
  auto       json   = AdjustmentTransferService::ExportPackage(
      AdjustmentTransferPackageBuilder::Build(source, SelectAllTransferableItems(source)));
  bool inserted = false;
  for (auto& grade : json.at("color_grades")) {
    if (grade.contains("masks")) {
      grade.at("masks").push_back(
          MaskModelToJson(grade_mask_test::MakeAiSegmentationMask(MaskId{"mask.ai.1"})));
      inserted = true;
    }
  }
  ASSERT_TRUE(inserted);
  try {
    (void)AdjustmentTransferService::ImportPackage(json);
    FAIL() << "a package with an AI Mask was imported";
  } catch (const std::runtime_error& e) {
    EXPECT_NE(std::string{e.what()}.find("AI Masks are not transferable"), std::string::npos)
        << e.what();
  }
}

TEST(AdjustmentTransferServiceTest, ImportRejectsOperatorListPackages) {
  const nlohmann::json json = {{"operators", nlohmann::json::array({nlohmann::json::object()})},
                               {"schema", std::string{kAdjustmentTransferSchema}}};
  EXPECT_THROW((void)AdjustmentTransferService::ImportPackage(json), std::runtime_error);
}

TEST(AdjustmentTransferServiceTest, TransferSurfaceHasNoPipelineMergeOperation) {
  test::EditorMiniGitProjectFixture project;
  project.SetUp();
  auto* graph = project.graph(test::EditorMiniGitProjectFixture::kElementA).get();
  ASSERT_NE(graph, nullptr);
  const auto package = test::MakeDefaultDocumentTransferPackage();
  const auto pasted  = AdjustmentTransferService::PasteAsRootRelativeVersion(
      *graph, CreateDefaultPipelineDocument(), package, "Pasted Adjustments");
  ASSERT_TRUE(pasted.pasted) << pasted.error;
  EXPECT_EQ(graph->CommitCount(), 1u);
  const auto& commit = graph->GetCommit(pasted.new_head);
  ASSERT_TRUE(IsPipelineEditBatchJson(commit.GetPayloadJSON()));
  EXPECT_EQ(PipelineEditBatch::FromJSON(commit.GetPayloadJSON()).operation_kind,
            PipelineEditOperationKind::Paste);
  // A Paste without attribution is a commit of the user.
  EXPECT_EQ(graph->FindCommitAttribution(pasted.new_head), nullptr);
  project.TearDown();
}

TEST(AdjustmentTransferServiceTest, AgentPasteCommitCarriesAgentAttribution) {
  test::EditorMiniGitProjectFixture project;
  project.SetUp();
  auto* graph = project.graph(test::EditorMiniGitProjectFixture::kElementA).get();
  ASSERT_NE(graph, nullptr);
  const EditCommitAttribution attribution{std::string(kEditCommitAuthorAgent), "apply the look"};
  const auto                  pasted = AdjustmentTransferService::PasteAsRootRelativeVersion(
      *graph, CreateDefaultPipelineDocument(), test::MakeDefaultDocumentTransferPackage(),
      "Pasted Adjustments", {}, attribution);
  ASSERT_TRUE(pasted.pasted) << pasted.error;
  const auto* stored = graph->FindCommitAttribution(pasted.new_head);
  ASSERT_NE(stored, nullptr);
  EXPECT_EQ(*stored, attribution);
  project.TearDown();
}

TEST(AdjustmentTransferServiceTest, PasteWithUserAuthorAttributionFailsAndKeepsActiveVersion) {
  test::EditorMiniGitProjectFixture project;
  project.SetUp();
  auto* graph = project.graph(test::EditorMiniGitProjectFixture::kElementA).get();
  ASSERT_NE(graph, nullptr);
  const auto prior_version = graph->GetActiveVersionId();
  const auto prior_count   = graph->GetAllVersionRefs().size();
  const auto pasted        = AdjustmentTransferService::PasteAsRootRelativeVersion(
      *graph, CreateDefaultPipelineDocument(), test::MakeDefaultDocumentTransferPackage(),
      "Pasted Adjustments", {},
      EditCommitAttribution{std::string(kEditCommitAuthorUser), std::string()});
  EXPECT_FALSE(pasted.pasted);
  EXPECT_FALSE(pasted.error.empty());
  EXPECT_EQ(graph->GetActiveVersionId(), prior_version);
  EXPECT_EQ(graph->GetAllVersionRefs().size(), prior_count);
  project.TearDown();
}

// The transfer coordinator persists the library HDR flag from IsHdrExportEncoding(document DRT).
TEST(AdjustmentTransferServiceTest, HdrExportFlagFollowsDocumentDrtEncoding) {
  auto  document = CreateDefaultPipelineDocument();
  auto* drt      = document.Drt();
  ASSERT_NE(drt, nullptr);
  EXPECT_FALSE(IsHdrExportEncoding(*drt));

  DrtParameterUpdate pq;
  pq.encoding_eotf = DrtEotf::St2084;
  drt->Params().ApplyUpdate(pq);
  EXPECT_TRUE(IsHdrExportEncoding(*drt));

  DrtParameterUpdate hlg;
  hlg.encoding_eotf = DrtEotf::Hlg;
  drt->Params().ApplyUpdate(hlg);
  EXPECT_TRUE(IsHdrExportEncoding(*drt));

  DrtParameterUpdate gamma;
  gamma.encoding_eotf = DrtEotf::Gamma22;
  drt->Params().ApplyUpdate(gamma);
  EXPECT_FALSE(IsHdrExportEncoding(*drt));
  EXPECT_EQ(drt->Params().ToJson(), CreateDefaultPipelineDocument().Drt()->Params().ToJson());
}

}  // namespace
}  // namespace altraw
