//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "app/document_transfer_planner.hpp"

#include <QUuid>
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "app/document_transfer.hpp"
#include "app/editor_aldrt_fields.hpp"
#include "app/editor_pipeline_command_service.hpp"
#include "app/pipeline_document_history.hpp"
#include "app/pipeline_history_applier.hpp"
#include "app/transfer_scene_path.hpp"
#include "edit/graph/adjustment_ownership.hpp"
#include "edit/graph/aldrt_params.hpp"
#include "edit/graph/color_grade_node_model.hpp"
#include "edit/graph/drt_node_model.hpp"
#include "edit/graph/film_format.hpp"
#include "edit/graph/mixer_node_model.hpp"
#include "edit/graph/pipeline_graph_commands.hpp"
#include "edit/mask/ai_mask_asset_references.hpp"
#include "edit/mask/mask_model.hpp"
#include "edit/operators/models/adjustment_catalog.hpp"
#include "edit/operators/models/builtin_type_ids.hpp"
#include "edit/runtime/graph_compiler.hpp"
#include "edit/runtime/vulkan/vulkan_develop_pass.hpp"
#include "edit/runtime/vulkan/vulkan_repair_pass.hpp"
#include "type/hash_type.hpp"

namespace altraw {
namespace {

TransferIdentitySource* g_identity_for_testing = nullptr;

[[noreturn]] void       Fail(std::string message) { throw std::runtime_error(std::move(message)); }

auto OccupiedIdentities(const PipelineDocument& document) -> std::set<std::string> {
  std::set<std::string> occupied;
  for (const auto& node : document.Graph().Nodes()) {
    occupied.insert(std::string{node->Id().Value()});
    if (const auto* grade = dynamic_cast<const ColorGradeNodeModel*>(node.get())) {
      for (std::size_t index = 0; index < grade->AdjustmentCount(); ++index) {
        occupied.insert(std::string{grade->AdjustmentIdAt(index).Value()});
      }
      for (const auto& mask : grade->Masks()) {
        occupied.insert(std::string{mask.id.Value()});
      }
    }
    if (const auto* drt = dynamic_cast<const DrtNodeModel*>(node.get())) {
      for (std::size_t index = 0; index < drt->AdjustmentCount(); ++index) {
        occupied.insert(std::string{drt->AdjustmentIdAt(index).Value()});
      }
    }
  }
  return occupied;
}

void CollectSourceIdentities(const AdjustmentTransferPackage& package,
                             std::set<std::string>*           occupied) {
  if (package.scene_) {
    for (const auto& id : package.scene_->order) occupied->insert(std::string{id.Value()});
  }
  for (const auto& grade : package.color_grades_) {
    occupied->insert(std::string{grade.source_node_id.Value()});
    for (const auto& adjustment : grade.adjustments) {
      occupied->insert(std::string{adjustment.source_id.Value()});
    }
    if (grade.masks.has_value()) {
      for (const auto& mask : *grade.masks) {
        occupied->insert(std::string{mask.id.Value()});
      }
    }
  }
  for (const auto& adjustment : package.drt_post_.adjustments) {
    occupied->insert(std::string{adjustment.source_id.Value()});
  }
}

void RejectCollision(const std::string& id, const std::set<std::string>& occupied,
                     const char* kind) {
  if (id.empty()) {
    Fail(std::string{kind} + " identity must not be empty");
  }
  if (occupied.contains(id)) {
    Fail(std::string{"Paste identity collision: "} + kind + " '" + id + "'");
  }
}

class DefaultTransferIdentitySource final : public TransferIdentitySource {
 public:
  explicit DefaultTransferIdentitySource(bool graph) : prefix_(graph ? "node." : "grade.") {}
  auto NextNodeId() -> NodeId override { return NodeId{prefix_ + Token()}; }
  auto NextAdjustmentInstanceId(const NodeId& node_id, const OperatorTypeId& type)
      -> AdjustmentInstanceId override {
    auto id = MakeAdjustmentInstanceId(node_id, type);
    if (used_.insert(std::string{id.Value()}).second) {
      return id;
    }
    return AdjustmentInstanceId{std::string{id.Value()} + "." + Token()};
  }
  auto NextMaskId() -> MaskId override { return MaskId{"mask." + Token()}; }
#ifdef ALCEDO_ENABLE_BRUSH_MASK
  auto NextStrokeId() -> StrokeId override { return StrokeId{"stroke." + Token()}; }
#endif

