//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "ui/alcedo_main/album_backend/editor_node_controller.hpp"

#include <qqml.h>

#include <QMetaObject>
#include <QScopeGuard>
#include <QUuid>
#include <QVariantMap>
#include <algorithm>
#include <exception>
#include <optional>
#include <utility>
#include <vector>

#include "app/editor_adjustment_context.hpp"
#include "app/editor_session_service.hpp"
#include "app/mixer_edit.hpp"
#include "edit/graph/mixer_node_model.hpp"
#include "edit/graph/pipeline_graph_commands.hpp"
#include "ui/alcedo_main/album_backend/alcedo_qan_graph.hpp"
#include "ui/alcedo_main/album_backend/editor_node_graph_presentation.hpp"
#include "ui/alcedo_main/album_backend/editor_node_layout_store.hpp"
#include "ui/alcedo_main/album_backend/editor_session_controller.hpp"
#include "ui/alcedo_main/shortcut_registry.hpp"
#include "ui/editor_rhi/direct_frame_sink.hpp"
#include "ui/editor_rhi/editor_viewport_item.hpp"

namespace altraw::ui {
namespace {

[[nodiscard]] auto HasQueuedFieldWrites(const altraw::EditorPendingInputView& view) -> bool {
  for (const auto& sequence : view.sequences) {
    if (!sequence.fields.empty()) {
      return true;
    }
  }
  return false;
}

auto SameTopology(const EditorNodeGraphSnapshot& lhs, const EditorNodeGraphSnapshot& rhs) -> bool {
  if (lhs.nodes.size() != rhs.nodes.size() || lhs.edges.size() != rhs.edges.size()) {
    return false;
  }
  for (std::size_t i = 0; i < lhs.nodes.size(); ++i) {
    if (lhs.nodes[i].node_id != rhs.nodes[i].node_id ||
        lhs.nodes[i].node_kind != rhs.nodes[i].node_kind ||
        lhs.nodes[i].mixer_inputs != rhs.nodes[i].mixer_inputs) {
      return false;
    }
  }
  for (std::size_t i = 0; i < lhs.edges.size(); ++i) {
    if (lhs.edges[i].source_node_id != rhs.edges[i].source_node_id ||
        lhs.edges[i].source_port_id != rhs.edges[i].source_port_id ||
        lhs.edges[i].destination_node_id != rhs.edges[i].destination_node_id ||
        lhs.edges[i].destination_port_id != rhs.edges[i].destination_port_id) {
      return false;
    }
  }
  return true;
}

auto SameProjectionContent(const EditorNodeGraphSnapshot& lhs, const EditorNodeGraphSnapshot& rhs)
    -> bool {
  return lhs.default_grade_id == rhs.default_grade_id && lhs.nodes == rhs.nodes &&
         lhs.edges == rhs.edges;
}

/// QML-facing key for one Mask source category. Shared by the node-card Mask
/// rows and the Mask Groups sub-rows.
[[nodiscard]] auto MaskSourceKindKey(altraw::MaskSourceKind source_kind) -> QString {
  switch (source_kind) {
#ifdef ALCEDO_ENABLE_BRUSH_MASK
    case altraw::MaskSourceKind::Brush:
      return QStringLiteral("brush");
#endif
    case altraw::MaskSourceKind::Radial:
      return QStringLiteral("radial");
    case altraw::MaskSourceKind::LinearGradient:
      return QStringLiteral("linearGradient");
    case altraw::MaskSourceKind::AiSegmentation:
      return QStringLiteral("aiSegmentation");
  }
  return {};
}

}  // namespace

EditorNodeController::EditorNodeController(QObject* parent)
    : QObject(parent), mask_thumbnails_(new MaskThumbnailCoordinator(this)) {}

EditorNodeController::~EditorNodeController() {
  if (graph_adapter_ != nullptr) {
    disconnect(graph_adapter_.data(), nullptr, this, nullptr);
  }
  graph_adapter_connection_ = {};
  DisconnectSession();
}

auto EditorNodeController::editor_session_object() const -> QObject* { return session_.data(); }

auto EditorNodeController::session() const -> EditorSessionController* { return session_.data(); }

void EditorNodeController::DisconnectSession() {
  if (session_ != nullptr) {
    session_->BindNodeSelectionSource(nullptr);
  }
  if (state_connection_) {
    QObject::disconnect(state_connection_);
    state_connection_ = {};
  }
  QObject::disconnect(draft_result_connection_);
  if (history_connection_) {
    QObject::disconnect(history_connection_);
    history_connection_ = {};
  }
  if (availability_connection_) {
    QObject::disconnect(availability_connection_);
    availability_connection_ = {};
  }
  if (presentation_binding_connection_) {
    QObject::disconnect(presentation_binding_connection_);
    presentation_binding_connection_ = {};
  }
  QObject::disconnect(group_thumbnails_connection_);
  if (presented_geometry_connection_) {
    QObject::disconnect(presented_geometry_connection_);
    presented_geometry_connection_ = {};
  }
  if (mask_thumbnails_ != nullptr) {
    mask_thumbnails_->SetService(nullptr);
  }
  session_.clear();
}

void EditorNodeController::set_editor_session(QObject* session) {
  auto* typed = qobject_cast<EditorSessionController*>(session);
  if (typed == session_.data()) {
    return;
  }
  DisconnectSession();
  session_ = typed;
  if (session_ != nullptr) {
    session_->BindNodeSelectionSource(this);
    state_connection_   = connect(session_.data(), &EditorSessionController::StateChanged, this,
                                  &EditorNodeController::OnSessionStateChanged);
    history_connection_ = connect(session_.data(), &EditorSessionController::HistoryChanged, this,
                                  &EditorNodeController::OnSessionHistoryChanged);
    draft_result_connection_ = connect(
        session_.data(), &EditorSessionController::SessionResultObserved, this,
        [this](const EditorSessionResult& result) {
          if (pending_mixer_operation_ && result.operation_id == pending_mixer_operation_ &&
              EditorSessionResultIsTerminal(result.kind)) {
            pending_mixer_operation_ = 0;
            SetCommandActive(true);
            FinishConnected(result);
            SetCommandActive(false);
            return;
          }
          if (!pending_draft_operation_ || result.operation_id != pending_draft_operation_ ||
              !EditorSessionResultIsFailure(result.kind))
            return;
          pending_draft_operation_ = 0;
          SetLastError(QString::fromStdString(result.message));
          emit CommandStateChanged();
          emit ActionAvailabilityChanged();
        });
    availability_connection_ =
        connect(session_.data(), &EditorSessionController::ActionAvailabilityChanged, this,
                &EditorNodeController::ActionAvailabilityChanged);
    presentation_binding_connection_ =
        connect(session_.data(), &EditorSessionController::PresentationBindingChanged, this,
                &EditorNodeController::BindThumbnailGeometry);
    if (mask_thumbnails_ != nullptr) {
      mask_thumbnails_->SetService(session_->mask_thumbnail_service());
    }
    BindThumbnailGeometry();
  }
  emit EditorSessionChanged();
  DiscardDraft();
  if (session_ != nullptr) {
    if (SessionHidesGraph()) {
      ClearSnapshot();
    } else {
      // An identical graph can keep its selection when a different session takes ownership.
      if (refreshFromSession() && has_selected_mixer() &&
          session_->active_adjustment_panel() != "mixer")
        RestoreAdjustmentPage();
    }
  } else {
    ClearSnapshot();
  }
}

void EditorNodeController::SetLayoutIdentity(quint64 element_id, quint64 image_id,
                                             QString version_id) {
  const bool identity_changed =
      element_id_ != element_id || image_id_ != image_id || version_id_ != version_id;
  element_id_ = element_id;
  image_id_   = image_id;
  version_id_ = std::move(version_id);
  if (identity_changed) {
    path_branch_ = {};
    SyncLayoutKey();
    if (has_snapshot_) {
      RestoreSelectionAfterSnapshot(false);
    }
  }
  emit SnapshotChanged();
  emit snapshotChanged();
}

void EditorNodeController::SetLastError(QString error) {
  if (last_error_ == error) {
    return;
  }
  last_error_ = std::move(error);
  emit lastErrorChanged();
}

void EditorNodeController::ClearSnapshot() {
  bypass_selection_        = {};
  pending_mixer_operation_ = 0;
  insertion_point_.reset();
  path_branch_ = {};
  DiscardDraft();
  snapshot_                     = {};
  has_snapshot_                 = false;
  const bool had_mask_groups    = has_mask_group_snapshot_;
  mask_group_snapshot_          = {};
  has_mask_group_snapshot_      = false;
  selected_node_id_             = {};
  selected_node_ids_.clear();
  last_selected_color_grade_id_ = {};
  selection_restore_node_id_    = {};
  pending_inserted_selection_id_ = {};
  session_generation_ =
      session_ != nullptr ? static_cast<quint64>(session_->session_generation()) : 0;
  projection_revision_ = 0;
  topology_revision_   = 0;
  snapshot_element_id_ = 0;
  snapshot_image_id_   = 0;
  snapshot_version_id_.clear();
  if (session_ && session_->active_adjustment_panel() == "mixer") RestoreAdjustmentPage();
  emit SnapshotChanged();
  emit snapshotChanged();
  emit SelectionChanged();
  emit selectionChanged();
  emit ActionAvailabilityChanged();
  if (had_mask_groups) {
    emit MaskGroupsChanged();
  }
  if (mask_thumbnails_ != nullptr) {
    mask_thumbnails_->Clear();
  }
}

auto EditorNodeController::HasActiveGraph() const -> bool {
  return draft_ != nullptr || has_snapshot_;
}

auto EditorNodeController::ActiveNodes() const -> const std::vector<EditorNodeProjection>& {
  if (draft_ != nullptr) {
    return draft_->Nodes();
  }
  return snapshot_.nodes;
}

auto EditorNodeController::ActiveEdges() const -> const std::vector<EditorNodeEdgeProjection>& {
  if (draft_ != nullptr) {
    return draft_->Edges();
  }
  return snapshot_.edges;
}

auto EditorNodeController::ContainsNode(const NodeId& node_id) const -> bool {
  return NodeFor(node_id) != nullptr;
}

auto EditorNodeController::DefaultSelectedNodeId() const -> NodeId {
  // The document default Grade identity is not always `grade.primary`: Paste
  // remaps every transferred Grade to a new identity. Use the published default
  // Grade, then the first Grade on the backbone.
  if (IsColorGrade(snapshot_.default_grade_id)) {
    return snapshot_.default_grade_id;
  }
  for (const auto& node : ActiveNodes()) {
    if (node.node_kind == EditorNodeKind::ColorGrade) {
      return node.node_id;
    }
  }
  return {};
}

auto EditorNodeController::IndexOf(const NodeId& node_id) const -> int {
  if (!HasActiveGraph()) {
    return -1;
  }
  const auto& nodes = ActiveNodes();
  for (int i = 0; i < static_cast<int>(nodes.size()); ++i) {
    if (nodes[static_cast<std::size_t>(i)].node_id == node_id) {
      return i;
    }
  }
  return -1;
}

auto EditorNodeController::NodeFor(const NodeId& node_id) const -> const EditorNodeProjection* {
  if (node_id.Empty() || !HasActiveGraph()) {
    return nullptr;
  }
  if (draft_ != nullptr) {
    return draft_->FindNode(node_id);
  }
  const auto it = std::find_if(snapshot_.nodes.begin(), snapshot_.nodes.end(),
                               [&](const auto& node) { return node.node_id == node_id; });
  return it == snapshot_.nodes.end() ? nullptr : &*it;
}

auto EditorNodeController::IsColorGrade(const NodeId& node_id) const -> bool {
  const auto* node = NodeFor(node_id);
  return node != nullptr && node->node_kind == EditorNodeKind::ColorGrade;
}

auto EditorNodeController::TopologyChanged(const EditorNodeGraphSnapshot& snapshot) const -> bool {
  if (!has_snapshot_) {
    return true;
  }
  return !SameTopology(snapshot_, snapshot);
}

void EditorNodeController::RestoreSelectionAfterSnapshot(bool select_default_color_grade) {
  if (layout_store_ != nullptr) {
    const auto key         = layout_store_->current_key();
    const bool key_changed = key != last_layout_key_;
    last_layout_key_       = key;
    if (key_changed) {
      const auto stored = layout_store_->selected_node_id();
      if (ContainsNode(stored)) {
        selected_node_id_          = stored;
        selected_node_ids_         = {stored};
        selection_restore_node_id_ = {};
        return;
      }
    }
  }
  // A node that vanished and returned (Undo, Version checkout) takes the
  // selection back from the default Grade chosen when it vanished. Every
  // explicit selection clears the restore identity.
  if (ContainsNode(selection_restore_node_id_)) {
    selected_node_id_          = selection_restore_node_id_;
    selected_node_ids_         = {selected_node_id_};
    selection_restore_node_id_ = {};
    return;
  }
  // The controller-owned selection survives a snapshot refresh; dead members
  // are pruned and the most recently selected survivor stays primary.
  std::vector<NodeId> surviving;
  surviving.reserve(selected_node_ids_.size());
  for (const auto& node_id : selected_node_ids_) {
    if (ContainsNode(node_id)) {
      surviving.push_back(node_id);
    }
  }
  selected_node_ids_ = std::move(surviving);
  if (!selected_node_ids_.empty()) {
    if (std::find(selected_node_ids_.begin(), selected_node_ids_.end(), selected_node_id_) ==
        selected_node_ids_.end()) {
      selected_node_id_          = selected_node_ids_.back();
      selection_restore_node_id_ = {};
    }
    return;
  }
  if (ContainsNode(selected_node_id_)) {
    selected_node_ids_ = {selected_node_id_};
    return;
  }
  // A selected node that left the document (Paste remaps every Grade, Version
  // checkout replaces the graph) must not leave the adjustment panels without a
  // write target: select the default Grade and keep the old identity for restore.
  const bool selection_vanished = !selected_node_id_.Empty();
  if (selection_vanished && ContainsNode(bypass_selection_)) {
    selection_restore_node_id_ = selected_node_id_;
    selected_node_id_          = bypass_selection_;
    selected_node_ids_         = {selected_node_id_};
    PersistSavedSelection();
    return;
  }
  if (selection_vanished) {
    selection_restore_node_id_ = selected_node_id_;
  }
  selected_node_id_ = select_default_color_grade || selection_vanished ? DefaultSelectedNodeId()
                                                                       : NodeId{};
  if (!selected_node_id_.Empty()) {
    selected_node_ids_.push_back(selected_node_id_);
  }
}

void EditorNodeController::RestoreAdjustmentPage() { SyncSessionAdjustmentNode(false); }

auto EditorNodeController::has_selected_mixer() const -> bool {
  const auto* node = NodeFor(selected_node_id_);
  return selected_node_count() == 1 && node && node->IsMixer();
}

void EditorNodeController::SyncSessionAdjustmentNode(bool seal_open_sequence) {
  if (IsColorGrade(selected_node_id_)) {
    last_selected_color_grade_id_ = selected_node_id_;
  }
  if (session_ == nullptr) {
    return;
  }
  if (seal_open_sequence && session_->can_edit() &&
      HasQueuedFieldWrites(session_->PeekPendingInput())) {
    (void)session_->enqueueNodeSwitchBoundary();
  }
  const auto* node = NodeFor(selected_node_id_);
  if (!node || (node->IsMixer() && !has_selected_mixer())) {
    session_->ApplySelectedAdjustmentNode({}, EditorNodeKind::ColorGrade);
    return;
  }
  session_->ApplySelectedAdjustmentNode(selected_node_id_, node->node_kind);
}

auto EditorNodeController::selected_node_id_string() const -> QString {
  return NodeIdToQString(selected_node_id_);
}

auto EditorNodeController::selected_node_ids() const -> QStringList {
  QStringList ids;
  ids.reserve(static_cast<qsizetype>(selected_node_ids_.size()));
  for (const auto& node_id : selected_node_ids_) {
    ids.push_back(NodeIdToQString(node_id));
  }
  return ids;
}

auto EditorNodeController::backbone_node_ids() const -> QStringList {
  QStringList ids;
  if (!HasActiveGraph()) {
    return ids;
  }
  const auto& nodes = ActiveNodes();
  ids.reserve(static_cast<qsizetype>(nodes.size()));
  for (const auto& node : nodes) {
    if (node.detached) {
      continue;
    }
    ids.push_back(NodeIdToQString(node.node_id));
  }
  return ids;
}

auto EditorNodeController::selected_node_name() const -> QString {
  const auto* node = NodeFor(selected_node_id_);
  return node == nullptr ? QString{} : QString::fromStdString(node->display_name);
}

auto EditorNodeController::selected_node_kind() const -> QString {
  const auto* node = NodeFor(selected_node_id_);
  if (node == nullptr) {
    return {};
  }
  switch (node->node_kind) {
    case EditorNodeKind::Develop:
      return QStringLiteral("develop");
    case EditorNodeKind::ColorGrade:
      return QStringLiteral("colorGrade");
    case EditorNodeKind::Drt:
      return QStringLiteral("drt");
    case EditorNodeKind::ParallelMixer:
      return QStringLiteral("parallelMixer");
    case EditorNodeKind::LayerMixer:
      return QStringLiteral("layerMixer");
  }
  return {};
}

auto EditorNodeController::selected_node_deletion_protected() const -> bool {
  const auto* node = NodeFor(selected_node_id_);
  return node != nullptr && node->node_kind == EditorNodeKind::ColorGrade &&
         node->deletion_protected;
}

auto EditorNodeController::supported_adjustment_panels() const -> QStringList {
  const auto* node = NodeFor(selected_node_id_);
  if (!node || (node->IsMixer() && !has_selected_mixer())) return {};
  QStringList panels;
  for (const auto panel : SupportedAdjustmentPanels(node->node_kind)) {
    panels.push_back(QString::fromUtf8(panel.data(), static_cast<int>(panel.size())));
  }
  return panels;
}

auto EditorNodeController::selected_node_masks() const -> QVariantList {
  const auto* node = NodeFor(selected_node_id_);
  if (node == nullptr) {
    return {};
  }
  QVariantList rows;
  rows.reserve(static_cast<qsizetype>(node->masks.size()));
  for (const auto& mask : node->masks) {
    QVariantMap row;
    row.insert(QStringLiteral("maskId"),
               QString::fromUtf8(mask.mask_id.Value().data(),
                                 static_cast<int>(mask.mask_id.Value().size())));
    row.insert(QStringLiteral("sourceKind"), MaskSourceKindKey(mask.source_kind));
    rows.push_back(row);
  }
  return rows;
}

auto EditorNodeController::can_add_color_grade() const -> bool {
  return has_snapshot_ && session_ != nullptr && session_->can_edit() && !command_active();
}

auto EditorNodeController::can_rename_selected_color_grade() const -> bool {
  return can_add_color_grade() && selected_node_ids_.size() <= 1 &&
         IsColorGrade(selected_node_id_) && draft_ == nullptr;
}

auto EditorNodeController::can_delete_selected_nodes() const -> bool {
  if (!can_add_color_grade() || selected_node_ids_.empty()) {
    return false;
  }
  return std::all_of(selected_node_ids_.begin(), selected_node_ids_.end(),
                     [this](const NodeId& node_id) {
                       const auto* node = NodeFor(node_id);
                       return node &&
                              (node->node_kind == EditorNodeKind::ColorGrade || node->IsMixer()) &&
                              !node->deletion_protected;
                     });
}

auto EditorNodeController::incomplete_draft() const -> bool {
  return draft_ != nullptr && !draft_->SubmissionValid();
}

auto EditorNodeController::incomplete_draft_instruction() const -> QString {
  if (!incomplete_draft()) {
    return {};
  }
  for (const auto& node : draft_->Nodes()) {
    if (node.IsMixer() && node.mixer_inputs.size() < 2)
      return tr(
          "Drag two different outputs onto the Mixer. The preview keeps the last complete edit.");
  }
  return tr("Connect every required input and complete each path from Develop to DRT.");
}

auto EditorNodeController::PublishSnapshot(EditorNodeGraphSnapshot snapshot) -> bool {
  if (snapshot.nodes.empty()) {
    SetLastError(tr("The graph snapshot has no nodes"));
    return false;
  }
  if (has_snapshot_ && snapshot.session_generation == session_generation_ &&
      element_id_ == snapshot_element_id_ && image_id_ == snapshot_image_id_ &&
      version_id_ == snapshot_version_id_ && SameProjectionContent(snapshot, snapshot_)) {
    SetLastError({});
    return true;
  }

  const bool generation_changed =
      !has_snapshot_ || snapshot.session_generation != session_generation_;
  if (generation_changed) {
    last_selected_color_grade_id_  = {};
    selection_restore_node_id_     = {};
    pending_inserted_selection_id_ = {};
    session_generation_           = snapshot.session_generation;
    topology_revision_            = 1;
    projection_revision_          = 1;
  } else if (TopologyChanged(snapshot)) {
    ++topology_revision_;
    ++projection_revision_;
  } else {
    ++projection_revision_;
  }
  snapshot.session_generation = session_generation_;
  snapshot_                   = std::move(snapshot);
  has_snapshot_               = true;
  snapshot_element_id_        = element_id_;
  snapshot_image_id_          = image_id_;
  snapshot_version_id_        = version_id_;
  SyncLayoutKey();
  RestoreSelectionAfterSnapshot(generation_changed);
  SyncSessionAdjustmentNode(false);
  SetLastError({});
  emit SnapshotChanged();
  emit snapshotChanged();
  emit SelectionChanged();
  emit selectionChanged();
  emit ActionAvailabilityChanged();
  QueueProjectionApply();
  return true;
}

auto EditorNodeController::PublishDocument(const PipelineDocument& document,
                                           std::uint64_t           session_generation) -> bool {
  try {
    EditorMaskGroupSnapshot groups;
    auto       built   = EditorNodeGraphProjection::Build(document, session_generation, &groups);
    const bool changed = InstallGroups(std::move(groups));
    const bool replace_draft = draft_ && !draft_->MatchesBase(document);
    if (replace_draft) draft_.reset();
    if (!PublishSnapshot(std::move(built))) return false;
    if (replace_draft) {
      if (std::exchange(pending_draft_operation_, 0)) {
        emit CommandStateChanged();
        emit ActionAvailabilityChanged();
      }
      emit DraftStateChanged();
    }
    if (changed) emit MaskGroupsChanged();
    SyncMaskThumbnails(document);
    return true;
  } catch (const std::exception& ex) {
    SetLastError(QString::fromUtf8(ex.what()));
    return false;
  }
}

auto EditorNodeController::InstallGroups(EditorMaskGroupSnapshot groups) -> bool {
  if (has_mask_group_snapshot_ && groups == mask_group_snapshot_) return false;
  mask_group_snapshot_     = std::move(groups);
  has_mask_group_snapshot_ = true;
  return true;
}

bool EditorNodeController::applyToGraph(QObject* adapter) {
  auto* graph = qobject_cast<AlcedoQanGraph*>(adapter);
  if (graph == nullptr) {
    SetLastError(tr("The graph adapter is missing"));
    return false;
  }
  if (!HasActiveGraph()) {
    SetLastError(tr("The node graph has no snapshot"));
    return false;
  }
  EditorNodeGraphSnapshot        view;
  const EditorNodeGraphSnapshot* projected = &snapshot_;
  if (draft_ != nullptr) {
    view      = draft_->CurrentSnapshot();
    projected = &view;
  } else if (!has_snapshot_) {
    SetLastError(tr("The node graph has no snapshot"));
    return false;
  }
  const auto promoted = graph->PromoteCommittedSnapshot(*projected);
  if (promoted.succeeded) {
    SetLastError({});
    return true;
  }
  const auto result = graph->ApplySnapshot(*projected);
  if (!result.succeeded) {
    SetLastError(result.error);
    return false;
  }
  SetLastError({});
  return true;
}

void EditorNodeController::ApplyLayoutToAdapter() {
  auto* layout = layout_store_.data();
  if (layout == nullptr || graph_adapter_ == nullptr || !HasActiveGraph() || applying_layout_) {
    return;
  }
  applying_layout_  = true;
  const auto finish = qScopeGuard([this] { applying_layout_ = false; });
  if (draft_ != nullptr) {
    layout->EnsureDefaultPositions(draft_->CurrentSnapshot());
  } else {
    layout->EnsureDefaultPositions(snapshot_);
  }
  for (const auto& node : ActiveNodes()) {
    const auto id = NodeIdToQString(node.node_id);
    graph_adapter_->SetCardWidth(node.node_id, layout->CardWidth(node.node_id));
    if (layout->hasNodePosition(id)) {
      const auto pos = layout->nodePosition(id);
      graph_adapter_->setNodePosition(id, pos.x(), pos.y());
    }
    graph_adapter_->setDrawerOpen(id, layout->drawerOpen(id));
  }
}

auto EditorNodeController::graph_adapter_object() const -> QObject* {
  return graph_adapter_.data();
}

void EditorNodeController::set_graph_adapter(QObject* adapter) {
  auto* graph = qobject_cast<AlcedoQanGraph*>(adapter);
  if (graph_adapter_.data() == graph) {
    return;
  }
  if (graph_adapter_ != nullptr) {
    disconnect(graph_adapter_.data(), nullptr, this, nullptr);
  }
  graph_adapter_connection_ = {};
  graph_adapter_            = graph;
  ++adapter_attach_generation_;
  if (graph_adapter_ != nullptr) {
    graph_adapter_connection_ = connect(graph_adapter_.data(), &AlcedoQanGraph::GraphChanged, this,
                                        [this] { QueueProjectionApply(); });
    connect(graph_adapter_.data(), &AlcedoQanGraph::ConnectorMoveRequested, this,
            &EditorNodeController::OnConnectorMoveRequested);
    connect(graph_adapter_.data(), &AlcedoQanGraph::ConnectorRequestRejected, this,
            &EditorNodeController::OnConnectorRequestRejected);
  }
  emit GraphAdapterChanged();
  if (graph_adapter_ != nullptr && HasActiveGraph() && graph_adapter_->graph() != nullptr) {
    ApplyBoundGraph();
  }
}

auto EditorNodeController::layout_store_object() const -> QObject* { return layout_store_.data(); }

auto EditorNodeController::mask_thumbnails_object() const -> QObject* { return mask_thumbnails_; }

void EditorNodeController::SyncMaskThumbnails(const PipelineDocument& document) {
  if (mask_thumbnails_ == nullptr) {
    return;
  }
  if (session_ != nullptr) {
    mask_thumbnails_->SetService(session_->mask_thumbnail_service());
  } else {
    mask_thumbnails_->SetService(nullptr);
  }
  if (!has_mask_group_snapshot_) {
    return;
  }
  if (session_) {
    auto* viewport =
        qobject_cast<editor_rhi::EditorViewportItem*>(session_->presentation_viewport());
    mask_thumbnails_->SetGradeThumbnails(viewport ? viewport->frameSink()->CurrentGradeThumbnails()
                                                  : nullptr);
  }
  mask_thumbnails_->Sync(document, mask_group_snapshot_);
}

void EditorNodeController::BindThumbnailGeometry() {
  QObject::disconnect(group_thumbnails_connection_);
  if (presented_geometry_connection_) {
    QObject::disconnect(presented_geometry_connection_);
    presented_geometry_connection_ = {};
  }
  if (session_ == nullptr) {
    return;
  }
  auto* viewport =
      qobject_cast<altraw::editor_rhi::EditorViewportItem*>(session_->presentation_viewport());
  if (viewport == nullptr) {
    return;
  }
  group_thumbnails_connection_ =
      connect(viewport, &editor_rhi::EditorViewportItem::GradeThumbnailsChanged, this,
              &EditorNodeController::NotePhotographGeometry, Qt::QueuedConnection);
  presented_geometry_connection_ =
      connect(viewport, &altraw::editor_rhi::EditorViewportItem::PresentedMaskGeometryChanged, this,
              &EditorNodeController::NotePhotographGeometry);
  NotePhotographGeometry();
}

void EditorNodeController::NotePhotographGeometry() {
  if (session_ == nullptr || mask_thumbnails_ == nullptr) {
    return;
  }
  auto* viewport =
      qobject_cast<altraw::editor_rhi::EditorViewportItem*>(session_->presentation_viewport());
  if (viewport == nullptr) {
    return;
  }
  mask_thumbnails_->SetGradeThumbnails(viewport->frameSink()->CurrentGradeThumbnails());
  const auto extent = viewport->presentedMaskGeometry().full_reference_extent;
  if (!mask_thumbnails_->SetFullReference(extent)) {
    return;
  }
  const auto document = session_->pipeline_document();
  if (document) {
    SyncMaskThumbnails(*document);
  }
}

void EditorNodeController::set_layout_store(QObject* store) {
  auto* layout = qobject_cast<EditorNodeLayoutStore*>(store);
  if (layout_store_.data() == layout) {
    return;
  }
  if (layout_store_ != nullptr) {
    disconnect(layout_store_.data(), nullptr, this, nullptr);
  }
  layout_store_connection_ = {};
  layout_store_            = layout;
  if (layout_store_ != nullptr) {
    layout_store_connection_ =
        connect(layout_store_.data(), &EditorNodeLayoutStore::NodeHeightChanged, this, [this] {
          ApplyLayoutToAdapter();
        });
  }
  emit LayoutStoreChanged();
  SyncLayoutKey();
}

void EditorNodeController::SyncLayoutKey() {
  if (layout_store_ == nullptr) {
    return;
  }
  layout_store_->activate(QString(), element_id_, image_id_, version_id_);
}

void EditorNodeController::PersistSavedSelection() {
  if (layout_store_ == nullptr) {
    return;
  }
  layout_store_->set_selected_node_id(selected_node_id_);
}

void EditorNodeController::ApplyLiveSelectionToAdapter() {
  if (graph_adapter_ == nullptr) {
    return;
  }
  graph_adapter_->ApplyProductSelection(selected_node_ids_, selected_node_id_);
}

void EditorNodeController::ApplyBoundGraph() {
  if (graph_adapter_.isNull() || graph_adapter_->graph() == nullptr || !HasActiveGraph()) {
    return;
  }
  SyncLayoutKey();
  if (!applyToGraph(graph_adapter_.data())) {
    return;
  }
  ++completed_projection_apply_count_;
  ApplyLayoutToAdapter();
  ApplyLiveSelectionToAdapter();
}

void EditorNodeController::QueueProjectionApply() {
  ++queued_projection_apply_count_;
  pending_apply_attach_generation_ = adapter_attach_generation_;
  if (projection_apply_queued_) {
    return;
  }
  projection_apply_queued_ = true;
  QMetaObject::invokeMethod(this, [this] { ApplyBoundGraphIfCurrent(); }, Qt::QueuedConnection);
}

void EditorNodeController::ApplyBoundGraphIfCurrent() {
  projection_apply_queued_ = false;
  if (graph_adapter_.isNull() || graph_adapter_->graph() == nullptr) {
    ++skipped_stale_projection_apply_count_;
    return;
  }
  if (adapter_attach_generation_ != pending_apply_attach_generation_) {
    ++skipped_stale_projection_apply_count_;
    return;
  }
  ApplyBoundGraph();
}

bool EditorNodeController::refreshFromSession() {
  if (session_ == nullptr) {
    ClearSnapshot();
    SetLastError(tr("No editor session is bound"));
    return false;
  }
  element_id_                = session_->element_id();
  image_id_                  = session_->image_id();
  version_id_                = session_->active_version_id();
  observed_history_revision_ = session_->history_revision();
  SyncLayoutKey();
  const auto document = session_->pipeline_document();
  if (!document) {
    ClearSnapshot();
    SetLastError({});
    emit SnapshotChanged();
    emit snapshotChanged();
    return false;
  }
  const bool published =
      PublishDocument(*document, static_cast<std::uint64_t>(session_->session_generation()));
  SelectPendingInsertedNode();
  return published;
}

void EditorNodeController::SelectPendingInsertedNode() {
  if (pending_inserted_selection_id_.Empty() || !ContainsNode(pending_inserted_selection_id_)) {
    return;
  }
  const auto node_id             = pending_inserted_selection_id_;
  pending_inserted_selection_id_ = {};
  selectNode(NodeIdToQString(node_id));
}

[[nodiscard]] auto EditorNodeController::SessionIdentityChanged() const -> bool {
  return SessionLocationChanged() ||
         (session_ != nullptr && session_->active_version_id() != version_id_);
}

[[nodiscard]] auto EditorNodeController::SessionLocationChanged() const -> bool {
  if (session_ == nullptr) {
    return false;
  }
  return static_cast<quint64>(session_->element_id()) != element_id_ ||
         static_cast<quint64>(session_->image_id()) != image_id_ ||
         static_cast<quint64>(session_->session_generation()) != session_generation_;
}

auto EditorNodeController::SessionHidesGraph() const -> bool {
  if (session_ == nullptr) {
    return true;
  }
  switch (session_->session_state()) {
    case altraw::EditorSessionState::Interactive:
    case altraw::EditorSessionState::Saving:
      return false;
    case altraw::EditorSessionState::NoImage:
    case altraw::EditorSessionState::Acquiring:
    case altraw::EditorSessionState::Loading:
    case altraw::EditorSessionState::Switching:
    case altraw::EditorSessionState::RetainedImageFailure:
    case altraw::EditorSessionState::Failed:
    case altraw::EditorSessionState::ShuttingDown:
      return true;
  }
  return true;
}

void EditorNodeController::OnSessionStateChanged() {
  if (session_ == nullptr) {
    DiscardDraft();
    ClearSnapshot();
    return;
  }
  if (SessionHidesGraph()) {
    DiscardDraft();
    ClearSnapshot();
    return;
  }
  if (SessionLocationChanged() || !has_snapshot_) {
    DiscardDraft();
    refreshFromSession();
  }
}

void EditorNodeController::OnSessionHistoryChanged() {
  if (session_ == nullptr || SessionHidesGraph()) {
    return;
  }
  const auto history_revision = session_->history_revision();
  if (history_revision == observed_history_revision_) {
    return;
  }
  observed_history_revision_ = history_revision;
  if (SessionIdentityChanged()) DiscardDraft();
  refreshFromSession();
}

void EditorNodeController::SelectNodeForAdjustmentPanel(const QString& panel) {
  const auto* selected = NodeFor(selected_node_id_);
  if (selected != nullptr && AdjustmentPanelIsSupported(selected->node_kind, panel.toStdString())) {
    return;
  }
  const NodeId owner = AdjustmentPanelOwnerCandidate(panel);
  if (owner.Empty()) {
    SetLastError(tr("No node supports the selected adjustment panel"));
    return;
  }
  selectNode(NodeIdToQString(owner));
}

auto EditorNodeController::AdjustmentPanelOwnerCandidate(const QString& panel) const -> NodeId {
  const auto key = panel.toStdString();
  if (IsColorGrade(last_selected_color_grade_id_) &&
      AdjustmentPanelIsSupported(EditorNodeKind::ColorGrade, key)) {
    return last_selected_color_grade_id_;
  }
  for (const auto& node : ActiveNodes()) {
    if (AdjustmentPanelIsSupported(node.node_kind, key)) {
      return node.node_id;
    }
  }
  return {};
}

void EditorNodeController::selectNode(const QString& node_id) {
  const auto id = NodeIdFromQString(node_id);
  if (!ContainsNode(id)) {
    SetLastError(tr("That node is not in the current graph"));
    return;
  }
  selection_restore_node_id_ = {};
  if (selected_node_id_ == id && selected_node_ids_.size() == 1) {
    SetLastError({});
    PersistSavedSelection();
    ApplyLiveSelectionToAdapter();
    return;
  }
  const bool primary_unchanged = selected_node_id_ == id;
  selected_node_ids_           = {id};
  selected_node_id_            = id;
  SetLastError({});
  PersistSavedSelection();
  ApplyLiveSelectionToAdapter();
  SyncSessionAdjustmentNode(!primary_unchanged);
  emit SelectionChanged();
  emit selectionChanged();
  emit ActionAvailabilityChanged();
}

void EditorNodeController::toggleNodeSelection(const QString& node_id) {
  const auto id = NodeIdFromQString(node_id);
  if (!ContainsNode(id)) {
    SetLastError(tr("That node is not in the current graph"));
    return;
  }
  selection_restore_node_id_ = {};
  const auto it =
      std::find(selected_node_ids_.begin(), selected_node_ids_.end(), id);
  if (it != selected_node_ids_.end()) {
    selected_node_ids_.erase(it);
    if (selected_node_id_ == id) {
      selected_node_id_ =
          selected_node_ids_.empty() ? NodeId{} : selected_node_ids_.back();
    }
  } else {
    selected_node_ids_.push_back(id);
    selected_node_id_ = id;
  }
  SetLastError({});
  PersistSavedSelection();
  ApplyLiveSelectionToAdapter();
  SyncSessionAdjustmentNode(true);
  emit SelectionChanged();
  emit selectionChanged();
  emit ActionAvailabilityChanged();
}

void EditorNodeController::extendNodeSelectionByStep(int direction) {
  if (!HasActiveGraph()) {
    return;
  }
  const auto& nodes = ActiveNodes();
  if (nodes.empty()) {
    return;
  }
  const int index = IndexOf(selected_node_id_);
  if (index < 0) {
    if (direction < 0) {
      SelectAt(0);
    } else {
      SelectAt(static_cast<int>(nodes.size()) - 1);
    }
    return;
  }
  ExtendTo(PathNeighbor(direction));
}

void EditorNodeController::ExtendTo(int target) {
  const auto& nodes = ActiveNodes();
  if (target < 0 || target == IndexOf(selected_node_id_)) return;
  const auto id = nodes[static_cast<std::size_t>(target)].node_id;
  const auto it =
      std::find(selected_node_ids_.begin(), selected_node_ids_.end(), id);
  if (it != selected_node_ids_.end()) {
    selected_node_ids_.erase(it);
  }
  selected_node_ids_.push_back(id);
  selected_node_id_          = id;
  selection_restore_node_id_ = {};
  SetLastError({});
  PersistSavedSelection();
  ApplyLiveSelectionToAdapter();
  SyncSessionAdjustmentNode(true);
  emit SelectionChanged();
  emit selectionChanged();
  emit ActionAvailabilityChanged();
}

void EditorNodeController::clearNodeSelection() {
  if (selected_node_ids_.empty() && selected_node_id_.Empty()) {
    return;
  }
  selected_node_ids_.clear();
  selected_node_id_ = {};
  PersistSavedSelection();
  ApplyLiveSelectionToAdapter();
  SyncSessionAdjustmentNode(false);
  emit SelectionChanged();
  emit selectionChanged();
  emit ActionAvailabilityChanged();
}

bool EditorNodeController::isNodeSelected(const QString& node_id) const {
  const auto id = NodeIdFromQString(node_id);
  return std::find(selected_node_ids_.begin(), selected_node_ids_.end(), id) !=
         selected_node_ids_.end();
}

void EditorNodeController::SetCommandActive(bool active) {
  if (command_active_ == active) {
    return;
  }
  command_active_ = active;
  emit CommandStateChanged();
  emit ActionAvailabilityChanged();
}

auto EditorNodeController::ValidateCommandState() -> bool {
  if (command_active()) {
    SetLastError(tr("Another node command is active"));
    return false;
  }
  if (session_ == nullptr || !has_snapshot_) {
    SetLastError(tr("No editable node graph is available"));
    return false;
  }
  if (!session_->can_edit()) {
    SetLastError(tr("The node graph is not editable in the current session state"));
    return false;
  }
  return true;
}

bool EditorNodeController::duplicateColorGrade(const QString& node_id) {
  if (!ValidateCommandState()) return false;
  if (draft_ || selected_node_ids_.size() != 1 || !IsColorGrade(selected_node_id_) ||
      selected_node_id_ != NodeIdFromQString(node_id)) {
    SetLastError(tr("Select one Color Grade in a complete graph"));
    return false;
  }
  return SubmitConnected({selected_node_id_, DuplicateGrade{}}, {});
}

bool EditorNodeController::addCleanColorGrade() { return addManualNode("nodes.addSerial", {}); }

bool EditorNodeController::addManualNode(const QString& command, const QVariant& position) {
  const bool grade = command == "nodes.addSerial";
  if (!grade && command != "nodes.addParallel" && command != "nodes.addLayer") return false;
  if (!ValidateCommandState()) {
    return false;
  }
  if (!EnsureDraft()) {
    return false;
  }
  const auto   uuid = QUuid::createUuid().toString(QUuid::WithoutBraces).toLower().toStdString();
  const NodeId new_id{(grade ? "grade." : "mixer.") + uuid};
  SetCommandActive(true);
  const auto reset_active = qScopeGuard([this] { SetCommandActive(false); });
  const auto kind =
      command == "nodes.addParallel" ? EditorNodeKind::ParallelMixer : EditorNodeKind::LayerMixer;
  auto mutation = grade ? draft_->AddColorGrade(new_id) : draft_->AddMixer(new_id, kind);
  if (!mutation.succeeded) {
    SetLastError(PresentNodeGraphDraftMutation(mutation));
    return false;
  }
  if (!ApplyDraftMutationToAdapter(mutation)) {
    return false;
  }
  if (layout_store_ != nullptr) {
    if (position.canConvert<QPointF>())
      layout_store_->PlaceNear(new_id, position.toPointF(), draft_->CurrentSnapshot());
    else
      layout_store_->AssignStagingPosition(new_id, snapshot_);
    const auto pos = layout_store_->NodePosition(new_id);
    if (graph_adapter_ != nullptr && pos.has_value()) {
      graph_adapter_->SetNodeItemPosition(new_id, *pos);
    }
  }
  emit DraftStateChanged();
  emit ActionAvailabilityChanged();
  selectNode(NodeIdToQString(new_id));
  return MaybeSubmitDraft();
}

bool EditorNodeController::renameColorGrade(const QString& node_id, const QString& display_name) {
  if (!ValidateCommandState()) {
    return false;
  }
  if (draft_ != nullptr) {
    SetLastError(tr("Finish the node graph before renaming"));
    return false;
  }
  const auto id = NodeIdFromQString(node_id);
  if (!IsColorGrade(id)) {
    SetLastError(tr("Only a Color Grade can be renamed"));
    return false;
  }
  const auto name = display_name.trimmed();
  if (name.isEmpty()) {
    SetLastError(tr("Color Grade name cannot be empty"));
    return false;
  }

  SetCommandActive(true);
  const auto reset_active = qScopeGuard([this] { SetCommandActive(false); });
  const auto result       = session_->SubmitRenameColorGrade(id, name.toStdString());
  if (altraw::EditorSessionResultIsFailure(result.kind)) {
    SetLastError(QString::fromStdString(result.message));
    return false;
  }
  refreshFromSession();
  selectNode(node_id);
  return true;
}

bool EditorNodeController::setColorGradeDeletionProtected(const QString& node_id,
                                                          bool           deletion_protected) {
  if (!ValidateCommandState()) return false;
  if (draft_ != nullptr) {
    SetLastError(tr("Finish the node graph before changing deletion protection"));
    return false;
  }
  const auto id = NodeIdFromQString(node_id);
  if (!IsColorGrade(id)) {
    SetLastError(tr("Only a Color Grade has editable deletion protection"));
    return false;
  }
  SetCommandActive(true);
  const auto reset_active = qScopeGuard([this] { SetCommandActive(false); });
  const auto result       = session_->SubmitSetColorGradeDeletionProtected(id, deletion_protected);
  if (altraw::EditorSessionResultIsFailure(result.kind)) {
    SetLastError(QString::fromStdString(result.message));
    return false;
  }
  refreshFromSession();
  return true;
}

bool EditorNodeController::setColorGradeEnabled(const QString& node_id, bool enabled) {
  if (!ValidateCommandState()) return false;
  if (draft_ != nullptr) {
    SetLastError(tr("Finish the node graph before showing or hiding a Color Grade"));
    return false;
  }
  const auto id = NodeIdFromQString(node_id);
  if (!IsColorGrade(id)) {
    SetLastError(tr("Only a Color Grade can be shown or hidden"));
    return false;
  }
  SetCommandActive(true);
  const auto reset_active = qScopeGuard([this] { SetCommandActive(false); });
  const auto result       = session_->SubmitSetColorGradeEnabled(id, enabled);
  if (altraw::EditorSessionResultIsFailure(result.kind)) {
    SetLastError(QString::fromStdString(result.message));
    return false;
  }
  refreshFromSession();
  return true;
}

bool EditorNodeController::deleteColorGrade(const QString& node_id) {
  if (!ValidateCommandState()) {
    return false;
  }
  const auto id = NodeIdFromQString(node_id);
  if (!IsColorGrade(id)) {
    SetLastError(tr("Only a Color Grade can be deleted"));
    return false;
  }
  if (!EnsureDraft()) {
    return false;
  }
  const auto document = session_->pipeline_document();
  if (!document) {
    SetLastError(tr("No editable node graph is available"));
    return false;
  }
  const int  deleted_index = IndexOf(id);
  const auto pre_edges     = ActiveEdges();
  SetCommandActive(true);
  const auto reset_active = qScopeGuard([this] { SetCommandActive(false); });
  auto       mutation     = draft_->RemoveColorGrades(*document, {id});
  if (!mutation.succeeded) {
    SetLastError(PresentNodeGraphDraftMutation(mutation));
    if (draft_->DeltaEmpty()) {
      DiscardDraft();
    }
    return false;
  }
  if (!ApplyDraftMutationToAdapter(mutation)) {
    return false;
  }
  emit DraftStateChanged();
  emit ActionAvailabilityChanged();
  UpdateSelectionAfterRemoval({id}, pre_edges, id, deleted_index);
  return MaybeSubmitDraft();
}

bool EditorNodeController::deleteSelectedNodes() {
  if (!ValidateCommandState()) {
    return false;
  }
  if (selected_node_ids_.empty()) {
    SetLastError(tr("No node is selected"));
    return false;
  }
  for (const auto& id : selected_node_ids_) {
    const auto* node = NodeFor(id);
    if (!node || (node->node_kind != EditorNodeKind::ColorGrade && !node->IsMixer())) {
      SetLastError(tr("The selection contains a protected node"));
      return false;
    }
  }
  if (!EnsureDraft()) {
    return false;
  }
  const auto document = session_->pipeline_document();
  if (!document) {
    SetLastError(tr("No editable node graph is available"));
    return false;
  }
  const auto removed_ids = selected_node_ids_;
  int        first_removed_index = -1;
  for (const auto& node_id : removed_ids) {
    const int index = IndexOf(node_id);
    if (index >= 0 && (first_removed_index < 0 || index < first_removed_index)) {
      first_removed_index = index;
    }
  }
  const NodeId path_start =
      first_removed_index >= 0
          ? ActiveNodes()[static_cast<std::size_t>(first_removed_index)].node_id
          : NodeId{};
  const auto pre_edges = ActiveEdges();
  SetCommandActive(true);
  const auto reset_active = qScopeGuard([this] { SetCommandActive(false); });
  auto       mutation     = draft_->RemoveColorGrades(*document, removed_ids);
  if (!mutation.succeeded) {
    SetLastError(PresentNodeGraphDraftMutation(mutation));
    if (draft_->DeltaEmpty()) {
      DiscardDraft();
    }
    return false;
  }
  if (!ApplyDraftMutationToAdapter(mutation)) {
    return false;
  }
  emit DraftStateChanged();
  emit ActionAvailabilityChanged();
  UpdateSelectionAfterRemoval(removed_ids, pre_edges, path_start, first_removed_index);
  return MaybeSubmitDraft();
}

void EditorNodeController::UpdateSelectionAfterRemoval(
    const std::vector<NodeId>&                   removed_ids,
    const std::vector<EditorNodeEdgeProjection>& pre_removal_edges,
    const NodeId&                                path_start_id,
    int                                          first_removed_index) {
  bool changed = false;
  for (const auto& node_id : removed_ids) {
    const auto it =
        std::find(selected_node_ids_.begin(), selected_node_ids_.end(), node_id);
    if (it != selected_node_ids_.end()) {
      selected_node_ids_.erase(it);
      changed = true;
    }
  }
  if (ContainsNode(selected_node_id_)) {
    if (!changed) {
      return;
    }
  } else if (!selected_node_ids_.empty()) {
    selected_node_id_ = selected_node_ids_.back();
    changed           = true;
  } else {
    // Every selected node was removed: prefer the nearest surviving neighbor
    // downstream of the removed run along the pre-removal path, then upstream.
    const auto is_removed = [&removed_ids](const NodeId& id) {
      return std::find(removed_ids.begin(), removed_ids.end(), id) != removed_ids.end();
    };
    const auto walk_path = [&](bool downstream) -> NodeId {
      std::vector<NodeId> visited;
      NodeId              cursor = path_start_id;
      while (!cursor.Empty() &&
             std::find(visited.begin(), visited.end(), cursor) == visited.end()) {
        visited.push_back(cursor);
        NodeId next;
        for (const auto& edge : pre_removal_edges) {
          const auto& adjacent =
              downstream ? edge.source_node_id : edge.destination_node_id;
          if (adjacent == cursor) {
            next = downstream ? edge.destination_node_id : edge.source_node_id;
            break;
          }
        }
        if (next.Empty()) {
          return {};
        }
        if (is_removed(next)) {
          cursor = next;
          continue;
        }
        return ContainsNode(next) ? next : NodeId{};
      }
      return {};
    };
    selected_node_id_ = walk_path(true);
    if (selected_node_id_.Empty()) {
      selected_node_id_ = walk_path(false);
    }
    if (selected_node_id_.Empty()) {
      const auto& nodes = ActiveNodes();
      if (!nodes.empty() && first_removed_index >= 0) {
        selected_node_id_ =
            nodes[std::min(first_removed_index, static_cast<int>(nodes.size()) - 1)].node_id;
      }
    }
    if (!selected_node_id_.Empty()) {
      selected_node_ids_.push_back(selected_node_id_);
    }
    changed = true;
  }
  if (!changed) {
    return;
  }
  PersistSavedSelection();
  ApplyLiveSelectionToAdapter();
  SyncSessionAdjustmentNode(false);
  emit SelectionChanged();
  emit selectionChanged();
  emit ActionAvailabilityChanged();
}

bool EditorNodeController::insertMaskGroupAtTop() {
  if (!ValidateCommandState()) {
    return false;
  }
  if (draft_ != nullptr) {
    SetLastError(tr("Finish the node graph before changing Mask Groups"));
    return false;
  }
  const auto  document = session_->pipeline_document();
  const auto* drt      = document ? document->Drt() : nullptr;
  const auto* input    = drt ? FindSceneImagePredecessor(document->Graph(), drt->Id()) : nullptr;
  if (!input) {
    SetLastError(tr("The node graph has no editable Mask Groups"));
    return false;
  }
  const auto   predecessor = input->from_node;
  const auto   uuid = QUuid::createUuid().toString(QUuid::WithoutBraces).toLower().toStdString();
  const NodeId new_id{"grade." + uuid};
  SetCommandActive(true);
  const auto reset_active = qScopeGuard([this] { SetCommandActive(false); });
  const auto result             = session_->SubmitInsertColorGradeAtTop(new_id, predecessor);
  if (altraw::EditorSessionResultIsFailure(result.kind)) {
    SetLastError(QString::fromStdString(result.message));
    return false;
  }
  last_inserted_mask_group_id_   = new_id;
  pending_inserted_selection_id_ = new_id;
  refreshFromSession();
  emit ActionAvailabilityChanged();
  return true;
}

auto EditorNodeController::last_inserted_mask_group_id() const -> QString {
  return last_inserted_mask_group_id_.Empty() ? QString{}
                                              : NodeIdToQString(last_inserted_mask_group_id_);
}

bool EditorNodeController::removeMaskGroup(const QString& node_id) {
  if (!ValidateCommandState()) {
    return false;
  }
  if (draft_ != nullptr) {
    SetLastError(tr("Finish the node graph before changing Mask Groups"));
    return false;
  }
  const auto id = NodeIdFromQString(node_id);
  if (!IsColorGrade(id)) {
    SetLastError(tr("Only a Color Grade Mask Group can be removed"));
    return false;
  }
  const auto document = session_->pipeline_document();
  if (!document) {
    SetLastError(tr("No editable node graph is available"));
    return false;
  }
  if (const auto errors = document->ValidateUserDeletion(id); !errors.empty()) {
    SetLastError(QString::fromStdString(errors.front().message));
    return false;
  }
  NodeId successor;
  if (!NodeFor(id)->detached) {
    const auto* next = FindSceneImageSuccessor(document->Graph(), id);
    if (!next || !FindSceneImagePredecessor(document->Graph(), id)) {
      SetLastError(tr("Choose a single branch in Layers"));
      return false;
    }
    successor = next->to_node;
  }
  // A detached group has no neighbors to bridge: it leaves through the same
  // topology delta a Nodes-page delete stores.
  const bool detached = NodeFor(id)->detached;
  std::optional<altraw::NodeGraphTopologyChange> detached_removal;
  if (detached) {
    auto       remove_draft = altraw::EditorNodeGraphDraft::FromDocument(*document);
    const auto mutation     = remove_draft.RemoveColorGrade(*document, id);
    if (!mutation.succeeded) {
      SetLastError(PresentNodeGraphDraftMutation(mutation));
      return false;
    }
    detached_removal = remove_draft.MakeChange();
  }
  SetCommandActive(true);
  const auto reset_active = qScopeGuard([this] { SetCommandActive(false); });
  if (mask_thumbnails_ != nullptr) {
    mask_thumbnails_->invalidateNode(node_id);
  }
  const auto result = detached_removal.has_value()
                          ? session_->SubmitNodeGraphTopologyEdit(std::move(*detached_removal))
                          : session_->SubmitRemoveColorGradeAndBridge(id);
  if (altraw::EditorSessionResultIsFailure(result.kind)) {
    SetLastError(QString::fromStdString(result.message));
    const auto document = session_->pipeline_document();
    if (document) {
      SyncMaskThumbnails(*document);
    }
    return false;
  }
  refreshFromSession();
  if (!ContainsNode(selected_node_id_) && !successor.Empty()) {
    selectNode(NodeIdToQString(successor));
  }
  return true;
}

void EditorNodeController::previewMaskGroup(const QString& node_id) {
  if (!session_ || selected_node_id_ != NodeIdFromQString(node_id)) return;
  auto* backend = session_->session_backend();
  if (!backend) return;
  session_->mask_creation()->finishBody();
  const auto shown = backend->mask_coverage_preview_state().range_probe;
  if (shown && shown->target == MaskCoverageTarget::Grade && shown->grade_id == selected_node_id_) {
    (void)backend->HideMaskRangeCoverage();
    return;
  }
  const auto result = backend->ShowMaskCoverage(selected_node_id_, {}, MaskCoverageTarget::Grade);
  if (result.kind == EditorSessionResultKind::Rejected ||
      result.kind == EditorSessionResultKind::Failed) {
    (void)backend->HideMaskRangeCoverage();
    SetLastError(QString::fromStdString(result.message));
  }
}

bool EditorNodeController::editMaskRow(const QString& node_id, const QString& mask_id,
                                       int operation, int destination) {
  if (!ValidateCommandState()) return false;
  if (draft_ || operation < 0 || operation > static_cast<int>(MaskOp::Complement)) {
    SetLastError(tr("Cannot edit this mask operation"));
    return false;
  }
  const auto document = session_->pipeline_document();
  if (!document) {
    SetLastError(tr("No editable node graph is available"));
    return false;
  }
  EditorMaskCreationCommand command;
  command.kind    = EditorMaskCreationCommandKind::SetMaskExpression;
  command.node_id = NodeIdFromQString(node_id);
  try {
    command.expression_edit =
        MakeMaskRowEdit(*document, command.node_id, MaskId{mask_id.toStdString()},
                        static_cast<MaskOp>(operation), destination);
  } catch (const std::exception& error) {
    SetLastError(QString::fromUtf8(error.what()));
    return false;
  }
  if (command.expression_edit.expected == command.expression_edit.replacement) return true;
  if (!session_->EnqueueMaskCreation(std::move(command))) {
    SetLastError(tr("Cannot edit this mask operation"));
    return false;
  }
  SetLastError({});
  return true;
}

QVariantMap EditorNodeController::selected_mixer() const {
  if (!has_selected_mixer()) return {};
  if (draft_) return PresentMixer(draft_->CurrentSnapshot(), *NodeFor(selected_node_id_));
  return PresentMixer(snapshot_, *NodeFor(selected_node_id_));
}

QVariantMap EditorNodeController::previewMixerChange(const QString& owner, const QString& action,
                                                     const QString&      port,
                                                     const QVariantList& sources) const {
  if (!has_selected_mixer() || owner != selected_node_id_string() ||
      !can_edit_mask_group_structure())
    return {{"error", tr("The graph is read-only")}};
  const auto document = session_->pipeline_document();
  if (!document) return {{"error", tr("No editable node graph is available")}};
  try {
    const auto  edit   = MixerCardEdit(*document, selected_node_id_, action, port, sources);
    const auto  change = MakeMixerChange(*document, edit);
    QStringList detached;
    for (const auto& item : change.topology.disconnected_edges) {
      const auto* node = NodeFor(item.edge.to_node);
      // An exclusive Grade loses its incoming edge. Retained consumers receive a bypass.
      if (node && node->node_kind == EditorNodeKind::ColorGrade &&
          std::none_of(edit.connect.begin(), edit.connect.end(),
                       [&](const auto& edge) { return edge.to_node == node->node_id; }))
        detached.push_back(QString::fromStdString(node->display_name));
    }
    return {{"detached", detached}};
  } catch (const std::exception& ex) {
    return {{"error", QString::fromUtf8(ex.what())}};
  }
}

bool EditorNodeController::setMixerKind(bool layer) {
  if (!ValidateCommandState() || !has_selected_mixer()) return false;
  const auto* node = NodeFor(selected_node_id_);
  if (layer == node->layer_mode.has_value()) return false;
  if (!draft_)
    return SubmitConnected(
        {selected_node_id_, ConvertMixer{layer ? MixerKind::Layer : MixerKind::Parallel}}, {});
  SetCommandActive(true);
  const auto reset    = qScopeGuard([this] { SetCommandActive(false); });
  auto       mutation = draft_->EditMixer(
      selected_node_id_, layer ? EditorNodeKind::LayerMixer : EditorNodeKind::ParallelMixer,
      layer ? std::optional{LayerMode::Normal} : std::nullopt, node->mixer_inputs);
  if (!FinishWiring(mutation)) return false;
  SyncSessionAdjustmentNode(false);
  return true;
}

bool EditorNodeController::changeMixer(const QString& owner, const QString& action,
                                       const QString& port, const QVariantList& sources) {
  if (draft_ && action == "mode" && has_selected_mixer() && owner == selected_node_id_string() &&
      ValidateCommandState()) {
    bool        valid = false;
    const auto  mode  = port.toInt(&valid);
    const auto* node  = NodeFor(selected_node_id_);
    if (!valid || mode < 0 || mode > int(LayerMode::Difference) || !node->layer_mode) return false;
    SetCommandActive(true);
    const auto reset = qScopeGuard([this] { SetCommandActive(false); });
    return FinishWiring(draft_->EditMixer(selected_node_id_, node->node_kind,
                                          static_cast<LayerMode>(mode), node->mixer_inputs));
  }
  if (!ValidateCommandState() || draft_ || !has_selected_mixer() ||
      owner != selected_node_id_string() ||
      (session_->active_adjustment_panel() != "mixer" && NodeFor(selected_node_id_)->layer_mode))
    return false;
  const auto document = session_->pipeline_document();
  if (!document) return false;
  try {
    auto edit = MixerCardEdit(*document, selected_node_id_, action, port, sources);
    if (action == "remove") bypass_selection_ = edit.connect.front().from_node;
    return SubmitConnected(std::move(edit), {});
  } catch (const std::exception& ex) {
    SetLastError(QString::fromUtf8(ex.what()));
    return false;
  }
}

bool EditorNodeController::moveLayerInput(const QString& mixer, const QString& port,
                                          const QString& target_mixer, const QString& target_port) {
  if (!ValidateCommandState()) return false;
  if (draft_ && (selected_node_id_string() != mixer || !has_selected_mixer())) {
    SetLastError(tr("Finish the node graph before changing Mask Groups"));
    return false;
  }
  const auto id = NodeIdFromQString(mixer);
  const auto* owner = NodeFor(id);
  if (mixer != target_mixer || !owner || !owner->layer_mode) {
    SetLastError(tr("Move inputs within the same Layer Mixer"));
    return false;
  }
  ReorderMixerInputs move{owner->mixer_inputs};
  auto&      order = move.order;
  const auto from  = std::find(order.begin(), order.end(), PortId{port.toStdString()});
  const auto to    = std::find(order.begin(), order.end(), PortId{target_port.toStdString()});
  if (from == order.end() || to == order.end()) {
    SetLastError(
        tr("Mixer %1 no longer has input %2").arg(mixer, from == order.end() ? port : target_port));
    return false;
  }
  SetLastError({});
  if (from == to) return true;
  if (from < to)
    std::rotate(from, from + 1, to + 1);
  else
    std::rotate(to, from, from + 1);
  if (draft_) {
    SetCommandActive(true);
    const auto reset = qScopeGuard([this] { SetCommandActive(false); });
    return FinishWiring(
        draft_->EditMixer(id, owner->node_kind, owner->layer_mode, std::move(order)));
  }
  return SubmitConnected({id, std::move(move)}, {});
}

bool EditorNodeController::moveMaskGroupToIndex(const QString& node_id, int target_index) {
  if (!ValidateCommandState()) {
    return false;
  }
  if (draft_ != nullptr) {
    SetLastError(tr("Finish the node graph before changing Mask Groups"));
    return false;
  }
  const auto id = NodeIdFromQString(node_id);
  if (!IsColorGrade(id)) {
    SetLastError(tr("Only a Color Grade Mask Group can be moved"));
    return false;
  }
  if (NodeFor(id)->detached) {
    SetLastError(tr("Connect the Mask Group in Nodes before moving it"));
    return false;
  }
  const auto& groups = mask_group_snapshot_.groups;
  const auto  count =
      std::count_if(groups.begin(), groups.end(), [](const auto& g) { return !g.detached; });
  if (!count) return false;
  const auto& target = groups[std::clamp(target_index, 0, int(count) - 1)].node_id;
  if (target == id) return true;
  const auto document = session_->pipeline_document();
  if (!document) {
    SetLastError(tr("No editable node graph is available"));
    return false;
  }
  NodeGraphTopologyChange change;
  try {
    change = MakeMixerChange(*document, {id, MoveSerialGrade{target}}).topology;
  } catch (const std::exception& ex) {
    SetLastError(QString::fromUtf8(ex.what()));
    return false;
  }

  SetCommandActive(true);
  const auto reset_active = qScopeGuard([this] { SetCommandActive(false); });
  // A layer reorder restacks the cards in the new chain order.
  const auto result       = session_->SubmitNodeGraphTopologyEdit(change);
  if (altraw::EditorSessionResultIsFailure(result.kind)) {
    SetLastError(QString::fromStdString(result.message));
    return false;
  }
  refreshFromSession();
  return true;
}

bool EditorNodeController::locateNodeInGraph(const QString& node_id) {
  if (session_ == nullptr) {
    SetLastError(tr("No editor session is bound"));
    return false;
  }
  const auto id = NodeIdFromQString(node_id);
  if (!ContainsNode(id)) {
    SetLastError(tr("That node is not in the current graph"));
    return false;
  }
  session_->set_editor_tool_panel_page(QStringLiteral("nodes"));
  selectNode(node_id);
  return true;
}

auto EditorNodeController::unfinished_draft_node_ids() const -> QStringList {
  QStringList ids;
  if (draft_ == nullptr) {
    return ids;
  }
  for (const auto& node_id : draft_->UnfinishedNodeIds()) {
    ids.push_back(NodeIdToQString(node_id));
  }
  return ids;
}

auto EditorNodeController::can_edit_mask_group_structure() const -> bool {
  return can_add_color_grade() && draft_ == nullptr;
}

QVariantMap EditorNodeController::layerPresentation() const {
  return PresentLayers(snapshot_, mask_group_snapshot_, mask_groups());
}

auto EditorNodeController::mask_groups() const -> QVariantList {
  QVariantList rows;
  rows.reserve(static_cast<qsizetype>(mask_group_snapshot_.groups.size()));
  for (const auto& group : mask_group_snapshot_.groups) {
    QVariantMap row;
    row.insert(QStringLiteral("nodeId"), NodeIdToQString(group.node_id));
    row.insert(QStringLiteral("displayName"), QString::fromStdString(group.display_name));
    row.insert(QStringLiteral("enabled"), group.enabled);
    row.insert(QStringLiteral("detached"), group.detached);
    row.insert(QStringLiteral("deletionProtected"), group.deletion_protected);
    QVariantList masks;
    masks.reserve(static_cast<qsizetype>(group.masks.size()));
    for (const auto& mask : group.masks) {
      QVariantMap mask_row;
      mask_row.insert(QStringLiteral("nodeId"), NodeIdToQString(mask.node_id));
      mask_row.insert(QStringLiteral("maskId"),
                      QString::fromUtf8(mask.mask_id.Value().data(),
                                        static_cast<int>(mask.mask_id.Value().size())));
      mask_row.insert(QStringLiteral("sourceKind"), MaskSourceKindKey(mask.source_kind));
      mask_row.insert(QStringLiteral("displayName"), QString::fromStdString(mask.display_name));
      mask_row.insert(QStringLiteral("enabled"), mask.enabled);
      mask_row.insert(QStringLiteral("deletionProtected"), mask.deletion_protected);
      mask_row.insert(QStringLiteral("invert"), mask.invert);
      mask_row.insert(QStringLiteral("operation"), static_cast<int>(mask.operation));
      mask_row.insert(QStringLiteral("operandInverted"), mask.operand_inverted);
      mask_row.insert(QStringLiteral("opening"), QString::fromStdString(mask.opening));
      mask_row.insert(QStringLiteral("closing"), QString::fromStdString(mask.closing));
      mask_row.insert(QStringLiteral("opacity"), static_cast<double>(mask.opacity));
      masks.push_back(mask_row);
    }
    row.insert(QStringLiteral("masks"), masks);
    rows.push_back(row);
  }
  return rows;
}

QString EditorNodeController::insertionRefusal(const QString& node) const {
  if (command_active()) return tr("Another node command is active");
  if (!can_add_color_grade()) return tr("The graph is read-only");
  if (draft_) return tr("Finish or cancel the current connections first");
  if (session_->active_adjustment_panel() == "compare" ||
      (session_->mask_creation() && session_->mask_creation()->mask_controls_active()))
    return tr("Finish the active tool before changing connections");
  if (node.isEmpty()) return {};
  const auto* owner = NodeFor(NodeIdFromQString(node));
  if (!owner) return tr("This node is no longer available");
  if (owner->detached) return tr("Connect this Grade before adding a branch");
  return {};
}

QVariantList EditorNodeController::insertionTargets(const QString& node) const {
  QVariantList choices;
  if (node.isEmpty()) return choices;
  const auto  id    = NodeIdFromQString(node);
  const auto* owner = NodeFor(id);
  if (!owner) return choices;
  for (const auto& edge : ActiveEdges()) {
    if (owner->node_kind == EditorNodeKind::Drt ? edge.destination_node_id != id
                                                : edge.source_node_id != id)
      continue;
    const auto* dest = NodeFor(edge.destination_node_id);
    if (!dest) continue;
    const auto& inputs = dest->mixer_inputs;
    const auto  port   = std::find(inputs.begin(), inputs.end(), edge.destination_port_id);
    QString     name   = QString::fromStdString(dest->display_name);
    if (dest->node_kind == EditorNodeKind::ParallelMixer) name = tr("Parallel Mixer");
    if (dest->node_kind == EditorNodeKind::LayerMixer) name = tr("Layer Mixer");
    choices.append(QVariantMap{
        {"source", NodeIdToQString(edge.source_node_id)},
        {"output", QString::fromStdString(std::string(edge.source_port_id.Value()))},
        {"destination", NodeIdToQString(dest->node_id)},
        {"input", QString::fromStdString(std::string(edge.destination_port_id.Value()))},
        {"name", name},
        {"position", int(port - inputs.begin()) + 1}});
  }
  return choices;
}

bool EditorNodeController::insertConnected(const QString& command, const QVariantMap& target,
                                           const QVariant& position) {
  const auto source = target.value("source").toString();
  const auto reason = insertionRefusal(source);
  if (!reason.isEmpty()) {
    SetLastError(reason);
    return false;
  }
  const auto id = NodeIdFromQString(source);
  if (command == "input") {
    const auto* owner = NodeFor(id);
    if (owner && !owner->mixer_inputs.empty())
      return SubmitConnected({id, AddCleanMixerInput{}}, position);
  } else {
    ConnectedNodeAction action;
    if (command == shortcut_id::kNodesAddSerial)
      action = ConnectedNodeAction::Serial;
    else if (command == shortcut_id::kNodesAddParallel)
      action = ConnectedNodeAction::Parallel;
    else if (command == shortcut_id::kNodesAddLayer)
      action = ConnectedNodeAction::Layer;
    else {
      SetLastError(tr("Unknown node action"));
      return false;
    }
    for (const auto& e : ActiveEdges()) {
      if (e.source_node_id == id &&
          e.source_port_id.Value() == target.value("output").toString().toStdString() &&
          e.destination_node_id == NodeIdFromQString(target.value("destination").toString()) &&
          e.destination_port_id.Value() == target.value("input").toString().toStdString()) {
        return SubmitConnected(
            MixerEdit::Insert(action,
                              {id, e.source_port_id, e.destination_node_id, e.destination_port_id}),
            position);
      }
    }
  }
  SetLastError(tr("The selected connection has changed"));
  return false;
}

auto EditorNodeController::SubmitConnected(MixerEdit edit, const QVariant& position) -> bool {
  SetCommandActive(true);
  const auto done = qScopeGuard([this] { SetCommandActive(false); });
  SetLastError({});
  if (position.canConvert<QPointF>()) insertion_point_ = position.toPointF();
  const auto result = session_->SubmitMixerEdit(std::move(edit));
  if (result.kind == EditorSessionResultKind::Accepted && result.operation_id &&
      result.inserted_grade_id.Empty()) {
    pending_mixer_operation_ = result.operation_id;
    return true;
  }
  return FinishConnected(result);
}

auto EditorNodeController::FinishConnected(const EditorSessionResult& result) -> bool {
  const auto clear_bypass = qScopeGuard([this] { bypass_selection_ = {}; });
  const auto point = std::exchange(insertion_point_, std::nullopt);
  if (EditorSessionResultIsFailure(result.kind)) {
    SetLastError(QString::fromStdString(result.message));
    return false;
  }
  if (!refreshFromSession()) return false;
  const auto& id = result.inserted_grade_id;
  if (!id.Empty() && ContainsNode(id)) {
    if (point && layout_store_) {
      layout_store_->PlaceNear(id, *point, snapshot_);
      ApplyLayoutToAdapter();
    }
    selectNode(NodeIdToQString(id));
  }
  return true;
}

bool EditorNodeController::requestConnect(const QString& source_node_id,
                                          const QString& destination_node_id,
                                          const QString& input) {
  return editWire(source_node_id, destination_node_id, input, {});
}

bool EditorNodeController::editWire(const QString& source_id, const QString& destination_id,
                                    const QString& input, const QVariantMap& previous) {
  if (graph_adapter_) graph_adapter_->hideConnectorPreview();
  if (!ValidateCommandState() || !EnsureDraft()) return false;
  SetCommandActive(true);
  const auto reset_active = qScopeGuard([this] { SetCommandActive(false); });
  const auto                              source       = NodeIdFromQString(source_id);
  const auto                              destination  = NodeIdFromQString(destination_id);
  std::optional<EditorNodeEdgeProjection> prior;
  if (!previous.isEmpty()) {
    prior = EditorNodeEdgeProjection{NodeIdFromQString(previous.value("source").toString()),
                                     PortId{"image"},
                                     NodeIdFromQString(previous.value("destination").toString()),
                                     PortId{previous.value("input").toString().toStdString()}};
  }
  const auto mutation = destination.Empty() && prior
                            ? draft_->Disconnect(*prior)
                            : draft_->Wire(source, destination, PortId{input.toStdString()}, prior);
  if (layout_store_ && mutation.succeeded && !mutation.no_op) {
    for (const auto& id : {source, destination}) {
      if (const auto pos = layout_store_->NodePosition(id))
        layout_store_->SetNodePosition(id, *pos);
    }
  }
  return FinishWiring(mutation);
}

bool EditorNodeController::FinishWiring(const EditorNodeGraphDraftMutation& mutation) {
  if (!mutation.succeeded || mutation.no_op) {
    if (draft_->DeltaEmpty()) DiscardDraft();
    if (!mutation.succeeded) {
      SetLastError(PresentNodeGraphDraftMutation(mutation));
      return false;
    }
    SetLastError({});
    return true;
  }
  if (!ApplyDraftMutationToAdapter(mutation)) {
    return false;
  }
  if (mutation.mixer_layout_changed) emit SelectionChanged();
  emit DraftStateChanged();
  emit ActionAvailabilityChanged();
  return MaybeSubmitDraft();
}

bool EditorNodeController::requestConnectorMove(const QString& source_node_id,
                                                const QString& destination_node_id,
                                                bool           destination_is_output) {
  if (destination_is_output) {
    SetLastError(tr("Connections must go from an output port to an input port"));
    if (graph_adapter_ != nullptr) {
      graph_adapter_->hideConnectorPreview();
    }
    return false;
  }
  return requestConnect(source_node_id, destination_node_id);
}

void EditorNodeController::OnConnectorMoveRequested(const QString& source_node_id,
                                                    const QString& destination_node_id,
                                                    bool           destination_is_output,
                                                    const QString& input) {
  if (!input.isEmpty() && !destination_is_output) {
    requestConnect(source_node_id, destination_node_id, input);
    return;
  }
  requestConnectorMove(source_node_id, destination_node_id, destination_is_output);
}

void EditorNodeController::OnConnectorRequestRejected(const QString& error) {
  if (graph_adapter_ != nullptr) {
    graph_adapter_->hideConnectorPreview();
  }
  SetLastError(error);
}

auto EditorNodeController::EnsureDraft() -> bool {
  if (draft_ != nullptr) {
    return true;
  }
  if (session_ == nullptr) {
    SetLastError(tr("No editor session is bound"));
    return false;
  }
  const auto document = session_->pipeline_document();
  if (!document) {
    SetLastError(tr("No editable node graph is available"));
    return false;
  }
  try {
    draft_ = std::make_unique<altraw::EditorNodeGraphDraft>(
        altraw::EditorNodeGraphDraft::FromDocument(*document));
  } catch (const std::exception& ex) {
    SetLastError(QString::fromUtf8(ex.what()));
    return false;
  }
  emit DraftStateChanged();
  return true;
}

bool EditorNodeController::cancelDraft() {
  if (!draft_ || command_active()) return false;
  draft_.reset();
  RestoreSelectionAfterSnapshot(false);
  SyncSessionAdjustmentNode(false);
  SetLastError({});
  ApplyBoundGraph();
  emit DraftStateChanged();
  emit SelectionChanged();
  emit selectionChanged();
  emit ActionAvailabilityChanged();
  return true;
}

void EditorNodeController::DiscardDraft() {
  if (draft_ == nullptr) {
    return;
  }
  draft_.reset();
  if (std::exchange(pending_draft_operation_, 0)) {
    emit CommandStateChanged();
    emit ActionAvailabilityChanged();
  }
  emit DraftStateChanged();
}

void EditorNodeController::AdoptCommittedDocument(const PipelineDocument& document) {
  EditorMaskGroupSnapshot groups;
  auto built = EditorNodeGraphProjection::Build(document, session_generation_, &groups);
  if (TopologyChanged(built)) ++topology_revision_;
  ++projection_revision_;
  snapshot_          = std::move(built);
  has_snapshot_      = true;
  const bool changed = InstallGroups(std::move(groups));
  DiscardDraft();
  if (changed) emit MaskGroupsChanged();
  SyncMaskThumbnails(document);
}

auto EditorNodeController::ApplyDraftMutationToAdapter(
    const altraw::EditorNodeGraphDraftMutation& mutation) -> bool {
  if (graph_adapter_ == nullptr || graph_adapter_->graph() == nullptr) {
    return true;
  }
  if (mutation.mixer_layout_changed) {
    if (applyToGraph(graph_adapter_.data())) {
      ApplyLayoutToAdapter();
      ApplyLiveSelectionToAdapter();
      return true;
    }
    draft_->RestoreLastMutation();
    ApplyLayoutToAdapter();
    if (draft_->DeltaEmpty()) DiscardDraft();
    return false;
  }
  const auto result = graph_adapter_->ApplyMutation(mutation);
  if (result.succeeded) {
    return true;
  }
  if (draft_ != nullptr) {
    draft_->RestoreLastMutation();
    if (draft_->DeltaEmpty()) DiscardDraft();
  }
  SetLastError(result.error);
  return false;
}

auto EditorNodeController::MaybeSubmitDraft() -> bool {
  if (draft_ == nullptr) {
    return true;
  }
  if (!draft_->SubmissionValid()) {
    SetLastError({});
    emit DraftStateChanged();
    emit ActionAvailabilityChanged();
    return true;
  }
  if (draft_->DeltaEmpty()) {
    DiscardDraft();
    SetLastError({});
    if (graph_adapter_ && graph_adapter_->graph()) ApplyBoundGraph();
    emit ActionAvailabilityChanged();
    return true;
  }
  auto       change = draft_->MakeChange();
  const auto result = session_->SubmitNodeGraphTopologyEdit(change);
  if (altraw::EditorSessionResultIsFailure(result.kind)) {
    SetLastError(QString::fromStdString(result.message));
    emit DraftStateChanged();
    return false;
  }
  // A synchronous history notification can already have published the committed graph.
  if (!draft_) return true;
  QString    projection_error;
  const auto committed_document = session_ != nullptr ? session_->pipeline_document() : nullptr;
  if (result.kind == EditorSessionResultKind::Accepted && result.operation_id &&
      committed_document && draft_->MatchesBase(*committed_document)) {
    pending_draft_operation_ = result.operation_id;
    return true;
  }
  if (!committed_document) {
    ClearSnapshot();
    SetLastError(tr("No editable node graph is available"));
    return true;
  }
  try {
    AdoptCommittedDocument(*committed_document);
  } catch (const std::exception& ex) {
    DiscardDraft();
    SetLastError(QString::fromUtf8(ex.what()));
    return true;
  }
  if (graph_adapter_ != nullptr) {
    const auto promoted = graph_adapter_->PromoteCommittedSnapshot(snapshot_);
    if (!promoted.succeeded) {
      if (!promoted.error.isEmpty()) {
        projection_error = promoted.error;
        SetLastError(projection_error);
      }
      QueueProjectionApply();
    } else {
      ApplyLiveSelectionToAdapter();
    }
  }
  if (projection_error.isEmpty()) {
    SetLastError({});
  }
  emit SnapshotChanged();
  emit snapshotChanged();
  emit ActionAvailabilityChanged();
  return true;
}

void EditorNodeController::SelectAt(int index) {
  if (!HasActiveGraph() || index < 0 || index >= static_cast<int>(ActiveNodes().size())) {
    return;
  }
  selectNode(NodeIdToQString(ActiveNodes()[static_cast<std::size_t>(index)].node_id));
}

auto EditorNodeController::PathNeighbor(int direction) const -> int {
  const auto* node = NodeFor(selected_node_id_);
  if (!node) return direction < 0 ? 0 : int(ActiveNodes().size()) - 1;
  int next = -1;
  for (const auto& edge : ActiveEdges()) {
    if (direction < 0 ? edge.destination_node_id != selected_node_id_
                      : edge.source_node_id != selected_node_id_)
      continue;
    const auto& candidate = direction < 0 ? edge.source_node_id : edge.destination_node_id;
    if (candidate == path_branch_) return IndexOf(candidate);
    if (next < 0 || (direction < 0 && !node->mixer_inputs.empty() &&
                     edge.destination_port_id == node->mixer_inputs.front()))
      next = IndexOf(candidate);
  }
  return next;
}

void EditorNodeController::selectPreviousBackboneNode() {
  const int next = PathNeighbor(-1);
  if (next >= 0) {
    path_branch_ = selected_node_id_;
    SelectAt(next);
  }
}

void EditorNodeController::selectNextBackboneNode() {
  const int next = PathNeighbor(1);
  if (next >= 0) {
    path_branch_ = selected_node_id_;
    SelectAt(next);
  }
}

void EditorNodeController::selectSibling(int step, bool extend) {
  for (const auto& edge : ActiveEdges()) {
    if (edge.source_node_id != selected_node_id_) continue;
    const auto* mixer = NodeFor(edge.destination_node_id);
    if (!mixer || mixer->mixer_inputs.empty()) continue;
    const auto& inputs = mixer->mixer_inputs;
    const auto  at     = std::find(inputs.begin(), inputs.end(), edge.destination_port_id);
    if (at == inputs.end()) continue;
    const auto next = int(at - inputs.begin()) + (step < 0 ? -1 : 1);
    if (next < 0 || next >= int(inputs.size())) return;
    for (const auto& sibling : ActiveEdges()) {
      if (sibling.destination_node_id == mixer->node_id &&
          sibling.destination_port_id == inputs[next]) {
        const int index = IndexOf(sibling.source_node_id);
        if (extend)
          ExtendTo(index);
        else
          SelectAt(index);
        return;
      }
    }
  }
}

void EditorNodeController::SelectByKind(EditorNodeKind kind) {
  if (!HasActiveGraph()) {
    return;
  }
  for (const auto& node : ActiveNodes()) {
    if (node.node_kind == kind) {
      selectNode(NodeIdToQString(node.node_id));
      return;
    }
  }
}

void EditorNodeController::selectDevelop() { SelectByKind(EditorNodeKind::Develop); }

void EditorNodeController::selectDrt() { SelectByKind(EditorNodeKind::Drt); }

void RegisterEditorNodeQmlTypes() {
  RegisterShortcutRegistryQmlType();
  qmlRegisterType<EditorNodeController>("Alcedo.Main", 1, 0, "EditorNodeController");
  qmlRegisterType<EditorNodeLayoutStore>("Alcedo.Main", 1, 0, "EditorNodeLayoutStore");
  qmlRegisterType<AlcedoQanGraph>("Alcedo.Main", 1, 0, "AlcedoQanGraph");
}

}  // namespace altraw::ui
