//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "app/adjustment_transfer_service.hpp"

#include <algorithm>
#include <cstddef>
#include <set>
#include <stdexcept>
#include <utility>

#include "app/document_transfer.hpp"
#include "app/pipeline_document_history.hpp"
#include "app/pipeline_history_applier.hpp"
#include "app/pipeline_root_state.hpp"
#include "app/source_dng_profile_binding.hpp"
#include "decoders/dng_warp_rectilinear.hpp"
#include "edit/graph/develop_color_transform.hpp"
#include "edit/graph/mixer_node_model.hpp"
#include "edit/history/edit_commit.hpp"
#include "edit/history/pipeline_edit_batch.hpp"
#include "edit/input/raster_input_loader.hpp"
#include "edit/input/raw_input_loader.hpp"
#include "edit/pipeline/pipeline_executor.hpp"
#include "edit/runtime/graph_compiler.hpp"
#include "edit/runtime/lens/lens_calibration_resolver.hpp"
#include "io/image/exif_ifd_tags.hpp"
#include "io/image/image_loader.hpp"

namespace altraw {
namespace {

/// Batch Paste has the import root and history, without a live document. A serial root has
/// zero Mixers. Only indexed topology edits can change the count on the selected parent chain.
/// Replacements cancel and a removed group no longer prevents Paste.
void CheckActiveVersion(const CommitGraph& graph) {
  const auto count = [](const nlohmann::json& list) {
    return std::count_if(list.begin(), list.end(), [](const auto& item) {
      return MixerNodeModel::IsMixer(
          item.at("node").at("type").template get_ref<const std::string&>());
    });
  };
  const auto topology = PipelineEditChangeKindText(PipelineEditChangeKind::NodeGraphTopologyChange);
  std::ptrdiff_t mixers = 0;
  for (const auto& hash : graph.FirstParentChain(graph.GetActiveVersionRef().head_commit_hash)) {
    const auto& commit = graph.GetCommit(hash);
    // Leave unrelated parameter edits in their lazy storage representation.
    if (commit.GetPayloadText().find(topology) == std::string::npos) continue;
    for (const auto& change : commit.GetPayloadJSON().at("changes")) {
      if (!change.contains("inserted_nodes")) continue;
      mixers += count(change.at("inserted_nodes")) - count(change.at("removed_nodes"));
    }
  }
  if (mixers != 0)
    throw std::runtime_error("Transfer requires a serial path in the active Version");
}

auto UniqueVersionDisplayNameForGraph(const CommitGraph& graph, std::string requested,
                                      std::string fallback) -> std::string {
  auto base_name = requested.empty() ? std::move(fallback) : std::move(requested);
  bool base_exists = false;
  int  max_suffix  = 1;
  for (const auto& [id, ref] : graph.GetAllVersionRefs()) {
    (void)id;
    const auto& name = ref.display_name;
    if (name == base_name) {
      base_exists = true;
      continue;
    }
    const auto prefix = base_name + " (";
    if (name.size() <= prefix.size() || name.compare(0, prefix.size(), prefix) != 0 ||
        name.back() != ')') {
      continue;
    }
    try {
      const auto parsed = std::stoi(name.substr(prefix.size(), name.size() - prefix.size() - 1));
      if (parsed > 1) {
        max_suffix  = std::max(max_suffix, parsed);
        base_exists = true;
      }
    } catch (...) {
    }
  }
  if (!base_exists) {
    return base_name;
  }
  return base_name + " (" + std::to_string(max_suffix + 1) + ")";
}

/// Decode one original at a time. Inspection needs the denoised layout, not model output.
auto LoadSpotInput(const PipelineDocument& document, const image_path_t& path, bool search)
    -> PreparedRawInput {
  auto        bytes  = ByteBufferLoader::LoadByteBufferFromPath(path);
  auto        input  = LoadEncodedImage(std::as_bytes(std::span(bytes)), DecodeRes::FULL);
  const auto& params = document.Develop()->Params().Params();
  if (!params.ai_denoise) return input;
  if (!search) {
    auto layout                     = RawInputLoader::DenoisedLayout(input);
    layout.source_key.dng_warp_hash = input.source_key.dng_warp_hash;
    return layout;
  }
  auto&      model  = PipelineExecutor::ProcessAiDenoiseSession();
  const auto camera = ResolveDevelopXyzToCameraD65(params);
  if (!camera.ok) throw std::runtime_error(ColorTransformFailureMessage(params, camera.error));
  return model->Denoise(input, model->InstalledModelVersion(), camera.xyz_to_camera);
}

/// Match the actual grid and resolved Lens parameters used by Vulkan, independent of user crop.
auto MappingFor(const PipelineDocument& document, const PreparedRawInput& input,
                const image_path_t& path) -> AdjustmentTransferService::SpotMapping {
  const auto  plan    = GraphCompiler::CompileStatic(document, input.CompileSource());
  const auto& meta    = input.color_context;
  auto        mapping = AdjustmentTransferService::SpotMapping{
      plan.source.full_reference_extent,
      input.sensor_active_area,
      input.sensor.orientation_flip,
      input.source_key.dng_warp_hash,
      meta.camera_make_,
      meta.camera_model_,
             {},
             {},
      LensCalibrationResolver::Resolve(document.Develop()->Params().Params(), meta,
                                              plan.source.develop_output_extent,
                                              dng::CorrectionsOf(input.dng_warp_rectilinear)),
      input.input_kind == RawInputKind::RasterRgb};
  const auto tags = ReadExifIfdEntries(path);
  for (const auto& tag : tags.exif_)
    if (tag.tag_ == 0xa431) mapping.serial = tag.value_;
  for (const auto& tag : tags.ifd0_) {
    if (tag.tag_ == 0x112) mapping.orientation = tag.value_;
    if (tag.tag_ == 0x10f && mapping.make.empty())
      mapping.make.assign(tag.value_.begin(), tag.value_.end());
    if (tag.tag_ == 0x110 && mapping.model.empty())
      mapping.model.assign(tag.value_.begin(), tag.value_.end());
  }
  return mapping;
}
}  // namespace

auto AdjustmentTransferService::SpotMapping::Difference(const SpotMapping& other) const
    -> std::string {
  if (make != other.make || model != other.model || serial != other.serial)
    return "Different camera";
  if (flip != other.flip || orientation != other.orientation) return "Different orientation";
  if (raster != other.raster || extent != other.extent || active != other.active)
    return "Different reference grid";
  if (warp != other.warp || lens != other.lens) return "Different lens mapping";
  return {};
}

auto AdjustmentTransferService::InspectSpots(const PipelineDocument& document,
                                             const image_path_t&     path) -> SpotMapping {
  return MappingFor(document, LoadSpotInput(document, path, false), path);
}

/// Prepare the same proposed Version for inspection and publication. All edits stay private
/// until every selected spot has a source, including when a Grade accompanies the spots.
static auto SpotDestination(PipelineMgmtService& service, const ImageHistorySnapshot& base,
                            CommitGraph& graph, const AdjustmentTransferPackage* adjustments)
    -> std::shared_ptr<PipelineDocument> {
  if (adjustments) {
    const auto paste = AdjustmentTransferService::PasteAsRootRelativeVersion(
        graph, base.root_->document, *adjustments, "Pasted Adjustments", {.project = &service});
    if (!paste.pasted) throw std::runtime_error(paste.error);
  }
  std::string error;
  auto        replay = BuildDocumentFromRoot(graph, *base.root_,
                                             graph.GetActiveVersionRef().head_commit_hash, &error);
  if (!replay) throw std::runtime_error(error);
  return replay;
}

auto AdjustmentTransferService::SyncSpots(PipelineMgmtService& service, sl_element_id_t target,
                                          const image_path_t& path, const SpotMapping& source,
                                          std::span<const DocumentTransferPlanner::Spot> spots,
                                          const Published&                               published,
                                          const AdjustmentTransferPackage* adjustments)
    -> std::shared_ptr<const PipelineGraphSnapshot> {
  const auto  base   = service.LoadHistorySnapshot(target);
  CommitGraph graph  = *base.graph_;
  auto        replay = SpotDestination(service, base, graph, adjustments);
  const auto  head   = graph.GetActiveVersionRef().head_commit_hash;
  const auto  input  = LoadSpotInput(*replay, path, true);
  const auto  reason = source.Difference(MappingFor(*replay, input, path));
  if (!reason.empty()) throw std::runtime_error(reason);
  auto       batch  = DocumentTransferPlanner::PlanSpots(*replay, input, spots);
  auto       commit = EditCommit::MakePipelineEdit(graph.GetRootId(), head, std::move(batch));
  const auto hash   = commit.GetCommitHash();
  if (!graph.InsertCommit(std::move(commit))) throw std::runtime_error("Cannot insert spot edit");
  graph.MoveWorkingHead(graph.GetActiveVersionId(), hash);
  auto committed = service.PersistHistory(base, graph);
  if (published) published(*committed, graph);
  return committed;
}

auto AdjustmentTransferService::PasteParent(CommitGraph& graph, const PipelineDocument& root,
                                            const PipelineDocument* live) -> head_commit_hash_t {
  std::optional<PipelineDocument> current;
  if (!live) {
    const auto head = graph.GetActiveVersionRef().head_commit_hash;
    if (!head) return {};
    const auto chain = graph.FirstParentChain(head);
    if (std::ranges::none_of(chain, [&](const auto& id) {
          return graph.GetCommit(id).GetPayloadText().find("edit_repairs") != std::string::npos;
        }))
      return {};
    std::string error;
    current = ReplayPipelineDocumentFromRoot(root, FirstParentCommitsForHead(graph, head), &error);
    if (!current) throw std::runtime_error(error);
    live = &*current;
  }
  if (std::ranges::equal(root.Repairs(), live->Repairs())) return {};
  std::vector<PipelineEditChange> changes;
  auto                            before = root.Repairs();
  for (auto i = before.size(); i > 0; --i)
    changes.emplace_back(RepairChange{static_cast<std::uint32_t>(i - 1), before[i - 1], {}});
  std::uint32_t pos = 0;
  for (const auto& op : live->Repairs()) changes.emplace_back(RepairChange{pos++, {}, op});
  constexpr auto kind   = PipelineEditOperationKind::EditRepairs;
  auto           parent = EditCommit::MakePipelineEdit(
      graph.GetRootId(), {},
      PipelineEditBatch::Make(kind, std::move(changes), PresentationKeyForOperation(kind)));
  const auto hash = parent.GetCommitHash();
  if (!graph.FindCommit(hash) && !graph.InsertCommit(std::move(parent)))
    throw std::runtime_error("Cannot retain destination repairs");
  return hash;
}

auto AdjustmentTransferService::Capture(const PipelineDocument& document)
    -> AdjustmentTransferPackage {
  return CaptureDocumentTransfer(document);
}

auto AdjustmentTransferService::CopySupport(const PipelineDocument& document)
    -> AdjustmentCopySupport {
  return AdjustmentTransferPackageBuilder::CopySupport(document);
}

auto AdjustmentTransferService::CaptureGraph(const PipelineDocument& document)
    -> AdjustmentTransferPackage {
  return AdjustmentTransferPackageBuilder::BuildGraph(document);
}

auto AdjustmentTransferService::ImportPackage(const nlohmann::json& package_json)
    -> AdjustmentTransferPackage {
  return ImportDocumentTransfer(package_json);
}

auto AdjustmentTransferService::ExportPackage(const AdjustmentTransferPackage& package)
    -> nlohmann::json {
  return ExportDocumentTransfer(package);
}

auto AdjustmentTransferService::PackageFingerprint(const AdjustmentTransferPackage& package)
    -> std::string {
  return DocumentTransferFingerprint(package);
}

auto AdjustmentTransferService::PasteAsRootRelativeVersion(
    CommitGraph& graph, const PipelineDocument& root_document,
    const AdjustmentTransferPackage& package, std::string version_display_name,
    const DocumentTransferPasteOptions& options, std::optional<EditCommitAttribution> attribution)
    -> AdjustmentPasteResult {
  AdjustmentPasteResult result;
  result.prior_version_id = graph.GetActiveVersionId();
  PreparedDocumentPaste prepared;
  try {
    if (!package.scene_) CheckActiveVersion(graph);
    prepared = DocumentTransferPlanner::Plan(package, root_document, options);
  } catch (const std::exception& ex) {
    result.error = ex.what();
    return result;
  }

  version_ref_id_t new_version_id{};
  bool             version_created = false;
  try {
    const auto display_name =
        UniqueVersionDisplayNameForGraph(graph, std::move(version_display_name),
                                         "Pasted Adjustments");
    const auto parent = PasteParent(graph, root_document);
    new_version_id    = graph.CreateVersionRefAtHead(display_name, parent);
    version_created = true;
    graph.SetActiveVersionId(new_version_id);
    auto commit =
        EditCommit::MakePipelineEdit(graph.GetRootId(), parent, std::move(prepared.batch));
    if (!graph.InsertCommit(commit)) {
      throw std::runtime_error("Paste commit was not inserted");
    }
    if (attribution.has_value()) {
      graph.SetCommitAttribution(commit.GetCommitHash(), std::move(*attribution));
    }
    graph.MoveWorkingHead(new_version_id, commit.GetCommitHash());
    result.pasted         = true;
    result.new_version_id = new_version_id;
    result.new_head       = commit.GetCommitHash();
    return result;
  } catch (const std::exception& ex) {
    graph.SetActiveVersionId(result.prior_version_id);
    if (version_created) {
      (void)graph.RemoveVersionRef(new_version_id);
    }
    result.error = ex.what();
    return result;
  }
}

SpotSync::SpotSync(ProjectService& project, PipelineMgmtService& service,
                   std::shared_ptr<const CopiedSpots> source,
                   std::span<const sl_element_id_t>   targets)
    : source_(std::move(source)) {
  auto& storage = *project.GetStorage();
  mapping_      = AdjustmentTransferService::InspectSpots(*source_->document,
                                                          SourceImagePath(storage, source_->element));
  for (auto id : targets) {
    if (id == source_->element || targets_.contains(id)) continue;
    auto& row = targets_[id];
    try {
      const auto  base  = service.LoadHistorySnapshot(id);
      CommitGraph graph = *base.graph_;
      const auto  photo = SpotDestination(service, base, graph,
                                         source_->adjustments ? &*source_->adjustments : nullptr);
      row.reason        = mapping_.Difference(
          AdjustmentTransferService::InspectSpots(*photo, SourceImagePath(storage, id)));
      if (!row.reason.empty()) row.status = Status::Incompatible;
    } catch (const std::exception& e) {
      row = {Status::Incompatible, e.what()};
    }
  }
}

void SpotSync::Apply(ProjectService& project, PipelineMgmtService& service,
                     std::span<const sl_element_id_t> targets, const Published& published) {
  const std::set<sl_element_id_t> selected(targets.begin(), targets.end());
  if (selected.empty()) throw std::invalid_argument("Invalid spot selection");
  for (const auto id : selected) {
    if (targets_.at(id).status != (applied_ ? Status::Failed : Status::Ready))
      throw std::invalid_argument("Photo is not available for this operation");
  }
  applied_ = true;
  for (auto& [id, row] : targets_) {
    if (!selected.contains(id)) {
      if (row.status == Status::Ready) row.status = Status::Skipped;
      continue;
    }
    try {
      AdjustmentTransferService::SyncSpots(
          service, id, SourceImagePath(*project.GetStorage(), id), mapping_, source_->spots,
          [&](const auto& photo, const auto& graph) {
            row = {Status::Applied, {}};
            published(photo, graph);
          },
          source_->adjustments ? &*source_->adjustments : nullptr);
    } catch (const std::exception& e) {
      if (row.status == Status::Applied) throw;
      row = {Status::Failed, e.what()};
    }
  }
}

}  // namespace altraw
