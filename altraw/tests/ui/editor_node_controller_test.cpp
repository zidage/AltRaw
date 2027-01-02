//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "ui/alcedo_main/album_backend/editor_node_controller.hpp"

#include <gtest/gtest.h>

#include <QCoreApplication>
#include <QSignalSpy>
#include <QTranslator>
#include <algorithm>
#include <optional>
#include <set>
#include <vector>

#include "../support/landscape_layers.hpp"
#include "../support/mixer_edit_support.hpp"
#include "app/editor_action_policy.hpp"
#include "app/editor_adjustment_context.hpp"
#include "app/editor_comparison_types.hpp"
#include "app/editor_mask_creation_controller.hpp"
#include "app/editor_node_graph_projection.hpp"
#include "app/editor_parameter_write.hpp"
#include "app/editor_pending_input.hpp"
#include "app/editor_render_intent.hpp"
#include "app/editor_session_request_ids.hpp"
#include "app/editor_session_service.hpp"
#include "app/mixer_edit.hpp"
#include "app/pipeline_document_history.hpp"
#include "edit/frame_presentation_types.hpp"
#include "edit/graph/color_grade_node_model.hpp"
#include "edit/graph/pipeline_document.hpp"
#include "edit/graph/pipeline_graph_commands.hpp"
#include "edit/history/edit_commit_attribution.hpp"
#include "edit/operators/models/builtin_type_ids.hpp"
#include "grade_owned_mask_support.hpp"
#include "lut_library_model_test_support.hpp"
#include "type/type.hpp"
#include "ui/alcedo_main/album_backend/alcedo_qan_graph.hpp"
#include "ui/alcedo_main/album_backend/editor_mask_creation_adapter.hpp"
#include "ui/alcedo_main/album_backend/editor_node_graph_presentation.hpp"
#include "ui/alcedo_main/album_backend/editor_node_layout_store.hpp"
#include "ui/alcedo_main/album_backend/editor_session_controller.hpp"
#include "ui/alcedo_main/album_backend/lut_library_controller.hpp"

namespace {

using altraw::AddCleanColorGrade;
using altraw::CreateDefaultPipelineDocument;
using altraw::EditorNodeGraphProjection;
using altraw::EditorParameterOwnerKind;
using altraw::EditorPendingInputBoundaryKind;
using altraw::EditorPendingInputView;
using altraw::EditorScalarWrite;
using altraw::EditorSessionIdentity;
using altraw::EditorSessionResult;
using altraw::EditorSessionState;
using altraw::IEditorSessionBackend;
using altraw::ImageGeometryUpdate;
using altraw::NodeId;
using altraw::PipelineDocument;
using altraw::ui::EditorNodeController;
using altraw::ui::EditorNodeLayoutStore;
using altraw::ui::EditorSessionController;
using altraw::ui::NodeIdToQString;
using altraw::ui::PresentNodeGraphDraftIssue;

class DocumentSessionBackend final : public IEditorSessionBackend {
 public:
  DocumentSessionBackend() {
    identity_.element_id = 8;
    identity_.image_id   = 9;
    document_            = CreateDefaultPipelineDocument();
    availability_.decisions[static_cast<std::size_t>(altraw::EditorAction::PreviewAdjustment)]
        .allowed = true;
    availability_.decisions[static_cast<std::size_t>(altraw::EditorAction::CommitAdjustment)]
        .allowed = true;
  }

  [[nodiscard]] auto state() const -> EditorSessionState override { return state_; }
  [[nodiscard]] auto identity() const -> EditorSessionIdentity override { return identity_; }
  [[nodiscard]] auto active() const -> bool override { return true; }
  [[nodiscard]] auto has_image() const -> bool override { return has_image_; }
  [[nodiscard]] auto last_error() const -> std::string override { return {}; }
  [[nodiscard]] auto pipeline_document() const -> std::shared_ptr<const PipelineDocument> override {
    return {&document_, [](const PipelineDocument*) {}};
  }
  [[nodiscard]] auto history_revision() const -> std::uint64_t override {
    return history_revision_;
  }
  [[nodiscard]] auto active_version_id() const -> altraw::version_ref_id_t override {
    ++active_version_read_count_;
    return {};
  }
  [[nodiscard]] auto history_snapshot() -> altraw::EditorHistorySnapshot override {
    ++history_snapshot_read_count_;
    return {};
  }
  [[nodiscard]] auto active_image_load_request() const -> altraw::ImageLoadRequestId override {
    return request_;
  }
  [[nodiscard]] auto action_availability() const -> altraw::EditorActionAvailability override {
    return availability_;
  }

  void SetActionAvailabilityObserver(
      IEditorSessionBackend::ActionAvailabilityObserver observer) override {
    availability_observer_ = std::move(observer);
  }

  void SetPresentationSinkId(altraw::PresentationSinkId) override {}
  void SetPresentationSize(int, int) override {}
  auto SetAdjustmentProjectionNode(const NodeId& node_id) -> EditorSessionResult override {
    ++set_projection_count_;
    last_projection_node_ = node_id;
    return Accepted("Selected node panel projection updated");
  }
  auto EnqueueAdjustmentInput(altraw::EditorAdjustmentPatch patch) -> EditorSessionResult override {
    ++enqueue_count_;
    const auto admitted = pending_input_.AdmitFieldChange(identity_, std::move(patch));
    if (!admitted.accepted) {
      return Rejected(admitted.error);
    }
    return Accepted("Adjustment input queued");
  }
  auto EnqueuePendingInputBoundary(EditorPendingInputBoundaryKind kind,
                                   std::optional<altraw::EditCommitAttribution> = std::nullopt)
      -> EditorSessionResult override {
    ++boundary_count_;
    last_boundary_      = kind;
    const auto admitted = pending_input_.AdmitBoundary(identity_, kind);
    if (!admitted.accepted) {
      return Rejected(admitted.error);
    }
    return Accepted("Adjustment input boundary queued");
  }
  [[nodiscard]] auto PeekPendingInput() const -> EditorPendingInputView override {
    return pending_input_.Peek();
  }
  auto RequestViewChange(altraw::EditorRenderReason, std::optional<altraw::ViewportRenderRegion>)
      -> EditorSessionResult override {
    ++view_change_count_;
    auto result = Accepted("View change recorded");
    result.kind = altraw::EditorSessionResultKind::RenderRouted;
    return result;
  }
  auto Open(sl_element_id_t element_id, image_id_t image_id) -> EditorSessionResult override {
    identity_.element_id = element_id;
    identity_.image_id   = image_id;
    ++request_.value;
    NotifyChange();
    return Accepted("opened");
  }
  auto Switch(sl_element_id_t element_id, image_id_t image_id) -> EditorSessionResult override {
    identity_.element_id = element_id;
    identity_.image_id   = image_id;
    ++request_.value;
    NotifyChange();
    return Accepted("switched");
  }
  auto Close(bool) -> EditorSessionResult override { return {}; }
  auto Shutdown() -> EditorSessionResult override { return {}; }
  auto Discard() -> EditorSessionResult override { return {}; }
  auto Undo() -> EditorSessionResult override { return {}; }
  auto Redo() -> EditorSessionResult override { return {}; }

  auto RenameColorGrade(const NodeId& node_id, std::string display_name,
                        std::optional<altraw::EditCommitAttribution> = std::nullopt)
      -> EditorSessionResult override {
    ++rename_count_;
    if (fail_commands_) return Rejected("mini-Git journal append failed");
    const auto errors = altraw::RenameColorGrade(document_, node_id, std::move(display_name));
    if (!errors.empty()) return Rejected(errors.front().message);
    NotifyChange();
    return Accepted("Color Grade renamed");
  }
  auto EditMixer(altraw::MixerEdit edit,
                 std::optional<altraw::EditCommitAttribution> = std::nullopt)
      -> EditorSessionResult override {
    try {
      auto change = altraw::MakeMixerChange(document_, edit);
      auto result = EditNodeGraph(std::move(change.topology));
      if (result.kind == altraw::EditorSessionResultKind::RenderRouted)
        result.inserted_grade_id = change.inserted_grade;
      else if (defer_graph_)
        deferred_insert_id_ = change.inserted_grade;
      return result;
    } catch (const std::exception& ex) {
      return Rejected(ex.what());
    }
  }
  auto EditNodeGraph(altraw::NodeGraphTopologyChange change) -> EditorSessionResult override {
    ++edit_node_graph_count_;
    last_topology_change_ = change;
    if (defer_graph_) {
      auto queued         = Accepted("Editor session command queued");
      queued.operation_id = 42;
      return queued;
    }
    if (fail_commands_) return Rejected("mini-Git journal append failed");
    const auto errors = altraw::ApplyNodeGraphTopologyChange(
        document_, change, altraw::PipelineEditApplyDirection::Forward);
    if (!errors.empty()) return Rejected(errors.front().message);
    NotifyChange();
    auto result = Accepted("Node graph topology updated");
    result.kind = altraw::EditorSessionResultKind::RenderRouted;
    return result;
  }
  auto InsertColorGradeAtTop(const NodeId& new_id, const NodeId& expected_predecessor_id)
      -> EditorSessionResult override {
    ++insert_grade_top_count_;
    last_insert_new_id_        = new_id;
    last_expected_predecessor_ = expected_predecessor_id;
    if (fail_commands_) return Rejected("mini-Git journal append failed");
    const auto& drt  = document_.Drt()->Id();
    const auto* edge = altraw::FindSceneImagePredecessor(document_.Graph(), drt);
    if (!edge || edge->from_node != expected_predecessor_id) {
      return Rejected("The Mask Groups insertion point changed since the request was issued");
    }
    if (defer_inserts_) {
      // Production reduces the command on the session worker thread: the
      // submit returns Accepted before the document holds the new node.
      deferred_insert_id_ = new_id;
      return Accepted("Editor session command queued");
    }
    const auto errors = altraw::AddCleanColorGrade(document_, drt, new_id);
    if (!errors.empty()) return Rejected(errors.front().message);
    PublishHistoryChange();
    auto result = Accepted("Mask Group inserted");
    result.kind = altraw::EditorSessionResultKind::RenderRouted;
    return result;
  }
  auto RemoveColorGradeAndBridge(const NodeId& node_id,
                                 std::optional<altraw::EditCommitAttribution> = std::nullopt)
      -> EditorSessionResult override {
    ++remove_grade_count_;
    last_removed_node_id_ = node_id;
    if (fail_commands_) return Rejected("mini-Git journal append failed");
    const auto errors = altraw::RemoveColorGradeAndBridge(document_, node_id);
    if (!errors.empty()) return Rejected(errors.front().message);
    PublishHistoryChange();
    auto result = Accepted("Mask Group removed");
    result.kind = altraw::EditorSessionResultKind::RenderRouted;
    return result;
  }

  auto comparison_state() const -> altraw::EditorComparisonState override { return comparison; }
  altraw::EditorComparisonState comparison;
  auto                          EnqueueMaskCreation(altraw::EditorMaskCreationCommand command)
      -> EditorSessionResult override {
    mask_commands.push_back(command.kind);
    return Accepted("Mask command");
  }
  std::vector<altraw::EditorMaskCreationCommandKind> mask_commands;
  void SetGeneration(std::uint64_t value) { request_.value = value; }
  void SetState(EditorSessionState state, bool has_image = true) {
    state_     = state;
    has_image_ = has_image;
    NotifyChange();
  }
  void SetImageId(image_id_t image_id) {
    identity_.image_id = image_id;
    NotifyChange();
  }
  void PublishStateChange() { NotifyChange(); }
  void PublishHistoryChange() {
    ++history_revision_;
    NotifyChange();
  }
  auto Document() -> PipelineDocument& { return document_; }
  void SetFailCommands(bool fail) { fail_commands_ = fail; }
  void DeferGraphEdit() { defer_graph_ = true; }
  void FinishGraphEdit(bool success) {
    defer_graph_ = false;
    if (!success) {
      auto result         = Rejected("journal refused connection");
      result.operation_id = 42;
      NotifyResult(result);
      return;
    }
    ASSERT_TRUE(altraw::ApplyNodeGraphTopologyChange(document_, last_topology_change_,
                                                     altraw::PipelineEditApplyDirection::Forward)
                    .empty());
    PublishHistoryChange();
    auto result              = Accepted("Published");
    result.operation_id      = 42;
    result.inserted_grade_id = deferred_insert_id_;
    NotifyResult(result);
  }
  void SetDeferInserts(bool defer) { defer_inserts_ = defer; }
  /// Apply the queued insert and publish its history change, as the session
  /// worker does after the submit has returned.
  void CommitDeferredInsert() {
    ASSERT_FALSE(deferred_insert_id_.Empty());
    const auto backbone = document_.Graph().ImageBackboneNodeIds();
    ASSERT_TRUE(altraw::AddCleanColorGrade(document_, backbone.back(), deferred_insert_id_).empty());
    deferred_insert_id_ = {};
    PublishHistoryChange();
  }
  void PublishAvailability(altraw::EditorActionAvailability availability) {
    availability_ = std::move(availability);
    if (availability_observer_) {
      availability_observer_(availability_);
    }
  }
  [[nodiscard]] auto rename_count() const -> int { return rename_count_; }
  [[nodiscard]] auto edit_node_graph_count() const -> int { return edit_node_graph_count_; }
  [[nodiscard]] auto insert_grade_top_count() const -> int { return insert_grade_top_count_; }
  [[nodiscard]] auto remove_grade_count() const -> int { return remove_grade_count_; }
  [[nodiscard]] auto last_insert_new_id() const -> NodeId { return last_insert_new_id_; }
  [[nodiscard]] auto last_expected_predecessor() const -> NodeId {
    return last_expected_predecessor_;
  }
  [[nodiscard]] auto last_removed_node_id() const -> NodeId { return last_removed_node_id_; }
  [[nodiscard]] auto last_topology_change() const -> const altraw::NodeGraphTopologyChange& {
    return last_topology_change_;
  }
  [[nodiscard]] auto active_version_read_count() const -> int { return active_version_read_count_; }
  [[nodiscard]] auto history_snapshot_read_count() const -> int {
    return history_snapshot_read_count_;
  }
  [[nodiscard]] auto set_projection_count() const -> int { return set_projection_count_; }
  [[nodiscard]] auto last_projection_node() const -> NodeId { return last_projection_node_; }
  [[nodiscard]] auto enqueue_count() const -> int { return enqueue_count_; }
  [[nodiscard]] auto boundary_count() const -> int { return boundary_count_; }
  [[nodiscard]] auto view_change_count() const -> int { return view_change_count_; }
  [[nodiscard]] auto last_boundary() const -> EditorPendingInputBoundaryKind {
    return last_boundary_;
  }

 private:
  auto Accepted(std::string message) const -> EditorSessionResult {
    EditorSessionResult result;
    result.kind     = altraw::EditorSessionResultKind::Accepted;
    result.state    = EditorSessionState::Interactive;
    result.identity = identity_;
    result.message  = std::move(message);
    return result;
  }
  auto Rejected(std::string message) const -> EditorSessionResult {
    auto result = Accepted(std::move(message));
    result.kind = altraw::EditorSessionResultKind::Rejected;
    return result;
  }

