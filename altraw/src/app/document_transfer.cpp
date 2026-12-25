//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "app/document_transfer.hpp"

#ifdef ALCEDO_ENABLE_BRUSH_MASK
#include <QByteArray>
#include <algorithm>
#include <memory>
#include <variant>
#endif
#include <optional>
#include <set>
#include <stdexcept>
#include <utility>

#include "app/adjustment_transfer_package_builder.hpp"
#include "app/editor_adjustment_types.hpp"
#include "app/editor_pipeline_command_service.hpp"
#include "app/pipeline_history_applier.hpp"
#include "edit/graph/adjustment_ownership.hpp"
#include "edit/graph/drt_node_model.hpp"
#include "edit/mask/mask_model.hpp"
#include "edit/operators/models/adjustment_catalog.hpp"
#include "edit/operators/models/json_read.hpp"
#include "type/hash_type.hpp"

namespace altraw {
namespace {

[[noreturn]] void Fail(std::string message) { throw std::runtime_error(std::move(message)); }

auto              RequireObject(const nlohmann::json& json, std::string_view context) -> void {
  if (!json.is_object()) {
    Fail(std::string{context} + " must be a JSON object");
  }
}

void RejectUnknownKeys(const nlohmann::json& json, std::initializer_list<const char*> allowed,
                       std::string_view context) {
  for (const auto& [key, value] : json.items()) {
    bool ok = false;
    for (const char* allowed_key : allowed) {
      if (key == allowed_key) {
        ok = true;
        break;
      }
    }
    if (!ok) {
      Fail(std::string{context} + " has unknown field '" + key + "'");
    }
    (void)value;
  }
}

auto RequireStringField(const nlohmann::json& json, const char* key, std::string_view context)
    -> std::string {
  if (!json.contains(key) || !json.at(key).is_string() || json.at(key).get<std::string>().empty()) {
    Fail(std::string{context} + " requires a non-empty string field '" + key + "'");
  }
  return json.at(key).get<std::string>();
}

// ---------------------------------------------------------------------------
// Canonical v7 JSON
// ---------------------------------------------------------------------------

/// Develop field keys in canonical order, paired with their package member.
struct DevelopFieldSlot {
  const char*                                   field_key;
  std::optional<nlohmann::json> TransferDevelopValue::*member;
};

constexpr DevelopFieldSlot kDevelopFieldSlots[] = {
    {"raw_decode", &TransferDevelopValue::raw_decode},
    {"color_temp", &TransferDevelopValue::color_temp},
    {"lens_calib", &TransferDevelopValue::lens_calib},
};

constexpr const char* kGeometryFieldKey = "crop_rotate";

auto DevelopEntryJson(const TransferDevelopValue& develop) -> nlohmann::json {
  nlohmann::json json = nlohmann::json::object();
  for (const auto& slot : kDevelopFieldSlots) {
    if (const auto& value = develop.*slot.member; value.has_value()) {
      json[slot.field_key] = *value;
    }
  }
  if (develop.geometry.has_value()) {
    json["geometry"] = *develop.geometry;
  }
  return json;
}

auto AdjustmentValueJson(const TransferAdjustmentValue& value) -> nlohmann::json {
  return {{"id", std::string{value.source_id.Value()}},
          {"params", value.params},
          {"type", std::string{value.type.Text()}}};
}

auto ColorGradeEntryJson(const TransferColorGradeValue& grade) -> nlohmann::json {
  nlohmann::json adjustments = nlohmann::json::array();
  for (const auto& adjustment : grade.adjustments) {
    adjustments.push_back(AdjustmentValueJson(adjustment));
  }
  nlohmann::json json{{"id", std::string{grade.source_node_id.Value()}},
                      {"adjustments", std::move(adjustments)},
                      {"deletion_protected", grade.deletion_protected},
                      {"display_name", grade.display_name}};
  if (grade.enabled.has_value()) {
    json["enabled"] = *grade.enabled;
  }
  if (grade.mix.has_value()) {
    json["mix"] = *grade.mix;
  }
  if (grade.masks.has_value()) {
    json["masks"] = GradeMasksToJson(*grade.masks, grade.expression);
  }
  return json;
}

auto DrtPostEntryJson(const TransferDrtPostValue& drt_post) -> nlohmann::json {
  nlohmann::json adjustments = nlohmann::json::array();
  for (const auto& adjustment : drt_post.adjustments) {
    adjustments.push_back(AdjustmentValueJson(adjustment));
  }
  nlohmann::json json{{"adjustments", std::move(adjustments)}};
  if (drt_post.params.has_value()) {
    json["params"] = *drt_post.params;
  }
  return json;
}

auto AdjustmentValueFromJson(const nlohmann::json& json, std::string_view context)
    -> TransferAdjustmentValue {
  RequireObject(json, context);
  RejectUnknownKeys(json, {"id", "params", "type"}, context);
  TransferAdjustmentValue value;
  value.source_id = AdjustmentInstanceId{RequireStringField(json, "id", context)};
  value.type      = OperatorTypeId{RequireStringField(json, "type", context)};
  if (!json.contains("params") || !json.at("params").is_object()) {
    Fail(std::string{context} + " requires object params");
  }
  value.params = json.at("params");
  return value;
}

auto ColorGradeEntryFromJson(const nlohmann::json& json) -> TransferColorGradeValue {
  RequireObject(json, "color grade");
  RejectUnknownKeys(
      json, {"id", "adjustments", "deletion_protected", "display_name", "enabled", "masks", "mix"},
      "color grade");
  TransferColorGradeValue grade;
  grade.source_node_id = NodeId{RequireStringField(json, "id", "color grade")};
  grade.display_name   = RequireStringField(json, "display_name", "color grade");
  if (!json.contains("deletion_protected") || !json.at("deletion_protected").is_boolean()) {
    Fail("color grade requires boolean deletion_protected");
  }
  grade.deletion_protected = json.at("deletion_protected").get<bool>();
  if (json.contains("enabled")) {
    if (!json.at("enabled").is_boolean()) {
      Fail("color grade enabled must be boolean");
    }
    grade.enabled = json.at("enabled").get<bool>();
  }
  if (json.contains("mix")) {
    if (!json.at("mix").is_number()) {
      Fail("color grade mix must be a number");
    }
    grade.mix = json_util::ToFloat(json.at("mix"), "color grade mix");
  }
  if (!json.contains("adjustments") || !json.at("adjustments").is_array()) {
    Fail("color grade requires an adjustments array");
  }
  for (const auto& item : json.at("adjustments")) {
    grade.adjustments.push_back(AdjustmentValueFromJson(item, "color grade adjustment"));
  }
  if (json.contains("masks")) {
    grade.masks = GradeMasksFromJson(json.at("masks"), grade.expression);
  }
  return grade;
}

auto DrtPostEntryFromJson(const nlohmann::json& json) -> TransferDrtPostValue {
  RequireObject(json, "drt_post");
  RejectUnknownKeys(json, {"adjustments", "params"}, "drt_post");
  TransferDrtPostValue drt_post;
  if (!json.contains("adjustments") || !json.at("adjustments").is_array()) {
    Fail("drt_post requires an adjustments array");
  }
  for (const auto& item : json.at("adjustments")) {
    drt_post.adjustments.push_back(AdjustmentValueFromJson(item, "drt_post adjustment"));
  }
  if (json.contains("params")) {
    if (!json.at("params").is_object()) {
      Fail("drt_post params must be a JSON object");
    }
    drt_post.params = json.at("params");
  }
  return drt_post;
}

auto DevelopEntryFromJson(const nlohmann::json& json) -> TransferDevelopValue {
  RequireObject(json, "develop");
  RejectUnknownKeys(json, {"raw_decode", "color_temp", "lens_calib", "geometry"}, "develop");
  TransferDevelopValue develop;
  for (const auto& slot : kDevelopFieldSlots) {
    if (!json.contains(slot.field_key)) {
      continue;
    }
    if (!json.at(slot.field_key).is_object()) {
      Fail(std::string{"develop "} + slot.field_key + " must be a JSON object");
    }
    develop.*slot.member = json.at(slot.field_key);
  }
  if (json.contains("geometry")) {
    if (!json.at("geometry").is_object()) {
      Fail("develop geometry must be a JSON object");
    }
    develop.geometry = json.at("geometry");
  }
  return develop;
}

/// Checks each present Develop value by applying it to a clean default document
/// through the same parameter write path Paste uses.
void ValidateDevelopEntry(const TransferDevelopValue& develop) {
  if (develop.Empty()) {
    return;
  }
  auto        document = CreateDefaultPipelineDocument();
  const auto* node     = document.Develop();
  if (node == nullptr) {
    Fail("transfer Develop validation requires a Develop node");
  }
  std::string error;
  for (const auto& slot : kDevelopFieldSlots) {
    const auto& value = develop.*slot.member;
    if (!value.has_value()) {
      continue;
    }
    const auto* owned_keys = DevelopFieldOwnedKeys(slot.field_key);
    if (value->empty()) {
      Fail(std::string{"transfer Develop "} + slot.field_key + " must not be empty");
    }
    for (const auto& [key, item] : value->items()) {
      (void)item;
      bool owned = false;
      for (const auto owned_key : *owned_keys) {
        owned = owned || key == owned_key;
      }
      if (!owned) {
        Fail(std::string{"transfer Develop "} + slot.field_key + " has unowned field '" + key +
             "'");
      }
    }
    EditorParameterTarget target;
    target.owner_kind = EditorParameterOwnerKind::Develop;
    target.node_id    = node->Id();
    target.field_key  = slot.field_key;
    if (!ApplyEditorParameterPatch(document, target, *value, &error)) {
      Fail(std::string{"transfer Develop "} + slot.field_key + " failed to load: " + error);
    }
  }
  if (develop.geometry.has_value()) {
    EditorParameterTarget target;
    target.owner_kind = EditorParameterOwnerKind::Document;
    target.field_key  = kGeometryFieldKey;
    if (!ApplyEditorParameterPatch(document, target, *develop.geometry, &error)) {
      Fail("transfer geometry failed to load: " + error);
    }
  }
}

#ifdef ALCEDO_ENABLE_BRUSH_MASK
// Each chunk fits the preset reader's 256-byte string limit. Use fixed-size blocks so
// fingerprints do not depend on a compressor or platform.
constexpr std::size_t kChunk = 192;

auto                  EncodeBlocks(std::span<const std::uint8_t> bytes) -> nlohmann::json {
  auto blocks = nlohmann::json::array();
  while (!bytes.empty()) {
    auto block = bytes.first(std::min(kChunk, bytes.size()));
    blocks.push_back(
        QByteArray::fromRawData(reinterpret_cast<const char*>(block.data()), block.size())
            .toBase64()
            .toStdString());
    bytes = bytes.subspan(block.size());
  }
  return blocks;
}

auto DecodeBlocks(const nlohmann::json& blocks, std::size_t limit, std::size_t& remaining)
    -> BrushBytes {
  limit = std::min(limit, remaining);
  if (!blocks.is_array() || blocks.empty() || blocks.size() > (limit + kChunk - 1) / kChunk)
    Fail("Invalid Brush record size");
  BrushBytes bytes;
  bytes.reserve(std::min(limit, blocks.size() * kChunk));
  for (const auto& block : blocks) {
    if (!block.is_string()) Fail("Invalid Brush block");
    const auto& text = block.get_ref<const std::string&>();
    if (text.empty() || text.size() > 256) Fail("Invalid Brush block size");
    const auto data = QByteArray::fromBase64(QByteArray::fromStdString(text),
                                             QByteArray::AbortOnBase64DecodingErrors);
    if (data.isEmpty() || data.toBase64().toStdString() != text ||
        (&block != &blocks.back() && data.size() != kChunk) || bytes.size() + data.size() > limit)
      Fail("Invalid Brush block encoding");
    bytes.insert(bytes.end(), data.begin(), data.end());
  }
  remaining -= bytes.size();
  return bytes;
}

auto BrushRecords(const BrushTransfer& transfer) -> nlohmann::json {
  auto objects = nlohmann::json::object();
  auto tiles   = nlohmann::json::object();
  for (const auto& [key, bytes] : transfer.objects) objects[key] = EncodeBlocks(bytes);
  for (const auto& [key, tile] : transfer.tiles)
    tiles[std::string(key.Value())] = EncodeBlocks(tile->pixels);
  return {{"objects", std::move(objects)}, {"tiles", std::move(tiles)}};
}

auto ReadBrushRecords(const nlohmann::json& records) -> std::shared_ptr<const BrushTransfer> {
  if (!records.is_object() || records.size() != 2 || !records.contains("objects") ||
      !records.contains("tiles") || !records.at("objects").is_object() ||
      !records.at("tiles").is_object() || records.at("objects").empty() ||
      records.at("objects").size() + records.at("tiles").size() > BrushTransfer::kMaxRecords)
    Fail("Invalid Brush records");
  auto result    = std::make_shared<BrushTransfer>();
  auto remaining = BrushTransfer::kMaxBytes;
  for (const auto& [key, blocks] : records.at("objects").items()) {
    if (key.size() != 32) Fail("Invalid Brush object key");
    result->objects.emplace(key, DecodeBlocks(blocks, kMaxBrushObjectBytes, remaining));
  }
  for (const auto& [key, blocks] : records.at("tiles").items()) {
    if (key.size() != 32) Fail("Invalid Brush tile key");
    auto           pixels = DecodeBlocks(blocks, 512 * 512, remaining);
    const unsigned side = pixels.size() == 128 * 128 ? 128 : pixels.size() == 256 * 256 ? 256 : 512;
    if (pixels.size() != side * side) Fail("Invalid Brush tile size");
    auto asset = std::make_shared<const MaskAsset>(
        MaskAsset{MaskAssetKey{key}, {{side, side}, {}}, std::move(pixels)});
    result->tiles.emplace(asset->key, asset);
  }
  return result;
}
#endif

auto CanonicalBody(const AdjustmentTransferPackage& package) -> nlohmann::json {
  nlohmann::json grades = nlohmann::json::array();
  for (const auto& grade : package.color_grades_) {
    grades.push_back(ColorGradeEntryJson(grade));
  }
  nlohmann::json body = {
      {"color_grades", std::move(grades)},
      {"document_format_version", package.document_format_version_},
      {"default_grade_id", package.default_grade_id_.Empty()
                               ? nlohmann::json(nullptr)
                               : nlohmann::json(package.default_grade_id_.Value())},
      {"develop", DevelopEntryJson(package.develop_)},
      {"drt_post", DrtPostEntryJson(package.drt_post_)},
      {"schema",
       package.schema_.empty() ? std::string{kAdjustmentTransferSchema} : package.schema_}};
#ifdef ALCEDO_ENABLE_BRUSH_MASK
  if (package.brushes) body["brush"] = BrushRecords(*package.brushes);
#endif
  return body;
}

auto ComputeFingerprint(const AdjustmentTransferPackage& package) -> std::string {
  const auto dumped = CanonicalBody(package).dump();
  return Hash128::Compute(dumped.data(), dumped.size()).ToString();
}

void ValidateAdjustmentParams(const TransferAdjustmentValue& adjustment, std::string_view context) {
  auto model = BuiltinAdjustmentCatalog::Instance().CreateDefault(adjustment.type);
  if (model == nullptr) {
    Fail(std::string{context} + " has unknown adjustment type '" +
         std::string{adjustment.type.Text()} + "'");
  }
  try {
    model->LoadJson(adjustment.params);
  } catch (const std::exception& e) {
    Fail(std::string{context} + " has invalid params for '" + std::string{adjustment.type.Text()} +
         "': " + e.what());
  }
}

}  // namespace

#ifdef ALCEDO_ENABLE_BRUSH_MASK
auto AdjustmentTransferPackage::BrushStates() const -> std::set<std::string> {
  std::set<std::string> states;
  for (const auto& grade : color_grades_) {
    if (!grade.masks) continue;
    for (const auto& mask : *grade.masks)
      if (const auto* brush = std::get_if<BrushMaskSource>(&mask.source))
        states.insert(brush->state_key);
  }
  return states;
}
#endif

void ValidateDocumentTransfer(const AdjustmentTransferPackage& package) {
  if (package.schema_ != kAdjustmentTransferSchema) {
    Fail("unsupported adjustment package schema");
  }
  if (package.document_format_version_ != kPipelineDocumentFormatVersion) {
    Fail("unsupported transfer document_format_version");
  }
  if (package.Empty()) {
    Fail("transfer package requires at least one selected item");
  }
  ValidateDevelopEntry(package.develop_);
#ifdef ALCEDO_ENABLE_BRUSH_MASK
  const auto states = package.BrushStates();
  if (states.empty() != !package.brushes) Fail("Brush records do not match the selection");
  if (package.brushes) package.brushes->Validate(states);
#endif

  std::set<std::string> identities;
  const auto            claim = [&identities](const std::string& id, const char* kind) {
    if (id.empty()) {
      Fail(std::string{kind} + " identity must not be empty");
    }
    if (!identities.insert(id).second) {
      Fail(std::string{"duplicate "} + kind + " in transfer package: '" + id + "'");
    }
  };

  std::size_t default_matches = 0;
  for (const auto& grade : package.color_grades_) {
    claim(std::string{grade.source_node_id.Value()}, "NodeId");
    if (grade.display_name.empty()) {
      Fail("transfer Color Grade display_name must be non-empty");
    }
    if (grade.mix.has_value() && (*grade.mix < 0.0f || *grade.mix > 1.0f)) {
      Fail("transfer Color Grade mix is out of range");
    }
    std::set<std::string> grade_types;
    for (const auto& adjustment : grade.adjustments) {
      claim(std::string{adjustment.source_id.Value()}, "AdjustmentInstanceId");
      RequireAdjustmentOwner(adjustment.type, AdjustmentParameterOwner::ColorGrade,
                             "transfer Color Grade");
      if (!grade_types.insert(std::string{adjustment.type.Text()}).second) {
        Fail("transfer Color Grade has duplicate adjustment type '" +
             std::string{adjustment.type.Text()} + "'");
      }
      ValidateAdjustmentParams(adjustment, "transfer Color Grade");
    }
    if (grade.masks.has_value()) {
      ValidateMaskExpression(grade.expression, *grade.masks);
      if (HasDuplicateOrEmptyMaskId(*grade.masks)) {
        Fail("transfer Color Grade has an empty or duplicate MaskId");
      }
      for (const auto& mask : *grade.masks) {
        ValidateMaskModel(mask);
        // D18: no package carries an AI Mask; the package builder skips them.
        if (GetMaskSourceKind(mask.source) == MaskSourceKind::AiSegmentation) {
          Fail("transfer Color Grade contains the AI Mask '" + std::string{mask.id.Value()} +
               "'; AI Masks are not transferable");
        }
      }
    }
    if (!grade.masks && !grade.expression.empty()) Fail("Mask expression without members");
    if (grade.source_node_id == package.default_grade_id_) {
      ++default_matches;
    }
  }
  if (!package.default_grade_id_.Empty() && default_matches != 1) {
    Fail("transfer default_grade_id must identify exactly one Color Grade");
  }

  std::set<std::string> drt_types;
  for (const auto& adjustment : package.drt_post_.adjustments) {
    claim(std::string{adjustment.source_id.Value()}, "AdjustmentInstanceId");
    RequireAdjustmentOwner(adjustment.type, AdjustmentParameterOwner::DrtPost, "transfer DRT/Post");
    if (!drt_types.insert(std::string{adjustment.type.Text()}).second) {
      Fail("transfer DRT/Post has duplicate adjustment type '" +
           std::string{adjustment.type.Text()} + "'");
    }
    ValidateAdjustmentParams(adjustment, "transfer DRT/Post");
  }
  if (package.drt_post_.params.has_value()) {
    DrtParamsModel params_model;
    try {
      params_model.LoadJson(*package.drt_post_.params);
    } catch (const std::exception& e) {
      Fail(std::string{"transfer DRT params failed to load: "} + e.what());
    }
  }
}

auto CaptureDocumentTransfer(const PipelineDocument& document, const PipelineMgmtService* source)
    -> AdjustmentTransferPackage {
  return AdjustmentTransferPackageBuilder::Build(document, SelectAllTransferableItems(document),
                                                 source);
}

auto ExportDocumentTransfer(const AdjustmentTransferPackage& package) -> nlohmann::json {
#ifdef ALCEDO_ENABLE_BRUSH_MASK
  if (package.brushes || !package.BrushStates().empty()) ValidateDocumentTransfer(package);
#endif
  auto json = CanonicalBody(package);
  json["fingerprint"] =
      package.fingerprint_.empty() ? ComputeFingerprint(package) : package.fingerprint_;
  return json;
}

auto DocumentTransferFingerprint(const AdjustmentTransferPackage& package) -> std::string {
  return ComputeFingerprint(package);
}

auto ImportDocumentTransfer(const nlohmann::json& json) -> AdjustmentTransferPackage {
  RequireObject(json, "transfer package");
  if (json.contains("operators")) {
    Fail("operator-list transfer packages are not accepted");
  }
  RejectUnknownKeys(json,
                    {"color_grades", "default_grade_id", "develop", "document_format_version",
                     "drt_post", "fingerprint", "schema"
#ifdef ALCEDO_ENABLE_BRUSH_MASK
                     ,
                     "brush"
#endif
                    },
                    "transfer package");
  if (!json.contains("schema") || !json.at("schema").is_string() ||
      json.at("schema").get<std::string>() != kAdjustmentTransferSchema) {
    Fail("unsupported adjustment package schema");
  }
  AdjustmentTransferPackage package;
#ifdef ALCEDO_ENABLE_BRUSH_MASK
  if (json.contains("brush")) package.brushes = ReadBrushRecords(json.at("brush"));
#endif
  package.schema_ = json.at("schema").get<std::string>();
  if (!json.contains("document_format_version") ||
      !json.at("document_format_version").is_number_unsigned()) {
    Fail("transfer package requires document_format_version");
  }
  package.document_format_version_ = json.at("document_format_version").get<std::uint32_t>();
  if (!json.contains("default_grade_id") ||
      (!json.at("default_grade_id").is_null() &&
       (!json.at("default_grade_id").is_string() ||
        json.at("default_grade_id").get<std::string>().empty()))) {
    Fail("transfer package requires null or nonempty default_grade_id");
  }
  package.default_grade_id_ = json.at("default_grade_id").is_null()
                                  ? NodeId{}
                                  : NodeId{json.at("default_grade_id").get<std::string>()};
  if (!json.contains("color_grades") || !json.at("color_grades").is_array()) {
    Fail("transfer package requires a color_grades array");
  }
  for (const auto& grade : json.at("color_grades")) {
    package.color_grades_.push_back(ColorGradeEntryFromJson(grade));
  }
  if (!json.contains("develop")) {
    Fail("transfer package requires develop");
  }
  package.develop_ = DevelopEntryFromJson(json.at("develop"));
  if (!json.contains("drt_post")) {
    Fail("transfer package requires drt_post");
  }
  package.drt_post_ = DrtPostEntryFromJson(json.at("drt_post"));
  ValidateDocumentTransfer(package);
  package.fingerprint_ = ComputeFingerprint(package);
  if (json.contains("fingerprint")) {
    if (!json.at("fingerprint").is_string() ||
        json.at("fingerprint").get<std::string>() != package.fingerprint_) {
      Fail("transfer package fingerprint does not match canonical content");
    }
    const auto canonical = ExportDocumentTransfer(package);
    if (json.dump() != canonical.dump()) {
      Fail("transfer package JSON is not canonical");
    }
  }
  return package;
}

}  // namespace altraw