 private:
  auto Token() -> std::string {
    const auto now =
        static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    const std::uint64_t payload[2] = {now, seq_++};
    return Hash128::Compute(payload, sizeof(payload)).ToString().substr(0, 12);
  }

  std::string           prefix_;
  std::uint64_t         seq_ = 1;
  std::set<std::string> used_;
};

/**
 * @brief One remapped sparse Grade entry plus its materialized node JSON.
 *
 * The materialized node starts from the values of its target base Grade (see
 * @ref RemapGradeEntry), then applies only the selected source values, so
 * unselected fields keep the base values.
 */
struct RemappedGradeEntry {
  TransferColorGradeValue value;
  nlohmann::json          node;
};

/// The default Color Grade of @p root on its image backbone, or null.
auto RootDefaultGrade(const PipelineDocument& root) -> const ColorGradeNodeModel* {
  for (const auto* grade : ColorGradesOnImageBackbone(root)) {
    if (grade->Id() == root.DefaultGradeId()) {
      return grade;
    }
  }
  return nullptr;
}

/**
 * @brief Materialize one selected source Grade.
 *
 * A complete graph supplies its own ordered instances, default identity and protection.
 * For serial selections, the entry that becomes the
 * target default Grade replaces the root default Grade, so it starts from the
 * enabled, mix, and adjustment values of @p base (that root Grade, for example
 * the product Default look of an imported photo). Every other entry has no
 * target counterpart and starts from clean catalog values, like a Grade added in
 * the editor. The selected source values then overwrite the start values; an
 * unselected item keeps them.
 *
 * @p becomes_default marks the entry that establishes the target default Grade.
 * That Grade receives the required default deletion protection; every other
 * Grade keeps its transferred protection value.
 */
auto RemapGradeEntry(const TransferColorGradeValue& grade, TransferIdentitySource& identity,
                     std::set<std::string>* occupied, bool becomes_default,
                     const ColorGradeNodeModel* base, bool whole_graph) -> RemappedGradeEntry {
  const auto new_node = identity.NextNodeId();
  RejectCollision(std::string{new_node.Value()}, *occupied, "NodeId");
  occupied->insert(std::string{new_node.Value()});

  auto clean = whole_graph ? std::make_unique<ColorGradeNodeModel>(new_node)
                           : ColorGradeNodeModel::MakeClean(new_node);
  clean->SetDisplayName(grade.display_name);
  clean->SetDeletionProtected((!whole_graph && becomes_default) || grade.deletion_protected);
  if (becomes_default && base != nullptr) {
    clean->SetEnabled(base->Enabled());
    clean->SetMix(base->Mix());
    for (std::size_t index = 0; index < base->AdjustmentCount(); ++index) {
      const auto& base_adjustment = base->AdjustmentAt(index);
      if (auto* model = clean->FindAdjustmentByType(base_adjustment.Type())) {
        model->LoadJson(base_adjustment.ToJson());
      }
    }
  }
  if (grade.enabled.has_value()) {
    clean->SetEnabled(*grade.enabled);
  }
  if (grade.mix.has_value()) {
    clean->SetMix(*grade.mix);
  }

  RemappedGradeEntry remapped;
  remapped.value.display_name       = grade.display_name;
  remapped.value.enabled            = grade.enabled;
  remapped.value.mix                = grade.mix;
  remapped.value.expression         = grade.expression;
  remapped.value.source_node_id     = new_node;
  remapped.value.deletion_protected = clean->DeletionProtected();
  remapped.value.adjustments.reserve(grade.adjustments.size());
  for (const auto& adjustment : grade.adjustments) {
    if (whole_graph) {
      // A complete Grade can contain several instances of the same type in user order.
      auto id = identity.NextAdjustmentInstanceId(new_node, adjustment.type);
      RejectCollision(std::string{id.Value()}, *occupied, "AdjustmentInstanceId");
      occupied->insert(std::string{id.Value()});
      auto model = BuiltinAdjustmentCatalog::Instance().CreateDefault(adjustment.type);
      model->LoadJson(adjustment.params);
      clean->InsertAdjustment(clean->AdjustmentCount(), id, std::move(model));
      remapped.value.adjustments.push_back({std::move(id), adjustment.type, adjustment.params});
      continue;
    }
    auto* model = clean->FindAdjustmentByType(adjustment.type);
    if (model == nullptr) {
      Fail("clean Color Grade cannot place transfer adjustment type '" +
           std::string{adjustment.type.Text()} + "'");
    }
    try {
      model->LoadJson(adjustment.params);
    } catch (const std::exception& e) {
      Fail("transfer adjustment params failed to load for '" + std::string{adjustment.type.Text()} +
           "': " + e.what());
    }
    const auto* new_id = clean->FindAdjustmentIdByType(adjustment.type);
    occupied->insert(std::string{new_id->Value()});
    remapped.value.adjustments.push_back({*new_id, adjustment.type, adjustment.params});
  }

  if (grade.masks.has_value()) {
    std::map<MaskId, MaskId> ids;
    remapped.value.masks = std::vector<MaskModel>{};
    std::size_t index    = 0;
    for (auto mask : *grade.masks) {
      const auto new_mask = identity.NextMaskId();
      RejectCollision(std::string{new_mask.Value()}, *occupied, "MaskId");
      occupied->insert(std::string{new_mask.Value()});
      ids.emplace(mask.id, new_mask);
      mask.id = new_mask;
      clean->AddMask(mask, index++);
      remapped.value.masks->push_back(std::move(mask));
    }
    for (auto& term : remapped.value.expression) {
      if (term.op == MaskOp::Leaf) term.mask = ids.at(term.mask);
    }
    clean->SetMaskExpression(remapped.value.expression);
  }
  remapped.node = clean->ToJson();
  return remapped;
}

auto DrtFieldKeyForType(const OperatorTypeId& type) -> std::string {
  if (type == type_ids::Clarity()) {
    return "clarity";
  }
  if (type == type_ids::Sharpen()) {
    return "sharpen";
  }
  if (type == type_ids::Halation()) {
    return "halation";
  }
  if (type == type_ids::FilmGrain()) {
    return "film_grain";
  }
  Fail("Unsupported DRT/Post adjustment type: " + std::string{type.Text()});
}

void AppendDrtParameterChanges(const PipelineDocument& root, const TransferDrtPostValue& drt_post,
                               std::vector<PipelineEditChange>* changes) {
  if (drt_post.Empty()) {
    return;
  }
  const auto* drt = root.Drt();
  if (drt == nullptr) {
    Fail("Target root is missing DRT");
  }
  std::string error;
  if (drt_post.params.has_value()) {
    // The package holds the stored DRT params: the output transform, the diffusion strength, the
    // film format, and the ALDRT values. History records them as editor fields of their own:
    // "odt" (output transform only), "diffusion" ({"strength"}), "film_format"
    // ({"film_format"}), and one field for each ALDRT value ({"<key of params.aldrt>"}), so each
    // field that differs gets its own change. A package made before the film format reads 35mm,
    // and one made before ALDRT has the stored default ALDRT values. A package made before ALDRT
    // applies as an ALDRT document: its method `open_drt` reads as ALDRT, and its OpenDRT object
    // is not written, so the `odt` change writes `aldrt` (ALDRT plan, section 2.3, rules 5 and 7).
    DrtParamsModel package_params;
    package_params.LoadJson(*drt_post.params);
    DrtParameterUpdate without_stored_open_drt;
    without_stored_open_drt.stored_open_drt_json = std::optional<nlohmann::json>{};
    package_params.ApplyUpdate(std::move(without_stored_open_drt));
    std::vector<std::pair<std::string, nlohmann::json>> fields = {
        {"odt", package_params.OutputTransformJson()},
        {"diffusion", nlohmann::json{{"strength", package_params.DiffusionStrength()}}},
        {"film_format",
         nlohmann::json{{"film_format", std::string{FilmFormatId(package_params.FilmFormat())}}}},
    };
    const AldrtParams package_aldrt = package_params.Aldrt();
    for (const auto& aldrt : kAldrtFields) {
      fields.emplace_back(std::string{aldrt.field_key},
                          nlohmann::json{{std::string{EditorAldrtModelKey(aldrt)},
                                          AldrtFieldValue(package_aldrt, aldrt.aldrt_field)}});
    }
    for (const auto& [field_key, after_value] : fields) {
      EditorParameterTarget target;
      target.owner_kind = EditorParameterOwnerKind::DrtPost;
      target.node_id    = drt->Id();
      target.field_key  = field_key;
      nlohmann::json before_value;
      if (!ReadEditorParameterJson(root, target, &before_value, &error)) {
        Fail(error.empty() ? "Failed to read target DRT " + field_key : error);
      }
      if (before_value.dump() == after_value.dump()) {
        continue;
      }
      SetParameterChange change;
      change.target         = ToPipelineParameterTarget(target);
      change.before_value   = std::move(before_value);
      change.after_value    = after_value;
      change.before_enabled = true;
      change.after_enabled  = true;
      changes->push_back(std::move(change));
    }
  }

  std::map<std::string, const nlohmann::json*> incoming;
  for (const auto& item : drt_post.adjustments) {
    incoming.emplace(std::string{item.type.Text()}, &item.params);
  }
  for (std::size_t index = 0; index < drt->AdjustmentCount(); ++index) {
    const auto& model = drt->AdjustmentAt(index);
    const auto  found = incoming.find(std::string{model.Type().Text()});
    if (found == incoming.end()) {
      continue;
    }
    EditorParameterTarget target;
    target.owner_kind             = EditorParameterOwnerKind::DrtPost;
    target.node_id                = drt->Id();
    target.adjustment_instance_id = drt->AdjustmentIdAt(index);
    target.field_key              = DrtFieldKeyForType(model.Type());
    nlohmann::json before;
    if (!ReadEditorParameterJson(root, target, &before, &error)) {
      Fail(error.empty() ? "Failed to read target DRT/Post adjustment" : error);
    }
    if (before.dump() == found->second->dump()) {
      continue;
    }
    SetParameterChange change;
    change.target         = ToPipelineParameterTarget(target);
    change.before_value   = std::move(before);
    change.after_value    = *found->second;
    change.before_enabled = true;
    change.after_enabled  = true;
    changes->push_back(std::move(change));
  }
}

/// One SetParameter change for @p target when the selected value differs from
/// the target root. Develop fields compare and store only owned keys, so the
/// target camera profile and as-shot white balance are never rewritten.
void AppendParameterChange(const PipelineDocument& root, const EditorParameterTarget& target,
                           const nlohmann::json& selected_value,
                           std::vector<PipelineEditChange>* changes) {
  nlohmann::json before;
  std::string    error;
  if (!ReadEditorParameterJson(root, target, &before, &error)) {
    Fail(error.empty() ? "Failed to read target " + target.field_key : error);
  }
  auto before_owned = FieldOwnedParameterJson(target.field_key, before);
  auto after_owned  = FieldOwnedParameterJson(target.field_key, selected_value);
  if (before_owned.dump() == after_owned.dump()) {
    return;
  }
  SetParameterChange change;
  change.target         = ToPipelineParameterTarget(target);
  change.before_value   = std::move(before_owned);
  change.after_value    = std::move(after_owned);
  change.before_enabled = true;
  change.after_enabled  = true;
  changes->push_back(std::move(change));
}

void AppendDevelopParameterChanges(const PipelineDocument& root, const TransferDevelopValue& develop,
                                   std::vector<PipelineEditChange>* changes) {
  if (develop.Empty()) {
    return;
  }
  const auto* node = root.Develop();
  if (node == nullptr) {
    Fail("Target root is missing Develop");
  }
  const std::pair<const char*, const std::optional<nlohmann::json>*> fields[] = {
      {"raw_decode", &develop.raw_decode},
      {"color_temp", &develop.color_temp},
      {"lens_calib", &develop.lens_calib},
  };
  for (const auto& [field_key, value] : fields) {
    if (!value->has_value()) {
      continue;
    }
    EditorParameterTarget target;
    target.owner_kind = EditorParameterOwnerKind::Develop;
    target.node_id    = node->Id();
    target.field_key  = field_key;
    AppendParameterChange(root, target, **value, changes);
  }
  if (develop.geometry.has_value()) {
    EditorParameterTarget target;
    target.owner_kind = EditorParameterOwnerKind::Document;
    target.field_key  = "crop_rotate";
    AppendParameterChange(root, target, *develop.geometry, changes);
  }
}

/// Bind every source endpoint once. Mixer ports are local to their owner, so keep their IDs
/// and priority. A missing owner or a duplicate position cannot describe a complete scene.
void RemapScene(const AdjustmentTransferPackage& source, const PipelineDocument& root,
                TransferIdentitySource& identity, std::set<std::string>& occupied,
                AdjustmentTransferPackage& target) {
  const auto& original    = *source.scene_;
  auto&       scene       = target.scene_.emplace();
  scene.develop           = root.Develop()->Id();
  scene.drt               = root.Drt()->Id();
  scene.next_grade_number = std::max(original.next_grade_number, root.NextColorGradeNameNumber());
  std::map<NodeId, NodeId> ids{{original.develop, scene.develop}, {original.drt, scene.drt}};
  for (std::size_t i = 0; i < source.color_grades_.size(); ++i)
    ids.emplace(source.color_grades_[i].source_node_id, target.color_grades_[i].source_node_id);
  for (const auto& mixer : original.mixers) {
    const auto id = identity.NextNodeId();
    RejectCollision(std::string{id.Value()}, occupied, "Mixer");
    occupied.insert(std::string{id.Value()});
    ids.emplace(mixer->Id(), id);
    std::vector<PortId> ports;
    for (const auto& input : mixer->InputPorts()) ports.push_back(input.id);
    scene.mixers.push_back(std::make_shared<MixerNodeModel>(id, std::move(ports), mixer->Mode()));
  }
  const auto resolve = [&](const NodeId& id) -> const NodeId& {
    const auto it = ids.find(id);
    if (it == ids.end()) Fail("Unknown graph owner: " + std::string{id.Value()});
    return it->second;
  };
  // The two retained endpoints precede the inserted nodes in the target document.
  for (const auto& node : root.Graph().Nodes()) {
    if (node->Id() == scene.develop || node->Id() == scene.drt) scene.order.push_back(node->Id());
  }
  std::set<NodeId> seen;
  for (const auto& id : original.order) {
    if (!seen.insert(id).second) Fail("Duplicate node in graph order");
    if (id != original.develop && id != original.drt) scene.order.push_back(resolve(id));
  }
  if (seen.size() != ids.size()) Fail("Incomplete node order in graph package");
  for (const auto& edge : original.edges)
    scene.edges.push_back(
        {resolve(edge.from_node), edge.from_port, resolve(edge.to_node), edge.to_port});
  for (auto& item : target.drt_post_.adjustments) {
    const auto* id = root.Drt()->FindAdjustmentIdByType(item.type);
    if (!id) Fail("Missing target Post adjustment: " + std::string{item.type.Text()});
    item.source_id = *id;
  }
}

/// The existing Add change owns default identity. Clear the root with exact Undo indices,
/// establish that Grade on the endpoint edge, then wire the entire scene in one topology edit.
/// All three changes are private to the same Paste commit.
auto BuildGraphPaste(const PipelineDocument& root, const AdjustmentTransferPackage& package,
                     std::vector<nlohmann::json> grades) -> PipelineEditBatch {
  const auto&                     scene = *package.scene_;
  std::vector<PipelineEditChange> changes;
  AppendDevelopParameterChanges(root, package.develop_, &changes);
  NodeGraphTopologyChange clear;
  clear.before_next_color_grade_name_number = root.NextColorGradeNameNumber();
  clear.after_next_color_grade_name_number  = scene.next_grade_number;
  clear.removed_default_grade_id            = root.DefaultGradeId();
  const auto& nodes                         = root.Graph().Nodes();
  for (std::uint32_t i = 0; i < nodes.size(); ++i) {
    if (nodes[i]->Id() != scene.develop && nodes[i]->Id() != scene.drt)
      clear.removed_nodes.push_back({nodes[i]->ToJson(), i});
  }
  const auto& edges = root.Graph().Edges();
  for (std::uint32_t i = 0; i < edges.size(); ++i)
    clear.disconnected_edges.push_back({ToPipelineSceneEdge(edges[i]), i});
  const PortId            image{"image"};
  const PipelineSceneEdge direct{scene.develop, image, scene.drt, image};
  clear.connected_edges.push_back({direct, 0});
  changes.emplace_back(std::move(clear));

  std::map<NodeId, nlohmann::json> values;
  for (std::size_t i = 0; i < grades.size(); ++i)
    values.emplace(package.color_grades_[i].source_node_id, std::move(grades[i]));
  for (const auto& mixer : scene.mixers) values.emplace(mixer->Id(), mixer->ToJson());
  NodeGraphTopologyChange wire;
  wire.before_next_color_grade_name_number = scene.next_grade_number;
  wire.after_next_color_grade_name_number  = scene.next_grade_number;
  const auto& primary                      = package.default_grade_id_;
  if (primary.Empty()) {
    wire.disconnected_edges.push_back({direct, 0});
  } else {
    AddColorGradeChange add;
    add.node_id                             = primary;
    add.node                                = std::move(values.at(primary));
    add.establishes_default_grade           = true;
    add.predecessor_id                      = scene.develop;
    add.successor_id                        = scene.drt;
    add.incoming_edge                       = {scene.develop, image, primary, image};
    add.outgoing_edge                       = {primary, image, scene.drt, image};
    add.before_next_color_grade_name_number = scene.next_grade_number;
    add.after_next_color_grade_name_number  = scene.next_grade_number;
    wire.disconnected_edges                 = {{add.incoming_edge, 0}, {add.outgoing_edge, 1}};
    changes.emplace_back(std::move(add));
  }
  // Both target endpoints stay in place. Keep the captured order of all Grades and Mixers.
  std::uint32_t index = 2;
  for (const auto& id : scene.order) {
    if (id == scene.develop || id == scene.drt) continue;
    if (id != primary) wire.inserted_nodes.push_back({std::move(values.at(id)), index});
    ++index;
  }
  for (std::uint32_t i = 0; i < scene.edges.size(); ++i)
    wire.connected_edges.push_back({ToPipelineSceneEdge(scene.edges[i]), i});
  changes.emplace_back(std::move(wire));
  AppendDrtParameterChanges(root, package.drt_post_, &changes);
  auto        batch     = MakePasteBatch(std::move(changes));
  // Check the actual replay path before either caller creates a Version or writes the journal.
  auto        candidate = ClonePipelineDocument(root);
  std::string error;
  if (!ApplyPipelineEditBatch(candidate, batch, PipelineEditApplyDirection::Forward, &error))
    Fail(error);
  return batch;
}

auto BuildPasteBatch(const PipelineDocument&            root,
                     const std::vector<nlohmann::json>& materialized_grades,
                     const TransferDevelopValue&        develop,
                     const TransferDrtPostValue& drt_post, const NodeId& default_grade_id)
    -> PipelineEditBatch {
  auto                            working = ClonePipelineDocument(root);
  std::vector<PipelineEditChange> changes;
  AppendDevelopParameterChanges(root, develop, &changes);
  if (!materialized_grades.empty()) {
    if (default_grade_id.Empty()) {
      Fail("selective paste requires one default Grade identity");
    }
    std::vector<NodeId> existing;
    for (const auto* grade : ColorGradesOnImageBackbone(working)) {
      existing.push_back(grade->Id());
    }
    if (existing.empty()) {
      Fail("Target root has no Color Grade to replace");
    }
    for (auto it = existing.rbegin(); it != existing.rend(); ++it) {
      auto       change = CaptureRemoveColorGradeChange(working, *it);
      const auto errors = RemoveColorGradeAndBridge(working, *it);
      if (!errors.empty()) {
        Fail(errors.front().message);
      }
      changes.emplace_back(std::move(change));
    }
    if (!working.DefaultGradeId().Empty()) {
      Fail("Target root default Grade is not on the image backbone");
    }

    const auto* drt = working.Drt();
    if (!working.Develop() || !drt) {
      Fail("Target root is missing Develop or DRT");
    }
    for (const auto& node : materialized_grades) {
      const auto* input = FindSceneImagePredecessor(working.Graph(), drt->Id());
      if (!input) Fail("Paste requires one scene input at DRT");
      const NodeId        new_id{node.at("id").get<std::string>()};
      AddColorGradeChange change;
      change.node_id                   = new_id;
      change.establishes_default_grade = new_id == default_grade_id;
      change.node                      = node;
      change.predecessor_id            = input->from_node;
      change.successor_id              = input->to_node;
      change.incoming_edge = {input->from_node, input->from_port, new_id, PortId{"image"}};
      change.before_next_color_grade_name_number = working.NextColorGradeNameNumber();
      change.after_next_color_grade_name_number  = working.NextColorGradeNameNumber();
      change.outgoing_edge = {new_id, PortId{"image"}, input->to_node, input->to_port};
      const auto errors =
          InsertColorGradeFromJson(working, change.node, ToGraphEdge(change.incoming_edge),
                                   ToGraphEdge(change.outgoing_edge));
      if (!errors.empty()) {
        Fail(errors.front().message);
      }
      if (change.establishes_default_grade) {
        working.SetDefaultGradeId(new_id);
      }
      changes.emplace_back(std::move(change));
    }
  }
  AppendDrtParameterChanges(root, drt_post, &changes);
  if (changes.empty()) {
    Fail("transfer package produces no changes on the target document");
  }
  return MakePasteBatch(std::move(changes));
}

}  // namespace

auto CountingTransferIdentitySource::NextNodeId() -> NodeId {
  return NodeId{"grade.t" + std::to_string(next_node_++)};
}

auto CountingTransferIdentitySource::NextAdjustmentInstanceId(const NodeId&         node_id,
                                                              const OperatorTypeId& type)
    -> AdjustmentInstanceId {
  return MakeAdjustmentInstanceId(node_id, type);
}

auto CountingTransferIdentitySource::NextMaskId() -> MaskId {
  return MaskId{"mask.t" + std::to_string(next_mask_++)};
}

#ifdef ALCEDO_ENABLE_BRUSH_MASK
auto CountingTransferIdentitySource::NextStrokeId() -> StrokeId {
  return StrokeId{"stroke.t" + std::to_string(next_stroke_++)};
}
#endif

void SetDocumentTransferIdentitySourceForTesting(TransferIdentitySource* source) {
  g_identity_for_testing = source;
}

auto DocumentTransferPlanner::SelectSpots(const PipelineDocument&      source,
                                          std::span<const std::string> ids) -> std::vector<Spot> {
  std::set<std::string_view> wanted(ids.begin(), ids.end());
  if (wanted.empty() || wanted.size() != ids.size()) Fail("Select each spot once");
  std::vector<Spot> spots;
  for (const auto& op : source.Repairs()) {
    if (!wanted.erase(op.Id())) continue;
    if (!op.Enabled() || op.Mode() != RepairMode::Heal || op.Target().size() != 1)
      Fail("Select enabled circular Heal repairs only");
    spots.push_back({op.Target().front(), op.Radius()});
  }
  if (!wanted.empty()) Fail("A selected spot is missing");
  return spots;
}

auto DocumentTransferPlanner::PlanSpots(PipelineDocument& replay, const PreparedRawInput& input,
                                        std::span<const Spot> spots) -> PipelineEditBatch {
  if (spots.empty() || spots.size() > kMaxRepairOperations - replay.Repairs().size())
    Fail("Invalid spot count");
  const auto                      plan = GraphCompiler::Compile(replay, input.CompileSource(), {});
  std::vector<PipelineEditChange> changes;
  changes.reserve(spots.size());
  VulkanRenderDevice device;
  device.BeginRender();
  try {
    ExecuteVulkanDevelop(device, plan, input, replay);
    for (const auto& spot : spots) {
      const auto pos = static_cast<std::uint32_t>(replay.Repairs().size());
      const auto match =
          FindRepairSource(device, input, replay, pos, {&spot.center, 1}, spot.radius);
      auto           id     = QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
      auto&          change = changes.emplace_back(RepairChange{
          pos,
                   {},
          RepairOperation{
              std::move(id), {spot.center}, spot.radius, match.source, RepairMode::Heal, true}});
      std::string    error;
      constexpr auto kind = PipelineEditOperationKind::EditRepairs;
      if (!ApplyPipelineEditBatch(
              replay, PipelineEditBatch::Make(kind, {change}, PresentationKeyForOperation(kind)),
              PipelineEditApplyDirection::Forward, &error))
        Fail(error);
    }
    device.EndRender();
    device.WaitIdle();
  } catch (...) {
    device.CancelRender();
    throw;
  }
  constexpr auto kind = PipelineEditOperationKind::EditRepairs;
  return PipelineEditBatch::Make(kind, std::move(changes), PresentationKeyForOperation(kind));
}

auto DocumentTransferPlanner::Plan(const AdjustmentTransferPackage&    package,
                                   const PipelineDocument&             root_document,
                                   const DocumentTransferPasteOptions& options)
    -> PreparedDocumentPaste {
  ValidateDocumentTransfer(package);
  if (package.scene_) {
    if (const auto errors = root_document.Graph().Validate(); !errors.empty())
      Fail(errors.front().message);
    if (const auto errors = root_document.Graph().ValidateImageBackbone(); !errors.empty())
      Fail(errors.front().message);
  } else {
    RequireSerialTransferPath(root_document);
  }
#ifdef ALCEDO_ENABLE_BRUSH_MASK
  MaskReferences references;
  // Paste creates independent mask IDs. The immutable stroke chain and raster stay in this project.
  for (const auto& grade : package.color_grades_) {
    if (!grade.masks) continue;
    for (const auto& mask : *grade.masks) {
      if (const auto* brush = std::get_if<BrushMaskSource>(&mask.source)) {
        references.brush.insert(brush->state_key);
      }
    }
  }
  if (!references.brush.empty()) {
    if (!options.project) Fail("Brush paste requires the open project");
    options.project->CheckMaskReferences(references);
  }
#endif
  if (root_document.Develop() == nullptr || root_document.Drt() == nullptr) {
    Fail("target root must contain Develop and DRT");
  }

  DefaultTransferIdentitySource owned_identity(package.scene_.has_value());
  TransferIdentitySource*       identity = options.identity_source;
  if (identity == nullptr && g_identity_for_testing != nullptr) {
    identity = g_identity_for_testing;
  }
  TransferIdentitySource& source   = identity != nullptr ? *identity : owned_identity;

  auto                    occupied = OccupiedIdentities(root_document);
  CollectSourceIdentities(package, &occupied);

  PreparedDocumentPaste prepared;
  prepared.package.color_grades_.reserve(package.color_grades_.size());
  std::vector<nlohmann::json> materialized_grades;
  materialized_grades.reserve(package.color_grades_.size());
  const auto* base = package.scene_ ? nullptr : RootDefaultGrade(root_document);
  for (std::size_t index = 0; index < package.color_grades_.size(); ++index) {
    const auto& grade           = package.color_grades_[index];
    // Only serial selections promote the first Grade when the source default is absent.
    const bool  becomes_default = !package.default_grade_id_.Empty()
                                      ? grade.source_node_id == package.default_grade_id_
                                      : !package.scene_ && index == 0;
    auto        remapped        = RemapGradeEntry(grade, source, &occupied, becomes_default, base,
                                                  package.scene_.has_value());
    materialized_grades.push_back(std::move(remapped.node));
    if (becomes_default) {
      prepared.package.default_grade_id_ = remapped.value.source_node_id;
    }
    prepared.package.color_grades_.push_back(std::move(remapped.value));
  }
  prepared.package.develop_     = package.develop_;
  prepared.package.drt_post_    = package.drt_post_;
  if (package.scene_) {
    RemapScene(package, root_document, source, occupied, prepared.package);
    prepared.batch =
        BuildGraphPaste(root_document, prepared.package, std::move(materialized_grades));
    prepared.package.fingerprint_ = DocumentTransferFingerprint(prepared.package);
    return prepared;
  }
  prepared.package.fingerprint_ = DocumentTransferFingerprint(prepared.package);
  prepared.batch                = BuildPasteBatch(root_document, materialized_grades,
                                                  prepared.package.develop_, prepared.package.drt_post_,
                                                  prepared.package.default_grade_id_);
  return prepared;
}

}  // namespace altraw