  EditorSessionIdentity                             identity_{};
  PipelineDocument                                  document_;
  altraw::ImageLoadRequestId                        request_{};
  altraw::EditorActionAvailability                  availability_{};
  IEditorSessionBackend::ActionAvailabilityObserver availability_observer_;
  EditorSessionState                                state_     = EditorSessionState::Interactive;
  bool                                              has_image_ = true;
  bool                                              fail_commands_          = false;
  bool                                              defer_graph_            = false;
  bool                                              defer_inserts_          = false;
  NodeId                                            deferred_insert_id_;
  int                                               rename_count_           = 0;
  int                                               edit_node_graph_count_  = 0;
  int                                               insert_grade_top_count_ = 0;
  int                                               remove_grade_count_     = 0;
  NodeId                                            last_insert_new_id_;
  NodeId                                            last_expected_predecessor_;
  NodeId                                            last_removed_node_id_;
  std::uint64_t                                     history_revision_            = 0;
  mutable int                                       active_version_read_count_   = 0;
  int                                               history_snapshot_read_count_ = 0;
  int                                               set_projection_count_        = 0;
  int                                               enqueue_count_               = 0;
  int                                               boundary_count_              = 0;
  int                                               view_change_count_           = 0;
  NodeId                                            last_projection_node_;
  EditorPendingInputBoundaryKind  last_boundary_ = EditorPendingInputBoundaryKind::None;
  altraw::EditorPendingInputQueue pending_input_;
  altraw::NodeGraphTopologyChange last_topology_change_{};
};

TEST(EditorNodeController, LayoutStoreBindingDoesNotPublishASnapshot) {
  EditorNodeController  controller;
  EditorNodeLayoutStore store;
  EXPECT_EQ(controller.layout_store_object(), nullptr);
  controller.set_layout_store(&store);
  EXPECT_EQ(controller.layout_store_object(), &store);
  EXPECT_FALSE(controller.has_snapshot());
  controller.set_layout_store(nullptr);
  EXPECT_EQ(controller.layout_store_object(), nullptr);
}

TEST(EditorNodeController, PublishDocumentSelectsPrimaryColorGrade) {
  EditorNodeController controller;
  ASSERT_TRUE(controller.PublishDocument(CreateDefaultPipelineDocument(), 4));
  EXPECT_EQ(controller.selected_node_id(), NodeId{"grade.primary"});
  EXPECT_EQ(controller.backbone_node_ids().size(), 3);
  EXPECT_FALSE(controller.can_add_color_grade());
}

// Plan L5: the LUT target follows the session's node selection and submits the captured
// Color Grade target through EditorSessionController::SubmitTargetedWrite.
TEST(EditorNodeController, LutTargetFollowsSelectionAndQueuesTheCapturedGrade) {
  altraw::ui::test::TemporaryLutLibrary library(
      {{"looks/teal.cube", altraw::ui::test::CubeWithMetadata({})}});
  DocumentSessionBackend backend;
  ASSERT_TRUE(
      altraw::AddCleanColorGrade(backend.Document(), NodeId{"drt"}, NodeId{"grade.extra"}).empty());
  EditorSessionController session(&backend);
  EditorNodeController    nodes;
  nodes.set_editor_session(&session);
  altraw::ui::LutLibraryController target;
  target.setLibrary(library.Service());
  target.setEditorSession(&session);

  nodes.selectNode(QStringLiteral("grade.extra"));
  EXPECT_EQ(target.targetNodeId(), QStringLiteral("grade.extra"));
  ASSERT_TRUE(target.canApply()) << target.targetMessage().toStdString();
  ASSERT_TRUE(target.applyEntry(QStringLiteral("library:looks/teal.cube")));
  EXPECT_EQ(backend.enqueue_count(), 1);
  const auto  pending = backend.PeekPendingInput();
  const auto* field   = altraw::FindPendingField(pending, "lut");
  ASSERT_NE(field, nullptr);
  EXPECT_EQ(field->target.owner_kind, EditorParameterOwnerKind::ColorGrade);
  EXPECT_EQ(field->target.node_id, NodeId{"grade.extra"});
  const auto* extra = dynamic_cast<const altraw::ColorGradeNodeModel*>(
      backend.Document().Graph().FindNode(NodeId{"grade.extra"}));
  ASSERT_NE(extra, nullptr);
  EXPECT_EQ(field->target.adjustment_instance_id,
            *extra->FindAdjustmentIdByType(altraw::type_ids::Lmt()));
  const auto* write = std::get_if<altraw::EditorLutWrite>(&field->write);
  ASSERT_NE(write, nullptr);
  EXPECT_EQ(write->reference,
            std::optional<altraw::LutReference>(altraw::LibraryLutReference{"looks/teal.cube"}));
  EXPECT_FALSE(write->strength.has_value());

  // Selecting DRT or Develop opens its panel; the LUT still goes to the last Grade.
  for (const auto& node : {QStringLiteral("drt"), QStringLiteral("develop")}) {
    nodes.selectNode(node);
    ASSERT_NE(session.active_adjustment_panel(), QStringLiteral("geometry"));
    EXPECT_EQ(target.targetNodeId(), QStringLiteral("grade.extra")) << node.toStdString();
    EXPECT_TRUE(target.canApply()) << node.toStdString();
  }

  // The Geometry panel keeps Develop as the target and rejects LUT changes.
  session.set_active_adjustment_panel(QStringLiteral("geometry"));
  ASSERT_EQ(nodes.selected_node_id(), NodeId{"develop"});
  EXPECT_EQ(target.state(), altraw::ui::LutTargetState::kNotColorGrade);
  EXPECT_FALSE(target.applyEntry(QStringLiteral("library:looks/teal.cube")));
  EXPECT_EQ(backend.enqueue_count(), 1);
}

// Plan L6A: the LUT browser is an Editor left-rail page. Opening it, switching to another page,
// and closing it are UI state only: the image, the primary node, and the LUT target stay, and
// nothing is submitted.
TEST(EditorNodeController, LutPagePreservesImageAndNode) {
  altraw::ui::test::TemporaryLutLibrary library(
      {{"looks/teal.cube", altraw::ui::test::CubeWithMetadata({})}});
  DocumentSessionBackend backend;
  ASSERT_TRUE(
      altraw::AddCleanColorGrade(backend.Document(), NodeId{"drt"}, NodeId{"grade.extra"}).empty());
  EditorSessionController session(&backend);
  EditorNodeController    nodes;
  nodes.set_editor_session(&session);
  altraw::ui::LutLibraryController target;
  target.setLibrary(library.Service());
  target.setEditorSession(&session);
  nodes.selectNode(QStringLiteral("grade.extra"));
  ASSERT_TRUE(target.canApply()) << target.targetMessage().toStdString();
  const bool has_image = session.has_image();
  const uint image_id  = session.image_id();
  QSignalSpy target_changes(&target, &altraw::ui::LutLibraryController::targetChanged);

  for (const QString& page :
       {QStringLiteral("luts"), QStringLiteral("nodes"), QStringLiteral("LUTS"), QString()}) {
    session.set_editor_tool_panel_page(page);
    EXPECT_EQ(session.editor_tool_panel_page(), page.toLower());
    EXPECT_EQ(session.has_image(), has_image);
    EXPECT_EQ(session.image_id(), image_id);
    EXPECT_EQ(nodes.selected_node_id(), NodeId{"grade.extra"});
    EXPECT_EQ(target.targetNodeId(), QStringLiteral("grade.extra"));
    EXPECT_TRUE(target.canApply());
  }
  EXPECT_EQ(target_changes.count(), 0);
  EXPECT_EQ(backend.enqueue_count(), 0);
}

TEST(EditorNodeController, TopologyEditSelectsTheSurvivingDownstreamNode) {
  DocumentSessionBackend backend;
  backend.SetGeneration(17);
  ASSERT_TRUE(
      altraw::AddCleanColorGrade(backend.Document(), NodeId{"drt"}, NodeId{"grade.extra"}).empty());
  EditorSessionController session(&backend);
  EditorNodeController    controller;
  controller.set_editor_session(&session);
  controller.selectNode(QStringLiteral("grade.extra"));
  ASSERT_EQ(controller.selected_node_id(), NodeId{"grade.extra"});

  ASSERT_TRUE(controller.deleteColorGrade(QStringLiteral("grade.extra")));
  EXPECT_EQ(controller.selected_node_id(), NodeId{"drt"});
  EXPECT_EQ(backend.last_projection_node(), NodeId{"drt"});
  EXPECT_FALSE(session.submitWrite(QStringLiteral("exposure"), EditorScalarWrite{0.3f}, false));
}

TEST(EditorNodeController, UnknownNodeDoesNotCreateASecondSelection) {
  EditorNodeController controller;
  ASSERT_TRUE(controller.PublishDocument(CreateDefaultPipelineDocument(), 1));
  controller.selectNode(QStringLiteral("grade.primary"));
  controller.selectNode(QStringLiteral("missing"));
  EXPECT_EQ(controller.selected_node_id(), NodeId{"grade.primary"});
  EXPECT_FALSE(controller.last_error().isEmpty());
}

TEST(EditorNodeController, BackboneKeysMoveSelectionAlongTheImageBackbone) {
  EditorNodeController controller;
  ASSERT_TRUE(controller.PublishDocument(CreateDefaultPipelineDocument(), 1));
  controller.selectDevelop();
  EXPECT_EQ(controller.selected_node_id(), NodeId{"develop"});
  controller.selectNextBackboneNode();
  EXPECT_EQ(controller.selected_node_id(), NodeId{"grade.primary"});
  controller.selectNextBackboneNode();
  EXPECT_EQ(controller.selected_node_id(), NodeId{"drt"});
  controller.selectNextBackboneNode();
  EXPECT_EQ(controller.selected_node_id(), NodeId{"drt"});
  controller.selectPreviousBackboneNode();
  EXPECT_EQ(controller.selected_node_id(), NodeId{"grade.primary"});
  controller.selectDrt();
  EXPECT_EQ(controller.selected_node_id(), NodeId{"drt"});
}

TEST(EditorNodeController, EmptySnapshotIsRejectedAndKeepsTheLiveProjection) {
  DocumentSessionBackend backend;
  backend.SetGeneration(12);
  EditorSessionController session(&backend);
  EditorNodeController    controller;
  controller.set_editor_session(&session);
  ASSERT_TRUE(controller.has_snapshot());
  const auto nodes_before = controller.snapshot().nodes.size();

  EXPECT_FALSE(controller.PublishSnapshot(altraw::EditorNodeGraphSnapshot{}));
  EXPECT_TRUE(controller.has_snapshot());
  EXPECT_EQ(controller.snapshot().nodes.size(), nodes_before);
  EXPECT_FALSE(controller.last_error().isEmpty());
}

/// Nodes-page Add commits a detached Color Grade. Wiring it after Develop leaves
/// grade.primary half connected, which keeps an uncommitted draft open.
auto AddAndStartWiringAfterDevelop(EditorNodeController& controller) -> NodeId {
  EXPECT_TRUE(controller.addCleanColorGrade());
  const auto extra = controller.selected_node_id();
  EXPECT_TRUE(controller.requestConnect(QStringLiteral("develop"), NodeIdToQString(extra)));
  EXPECT_TRUE(controller.incomplete_draft());
  return extra;
}

TEST(EditorNodeController, AddCommitsOneDetachedGradeOutsideTheBackbone) {
  DocumentSessionBackend backend;
  backend.SetGeneration(15);
  EditorSessionController session(&backend);
  EditorNodeController    controller;
  controller.set_editor_session(&session);
  controller.selectNode(QStringLiteral("grade.primary"));

  ASSERT_TRUE(controller.addCleanColorGrade());
  EXPECT_EQ(backend.edit_node_graph_count(), 1);
  EXPECT_EQ(backend.Document().NextColorGradeNameNumber(), 3u);
  EXPECT_FALSE(controller.incomplete_draft());
  EXPECT_FALSE(controller.has_draft());
  EXPECT_EQ(controller.backbone_node_ids().size(), 3);
  ASSERT_EQ(controller.snapshot().nodes.size(), 4u);
  EXPECT_TRUE(controller.snapshot().nodes.back().detached);
  EXPECT_EQ(controller.selected_node_name(), QStringLiteral("Color Grade 2"));
  EXPECT_TRUE(backend.Document().Graph().IsDetachedColorGrade(controller.selected_node_id()));
  EXPECT_EQ(controller.ActiveEdges().size(), 2u);
  const auto groups = controller.mask_group_snapshot().groups;
  ASSERT_EQ(groups.size(), 2u);
  EXPECT_FALSE(groups[0].detached);
  EXPECT_TRUE(groups[1].detached);
}

TEST(EditorNodeController, AddPlacesTheDisconnectedGradeBelowTheBackbone) {
  DocumentSessionBackend backend;
  backend.SetGeneration(15);
  EditorSessionController session(&backend);
  EditorNodeController    controller;
  EditorNodeLayoutStore   store;
  controller.set_editor_session(&session);
  controller.set_layout_store(&store);
  store.EnsureDefaultPositions(controller.snapshot());

  const auto drt_before = store.NodePosition(NodeId{"drt"});
  ASSERT_TRUE(drt_before.has_value());
  ASSERT_TRUE(controller.addCleanColorGrade());

  const auto staged = store.NodePosition(controller.selected_node_id());
  ASSERT_TRUE(staged.has_value());
  EXPECT_DOUBLE_EQ(staged->x(), drt_before->x());
  EXPECT_GT(staged->y(), drt_before->y());
  EXPECT_EQ(store.NodePosition(NodeId{"drt"}), drt_before);
}

TEST(EditorNodeController, RenameChangesLabelWithoutChangingSelectionIdentity) {
  DocumentSessionBackend backend;
  backend.SetGeneration(16);
  EditorSessionController session(&backend);
  EditorNodeController    controller;
  controller.set_editor_session(&session);

  ASSERT_TRUE(controller.renameColorGrade(QStringLiteral("grade.primary"), QStringLiteral("Sky")));
  EXPECT_EQ(backend.rename_count(), 1);
  EXPECT_EQ(controller.selected_node_id(), NodeId{"grade.primary"});
  EXPECT_EQ(controller.selected_node_name(), QStringLiteral("Sky"));
}

TEST(EditorNodeController, DeleteOfADraftGradeDoesNotSubmitWhileThePathIsBroken) {
  DocumentSessionBackend backend;
  backend.SetGeneration(17);
  backend.Document().PrimaryGrade()->SetDeletionProtected(false);
  ASSERT_TRUE(
      altraw::AddCleanColorGrade(backend.Document(), NodeId{"drt"}, NodeId{"grade.extra"}).empty());
  EditorSessionController session(&backend);
  EditorNodeController    controller;
  controller.set_editor_session(&session);
  controller.selectNode(QStringLiteral("grade.primary"));

  ASSERT_TRUE(controller.deleteColorGrade(QStringLiteral("grade.primary")));
  EXPECT_EQ(backend.edit_node_graph_count(), 0);
  EXPECT_TRUE(controller.incomplete_draft());
  EXPECT_EQ(controller.ActiveNodes().size(), 3u);
  EXPECT_EQ(controller.selected_node_id(), NodeId{"grade.extra"});
}

TEST(EditorNodeController, EndpointsAndUnknownNodesRejectCommandsBeforeBackendMutation) {
  DocumentSessionBackend backend;
  backend.SetGeneration(18);
  EditorSessionController session(&backend);
  EditorNodeController    controller;
  controller.set_editor_session(&session);

  EXPECT_FALSE(controller.renameColorGrade(QStringLiteral("develop"), QStringLiteral("Raw")));
  EXPECT_FALSE(controller.deleteColorGrade(QStringLiteral("drt")));
  EXPECT_FALSE(
      controller.renameColorGrade(QStringLiteral("grade.missing"), QStringLiteral("Missing")));
  EXPECT_FALSE(controller.deleteColorGrade(QStringLiteral("grade.missing")));
  EXPECT_EQ(backend.edit_node_graph_count(), 0);
  EXPECT_EQ(backend.rename_count(), 0);
}

TEST(EditorNodeController, BackendFailurePreservesDocumentCounterProjectionAndSelection) {
  DocumentSessionBackend backend;
  backend.SetGeneration(19);
  EditorSessionController session(&backend);
  EditorNodeController    controller;
  controller.set_editor_session(&session);
  const auto before_ids      = controller.backbone_node_ids();
  const auto before_counter  = backend.Document().NextColorGradeNameNumber();
  const auto before_json     = backend.Document().ToJson().dump();
  const auto before_selected = controller.selected_node_id();

  backend.SetFailCommands(true);
  EXPECT_FALSE(controller.addCleanColorGrade());
  EXPECT_EQ(controller.last_error(), QStringLiteral("mini-Git journal append failed"));
  // The draft keeps the added grade so the user can retry; the document is unchanged.
  EXPECT_TRUE(controller.has_draft());
  EXPECT_EQ(controller.ActiveNodes().size(), controller.snapshot().nodes.size() + 1);
  EXPECT_EQ(controller.backbone_node_ids().size(), before_ids.size() + 1);
  EXPECT_EQ(backend.Document().NextColorGradeNameNumber(), before_counter);
  EXPECT_EQ(backend.Document().ToJson().dump(), before_json);
  EXPECT_NE(controller.selected_node_id(), before_selected);
}

TEST(EditorNodeController, MissingDefaultColorGradeAfterRefreshClearsSelection) {
  EditorNodeController controller;
  auto                 document = CreateDefaultPipelineDocument();
  ASSERT_TRUE(controller.PublishDocument(document, 2));
  controller.selectNode(QStringLiteral("grade.primary"));
  auto next = EditorNodeGraphProjection::Build(document, 2);
  next.nodes.erase(
      std::remove_if(next.nodes.begin(), next.nodes.end(),
                     [](const auto& node) { return node.node_id == NodeId{"grade.primary"}; }),
      next.nodes.end());
  ASSERT_TRUE(controller.PublishSnapshot(std::move(next)));
  EXPECT_TRUE(controller.selected_node_id().Empty());
}

TEST(EditorNodeController, PublishDocumentSelectsRemappedDefaultGradeWithoutPrimaryIdentity) {
  // Paste remaps every transferred Grade, so a pasted Version has no
  // `grade.primary`. The default Grade must still receive the selection, or
  // every adjustment panel write is rejected.
  auto document = CreateDefaultPipelineDocument();
  ASSERT_TRUE(
      altraw::AddCleanColorGrade(document, NodeId{"drt"}, NodeId{"grade.pasted"}).empty());
  ASSERT_TRUE(altraw::RemoveColorGradeAndBridge(document, NodeId{"grade.primary"}).empty());
  document.SetDefaultGradeId(NodeId{"grade.pasted"});

  EditorNodeController controller;
  ASSERT_TRUE(controller.PublishDocument(document, 3));
  EXPECT_EQ(controller.selected_node_id(), NodeId{"grade.pasted"});
}

TEST(EditorNodeController, VanishedSelectedGradeFallsBackToDefaultAndRestoresOnReturn) {
  auto document = CreateDefaultPipelineDocument();
  ASSERT_TRUE(
      altraw::AddCleanColorGrade(document, NodeId{"drt"}, NodeId{"grade.extra"}).empty());
  EditorNodeController controller;
  ASSERT_TRUE(controller.PublishDocument(document, 5));
  controller.selectNode(QStringLiteral("grade.extra"));
  ASSERT_EQ(controller.selected_node_id(), NodeId{"grade.extra"});

  auto without_extra = CreateDefaultPipelineDocument();
  ASSERT_TRUE(controller.PublishDocument(without_extra, 5));
  EXPECT_EQ(controller.selected_node_id(), NodeId{"grade.primary"});

  ASSERT_TRUE(controller.PublishDocument(document, 5));
  EXPECT_EQ(controller.selected_node_id(), NodeId{"grade.extra"});
}

TEST(EditorNodeController, BlockedEditAvailabilityDisablesAddWithoutSnapshotChange) {
  DocumentSessionBackend backend;
  backend.SetGeneration(21);
  EditorSessionController session(&backend);
  EditorNodeController    controller;
  controller.set_editor_session(&session);
  ASSERT_TRUE(controller.can_add_color_grade());

  altraw::EditorActionAvailability blocked;
  backend.PublishAvailability(blocked);
  EXPECT_FALSE(session.can_edit());
  EXPECT_FALSE(controller.can_add_color_grade());
  EXPECT_FALSE(controller.addCleanColorGrade());
  EXPECT_EQ(backend.edit_node_graph_count(), 0);
}

TEST(EditorNodeController, ActiveCommandRejectsNestedAddBeforeDraftMutation) {
  DocumentSessionBackend backend;
  backend.SetGeneration(22);
  EditorSessionController session(&backend);
  EditorNodeController    controller;
  controller.set_editor_session(&session);

  ASSERT_TRUE(controller.addCleanColorGrade());
  EXPECT_EQ(controller.snapshot().nodes.size(), 4u);
  EXPECT_EQ(backend.edit_node_graph_count(), 1);
}

TEST(EditorNodeController, NewOutputKeepsThePreviousReaderUntilItsInputIsDisconnected) {
  DocumentSessionBackend backend;
  backend.SetGeneration(30);
  EditorSessionController session(&backend);
  EditorNodeController    controller;
  controller.set_editor_session(&session);
  const auto extra = AddAndStartWiringAfterDevelop(controller);
  EXPECT_EQ(backend.edit_node_graph_count(), 1);

  ASSERT_TRUE(controller.requestConnect(NodeIdToQString(extra), QStringLiteral("drt")));
  EXPECT_TRUE(controller.incomplete_draft());
  EXPECT_EQ(controller.ActiveEdges().size(), 3u);
  ASSERT_TRUE(controller.editWire(
      "develop", "", "",
      {{"source", "develop"}, {"destination", "grade.primary"}, {"input", "image"}}));
  EXPECT_EQ(backend.edit_node_graph_count(), 2);
  EXPECT_FALSE(controller.incomplete_draft());
  EXPECT_TRUE(backend.Document().Graph().IsDetachedColorGrade(NodeId{"grade.primary"}));
  EXPECT_EQ(backend.Document().Graph().ImageBackboneNodeIds(),
            (std::vector<NodeId>{NodeId{"develop"}, extra, NodeId{"drt"}}));
}

TEST(EditorNodeController, CompletingThePathSubmitsOneTopologyChange) {
  DocumentSessionBackend backend;
  backend.SetGeneration(31);
  EditorSessionController session(&backend);
  EditorNodeController    controller;
  controller.set_editor_session(&session);
  const auto extra = AddAndStartWiringAfterDevelop(controller);
  ASSERT_TRUE(controller.requestConnect(NodeIdToQString(extra), QStringLiteral("grade.primary")));
  ASSERT_TRUE(controller.requestConnect(QStringLiteral("grade.primary"), QStringLiteral("drt")));
  // One commit for the detached Add, one for wiring it into the backbone.
  EXPECT_EQ(backend.edit_node_graph_count(), 2);
  EXPECT_FALSE(controller.incomplete_draft());
  EXPECT_EQ(backend.Document().Graph().FindNode(extra) != nullptr, true);
  EXPECT_EQ(backend.Document().NextColorGradeNameNumber(), 3u);
  EXPECT_EQ(controller.snapshot().nodes.size(), 4u);
  EXPECT_EQ(controller.ActiveNodes().size(), 4u);
}

TEST(EditorNodeController, ProductTopologyCommitKeepsProjectionFailureVisible) {
  DocumentSessionBackend backend;
  backend.SetGeneration(33);
  EditorSessionController    session(&backend);
  EditorNodeController       controller;
  altraw::ui::AlcedoQanGraph adapter;
  controller.set_editor_session(&session);
  controller.set_graph_adapter(&adapter);

  const auto extra = AddAndStartWiringAfterDevelop(controller);
  ASSERT_TRUE(controller.requestConnect(NodeIdToQString(extra), QStringLiteral("grade.primary")));

  EXPECT_EQ(backend.edit_node_graph_count(), 2);
  EXPECT_NE(backend.Document().Graph().FindNode(extra), nullptr);
  EXPECT_EQ(controller.snapshot().nodes.size(), 4u);
  EXPECT_FALSE(adapter.has_projection());
  EXPECT_EQ(controller.last_error(), QStringLiteral("AlcedoQanGraph has no Qan graph"));

  QCoreApplication::processEvents();
  EXPECT_EQ(controller.last_error(), QStringLiteral("AlcedoQanGraph has no Qan graph"));
  EXPECT_EQ(controller.snapshot().nodes.size(), 4u);
}

TEST(EditorNodeController, DevelopAndDrtRejectUnsupportedPortRoles) {
  DocumentSessionBackend backend;
  backend.SetGeneration(32);
  EditorSessionController session(&backend);
  EditorNodeController    controller;
  controller.set_editor_session(&session);
  ASSERT_TRUE(controller.addCleanColorGrade());
  const auto extra = controller.selected_node_id_string();

  EXPECT_FALSE(controller.requestConnect(extra, QStringLiteral("develop")));
  EXPECT_EQ(controller.last_error(), QStringLiteral("Develop has no incoming image port"));
  EXPECT_FALSE(controller.requestConnectorMove(extra, QStringLiteral("drt"), true));
  EXPECT_EQ(controller.last_error(),
            QStringLiteral("Connections must go from an output port to an input port"));
  EXPECT_FALSE(controller.requestConnect(QStringLiteral("drt"), extra));
  EXPECT_EQ(controller.last_error(), QStringLiteral("DRT/Post has no outgoing image port"));
  // Only the detached Add committed.
  EXPECT_EQ(backend.edit_node_graph_count(), 1);
}

TEST(EditorNodeController, SelfConnectLeavesTheDraftUnchanged) {
  DocumentSessionBackend backend;
  backend.SetGeneration(34);
  EditorSessionController session(&backend);
  EditorNodeController    controller;
  controller.set_editor_session(&session);
  ASSERT_TRUE(controller.addCleanColorGrade());
  const auto extra  = controller.selected_node_id_string();
  const auto before = controller.ActiveEdges().size();

  EXPECT_FALSE(controller.requestConnect(extra, extra));
  EXPECT_EQ(controller.last_error(), QStringLiteral("A node cannot connect to itself"));
  EXPECT_EQ(controller.ActiveEdges().size(), before);
  // Only the detached Add committed.
  EXPECT_EQ(backend.edit_node_graph_count(), 1);
}

TEST(EditorNodeController, ReturningADraftToTheBaseExitsEditingWithoutACommit) {
  DocumentSessionBackend backend;
  backend.SetGeneration(35);
  EditorSessionController session(&backend);
  EditorNodeController    controller;
  controller.set_editor_session(&session);
  const auto extra = AddAndStartWiringAfterDevelop(controller);
  // Only the new reader needs to disconnect.
  ASSERT_TRUE(controller.editWire(
      "develop", "", "",
      {{"source", "develop"}, {"destination", NodeIdToQString(extra)}, {"input", "image"}}));
  EXPECT_FALSE(controller.incomplete_draft());
  EXPECT_FALSE(controller.has_draft());
  EXPECT_EQ(backend.edit_node_graph_count(), 1);
  EXPECT_TRUE(backend.Document().Graph().IsDetachedColorGrade(extra));
}

TEST(EditorNodeController, DeletingTheDetachedAddedGradeCommitsItsRemoval) {
  DocumentSessionBackend backend;
  backend.SetGeneration(35);
  EditorSessionController session(&backend);
  EditorNodeController    controller;
  controller.set_editor_session(&session);
  ASSERT_TRUE(controller.addCleanColorGrade());
  const auto extra = controller.selected_node_id_string();
  ASSERT_TRUE(controller.deleteColorGrade(extra));
  EXPECT_FALSE(controller.incomplete_draft());
  EXPECT_EQ(backend.edit_node_graph_count(), 2);
  EXPECT_EQ(controller.snapshot().nodes.size(), 3u);
  EXPECT_EQ(backend.Document().Graph().FindNode(extra.toStdString()), nullptr);
}

TEST(EditorNodeController, OrdinaryDraftEditsDoNotCopyIntoTheCommittedSnapshot) {
  DocumentSessionBackend backend;
  backend.SetGeneration(36);
  EditorSessionController session(&backend);
  EditorNodeController    controller;
  controller.set_editor_session(&session);
  ASSERT_TRUE(controller.addCleanColorGrade());
  const auto extra          = controller.selected_node_id();
  const auto committed      = controller.snapshot();
  const auto applies_before = controller.completed_projection_apply_count();

  ASSERT_TRUE(controller.requestConnect(QStringLiteral("develop"), NodeIdToQString(extra)));
  ASSERT_TRUE(controller.incomplete_draft());
  EXPECT_EQ(controller.snapshot(), committed);
  EXPECT_NE(controller.ActiveEdges(), committed.edges);
  EXPECT_EQ(controller.ActiveNodes().size(), committed.nodes.size());
  EXPECT_EQ(controller.completed_projection_apply_count(), applies_before);
}

TEST(EditorNodeController, OnlyMixerSelectionExposesMixerControls) {
  using namespace altraw;
  DocumentSessionBackend backend;
  test::AddLandscapeLayers(backend.Document());
  EditorSessionController session(&backend);
  EditorNodeController    nodes;
  nodes.set_editor_session(&session);
  nodes.selectNode("Sky");
  session.set_active_adjustment_panel("look");
  auto* masks = session.mask_creation();
  masks->beginRadial();
  ASSERT_TRUE(masks->mask_controls_active());
  nodes.selectNode("outer");
  ASSERT_FALSE(masks->mask_controls_active());
  ASSERT_EQ(backend.mask_commands.size(), 2u);
  EXPECT_EQ(backend.mask_commands.back(), EditorMaskCreationCommandKind::FinishMode);
  masks->beginLinear();
  masks->beginRadial();
  EXPECT_EQ(backend.mask_commands.size(), 2u);
  EXPECT_EQ(nodes.selected_node_id(), NodeId{"outer"});
  EXPECT_EQ(session.active_adjustment_panel(), "mixer");
  EXPECT_EQ(nodes.selected_mixer()["inputs"].toList().first().toMap()["id"], "Cloud detail");
  nodes.toggleNodeSelection("inner");
  EXPECT_TRUE(nodes.selected_mixer().empty());
  EXPECT_TRUE(nodes.supported_adjustment_panels().empty());
  EXPECT_EQ(session.active_adjustment_panel(), "look");
  nodes.selectNode("inner");
  EXPECT_EQ(session.active_adjustment_panel(), "look");
  EXPECT_EQ(nodes.selected_mixer()["mode"], -1);
  backend.comparison.status = EditorComparisonStatus::Ready;
  backend.PublishStateChange();
  EXPECT_EQ(session.active_adjustment_panel(), "compare");
  backend.comparison = {};
  backend.PublishStateChange();
  EXPECT_EQ(session.active_adjustment_panel(), "look");
  backend.comparison.status = EditorComparisonStatus::Ready;
  backend.PublishStateChange();
  nodes.selectNode("Lake");
  EXPECT_EQ(session.active_adjustment_panel(), "compare");
  backend.comparison = {};
  backend.PublishStateChange();
  EXPECT_EQ(session.active_adjustment_panel(), "look");
  for (auto id : {"develop", "drt"}) {
    nodes.selectNode("outer");
    nodes.selectNode(id);
    EXPECT_TRUE(nodes.selected_mixer().empty());
    EXPECT_NE(session.active_adjustment_panel(), "mixer");
  }
  nodes.selectNode("outer");
  backend.SetState(EditorSessionState::Loading, false);
  EXPECT_NE(session.active_adjustment_panel(), "mixer");
  EXPECT_EQ(backend.edit_node_graph_count(), 0);
}

TEST(EditorNodeController, IdenticalGraphRebindsMixerToTheNewSessionWithoutAWrite) {
  DocumentSessionBackend first, second;
  altraw::test::AddLandscapeLayers(first.Document());
  altraw::test::AddLandscapeLayers(second.Document());
  EditorSessionController old_session(&first), new_session(&second);
  EditorNodeController nodes;
  nodes.set_editor_session(&old_session);
  nodes.selectNode("outer");
  nodes.set_editor_session(&new_session);
  EXPECT_NE(old_session.active_adjustment_panel(), "mixer");
  EXPECT_EQ(new_session.active_adjustment_panel(), "mixer");
  EXPECT_EQ(nodes.selected_mixer()["id"], "outer");
  EXPECT_EQ(first.edit_node_graph_count(), 0);
  EXPECT_EQ(second.edit_node_graph_count(), 0);
}

TEST(EditorNodeController, ConversionRestoresModeAndBindingsOnUndo) {
  using namespace altraw;
  DocumentSessionBackend backend;
  auto&                  doc = backend.Document();
  test::EditGroup(doc, test::CreateGroup(MixerKind::Layer));
  EditorSessionController session(&backend);
  EditorNodeController    nodes;
  nodes.set_editor_session(&session);
  nodes.selectNode("mix");
  for (int mode = 0; mode <= int(LayerMode::Difference); ++mode) {
    if (mode) ASSERT_TRUE(nodes.changeMixer("mix", "mode", QString::number(mode), {}));
    const auto before = doc.ToJson();
    const auto card   = nodes.selected_mixer();
    ASSERT_EQ(card["mode"].toInt(), mode);
    const int count = backend.edit_node_graph_count();
    ASSERT_FALSE(nodes.changeMixer("mix", "mode", QString::number(mode), {}));
    ASSERT_TRUE(nodes.changeMixer("mix", "parallel", "", {}));
    EXPECT_EQ(nodes.selected_mixer()["mode"], -1);
    EXPECT_FALSE(nodes.changeMixer("mix", "parallel", "", {}));
    ASSERT_TRUE(nodes.refreshFromSession());
    EXPECT_EQ(backend.edit_node_graph_count(), count + 1);
    ASSERT_TRUE(ApplyNodeGraphTopologyChange(doc, backend.last_topology_change(),
                                             PipelineEditApplyDirection::Inverse)
                    .empty());
    backend.PublishHistoryChange();
    EXPECT_EQ(nodes.selected_mixer(), card);
    EXPECT_EQ(doc.ToJson(), before);
  }
  ASSERT_TRUE(nodes.changeMixer("mix", "parallel", "", {}));
  ASSERT_TRUE(nodes.changeMixer("mix", "layer", "", {}));
  EXPECT_EQ(nodes.selected_mixer()["mode"], 0);
}

TEST(EditorNodeController, RemovalRequiresEveryOutputReplacement) {
  using namespace altraw;
  DocumentSessionBackend backend;
  auto&                  doc = backend.Document();
  test::EditGroup(doc, test::CreateGroup());
  test::EditGroup(doc,
                  MixerEdit::Insert(ConnectedNodeAction::Layer, test::ImageEdge("mix", "drt")));
  EditorSessionController session(&backend);
  EditorNodeController    nodes;
  nodes.set_editor_session(&session);
  nodes.selectNode("mix");
  auto outputs = nodes.selected_mixer()["outputs"].toList();
  ASSERT_EQ(outputs.size(), 2);
  for (auto& v : outputs) {
    auto row      = v.toMap();
    row["source"] = "grade.primary";
    v             = row;
  }
  const auto before = doc.ToJson();
  EXPECT_FALSE(nodes.changeMixer("mix", "remove", "", {outputs.front()}));
  EXPECT_TRUE(nodes.previewMixerChange("mix", "remove", "", {outputs.front()}).contains("error"));
  EXPECT_TRUE(nodes.previewMixerChange("mix", "remove", "", outputs).contains("detached"));
  EXPECT_EQ(backend.edit_node_graph_count(), 0);
  EXPECT_EQ(doc.ToJson(), before);
  backend.DeferGraphEdit();
  ASSERT_TRUE(nodes.changeMixer("mix", "remove", "", outputs));
  EXPECT_EQ(nodes.selected_node_id(), NodeId{"mix"});
  backend.FinishGraphEdit(true);
  EXPECT_EQ(nodes.selected_node_id(), NodeId{"grade.primary"});
  EXPECT_TRUE(doc.PrimaryGrade()->DeletionProtected());
  EXPECT_EQ(doc.Graph().FindNode("mix"), nullptr);
  for (const auto& output : outputs) {
    const auto id = output.toMap()["id"].toString();
    EXPECT_TRUE(std::any_of(nodes.snapshot().edges.begin(), nodes.snapshot().edges.end(),
                            [&](const auto& edge) {
                              return NodeIdToQString(edge.destination_node_id) == id &&
                                     edge.source_node_id == NodeId{"grade.primary"};
                            }));
  }
}

TEST(EditorNodeController, PortPreviewNamesOnlyExclusiveGradesAndRejectsStrandedMixers) {
  DocumentSessionBackend backend;
  altraw::test::AddLandscapeLayers(backend.Document());
  EditorSessionController session(&backend);
  EditorNodeController    nodes;
  nodes.set_editor_session(&session);
  nodes.selectNode("outer");
  const auto card = nodes.selected_mixer();
  EXPECT_TRUE(
      nodes.previewMixerChange("outer", "removeInput", "land", {})["error"].toString().contains(
          "inner"));
  const auto lost =
      nodes.previewMixerChange("outer", "removeInput", "sky", {})["detached"].toStringList();
  EXPECT_EQ(lost, QStringList({"Cloud detail", "Sky"}));
  EXPECT_EQ(backend.edit_node_graph_count(), 0);
  backend.SetFailCommands(true);
  EXPECT_FALSE(nodes.changeMixer("outer", "removeInput", "sky", {}));
  EXPECT_EQ(nodes.selected_mixer(), card);
  EXPECT_TRUE(nodes.last_error().contains("journal"));
  backend.SetFailCommands(false);
  ASSERT_TRUE(nodes.changeMixer("outer", "reconnect", "sky", {"Sky"}));
  EXPECT_EQ(nodes.selected_mixer()["inputs"].toList().first().toMap()["id"], "Sky");
  EXPECT_EQ(nodes.selected_mixer()["inputs"].toList().first().toMap()["port"], "sky");
  ASSERT_TRUE(nodes.changeMixer("outer", "removeInput", "direct", {}));
  EXPECT_EQ(nodes.selected_mixer()["inputs"].toList().size(), 2);
  EXPECT_FALSE(nodes.changeMixer("outer", "removeInput", "sky", {}));
  ASSERT_TRUE(nodes.changeMixer("outer", "add", "", {"grade.primary"}));
  EXPECT_EQ(nodes.selected_mixer()["inputs"].toList().size(), 3);
}

TEST(EditorNodeController, ForegroundMoveReversesExactlyOnce) {
  using namespace altraw;
  DocumentSessionBackend backend;
  auto&                  doc = backend.Document();
  test::AddLandscapeLayers(doc);
  EditorSessionController session(&backend);
  EditorNodeController    nodes;
  nodes.set_editor_session(&session);
  nodes.selectNode("Landscape");
  const auto before = doc.ToJson();
  const auto rows   = nodes.layerPresentation();
  ASSERT_TRUE(nodes.moveLayerInput("outer", "direct", "outer", "sky"));
  ASSERT_EQ(backend.edit_node_graph_count(), 1);
  const auto& ports = doc.Graph().FindNode("outer")->InputPorts();
  ASSERT_EQ(ports.size(), 3u);
  EXPECT_EQ(ports[0].id, PortId{"land"});
  EXPECT_EQ(ports[1].id, PortId{"sky"});
  EXPECT_EQ(ports[2].id, PortId{"direct"});
  EXPECT_EQ(nodes.layerPresentation()["rows"].toList()[2].toMap()["kind"], "reference");
  EXPECT_EQ(doc.ToJson()["edges"], before["edges"]);
  EXPECT_EQ(nodes.selected_node_id(), NodeId{"Landscape"});
  ASSERT_TRUE(ApplyNodeGraphTopologyChange(doc, backend.last_topology_change(),
                                           PipelineEditApplyDirection::Inverse)
                  .empty());
  backend.PublishHistoryChange();
  ASSERT_TRUE(nodes.refreshFromSession());
  EXPECT_EQ(doc.ToJson(), before);
  EXPECT_EQ(nodes.layerPresentation(), rows);
}

TEST(EditorNodeController, LayerMovesRequireCurrentSiblingPortsAndWaitForPublication) {
  DocumentSessionBackend backend;
  altraw::test::AddLandscapeLayers(backend.Document());
  EditorSessionController session(&backend);
  EditorNodeController    nodes;
  nodes.set_editor_session(&session);
  const auto before = nodes.snapshot();
  EXPECT_FALSE(nodes.moveLayerInput("inner", "lake", "inner", "ridge"));
  EXPECT_FALSE(nodes.moveLayerInput("outer", "land", "inner", "lake"));
  EXPECT_FALSE(nodes.moveLayerInput("outer", "old", "outer", "sky"));
  EXPECT_FALSE(nodes.moveLayerInput("outer", "sky", "outer", "old"));
  EXPECT_TRUE(nodes.moveLayerInput("outer", "sky", "outer", "sky"));
  EXPECT_EQ(backend.edit_node_graph_count(), 0);
  backend.DeferGraphEdit();
  ASSERT_TRUE(nodes.moveLayerInput("outer", "land", "outer", "sky"));
  EXPECT_FALSE(nodes.moveLayerInput("outer", "sky", "outer", "land"));
  EXPECT_EQ(nodes.snapshot(), before);
  backend.FinishGraphEdit(false);
  EXPECT_EQ(nodes.last_error(), "journal refused connection");
  EXPECT_EQ(nodes.snapshot(), before);
  EXPECT_EQ(backend.edit_node_graph_count(), 1);
}

TEST(EditorNodeController, AddingSkyPreservesTheDirectInput) {
  using namespace altraw;
  DocumentSessionBackend  backend;
  EditorSessionController session(&backend);
  EditorNodeController    nodes;
  nodes.set_editor_session(&session);
  ASSERT_TRUE(nodes.insertConnected("nodes.addLayer",
                                    nodes.insertionTargets("grade.primary")[0].toMap(), {}));
  const auto landscape = nodes.selected_node_id_string();
  const auto direct    = nodes.insertionTargets("grade.primary").first();
  const auto mixer     = direct.toMap()["destination"].toString();
  ASSERT_TRUE(nodes.requestConnect("grade.primary", landscape, "image"))
      << nodes.last_error().toStdString();
  EXPECT_FALSE(nodes.has_draft());
  ASSERT_TRUE(nodes.insertConnected("input", {{"source", mixer}}, {}));
  const auto sky     = nodes.selected_node_id_string();
  const auto targets = nodes.insertionTargets("grade.primary");
  EXPECT_EQ(targets.size(), 3);
  EXPECT_TRUE(targets.contains(direct));
  for (const auto& id : {landscape, sky}) {
    EXPECT_TRUE(std::any_of(targets.begin(), targets.end(), [&](const auto& target) {
      return target.toMap()["destination"] == id;
    }));
    EXPECT_EQ(nodes.insertionTargets(id).first().toMap()["destination"], mixer);
  }
  EXPECT_EQ(backend.edit_node_graph_count(), 3);
  ASSERT_TRUE(nodes.insertMaskGroupAtTop()) << nodes.last_error().toStdString();
  EXPECT_EQ(backend.last_expected_predecessor(), altraw::ui::NodeIdFromQString(mixer));
  EXPECT_EQ(nodes.insertionTargets("grade.primary"), targets);
}

TEST(EditorNodeController, SerialMovesAndBridgeDeletionStopAtTheBranchSplit) {
  using namespace altraw;
  DocumentSessionBackend backend;
  auto&                  doc = backend.Document();
  test::AddLandscapeLayers(doc);
  EditorSessionController session(&backend);
  EditorNodeController    nodes;
  nodes.set_editor_session(&session);
  const auto index = [&](const char* name) {
    for (const auto& entry : nodes.layerPresentation()["rows"].toList()) {
      const auto row = entry.toMap();
      if (row["nodeId"] == name) return row["gradeIndex"].toInt();
    }
    return -1;
  };
  const auto balance = nodes.insertionTargets("grade.primary");
  EXPECT_FALSE(nodes.removeMaskGroup("grade.primary"));
  EXPECT_FALSE(nodes.removeMaskGroup("Landscape"));
  EXPECT_EQ(backend.remove_grade_count(), 0);
  EXPECT_FALSE(nodes.moveMaskGroupToIndex("Sky", index("Ridge")));
  EXPECT_FALSE(nodes.moveMaskGroupToIndex("Sky", index("grade.primary")));
  EXPECT_EQ(backend.edit_node_graph_count(), 0);
  ASSERT_TRUE(nodes.moveMaskGroupToIndex("Sky", index("Cloud detail")))
      << nodes.last_error().toStdString();
  EXPECT_EQ(nodes.insertionTargets("Sky").first().toMap()["input"], "sky");
  EXPECT_EQ(nodes.insertionTargets("Cloud detail").first().toMap()["destination"], "Sky");
  ASSERT_TRUE(nodes.moveMaskGroupToIndex("Sky", index("Cloud detail")));
  EXPECT_EQ(nodes.insertionTargets("grade.primary").size(), balance.size());
  ASSERT_TRUE(nodes.removeMaskGroup("Cloud detail")) << nodes.last_error().toStdString();
  EXPECT_EQ(nodes.insertionTargets("Sky").first().toMap()["input"], "sky");
  EXPECT_EQ(nodes.insertionTargets("grade.primary").size(), 3);
}

TEST(EditorNodeController, EveryDeclaredInputHasOneVisibleBranchInPriorityOrder) {
  using namespace altraw;
  for (auto kind : {MixerKind::Layer, MixerKind::Parallel}) {
    auto doc = CreateDefaultPipelineDocument();
    test::EditGroup(doc, test::CreateGroup(kind));
    EditorNodeController controller;
    for (int count : {2, 3, 4, 8}) {
      while (test::MixerPorts(doc).size() < count)
        test::EditGroup(doc, {NodeId{"mix"}, AddCleanMixerInput{}});
      ASSERT_TRUE(controller.PublishDocument(doc, 1));
      const auto rows = controller.layerPresentation().value("rows").toList();
      ASSERT_EQ(rows.size(), count + 3);
      const auto ports = test::MixerPorts(doc);
      for (int j = 0; j < count; ++j) {
        const auto path = rows[j + 1].toMap().value("path").toList();
        ASSERT_EQ(path.size(), 1);
        const auto input = path.front().toMap();
        EXPECT_EQ(input.contains("up"), kind == MixerKind::Layer && j > 0);
        EXPECT_EQ(input.contains("down"), kind == MixerKind::Layer && j + 1 < count);
        const auto index = kind == MixerKind::Layer ? count - 1 - j : j;
        EXPECT_EQ(path.front().toMap().value("port").toString().toStdString(),
                  ports[index].Value());
      }
    }
  }
}

TEST(EditorNodeController, IncompleteBranchesAndWrongReferencesIdentifyTheFirstAmbiguousMixer) {
  using namespace altraw;
  auto doc = CreateDefaultPipelineDocument();
  test::AddLandscapeLayers(doc);
  EditorNodeController controller;
  ASSERT_TRUE(controller.PublishDocument(doc, 1));
  const auto& graph    = controller.snapshot();
  const auto  grades   = controller.mask_groups();
  auto        rejected = [&](auto mutate, const char* mixer) {
    auto layers = EditorNodeGraphProjection::BuildMaskGroups(doc);
    mutate(layers.rows);
    const auto view = altraw::ui::PresentLayers(graph, layers, grades);
    EXPECT_EQ(view.value("problem").toString(), QString::fromLatin1(mixer));
    EXPECT_TRUE(view.value("rows").toList().empty());
  };
  rejected([](auto& rows) { rows[6].branch_port = PortId{"ridge"}; }, "inner");
  rejected([](auto& rows) { rows[8].node_id = NodeId{"Sky"}; }, "outer");
  rejected([](auto& rows) { rows.erase(rows.begin() + 8); }, "outer");
  rejected([](auto& rows) { rows[4].parent = 99; }, "inner");
  EXPECT_EQ(controller.layerPresentation().value("rows").toList().size(), 11);
}

TEST(EditorNodeController, PortOnlyMoveRefreshesBothViews) {
  using namespace altraw;
  auto doc = CreateDefaultPipelineDocument();
  test::EditGroup(doc, test::CreateGroup(MixerKind::Layer));
  EditorNodeLayoutStore layout;
  EditorNodeController  controller;
  controller.set_layout_store(&layout);
  controller.SetLayoutIdentity(1, 2, QStringLiteral("v"));
  ASSERT_TRUE(controller.PublishDocument(doc, 7));
  const NodeId mix{"mix"};
  controller.selectNode(QStringLiteral("mix"));
  layout.SetNodePosition(mix, QPointF(83, 167));
  const auto topology = controller.topology_revision();
  const auto revision = controller.projection_revision();
  const auto edges    = controller.snapshot().edges;
  auto       ports    = test::MixerPorts(doc);
  std::swap(ports[0], ports[1]);
  int  reads = 0;
  auto check = [&] {
    ++reads;
    EXPECT_EQ(controller.snapshot().nodes.at(2).mixer_inputs, ports);
    const auto& rows = controller.mask_group_snapshot().rows;
    ASSERT_EQ(rows.size(), 5u);
    EXPECT_EQ(rows[2].node_id, doc.DefaultGradeId());
    EXPECT_EQ(rows[2].branch_port, ports[1]);
    EXPECT_EQ(rows[3].kind, EditorLayerRowKind::Reference);
    EXPECT_EQ(rows[3].branch_port, ports[0]);
    EXPECT_EQ(controller.selected_node_id(), mix);
  };
  QObject::connect(&controller, &EditorNodeController::SnapshotChanged, check);
  QObject::connect(&controller, &EditorNodeController::SelectionChanged, check);
  QObject::connect(&controller, &EditorNodeController::MaskGroupsChanged, check);
  test::EditGroup(doc, {mix, ReorderMixerInputs{ports}});
  ASSERT_TRUE(controller.PublishDocument(doc, 7));
  EXPECT_EQ(reads, 3);
  EXPECT_EQ(controller.snapshot().edges, edges);
  EXPECT_EQ(controller.topology_revision(), topology + 1);
  test::EditGroup(doc, {mix, SetLayerMode{LayerMode::Difference}});
  ASSERT_TRUE(controller.PublishDocument(doc, 7));
  EXPECT_EQ(controller.snapshot().nodes.at(2).layer_mode, LayerMode::Difference);
  EXPECT_EQ(controller.topology_revision(), topology + 1);
  EXPECT_EQ(controller.projection_revision(), revision + 2);
  EXPECT_EQ(layout.NodePosition(mix), QPointF(83, 167));
  EXPECT_EQ(reads, 5);
}

TEST(EditorNodeController, ManualMixerStartsEmptyAndPublishesOnlyWhenConnected) {
  using namespace altraw;
  DocumentSessionBackend  backend;
  EditorSessionController session(&backend);
  EditorNodeController    nodes;
  nodes.set_editor_session(&session);
  const auto original = nodes.snapshot();
  ASSERT_TRUE(nodes.addManualNode("nodes.addLayer", QPointF(140, 80)));
  const auto mixer = nodes.selected_node_id_string();
  ASSERT_EQ(nodes.selected_node_kind(), "layerMixer");
  ASSERT_EQ(nodes.ActiveEdges(), original.edges);
  EXPECT_TRUE(nodes.selected_mixer()["inputs"].toList().empty());
  EXPECT_TRUE(nodes.incomplete_draft());
  ASSERT_TRUE(nodes.requestConnect("develop", mixer));
  ASSERT_TRUE(nodes.requestConnect("grade.primary", mixer));
  ASSERT_TRUE(nodes.changeMixer(mixer, "mode", "2", {}));
  const auto rows = nodes.selected_mixer()["inputs"].toList();
  ASSERT_EQ(rows.size(), 2);
  EXPECT_EQ(rows.front().toMap()["id"], "grade.primary");
  ASSERT_TRUE(nodes.moveLayerInput(mixer, rows.front().toMap()["port"].toString(), mixer,
                                   rows.back().toMap()["port"].toString()));
  EXPECT_EQ(nodes.selected_mixer()["inputs"].toList().front().toMap()["id"], "develop");
  EXPECT_EQ(backend.edit_node_graph_count(), 0);
  ASSERT_TRUE(nodes.requestConnect(mixer, "drt")) << nodes.last_error().toStdString();
  EXPECT_FALSE(nodes.has_draft());
  EXPECT_EQ(backend.edit_node_graph_count(), 1);
  EXPECT_EQ(nodes.selected_mixer()["mode"], 2);
  ASSERT_TRUE(nodes.setMixerKind(false));
  EXPECT_NE(session.active_adjustment_panel(), "mixer");
  ASSERT_TRUE(nodes.setMixerKind(true));
  EXPECT_EQ(session.active_adjustment_panel(), "mixer");
}

TEST(EditorNodeController, WireDeletionAndNodeDeletionReleaseMixerPortsInOneEdit) {
  using namespace altraw;
  DocumentSessionBackend backend;
  auto&                  doc = backend.Document();
  test::EditGroup(doc, test::CreateGroup());
  EditorSessionController session(&backend);
  EditorNodeController    nodes;
  nodes.set_editor_session(&session);
  ASSERT_TRUE(nodes.addManualNode("nodes.addSerial", {}));
  const auto grade = nodes.selected_node_id_string();
  ASSERT_TRUE(nodes.requestConnect("develop", grade));
  ASSERT_TRUE(nodes.requestConnect(grade, "mix"));
  ASSERT_EQ(test::MixerPorts(doc).size(), 3u);
  const auto before = backend.edit_node_graph_count();
  nodes.selectNode(grade);
  ASSERT_TRUE(nodes.deleteSelectedNodes()) << nodes.last_error().toStdString();
  EXPECT_EQ(backend.edit_node_graph_count(), before + 1);
  ASSERT_EQ(test::MixerPorts(doc).size(), 2u);
  const auto wire = nodes.insertionTargets("develop").last().toMap();
  ASSERT_EQ(wire["destination"], "mix");
  ASSERT_TRUE(nodes.editWire("develop", "", "", wire));
  EXPECT_TRUE(nodes.incomplete_draft());
  EXPECT_EQ(backend.edit_node_graph_count(), before + 1);
  ASSERT_TRUE(nodes.requestConnect("develop", "mix"));
  EXPECT_FALSE(nodes.has_draft());
  EXPECT_EQ(backend.edit_node_graph_count(), before + 2);
}

TEST(EditorNodeController, OnlyACompleteNamedConnectionPublishesLayers) {
  DocumentSessionBackend backend;
  auto&                  doc = backend.Document();
  altraw::test::EditGroup(doc, altraw::test::CreateGroup());
  doc.Graph().AddNode(altraw::CreateCleanColorGradeNode(NodeId{"tip"}));
  const auto port = QString::fromStdString(std::string{altraw::test::MixerPorts(doc)[1].Value()});
  EditorSessionController session(&backend);
  EditorNodeController    controller;
  controller.set_editor_session(&session);
  const auto layers = controller.mask_group_snapshot();
  const auto before = controller.snapshot();
  QSignalSpy changed(&controller, &EditorNodeController::MaskGroupsChanged);
  EXPECT_FALSE(controller.requestConnect("grade.primary", "mix", port));
  EXPECT_FALSE(controller.has_draft());
  ASSERT_TRUE(controller.requestConnect("tip", "mix", port));
  EXPECT_TRUE(controller.incomplete_draft());
  EXPECT_TRUE(controller.unfinished_draft_node_ids().contains("mix"));
  EXPECT_FALSE(controller.requestConnect("develop", "mix", "missing"));
  EXPECT_EQ(controller.mask_group_snapshot(), layers);
  EXPECT_EQ(controller.snapshot(), before);
  ASSERT_TRUE(controller.cancelDraft());
  EXPECT_EQ(controller.ActiveEdges(), before.edges);
  EXPECT_EQ(backend.edit_node_graph_count(), 0);
  EXPECT_EQ(changed.count(), 0);
  ASSERT_TRUE(controller.requestConnect("tip", "mix", port));
  ASSERT_TRUE(controller.requestConnect("develop", "tip", "image"));
  EXPECT_EQ(backend.edit_node_graph_count(), 1);
  EXPECT_FALSE(controller.has_draft());
  EXPECT_EQ(changed.count(), 1);
  EXPECT_EQ(controller.mask_group_snapshot(), EditorNodeGraphProjection::BuildMaskGroups(doc));
  EXPECT_EQ(controller.snapshot().edges, EditorNodeGraphProjection::Build(doc, 1).edges);
  EXPECT_EQ(controller.snapshot().edges.size(), 5u);
}

TEST(EditorNodeController, DuplicateSelectsOnlyThePublishedGradeAndKeepsEveryConnection) {
  for (bool success : {false, true}) {
    DocumentSessionBackend backend;
    auto&                  doc = backend.Document();
    altraw::test::AddLandscapeLayers(doc);
    EditorSessionController session(&backend);
    EditorNodeController    controller;
    controller.set_editor_session(&session);
    controller.selectNode("Sky");
    const auto before = doc.Freeze();
    EXPECT_FALSE(controller.duplicateColorGrade("Lake"));
    EXPECT_FALSE(controller.duplicateColorGrade("outer"));
    EXPECT_EQ(backend.edit_node_graph_count(), 0);
    backend.DeferGraphEdit();
    ASSERT_TRUE(controller.duplicateColorGrade("Sky"));
    ASSERT_TRUE(controller.command_active());
    EXPECT_FALSE(controller.duplicateColorGrade("Sky"));
    EXPECT_EQ(controller.selected_node_id(), NodeId{"Sky"});
    EXPECT_EQ(doc.ToJson(), before->ToJson());
    backend.FinishGraphEdit(success);
    EXPECT_EQ(backend.edit_node_graph_count(), 1);
    EXPECT_FALSE(controller.command_active());
    EXPECT_EQ(doc.Graph().Edges(), before->Graph().Edges());
    if (!success) {
      EXPECT_EQ(controller.last_error(), "journal refused connection");
      EXPECT_EQ(doc.ToJson(), before->ToJson());
      EXPECT_EQ(controller.selected_node_id(), NodeId{"Sky"});
      continue;
    }
    const auto added = controller.selected_node_id();
    EXPECT_NE(added, NodeId{"Sky"});
    EXPECT_TRUE(doc.Graph().IsDetachedColorGrade(added));
    EXPECT_EQ(doc.Graph().NodeCount(), before->Graph().NodeCount() + 1);
    EXPECT_EQ(doc.DefaultGradeId(), before->DefaultGradeId());
  }
}

TEST(EditorNodeController, ConnectedSelectionWaitsForPublicationAndSurvivesRefusal) {
  for (bool success : {false, true}) {
    DocumentSessionBackend  backend;
    EditorSessionController session(&backend);
    EditorNodeController    controller;
    controller.set_editor_session(&session);
    auto       target = controller.insertionTargets("grade.primary").at(0).toMap();
    const auto before = controller.snapshot();
    backend.DeferGraphEdit();
    ASSERT_TRUE(controller.insertConnected("nodes.addParallel", target, {}));
    EXPECT_TRUE(controller.command_active());
    EXPECT_FALSE(controller.insertConnected("nodes.addSerial", target, {}));
    EXPECT_EQ(controller.selected_node_id(), NodeId{"grade.primary"});
    EXPECT_EQ(controller.snapshot(), before);
    backend.FinishGraphEdit(success);
    EXPECT_FALSE(controller.command_active());
    EXPECT_EQ(backend.edit_node_graph_count(), 1);
    if (!success) {
      EXPECT_EQ(controller.last_error(), "journal refused connection");
      EXPECT_EQ(controller.snapshot(), before);
      EXPECT_EQ(controller.selected_node_id(), NodeId{"grade.primary"});
      continue;
    }
    const auto added = controller.selected_node_id();
    EXPECT_NE(added, NodeId{"grade.primary"});
    ASSERT_EQ(controller.snapshot().nodes.size(), 5u);
    controller.selectSibling(-1, false);
    EXPECT_EQ(controller.selected_node_id(), NodeId{"grade.primary"});
    controller.selectSibling(1, false);
    EXPECT_EQ(controller.selected_node_id(), added);
    controller.selectNextBackboneNode();
    EXPECT_EQ(controller.selected_node_kind(), "parallelMixer");
    controller.selectPreviousBackboneNode();
    EXPECT_EQ(controller.selected_node_id(), added);
    EXPECT_FALSE(controller.insertConnected("nodes.addSerial", target, {}));
    EXPECT_EQ(backend.edit_node_graph_count(), 1);
  }
}

TEST(EditorNodeController, EdgeMenuChangesOnlyThePressedInput) {
  DocumentSessionBackend backend;
  altraw::test::EditGroup(backend.Document(), altraw::test::CreateGroup());
  EditorSessionController session(&backend);
  EditorNodeController    controller;
  controller.set_editor_session(&session);
  const auto edges = controller.insertionTargets("develop");
  ASSERT_EQ(edges.size(), 2);
  const auto second = edges[1].toMap();
  ASSERT_TRUE(controller.insertConnected("nodes.addSerial", second, {}));
  EXPECT_TRUE(controller.insertionTargets("develop").contains(edges.first()));
  EXPECT_FALSE(controller.insertionTargets("develop").contains(second));
  const auto after = controller.insertionTargets(controller.selected_node_id_string());
  ASSERT_EQ(after.size(), 1);
  EXPECT_EQ(after[0].toMap().value("destination"), second.value("destination"));
  EXPECT_EQ(after[0].toMap().value("input"), second.value("input"));
  EXPECT_FALSE(controller.insertConnected("nodes.addLayer", second, {}));
  EXPECT_EQ(backend.edit_node_graph_count(), 1);
}

TEST(EditorNodeController, QueuedDraftWaitsForPublishedHistoryOrRefusal) {
  for (const bool success : {false, true}) {
    DocumentSessionBackend  backend;
    EditorSessionController session(&backend);
    EditorNodeController    controller;
    controller.set_editor_session(&session);
    const auto before = controller.snapshot();
    const auto layers = controller.mask_group_snapshot();
    backend.DeferGraphEdit();
    ASSERT_TRUE(controller.addCleanColorGrade());
    const auto inserted = controller.selected_node_id();
    EXPECT_TRUE(controller.command_active());
    EXPECT_FALSE(controller.cancelDraft());
    EXPECT_FALSE(controller.addCleanColorGrade());
    EXPECT_EQ(controller.snapshot(), before);
    EXPECT_EQ(controller.mask_group_snapshot(), layers);
    EXPECT_TRUE(controller.has_draft());
    QObject::connect(&controller, &EditorNodeController::DraftStateChanged, [&] {
      if (success && !controller.has_draft()) {
        EXPECT_EQ(controller.snapshot().nodes.back().node_id, inserted);
        EXPECT_EQ(controller.mask_group_snapshot().groups.back().node_id, inserted);
      }
    });
    backend.FinishGraphEdit(success);
    EXPECT_FALSE(controller.command_active());
    EXPECT_EQ(backend.edit_node_graph_count(), 1);
    if (success) {
      EXPECT_FALSE(controller.has_draft());
      EXPECT_EQ(controller.snapshot().nodes.back().node_id, inserted);
      EXPECT_EQ(controller.mask_group_snapshot().groups.back().node_id, inserted);
      EXPECT_EQ(controller.selected_node_id(), inserted);
    } else {
      EXPECT_EQ(controller.last_error(), "journal refused connection");
      EXPECT_EQ(controller.snapshot(), before);
      EXPECT_EQ(controller.mask_group_snapshot(), layers);
      ASSERT_TRUE(controller.cancelDraft());
      EXPECT_EQ(controller.selected_node_id(), backend.Document().DefaultGradeId());
    }
  }
}

TEST(EditorNodeController, IdenticalCommittedProjectionDoesNotPublishOrQueueAnotherApply) {
  EditorNodeController controller;
  ASSERT_TRUE(controller.PublishDocument(CreateDefaultPipelineDocument(), 1));
  const auto queued_after_first   = controller.queued_projection_apply_count();
  const auto revision_after_first = controller.projection_revision();
  EXPECT_GE(queued_after_first, 1);
  ASSERT_TRUE(controller.PublishDocument(CreateDefaultPipelineDocument(), 1));
  EXPECT_EQ(controller.queued_projection_apply_count(), queued_after_first);
  EXPECT_EQ(controller.projection_revision(), revision_after_first);
  QCoreApplication::processEvents();
  EXPECT_EQ(controller.completed_projection_apply_count(), 0);
  EXPECT_GE(controller.skipped_stale_projection_apply_count(), 1);
}

TEST(EditorNodeController, RepeatedSessionStateChangesDoNotReadHistoryOrRepublishNodes) {
  DocumentSessionBackend backend;
  backend.SetGeneration(81);
  EditorSessionController session(&backend);
  EditorNodeController    controller;
  controller.set_editor_session(&session);
  const auto revision             = controller.projection_revision();
  const auto queued               = controller.queued_projection_apply_count();
  const auto active_version_reads = backend.active_version_read_count();

  for (int index = 0; index < 20; ++index) {
    backend.PublishStateChange();
  }

  EXPECT_EQ(backend.history_snapshot_read_count(), 0);
  EXPECT_EQ(backend.active_version_read_count(), active_version_reads);
  EXPECT_EQ(controller.projection_revision(), revision);
  EXPECT_EQ(controller.queued_projection_apply_count(), queued);
}

TEST(EditorNodeController, UnchangedHistoryProjectionDoesNotPublishOrQueueAnotherApply) {
  DocumentSessionBackend backend;
  backend.SetGeneration(82);
  EditorSessionController session(&backend);
  EditorNodeController    controller;
  controller.set_editor_session(&session);
  const auto revision = controller.projection_revision();
  const auto queued   = controller.queued_projection_apply_count();

  backend.PublishHistoryChange();

  EXPECT_EQ(backend.history_snapshot_read_count(), 0);
  EXPECT_EQ(controller.projection_revision(), revision);
  EXPECT_EQ(controller.queued_projection_apply_count(), queued);
}

TEST(EditorNodeController, ChangedHistoryProjectionPublishesExactlyOneApply) {
  DocumentSessionBackend backend;
  backend.SetGeneration(83);
  EditorSessionController session(&backend);
  EditorNodeController    controller;
  controller.set_editor_session(&session);
  const auto revision = controller.projection_revision();
  const auto queued   = controller.queued_projection_apply_count();
  ASSERT_TRUE(
      altraw::RenameColorGrade(backend.Document(), NodeId{"grade.primary"}, "Updated").empty());

  backend.PublishHistoryChange();

  EXPECT_EQ(backend.history_snapshot_read_count(), 0);
  EXPECT_EQ(controller.projection_revision(), revision + 1);
  EXPECT_EQ(controller.queued_projection_apply_count(), queued + 1);
}

TEST(EditorNodeController, QueuedProjectionApplyIgnoresStaleAdapterAfterDetach) {
  EditorNodeController controller;
  ASSERT_TRUE(controller.PublishDocument(CreateDefaultPipelineDocument(), 2));
  controller.set_graph_adapter(nullptr);
  QCoreApplication::processEvents();
  EXPECT_EQ(controller.completed_projection_apply_count(), 0);
  EXPECT_GE(controller.skipped_stale_projection_apply_count(), 1);
}

TEST(EditorNodeController, LayoutKeyActivatesBeforeSavedSelectionRestore) {
  EditorNodeLayoutStore store;
  EditorNodeController  controller;
  controller.set_layout_store(&store);
  controller.SetLayoutIdentity(1, 2, QStringLiteral("version-a"));
  ASSERT_TRUE(controller.PublishDocument(CreateDefaultPipelineDocument(), 3));
  controller.selectNode(QStringLiteral("develop"));
  store.SetNodePosition(NodeId{"grade.primary"}, QPointF(11, 22));
  EXPECT_EQ(store.selected_node_id(), NodeId{"develop"});

  controller.SetLayoutIdentity(1, 2, QStringLiteral("version-b"));
  EXPECT_EQ(store.current_key().version_id, QStringLiteral("version-b"));
  EXPECT_TRUE(store.selected_node_id().Empty());
  EXPECT_FALSE(store.hasNodePosition(QStringLiteral("grade.primary")));

  controller.SetLayoutIdentity(1, 2, QStringLiteral("version-a"));
  ASSERT_TRUE(controller.PublishDocument(CreateDefaultPipelineDocument(), 3));
  EXPECT_EQ(store.current_key().version_id, QStringLiteral("version-a"));
  EXPECT_EQ(controller.selected_node_id(), NodeId{"develop"});
  EXPECT_EQ(store.NodePosition(NodeId{"grade.primary"}), QPointF(11, 22));
}

TEST(EditorNodeController, SavedLayoutSelectionDoesNotOverrideLiveSelectionOnTheSameKey) {
  EditorNodeLayoutStore store;
  EditorNodeController  controller;
  controller.set_layout_store(&store);
  controller.SetLayoutIdentity(4, 5, QStringLiteral("v"));
  ASSERT_TRUE(controller.PublishDocument(CreateDefaultPipelineDocument(), 4));
  controller.selectNode(QStringLiteral("develop"));
  store.set_selected_node_id(NodeId{"grade.primary"});
  ASSERT_TRUE(controller.PublishDocument(CreateDefaultPipelineDocument(), 4));
  EXPECT_EQ(controller.selected_node_id(), NodeId{"develop"});
}

TEST(EditorNodeController, ImageSwitchAfterSubmitRefreshesTheCommittedProjection) {
  DocumentSessionBackend backend;
  backend.SetGeneration(37);
  EditorSessionController session(&backend);
  EditorNodeController    controller;
  controller.set_editor_session(&session);
  EXPECT_EQ(controller.image_id(), 9u);
  backend.SetImageId(50);
  EXPECT_EQ(session.image_id(), 50u);
  EXPECT_EQ(controller.image_id(), 50u);

  backend.SetImageId(9);
  ASSERT_TRUE(controller.addCleanColorGrade());
  const auto extra = controller.selected_node_id();
  ASSERT_TRUE(controller.requestConnect(QStringLiteral("develop"), NodeIdToQString(extra)));
  ASSERT_TRUE(controller.requestConnect(NodeIdToQString(extra), QStringLiteral("grade.primary")));
  ASSERT_TRUE(controller.requestConnect(QStringLiteral("grade.primary"), QStringLiteral("drt")));
  EXPECT_FALSE(controller.incomplete_draft());
  EXPECT_EQ(controller.image_id(), 9u);

  backend.SetImageId(99);
  EXPECT_EQ(session.image_id(), 99u);
  EXPECT_EQ(controller.image_id(), 99u);
  EXPECT_EQ(controller.snapshot().nodes.size(), 4u);
}

TEST(EditorNodeController, LoadingSessionClearsThePriorGraphAndInteractiveRepublishesIt) {
  DocumentSessionBackend backend;
  backend.SetGeneration(41);
  EditorSessionController session(&backend);
  EditorNodeController    controller;
  controller.set_editor_session(&session);
  ASSERT_TRUE(controller.has_snapshot());
  EXPECT_EQ(controller.snapshot().nodes.size(), 3u);

  backend.SetState(EditorSessionState::Loading);
  EXPECT_FALSE(controller.has_snapshot());
  EXPECT_TRUE(controller.snapshot().nodes.empty());
  EXPECT_EQ(backend.pipeline_document()->Graph().NodeCount(), 3u);

  backend.SetState(EditorSessionState::Switching);
  EXPECT_FALSE(controller.has_snapshot());

  backend.SetState(EditorSessionState::Interactive);
  EXPECT_TRUE(controller.has_snapshot());
  EXPECT_EQ(controller.snapshot().nodes.size(), 3u);
}

TEST(EditorNodeController, KnownDraftIssuesArePresentedAndUnknownFailuresKeepExactText) {
  class SelfConnectTranslator final : public QTranslator {
   public:
    bool    isEmpty() const override { return false; }

    QString translate(const char* context, const char* source, const char*, int) const override {
      if (QLatin1String(context) != QLatin1String("EditorNodeGraphPresentation")) {
        return {};
      }
      if (QLatin1String(source) == QLatin1String("A node cannot connect to itself")) {
        return QStringLiteral("Ein Knoten kann nicht mit sich selbst verbunden werden");
      }
      return {};
    }
  };

  EXPECT_EQ(PresentNodeGraphDraftIssue(altraw::NodeGraphDraftIssue::None,
                                       "mini-Git journal append failed"),
            QStringLiteral("mini-Git journal append failed"));
  EXPECT_EQ(PresentNodeGraphDraftIssue(altraw::NodeGraphDraftIssue::SelfConnection, {}),
            QStringLiteral("A node cannot connect to itself"));

  SelfConnectTranslator translator;
  ASSERT_TRUE(QCoreApplication::installTranslator(&translator));
  EXPECT_EQ(PresentNodeGraphDraftIssue(altraw::NodeGraphDraftIssue::SelfConnection, {}),
            QStringLiteral("Ein Knoten kann nicht mit sich selbst verbunden werden"));
  EXPECT_EQ(PresentNodeGraphDraftIssue(altraw::NodeGraphDraftIssue::None,
                                       "mini-Git journal append failed"),
            QStringLiteral("mini-Git journal append failed"));

  DocumentSessionBackend backend;
  backend.SetGeneration(42);
  EditorSessionController session(&backend);
  EditorNodeController    controller;
  controller.set_editor_session(&session);
  ASSERT_TRUE(controller.addCleanColorGrade());
  const auto extra = controller.selected_node_id_string();
  EXPECT_FALSE(controller.requestConnect(extra, extra));
  EXPECT_EQ(controller.last_error(),
            QStringLiteral("Ein Knoten kann nicht mit sich selbst verbunden werden"));
  QCoreApplication::removeTranslator(&translator);
}

TEST(EditorSessionToolPanelPage, AcceptsOnlyEmptyHistoryVersionsNodesAndLuts) {
  EditorSessionController session;
  session.set_editor_tool_panel_page(QStringLiteral("luts"));
  EXPECT_EQ(session.editor_tool_panel_page(), QStringLiteral("luts"));
  session.set_editor_tool_panel_page(QStringLiteral("history"));
  EXPECT_EQ(session.editor_tool_panel_page(), QStringLiteral("history"));
  session.set_editor_tool_panel_page(QStringLiteral("versions"));
  EXPECT_EQ(session.editor_tool_panel_page(), QStringLiteral("versions"));
  session.set_editor_tool_panel_page(QStringLiteral("nodes"));
  EXPECT_EQ(session.editor_tool_panel_page(), QStringLiteral("nodes"));
  session.set_editor_tool_panel_page(QStringLiteral("tone"));
  EXPECT_TRUE(session.editor_tool_panel_page().isEmpty());
  session.set_editor_tool_panel_page(QStringLiteral("NODES"));
  EXPECT_EQ(session.editor_tool_panel_page(), QStringLiteral("nodes"));
}

TEST(EditorNodeController, SubmitWriteStampsSelectedColorGradeInstance) {
  DocumentSessionBackend backend;
  ASSERT_TRUE(AddCleanColorGrade(backend.Document(), NodeId{"drt"}, NodeId{"grade.b"}).empty());
  EditorSessionController session(&backend);
  EditorNodeController    nodes;
  nodes.set_editor_session(&session);
  nodes.selectNode(NodeIdToQString(NodeId{"grade.b"}));
  EXPECT_EQ(backend.last_projection_node(), NodeId{"grade.b"});

  ASSERT_TRUE(session.submitWrite(QStringLiteral("exposure"), EditorScalarWrite{0.4f}, false));
  const auto pending = session.PeekPendingInput();
  ASSERT_EQ(pending.sequences.size(), 1u);
  EXPECT_EQ(pending.sequences.front().captured_target.owner_kind,
            EditorParameterOwnerKind::ColorGrade);
  EXPECT_EQ(pending.sequences.front().captured_target.node_id, NodeId{"grade.b"});
  const auto* extra = dynamic_cast<altraw::ColorGradeNodeModel*>(
      backend.Document().Graph().FindNode(NodeId{"grade.b"}));
  ASSERT_NE(extra, nullptr);
  const auto* instance = extra->FindAdjustmentIdByType(altraw::type_ids::Exposure());
  ASSERT_NE(instance, nullptr);
  EXPECT_EQ(pending.sequences.front().captured_target.adjustment_instance_id, *instance);
  EXPECT_NE(pending.sequences.front().captured_target.adjustment_instance_id,
            altraw::AdjustmentInstanceId{"grade.primary.exposure"});
}

TEST(EditorNodeController, LookPanelClarityWriteQueuesDrtTargetWhileColorGradeSelected) {
  DocumentSessionBackend  backend;
  EditorSessionController session(&backend);
  EditorNodeController    nodes;
  nodes.set_editor_session(&session);
  nodes.selectNode(QStringLiteral("grade.primary"));
  session.set_active_adjustment_panel(QStringLiteral("look"));
  EXPECT_EQ(nodes.selected_node_id(), NodeId{"grade.primary"});

  ASSERT_TRUE(session.submitWrite(QStringLiteral("clarity"), EditorScalarWrite{18.0f}, false));
  const auto pending = session.PeekPendingInput();
  ASSERT_EQ(pending.sequences.size(), 1u);
  EXPECT_EQ(pending.sequences.front().captured_target.owner_kind,
            EditorParameterOwnerKind::DrtPost);
  EXPECT_EQ(pending.sequences.front().captured_target.node_id, NodeId{"drt"});
  const auto* drt = backend.Document().Drt();
  ASSERT_NE(drt, nullptr);
  const auto* instance = drt->FindAdjustmentIdByType(altraw::type_ids::Clarity());
  ASSERT_NE(instance, nullptr);
  EXPECT_EQ(pending.sequences.front().captured_target.adjustment_instance_id, *instance);
  EXPECT_EQ(backend.enqueue_count(), 1);
}

TEST(EditorNodeController, GeometryWriteTargetsTheDocumentWhenColorGradeIsSelected) {
  DocumentSessionBackend  backend;
  EditorSessionController session(&backend);
  EditorNodeController    nodes;
  nodes.set_editor_session(&session);
  ASSERT_EQ(nodes.selected_node_id(), NodeId{"grade.primary"});
  ASSERT_TRUE(session.submitWrite(QStringLiteral("exposure"), EditorScalarWrite{0.1f}, true));
  // Geometry belongs to the document, so a Geometry panel write still reaches it while a
  // Color Grade is selected.
  EXPECT_TRUE(session.submitWrite(QStringLiteral("crop_rotate"), ImageGeometryUpdate{}, false));
  EXPECT_EQ(nodes.selected_node_id(), NodeId{"grade.primary"});
  const auto  pending  = session.PeekPendingInput();
  const auto* exposure = altraw::FindPendingField(pending, "exposure");
  ASSERT_NE(exposure, nullptr);
  EXPECT_EQ(exposure->target.owner_kind, EditorParameterOwnerKind::ColorGrade);
  const auto* geometry = altraw::FindPendingField(pending, "crop_rotate");
  ASSERT_NE(geometry, nullptr);
  EXPECT_EQ(geometry->target.owner_kind, EditorParameterOwnerKind::Document);
  EXPECT_TRUE(geometry->target.node_id.Empty());
}

TEST(EditorNodeController, SelectingAndMovingNodesDoesNotEditOrRender) {
  using namespace altraw;
  DocumentSessionBackend backend;
  auto&                  doc = backend.Document();
  test::EditGroup(doc, test::CreateGroup(MixerKind::Layer));
  for (int i = 2; i < 8; ++i) test::EditGroup(doc, {NodeId{"mix"}, AddCleanMixerInput{}});
  ASSERT_EQ(test::MixerPorts(doc).size(), 8u);
  EditorSessionController session(&backend);
  EditorNodeLayoutStore   layout;
  EditorNodeController    nodes;
  nodes.set_layout_store(&layout);
  nodes.set_editor_session(&session);
  const auto& grades = nodes.mask_group_snapshot().groups;
  ASSERT_EQ(grades.size(), 7u);  // One input uses Develop directly.
  const auto revision  = backend.history_revision();
  const auto topology  = nodes.topology_revision();
  const auto applies   = nodes.completed_projection_apply_count();
  const auto original  = doc.ToJson();
  const auto unchanged = [&] {
    EXPECT_EQ(backend.history_revision(), revision);
    EXPECT_EQ(backend.view_change_count(), 0);
    EXPECT_EQ(backend.edit_node_graph_count(), 0);
    EXPECT_EQ(backend.enqueue_count(), 0);
    EXPECT_EQ(backend.boundary_count(), 0);
    EXPECT_EQ(nodes.topology_revision(), topology);
    EXPECT_EQ(nodes.completed_projection_apply_count(), applies);
    EXPECT_EQ(doc.ToJson(), original);
  };
  const auto selection = nodes.selected_node_id();
  for (int i = 0; i < 100; ++i) {
    layout.setNodePosition("mix", 20 + i, 100 - i);
    ASSERT_EQ(layout.nodePosition("mix"), QPointF(20 + i, 100 - i));
  }
  EXPECT_EQ(nodes.selected_node_id(), selection);
  unchanged();
  QSignalSpy selections(&nodes, &EditorNodeController::SelectionChanged);
  int        index = grades.front().node_id == selection ? 1 : 0;
  for (int i = 0; i < 100; ++i) {
    const auto id = grades[index++ % grades.size()].node_id;
    nodes.selectNode(NodeIdToQString(id));
    ASSERT_EQ(nodes.selected_node_id(), id);
    ASSERT_EQ(backend.last_projection_node(), id);
  }
  EXPECT_EQ(selections.count(), 100);
  unchanged();
}

TEST(EditorNodeController, EmptySelectionDoesNotQueueBoundaryOrRender) {
  DocumentSessionBackend backend;
  ASSERT_TRUE(AddCleanColorGrade(backend.Document(), NodeId{"drt"}, NodeId{"grade.b"}).empty());
  EditorSessionController session(&backend);
  EditorNodeController    nodes;
  nodes.set_editor_session(&session);
  const int  views_before      = backend.view_change_count();
  const int  boundaries_before = backend.boundary_count();
  const int  enqueue_before    = backend.enqueue_count();
  const auto revision_before   = backend.history_revision();
  nodes.selectNode(NodeIdToQString(NodeId{"grade.b"}));
  EXPECT_EQ(backend.boundary_count(), boundaries_before);
  EXPECT_EQ(backend.enqueue_count(), enqueue_before);
  EXPECT_EQ(backend.view_change_count(), views_before);
  EXPECT_EQ(backend.history_revision(), revision_before);
  EXPECT_EQ(backend.last_projection_node(), NodeId{"grade.b"});
  EXPECT_TRUE(session.PeekPendingInput().sequences.empty());
}

TEST(EditorNodeController, NodeSwitchSealsOpenSequenceAndLaterWriteTargetsNewGrade) {
  DocumentSessionBackend backend;
  ASSERT_TRUE(AddCleanColorGrade(backend.Document(), NodeId{"drt"}, NodeId{"grade.b"}).empty());
  EditorSessionController session(&backend);
  EditorNodeController    nodes;
  nodes.set_editor_session(&session);
  ASSERT_EQ(nodes.selected_node_id(), NodeId{"grade.primary"});
  ASSERT_TRUE(session.submitWrite(QStringLiteral("exposure"), EditorScalarWrite{0.1f}, false));
  nodes.selectNode(NodeIdToQString(NodeId{"grade.b"}));
  EXPECT_EQ(backend.last_boundary(), EditorPendingInputBoundaryKind::NodeSwitch);
  ASSERT_TRUE(session.submitWrite(QStringLiteral("exposure"), EditorScalarWrite{0.2f}, false));

  const auto pending = session.PeekPendingInput();
  ASSERT_EQ(pending.sequences.size(), 2u);
  EXPECT_EQ(pending.sequences[0].seal, EditorPendingInputBoundaryKind::NodeSwitch);
  EXPECT_EQ(pending.sequences[0].captured_target.node_id, NodeId{"grade.primary"});
  EXPECT_EQ(pending.sequences[1].captured_target.node_id, NodeId{"grade.b"});
}

TEST(EditorNodeController, PanelNavigationSelectsOwnersAndReturnsToLastGradeWithoutRendering) {
  DocumentSessionBackend backend;
  ASSERT_TRUE(AddCleanColorGrade(backend.Document(), NodeId{"drt"}, NodeId{"grade.b"}).empty());
  EditorSessionController session(&backend);
  EditorNodeController    nodes;
  nodes.set_editor_session(&session);
  nodes.selectNode(QStringLiteral("grade.b"));
  const int views_before = backend.view_change_count();
  // "post" writes the document DRT from any Grade selection, so it keeps the last Grade.
  for (const auto& panel : {"display", "raw", "tone", "look", "lut", "post", "detail"}) {
    session.set_active_adjustment_panel(QString::fromLatin1(panel));
    const NodeId expected{std::string(panel) == "display" ? "drt"
                          : std::string(panel) == "raw"   ? "develop"
                                                          : "grade.b"};
    EXPECT_EQ(nodes.selected_node_id(), expected);
    EXPECT_EQ(backend.last_projection_node(), expected);
    EXPECT_EQ(session.active_adjustment_panel(), QString::fromLatin1(panel));
    // The LUT browser target on Develop and DRT panels: the Grade the LUT panel returns to.
    EXPECT_EQ(session.lut_panel_node_id(), NodeId{"grade.b"});
  }
  EXPECT_EQ(backend.view_change_count(), views_before);
  EXPECT_EQ(backend.enqueue_count(), 0);
  EXPECT_EQ(backend.boundary_count(), 0);
  ASSERT_TRUE(session.submitWrite(QStringLiteral("exposure"), EditorScalarWrite{0.4f}, false));
  EXPECT_EQ(session.PeekPendingInput().sequences.front().captured_target.node_id,
            NodeId{"grade.b"});
}

TEST(EditorNodeController, PanelNavigationWithoutPreviousGradeSelectsFirstGrade) {
  auto document = CreateDefaultPipelineDocument();
  ASSERT_TRUE(AddCleanColorGrade(document, NodeId{"grade.primary"}, NodeId{"grade.first"}).empty());
  EditorNodeController nodes;
  ASSERT_TRUE(nodes.PublishDocument(document, 1));
  nodes.selectNode(QStringLiteral("drt"));
  ASSERT_TRUE(nodes.PublishDocument(document, 2));
  ASSERT_EQ(nodes.selected_node_id(), NodeId{"drt"});
  nodes.SelectNodeForAdjustmentPanel(QStringLiteral("look"));
  EXPECT_EQ(nodes.selected_node_id(), NodeId{"grade.first"});
}

TEST(EditorNodeController, DeletedRememberedGradeReturnsToFirstExistingGrade) {
  DocumentSessionBackend backend;
  ASSERT_TRUE(AddCleanColorGrade(backend.Document(), NodeId{"drt"}, NodeId{"grade.b"}).empty());
  EditorSessionController session(&backend);
  EditorNodeController    nodes;
  nodes.set_editor_session(&session);
  nodes.selectNode(QStringLiteral("grade.b"));
  session.set_active_adjustment_panel(QStringLiteral("display"));
  backend.Document() = CreateDefaultPipelineDocument();
  backend.PublishHistoryChange();
  session.set_active_adjustment_panel(QStringLiteral("tone"));
  EXPECT_EQ(nodes.selected_node_id(), NodeId{"grade.primary"});
}

TEST(EditorNodeController, GeometryExitSubmitsWhileDevelopSelectedBeforeReturningToGrade) {
  DocumentSessionBackend backend;
  ASSERT_TRUE(AddCleanColorGrade(backend.Document(), NodeId{"drt"}, NodeId{"grade.b"}).empty());
  EditorSessionController session(&backend);
  EditorNodeController    nodes;
  nodes.set_editor_session(&session);
  nodes.selectNode(QStringLiteral("grade.b"));
  const int views_before = backend.view_change_count();
  session.set_active_adjustment_panel(QStringLiteral("geometry"));
  ASSERT_EQ(nodes.selected_node_id(), NodeId{"develop"});
  EXPECT_EQ(session.active_adjustment_panel(), QStringLiteral("geometry"));
  EXPECT_EQ(backend.view_change_count(), views_before + 1);
  bool submitted = false;
  QObject::connect(&session, &EditorSessionController::DesktopUiChanged, &session, [&] {
    if (session.active_adjustment_panel() == QStringLiteral("tone")) {
      EXPECT_EQ(nodes.selected_node_id(), NodeId{"develop"});
      submitted = session.submitWrite(QStringLiteral("crop_rotate"), ImageGeometryUpdate{}, true);
    }
  });
  session.set_active_adjustment_panel(QStringLiteral("tone"));
  EXPECT_TRUE(submitted);
  EXPECT_EQ(nodes.selected_node_id(), NodeId{"grade.b"});
  EXPECT_EQ(backend.view_change_count(), views_before + 2);
  session.set_active_adjustment_panel(QStringLiteral("look"));
  EXPECT_EQ(backend.view_change_count(), views_before + 2);
}

TEST(EditorNodeController, LeavingDevelopGeometryDoesNotRequestViewChange) {
  DocumentSessionBackend  backend;
  EditorSessionController session(&backend);
  EditorNodeController    nodes;
  nodes.set_editor_session(&session);
  nodes.selectNode(NodeIdToQString(NodeId{"develop"}));
  session.set_active_adjustment_panel(QStringLiteral("geometry"));
  const int views_after_geometry = backend.view_change_count();
  EXPECT_GT(views_after_geometry, 0);
  nodes.selectNode(NodeIdToQString(NodeId{"grade.primary"}));
  EXPECT_EQ(session.active_adjustment_panel(), QStringLiteral("tone"));
  EXPECT_EQ(backend.view_change_count(), views_after_geometry);
}

TEST(EditorNodeController, MaskGroupsPublishDownstreamFirstWithEmptyDrawers) {
  DocumentSessionBackend backend;
  backend.SetGeneration(40);
  ASSERT_TRUE(
      altraw::AddCleanColorGrade(backend.Document(), NodeId{"grade.primary"}, NodeId{"grade.top"})
          .empty());
  EditorSessionController session(&backend);
  EditorNodeController    controller;
  controller.set_editor_session(&session);

  const auto groups = controller.mask_groups();
  ASSERT_EQ(groups.size(), 2);
  const auto first  = groups[0].toMap();
  const auto second = groups[1].toMap();
  EXPECT_EQ(first.value(QStringLiteral("nodeId")).toString(), QStringLiteral("grade.primary"));
  EXPECT_EQ(first.value(QStringLiteral("displayName")).toString(), QStringLiteral("Color Grade 1"));
  EXPECT_TRUE(first.value(QStringLiteral("masks")).toList().empty());
  EXPECT_EQ(second.value(QStringLiteral("nodeId")).toString(), QStringLiteral("grade.top"));
  EXPECT_EQ(second.value(QStringLiteral("displayName")).toString(),
            QStringLiteral("Color Grade 2"));
  EXPECT_TRUE(controller.has_mask_group_snapshot());
  ASSERT_EQ(controller.mask_group_snapshot().groups.size(), 2u);
  EXPECT_EQ(controller.mask_group_snapshot().groups[0].node_id, NodeId{"grade.primary"});
}

TEST(EditorNodeController, InsertMaskGroupAtTopSubmitsOneCommandAndSelectsTheNewGroup) {
  DocumentSessionBackend backend;
  backend.SetGeneration(41);
  EditorSessionController session(&backend);
  EditorNodeController    controller;
  controller.set_editor_session(&session);
  controller.selectNode(QStringLiteral("grade.primary"));

  ASSERT_TRUE(controller.insertMaskGroupAtTop());
  EXPECT_EQ(backend.insert_grade_top_count(), 1);
  EXPECT_EQ(backend.last_expected_predecessor(), NodeId{"grade.primary"});
  const auto new_id = backend.last_insert_new_id();
  EXPECT_NE(backend.Document().Graph().FindNode(new_id), nullptr);
  EXPECT_EQ(
      backend.Document().Graph().ImageBackboneNodeIds(),
      (std::vector<NodeId>{NodeId{"develop"}, NodeId{"grade.primary"}, new_id, NodeId{"drt"}}));
  EXPECT_EQ(controller.selected_node_id(), new_id);
  ASSERT_EQ(controller.mask_group_snapshot().groups.size(), 2u);
  EXPECT_EQ(controller.mask_group_snapshot().groups[0].node_id, new_id);
  EXPECT_EQ(controller.mask_group_snapshot().groups[0].display_name, "Color Grade 2");
  EXPECT_TRUE(controller.last_error().isEmpty());
}

TEST(EditorNodeController, QueuedInsertMaskGroupSelectsTheNewGroupWhenItsCommitArrives) {
  DocumentSessionBackend backend;
  backend.SetGeneration(49);
  backend.SetDeferInserts(true);
  EditorSessionController session(&backend);
  EditorNodeController    controller;
  controller.set_editor_session(&session);
  controller.selectNode(QStringLiteral("grade.primary"));

  ASSERT_TRUE(controller.insertMaskGroupAtTop());
  const auto new_id = backend.last_insert_new_id();
  EXPECT_EQ(controller.last_inserted_mask_group_id(),
            QString::fromUtf8(new_id.Value().data(), static_cast<int>(new_id.Value().size())));
  // The commit has not arrived: the locked grade stays selected, no error.
  EXPECT_EQ(controller.selected_node_id(), NodeId{"grade.primary"});
  EXPECT_TRUE(controller.last_error().isEmpty());

  backend.CommitDeferredInsert();
  EXPECT_EQ(controller.selected_node_id(), new_id);
  EXPECT_FALSE(controller.selected_node_deletion_protected());

  // Later history refreshes keep the user's own selection.
  controller.selectNode(QStringLiteral("grade.primary"));
  backend.PublishHistoryChange();
  EXPECT_EQ(controller.selected_node_id(), NodeId{"grade.primary"});
}

TEST(EditorNodeController, SelectedNodeDeletionProtectedTracksTheLockedDefaultGrade) {
  DocumentSessionBackend backend;
  backend.SetGeneration(47);
  EditorSessionController session(&backend);
  EditorNodeController    controller;
  controller.set_editor_session(&session);

  // The default Color Grade carries application defaults and starts locked.
  controller.selectNode(QStringLiteral("grade.primary"));
  EXPECT_TRUE(controller.selected_node_deletion_protected());
  EXPECT_TRUE(controller.property("selectedNodeDeletionProtected").toBool());

  // A user-inserted layer is not locked; the prompt must not apply to it.
  ASSERT_TRUE(controller.insertMaskGroupAtTop());
  EXPECT_NE(controller.selected_node_id(), NodeId{"grade.primary"});
  EXPECT_FALSE(controller.selected_node_deletion_protected());

  // Endpoints are never reported as locked Color Grades.
  controller.selectDevelop();
  EXPECT_FALSE(controller.selected_node_deletion_protected());
  controller.selectDrt();
  EXPECT_FALSE(controller.selected_node_deletion_protected());
}

TEST(EditorNodeController, SelectedNodeDeletionProtectedIsFalseForAnUnlockedDefaultGrade) {
  DocumentSessionBackend backend;
  backend.SetGeneration(48);
  backend.Document().PrimaryGrade()->SetDeletionProtected(false);
  EditorSessionController session(&backend);
  EditorNodeController    controller;
  controller.set_editor_session(&session);
  controller.selectNode(QStringLiteral("grade.primary"));

  EXPECT_EQ(controller.selected_node_kind(), QStringLiteral("colorGrade"));
  EXPECT_FALSE(controller.selected_node_deletion_protected());
}

TEST(EditorNodeController, RemoveMaskGroupBridgesAndSelectsTheSuccessor) {
  DocumentSessionBackend backend;
  backend.SetGeneration(42);
  backend.Document().PrimaryGrade()->SetDeletionProtected(false);
  EditorSessionController session(&backend);
  EditorNodeController    controller;
  controller.set_editor_session(&session);
  controller.selectNode(QStringLiteral("grade.primary"));

  ASSERT_TRUE(controller.removeMaskGroup(QStringLiteral("grade.primary")));
  EXPECT_EQ(backend.remove_grade_count(), 1);
  EXPECT_EQ(backend.last_removed_node_id(), NodeId{"grade.primary"});
  EXPECT_EQ(backend.Document().Graph().ImageBackboneNodeIds(),
            (std::vector<NodeId>{NodeId{"develop"}, NodeId{"drt"}}));
  EXPECT_EQ(controller.selected_node_id(), NodeId{"drt"});
  EXPECT_TRUE(controller.mask_group_snapshot().groups.empty());
}

TEST(EditorNodeController, MaskGroupCommandsRejectDraftEndpointsAndFailures) {
  DocumentSessionBackend backend;
  backend.SetGeneration(43);
  EditorSessionController session(&backend);
  EditorNodeController    controller;
  controller.set_editor_session(&session);

  // Draft boundary: structural commands and the panel stay disabled.
  const auto extra = AddAndStartWiringAfterDevelop(controller);
  EXPECT_FALSE(controller.can_edit_mask_group_structure());
  EXPECT_FALSE(controller.insertMaskGroupAtTop());
  EXPECT_FALSE(controller.removeMaskGroup(QStringLiteral("grade.primary")));
  EXPECT_EQ(backend.insert_grade_top_count(), 0);
  EXPECT_EQ(backend.remove_grade_count(), 0);

  // The original path remains connected. Only the new branch needs an output.
  const auto unfinished = controller.unfinished_draft_node_ids();
  ASSERT_EQ(unfinished, QStringList{NodeIdToQString(extra)});
  ASSERT_TRUE(controller.locateNodeInGraph(unfinished[0]));
  EXPECT_EQ(session.editor_tool_panel_page(), QStringLiteral("nodes"));
  EXPECT_EQ(controller.selected_node_id_string(), unfinished[0]);

  // Completing the path re-enables structural commands. The grade.primary to
  // drt edge is retained from the committed document, so this connect already
  // submits and discards the draft.
  ASSERT_TRUE(controller.requestConnect(NodeIdToQString(extra), QStringLiteral("grade.primary")));
  EXPECT_EQ(backend.edit_node_graph_count(), 2);
  EXPECT_TRUE(controller.can_edit_mask_group_structure());

  // Endpoints and unknown ids are rejected before submission.
  EXPECT_FALSE(controller.removeMaskGroup(QStringLiteral("develop")));
  EXPECT_FALSE(controller.removeMaskGroup(QStringLiteral("drt")));
  EXPECT_FALSE(controller.removeMaskGroup(QStringLiteral("grade.missing")));
  EXPECT_EQ(backend.remove_grade_count(), 0);

  // A backend failure surfaces the error and leaves the document unchanged.
  backend.SetFailCommands(true);
  const auto hash_before = backend.Document().ToJson().dump();
  EXPECT_FALSE(controller.insertMaskGroupAtTop());
  EXPECT_EQ(controller.last_error(), QStringLiteral("mini-Git journal append failed"));
  EXPECT_EQ(backend.Document().ToJson().dump(), hash_before);
  EXPECT_EQ(backend.insert_grade_top_count(), 1);
}

TEST(EditorNodeController, PanelSwitchKeepsTheIncompleteDraftAndCommittedGroups) {
  DocumentSessionBackend backend;
  backend.SetGeneration(46);
  EditorSessionController session(&backend);
  EditorNodeController    controller;
  controller.set_editor_session(&session);
  ASSERT_TRUE(controller.addCleanColorGrade());
  const auto extra            = controller.selected_node_id();
  const auto committed_groups = controller.mask_groups();
  ASSERT_EQ(committed_groups.size(), 2);
  ASSERT_TRUE(controller.requestConnect(QStringLiteral("develop"), NodeIdToQString(extra)));
  EXPECT_TRUE(controller.incomplete_draft());

  // Switching away and back does not discard the draft and does not republish
  // Mask Groups from the incomplete draft.
  session.set_editor_tool_panel_page(QStringLiteral("history"));
  session.set_editor_tool_panel_page(QStringLiteral("nodes"));
  EXPECT_TRUE(controller.incomplete_draft());
  EXPECT_EQ(controller.unfinished_draft_node_ids(), QStringList{NodeIdToQString(extra)});
  EXPECT_EQ(controller.mask_groups(), committed_groups);
  EXPECT_EQ(backend.edit_node_graph_count(), 1);
}

TEST(EditorNodeController, MoveMaskGroupToIndexMovesAcrossMultiplePositionsAndKeepsSelection) {
  DocumentSessionBackend backend;
  backend.SetGeneration(50);
  // Backbone: develop -> grade.primary -> grade.a -> grade.b -> drt; the Mask
  // Groups view lists them downstream-first as [grade.b, grade.a, grade.primary].
  ASSERT_TRUE(
      altraw::AddCleanColorGrade(backend.Document(), NodeId{"drt"}, NodeId{"grade.a"}).empty());
  ASSERT_TRUE(
      altraw::AddCleanColorGrade(backend.Document(), NodeId{"drt"}, NodeId{"grade.b"}).empty());
  EditorSessionController session(&backend);
  EditorNodeController    controller;
  controller.set_editor_session(&session);
  controller.selectNode(QStringLiteral("grade.b"));

  // Drag the top row to the bottom slot in one drop: the shortcut becomes one
  // Nodes-page topology delta and one owner command.
  ASSERT_TRUE(controller.moveMaskGroupToIndex(QStringLiteral("grade.b"), 2));
  EXPECT_EQ(backend.edit_node_graph_count(), 1);
  const auto& change = backend.last_topology_change();
  EXPECT_TRUE(change.inserted_nodes.empty());
  EXPECT_TRUE(change.removed_nodes.empty());
  EXPECT_EQ(change.disconnected_edges.size(), 3u);
  EXPECT_EQ(change.connected_edges.size(), 3u);
  EXPECT_EQ(backend.Document().Graph().ImageBackboneNodeIds(),
            (std::vector<NodeId>{NodeId{"develop"}, NodeId{"grade.b"}, NodeId{"grade.primary"},
                                 NodeId{"grade.a"}, NodeId{"drt"}}));
  EXPECT_EQ(controller.selected_node_id(), NodeId{"grade.b"});
  ASSERT_EQ(controller.mask_group_snapshot().groups.size(), 3u);
  EXPECT_EQ(controller.mask_group_snapshot().groups[0].node_id, NodeId{"grade.a"});
  EXPECT_EQ(controller.mask_group_snapshot().groups[1].node_id, NodeId{"grade.primary"});
  EXPECT_EQ(controller.mask_group_snapshot().groups[2].node_id, NodeId{"grade.b"});

  // And back to the top in one drop: the neighbors bracket the move between
  // grade.a and DRT.
  ASSERT_TRUE(controller.moveMaskGroupToIndex(QStringLiteral("grade.b"), 0));
  EXPECT_EQ(backend.edit_node_graph_count(), 2);
  EXPECT_EQ(backend.Document().Graph().ImageBackboneNodeIds(),
            (std::vector<NodeId>{NodeId{"develop"}, NodeId{"grade.primary"}, NodeId{"grade.a"},
                                 NodeId{"grade.b"}, NodeId{"drt"}}));
  const auto rows = controller.mask_groups();
  ASSERT_EQ(rows.size(), 3);
  EXPECT_EQ(rows[0].toMap().value(QStringLiteral("nodeId")).toString(), QStringLiteral("grade.b"));
  EXPECT_EQ(controller.selected_node_id(), NodeId{"grade.b"});
  EXPECT_TRUE(controller.last_error().isEmpty());
}

TEST(EditorNodeController, MoveMaskGroupToIndexClampsOutOfRangeIndices) {
  DocumentSessionBackend backend;
  backend.SetGeneration(51);
  // Backbone: develop -> grade.top -> grade.primary -> drt.
  ASSERT_TRUE(
      altraw::AddCleanColorGrade(backend.Document(), NodeId{"grade.primary"}, NodeId{"grade.top"})
          .empty());
  EditorSessionController session(&backend);
  EditorNodeController    controller;
  controller.set_editor_session(&session);

  // A drop past the top clamps to index 0 (nearest DRT); a drop past the
  // bottom clamps to the last slot (nearest Develop).
  ASSERT_TRUE(controller.moveMaskGroupToIndex(QStringLiteral("grade.top"), -4));
  EXPECT_EQ(backend.Document().Graph().ImageBackboneNodeIds(),
            (std::vector<NodeId>{NodeId{"develop"}, NodeId{"grade.primary"}, NodeId{"grade.top"},
                                 NodeId{"drt"}}));

  ASSERT_TRUE(controller.moveMaskGroupToIndex(QStringLiteral("grade.top"), 99));
  EXPECT_EQ(backend.Document().Graph().ImageBackboneNodeIds(),
            (std::vector<NodeId>{NodeId{"develop"}, NodeId{"grade.top"}, NodeId{"grade.primary"},
                                 NodeId{"drt"}}));
  EXPECT_EQ(backend.edit_node_graph_count(), 2);
}

TEST(EditorNodeController, MoveMaskGroupToIndexSameSlotIsAnAcceptedNoOp) {
  DocumentSessionBackend backend;
  backend.SetGeneration(52);
  // Backbone: develop -> grade.top -> grade.primary -> drt.
  ASSERT_TRUE(
      altraw::AddCleanColorGrade(backend.Document(), NodeId{"grade.primary"}, NodeId{"grade.top"})
          .empty());
  EditorSessionController session(&backend);
  EditorNodeController    controller;
  controller.set_editor_session(&session);
  const auto hash_before = backend.Document().ToJson().dump();

  // Dropping back onto the current slot submits nothing: no command, no
  // history revision, no render request.
  EXPECT_TRUE(controller.moveMaskGroupToIndex(QStringLiteral("grade.primary"), 0));
  EXPECT_TRUE(controller.moveMaskGroupToIndex(QStringLiteral("grade.top"), 1));
  EXPECT_EQ(backend.edit_node_graph_count(), 0);
  EXPECT_EQ(backend.Document().ToJson().dump(), hash_before);
  EXPECT_TRUE(controller.last_error().isEmpty());

  // A single-group backbone accepts any target — every index clamps onto the
  // only slot and stays a no-op.
  DocumentSessionBackend single;
  single.SetGeneration(53);
  EditorSessionController single_session(&single);
  EditorNodeController    single_controller;
  single_controller.set_editor_session(&single_session);
  EXPECT_TRUE(single_controller.moveMaskGroupToIndex(QStringLiteral("grade.primary"), 7));
  EXPECT_EQ(single.edit_node_graph_count(), 0);
}

TEST(EditorNodeController, MoveMaskGroupToIndexRejectsEndpointsUnknownDraftAndFailure) {
  DocumentSessionBackend backend;
  backend.SetGeneration(54);
  // Backbone: develop -> grade.top -> grade.primary -> drt.
  ASSERT_TRUE(
      altraw::AddCleanColorGrade(backend.Document(), NodeId{"grade.primary"}, NodeId{"grade.top"})
          .empty());
  EditorSessionController session(&backend);
  EditorNodeController    controller;
  controller.set_editor_session(&session);
  const auto backbone_before = backend.Document().Graph().ImageBackboneNodeIds();

  // Endpoints and unknown ids are rejected before submission.
  EXPECT_FALSE(controller.moveMaskGroupToIndex(QStringLiteral("develop"), 0));
  EXPECT_EQ(controller.last_error(), QStringLiteral("Only a Color Grade Mask Group can be moved"));
  EXPECT_FALSE(controller.moveMaskGroupToIndex(QStringLiteral("drt"), 1));
  EXPECT_FALSE(controller.moveMaskGroupToIndex(QStringLiteral("grade.missing"), 0));
  EXPECT_EQ(backend.edit_node_graph_count(), 0);

  // A detached group stays outside the reorder.
  ASSERT_TRUE(controller.addCleanColorGrade());
  const auto extra = controller.selected_node_id();
  EXPECT_EQ(backend.edit_node_graph_count(), 1);
  EXPECT_FALSE(controller.moveMaskGroupToIndex(NodeIdToQString(extra), 0));
  EXPECT_EQ(controller.last_error(),
            QStringLiteral("Connect the Mask Group in Nodes before moving it"));
  EXPECT_EQ(backend.edit_node_graph_count(), 1);

  // An uncommitted node-graph draft blocks reordering.
  ASSERT_TRUE(controller.requestConnect(QStringLiteral("develop"), NodeIdToQString(extra)));
  EXPECT_TRUE(controller.incomplete_draft());
  EXPECT_FALSE(controller.moveMaskGroupToIndex(QStringLiteral("grade.top"), 0));
  EXPECT_EQ(controller.last_error(),
            QStringLiteral("Finish the node graph before changing Mask Groups"));
  EXPECT_EQ(backend.edit_node_graph_count(), 1);

  // Completing the draft re-enables reordering.
  ASSERT_TRUE(controller.requestConnect(NodeIdToQString(extra), QStringLiteral("grade.top")));
  EXPECT_EQ(backend.edit_node_graph_count(), 2);
  EXPECT_TRUE(controller.can_edit_mask_group_structure());
  ASSERT_EQ(backend.Document().Graph().ImageBackboneNodeIds().size(), backbone_before.size() + 1);

  // A backend failure surfaces the error and leaves the document unchanged.
  backend.SetFailCommands(true);
  const auto hash_before = backend.Document().ToJson().dump();
  EXPECT_FALSE(controller.moveMaskGroupToIndex(QStringLiteral("grade.top"), 0));
  EXPECT_EQ(controller.last_error(), QStringLiteral("mini-Git journal append failed"));
  EXPECT_EQ(backend.Document().ToJson().dump(), hash_before);
  EXPECT_EQ(backend.edit_node_graph_count(), 3);
}

TEST(EditorNodeController, PlainNodeSelectionReplacesTheCurrentSelection) {
  EditorNodeController controller;
  ASSERT_TRUE(controller.PublishDocument(CreateDefaultPipelineDocument(), 1));
  ASSERT_EQ(controller.selected_node_ids(), QStringList{QStringLiteral("grade.primary")});

  controller.toggleNodeSelection(QStringLiteral("develop"));
  ASSERT_EQ(controller.selected_node_ids(),
            (QStringList{QStringLiteral("grade.primary"), QStringLiteral("develop")}));

  controller.selectNode(QStringLiteral("drt"));
  EXPECT_EQ(controller.selected_node_ids(), QStringList{QStringLiteral("drt")});
  EXPECT_EQ(controller.selected_node_id(), NodeId{"drt"});
  EXPECT_EQ(controller.selected_node_count(), 1);
  EXPECT_TRUE(controller.isNodeSelected(QStringLiteral("drt")));
  EXPECT_FALSE(controller.isNodeSelected(QStringLiteral("grade.primary")));
}

TEST(EditorNodeController, ShiftSelectionTogglesOneNodeAndMakesAddedNodePrimary) {
  EditorNodeController controller;
  ASSERT_TRUE(controller.PublishDocument(CreateDefaultPipelineDocument(), 1));

  controller.toggleNodeSelection(QStringLiteral("drt"));
  EXPECT_EQ(controller.selected_node_ids(),
            (QStringList{QStringLiteral("grade.primary"), QStringLiteral("drt")}));
  EXPECT_EQ(controller.selected_node_id(), NodeId{"drt"});

  controller.toggleNodeSelection(QStringLiteral("drt"));
  EXPECT_EQ(controller.selected_node_ids(), QStringList{QStringLiteral("grade.primary")});
  EXPECT_EQ(controller.selected_node_id(), NodeId{"grade.primary"});
}

TEST(EditorNodeController, RemovingPrimarySelectionChoosesMostRecentRemainingNode) {
  EditorNodeController controller;
  ASSERT_TRUE(controller.PublishDocument(CreateDefaultPipelineDocument(), 1));

  controller.toggleNodeSelection(QStringLiteral("develop"));
  controller.toggleNodeSelection(QStringLiteral("drt"));
  ASSERT_EQ(controller.selected_node_id(), NodeId{"drt"});

  controller.toggleNodeSelection(QStringLiteral("drt"));
  EXPECT_EQ(controller.selected_node_ids(),
            (QStringList{QStringLiteral("grade.primary"), QStringLiteral("develop")}));
  EXPECT_EQ(controller.selected_node_id(), NodeId{"develop"});
}

TEST(EditorNodeController, SessionRefreshPrunesMissingSelectedIdsAndPreservesRemainingOrder) {
  DocumentSessionBackend backend;
  backend.SetGeneration(60);
  ASSERT_TRUE(
      altraw::AddCleanColorGrade(backend.Document(), NodeId{"drt"}, NodeId{"grade.extra"}).empty());
  ASSERT_TRUE(
      altraw::AddCleanColorGrade(backend.Document(), NodeId{"drt"}, NodeId{"grade.other"}).empty());
  EditorSessionController session(&backend);
  EditorNodeController    controller;
  controller.set_editor_session(&session);
  controller.selectNode(QStringLiteral("grade.primary"));
  controller.toggleNodeSelection(QStringLiteral("grade.extra"));
  controller.toggleNodeSelection(QStringLiteral("grade.other"));
  ASSERT_EQ(controller.selected_node_ids(),
            (QStringList{QStringLiteral("grade.primary"), QStringLiteral("grade.extra"),
                         QStringLiteral("grade.other")}));
  ASSERT_EQ(controller.selected_node_id(), NodeId{"grade.other"});

  // A history refresh that drops one member keeps the surviving order and the
  // live primary; dropping the primary promotes the most recent survivor.
  ASSERT_TRUE(
      altraw::RemoveColorGradeAndBridge(backend.Document(), NodeId{"grade.extra"}).empty());
  backend.PublishHistoryChange();
  EXPECT_EQ(controller.selected_node_ids(),
            (QStringList{QStringLiteral("grade.primary"), QStringLiteral("grade.other")}));
  EXPECT_EQ(controller.selected_node_id(), NodeId{"grade.other"});

  ASSERT_TRUE(
      altraw::RemoveColorGradeAndBridge(backend.Document(), NodeId{"grade.other"}).empty());
  backend.PublishHistoryChange();
  EXPECT_EQ(controller.selected_node_ids(), QStringList{QStringLiteral("grade.primary")});
  EXPECT_EQ(controller.selected_node_id(), NodeId{"grade.primary"});
}

TEST(EditorNodeController, ShiftArrowExtendsSelectionOutsideConnectMode) {
  EditorNodeController controller;
  ASSERT_TRUE(controller.PublishDocument(CreateDefaultPipelineDocument(), 1));

  controller.extendNodeSelectionByStep(1);
  EXPECT_EQ(controller.selected_node_ids(),
            (QStringList{QStringLiteral("grade.primary"), QStringLiteral("drt")}));
  EXPECT_EQ(controller.selected_node_id(), NodeId{"drt"});

  controller.extendNodeSelectionByStep(-1);
  EXPECT_EQ(controller.selected_node_ids(),
            (QStringList{QStringLiteral("drt"), QStringLiteral("grade.primary")}));
  EXPECT_EQ(controller.selected_node_id(), NodeId{"grade.primary"});

  controller.extendNodeSelectionByStep(-1);
  EXPECT_EQ(controller.selected_node_ids(),
            (QStringList{QStringLiteral("drt"), QStringLiteral("grade.primary"),
                         QStringLiteral("develop")}));
  EXPECT_EQ(controller.selected_node_id(), NodeId{"develop"});

  // The anchor stays put when the step reaches the backbone end.
  controller.extendNodeSelectionByStep(-1);
  EXPECT_EQ(controller.selected_node_count(), 3);
  EXPECT_EQ(controller.selected_node_id(), NodeId{"develop"});
}

TEST(EditorNodeController, ConnectModeArrowNavigationDoesNotExtendSelection) {
  EditorNodeController controller;
  ASSERT_TRUE(controller.PublishDocument(CreateDefaultPipelineDocument(), 1));
  controller.toggleNodeSelection(QStringLiteral("drt"));
  ASSERT_EQ(controller.selected_node_count(), 2);

  controller.selectPreviousBackboneNode();
  EXPECT_EQ(controller.selected_node_ids(), QStringList{QStringLiteral("grade.primary")});
  EXPECT_EQ(controller.selected_node_id(), NodeId{"grade.primary"});
}

TEST(EditorNodeController, PrimaryNodeAloneDrivesAdjustmentAndRenameActions) {
  DocumentSessionBackend backend;
  backend.SetGeneration(61);
  ASSERT_TRUE(
      altraw::AddCleanColorGrade(backend.Document(), NodeId{"drt"}, NodeId{"grade.b"}).empty());
  backend.Document().PrimaryGrade()->SetDeletionProtected(false);
  EditorSessionController session(&backend);
  EditorNodeController    controller;
  controller.set_editor_session(&session);
  controller.selectNode(QStringLiteral("grade.primary"));
  controller.toggleNodeSelection(QStringLiteral("grade.b"));
  ASSERT_EQ(controller.selected_node_count(), 2);
  ASSERT_EQ(controller.selected_node_id(), NodeId{"grade.b"});

  // Adjustment projection and pending writes follow the primary node only.
  EXPECT_EQ(backend.last_projection_node(), NodeId{"grade.b"});
  ASSERT_TRUE(session.submitWrite(QStringLiteral("exposure"), EditorScalarWrite{0.4f}, false));
  const auto pending = session.PeekPendingInput();
  ASSERT_EQ(pending.sequences.size(), 1u);
  EXPECT_EQ(pending.sequences.front().captured_target.node_id, NodeId{"grade.b"});

  // Rename stays a single-node action; delete covers the whole selection.
  EXPECT_FALSE(controller.can_rename_selected_color_grade());
  EXPECT_TRUE(controller.can_delete_selected_nodes());
}

TEST(EditorNodeController, MultiDeleteStaysAnIncompleteDraftUntilOneReconnectSubmits) {
  DocumentSessionBackend backend;
  backend.SetGeneration(62);
  ASSERT_TRUE(
      altraw::AddCleanColorGrade(backend.Document(), NodeId{"drt"}, NodeId{"grade.extra"}).empty());
  backend.Document().PrimaryGrade()->SetDeletionProtected(false);
  EditorSessionController session(&backend);
  EditorNodeController    controller;
  controller.set_editor_session(&session);
  controller.selectNode(QStringLiteral("grade.primary"));
  controller.toggleNodeSelection(QStringLiteral("grade.extra"));

  ASSERT_TRUE(controller.deleteSelectedNodes());
  EXPECT_EQ(backend.edit_node_graph_count(), 0);
  EXPECT_TRUE(controller.incomplete_draft());
  ASSERT_EQ(controller.ActiveNodes().size(), 2u);
  EXPECT_EQ(controller.selected_node_id(), NodeId{"drt"});
  EXPECT_EQ(controller.selected_node_ids(), QStringList{QStringLiteral("drt")});

  ASSERT_TRUE(controller.requestConnect(QStringLiteral("develop"), QStringLiteral("drt")));
  EXPECT_EQ(backend.edit_node_graph_count(), 1);
  EXPECT_FALSE(controller.incomplete_draft());
  const auto&          change = backend.last_topology_change();
  std::set<std::string> removed_ids;
  for (const auto& item : change.removed_nodes) {
    removed_ids.insert(item.node.at("id").get<std::string>());
  }
  EXPECT_EQ(removed_ids, (std::set<std::string>{"grade.primary", "grade.extra"}));
  EXPECT_EQ(backend.Document().Graph().ImageBackboneNodeIds(),
            (std::vector<NodeId>{NodeId{"develop"}, NodeId{"drt"}}));
}

TEST(EditorNodeController, RejectedMultiDeleteLeavesSelectionDraftAndHistoryUntouched) {
  DocumentSessionBackend backend;
  backend.SetGeneration(63);
  ASSERT_TRUE(
      altraw::AddCleanColorGrade(backend.Document(), NodeId{"drt"}, NodeId{"grade.extra"}).empty());
  EditorSessionController session(&backend);
  EditorNodeController    controller;
  controller.set_editor_session(&session);
  const auto revision_before = backend.history_revision();

  // An endpoint inside the selection fails before any draft mutation.
  controller.selectNode(QStringLiteral("grade.primary"));
  controller.toggleNodeSelection(QStringLiteral("develop"));
  EXPECT_FALSE(controller.deleteSelectedNodes());
  EXPECT_EQ(controller.last_error(), QStringLiteral("The selection contains a protected node"));
  EXPECT_EQ(controller.selected_node_ids(),
            (QStringList{QStringLiteral("grade.primary"), QStringLiteral("develop")}));
  EXPECT_EQ(backend.edit_node_graph_count(), 0);
  EXPECT_FALSE(controller.incomplete_draft());

  // A protected Color Grade inside the selection disables the affordance and
  // still fails inside the draft when invoked directly.
  controller.selectNode(QStringLiteral("grade.primary"));
  controller.toggleNodeSelection(QStringLiteral("grade.extra"));
  EXPECT_FALSE(controller.can_delete_selected_nodes());
  EXPECT_FALSE(controller.deleteSelectedNodes());
  EXPECT_EQ(controller.last_error(),
            QStringLiteral("Unlock Color Grade before deletion: grade.primary"));
  EXPECT_EQ(controller.selected_node_ids(),
            (QStringList{QStringLiteral("grade.primary"), QStringLiteral("grade.extra")}));
  EXPECT_EQ(backend.edit_node_graph_count(), 0);
  EXPECT_EQ(backend.history_revision(), revision_before);
  EXPECT_FALSE(controller.incomplete_draft());
}

TEST(EditorNodeController, DeleteSelectedNodesLeavesUnselectedGradesUntilReconnectSubmits) {
  DocumentSessionBackend backend;
  backend.SetGeneration(64);
  ASSERT_TRUE(
      altraw::AddCleanColorGrade(backend.Document(), NodeId{"drt"}, NodeId{"grade.extra"}).empty());
  EditorSessionController session(&backend);
  EditorNodeController    controller;
  controller.set_editor_session(&session);

  // Removing one selected middle grade does not bridge the path: the draft
  // stays incomplete until the neighbors are reconnected, then submits once.
  controller.selectNode(QStringLiteral("grade.extra"));
  ASSERT_TRUE(controller.deleteSelectedNodes());
  EXPECT_EQ(backend.edit_node_graph_count(), 0);
  EXPECT_TRUE(controller.incomplete_draft());
  ASSERT_EQ(controller.ActiveNodes().size(), 3u);
  EXPECT_EQ(controller.selected_node_id(), NodeId{"drt"});

  ASSERT_TRUE(
      controller.requestConnect(QStringLiteral("grade.primary"), QStringLiteral("drt")));
  EXPECT_EQ(backend.edit_node_graph_count(), 1);
  ASSERT_EQ(backend.last_topology_change().removed_nodes.size(), 1u);
  EXPECT_EQ(backend.last_topology_change().removed_nodes.front().node.at("id"),
            "grade.extra");
  EXPECT_EQ(backend.Document().Graph().ImageBackboneNodeIds(),
            (std::vector<NodeId>{NodeId{"develop"}, NodeId{"grade.primary"}, NodeId{"drt"}}));
}

}  // namespace
