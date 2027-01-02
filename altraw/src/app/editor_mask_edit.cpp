//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "app/editor_mask_edit.hpp"

#include <exception>
#include <stdexcept>
#include <utility>
#include <variant>

#ifdef ALCEDO_ENABLE_BRUSH_MASK
#include "brush_input_submission.hpp"
#endif
#include "app/editor_node_graph_projection.hpp"
#include "app/pipeline_document_history.hpp"
#include "app/pipeline_history_applier.hpp"
#include "edit/graph/color_grade_node_model.hpp"
#include "edit/history/pipeline_edit_batch.hpp"
#include "edit/mask/analytic_mask_edit.hpp"

namespace altraw {
namespace {

using Settle = IEditorHistoryPort::MaskSettle;

/// Apply the validated batch once. The journal reads the after values from the live document.
auto PublishUpdate(PipelineDocument& document, const PipelineEditBatch& batch, const Settle& settle)
    -> EditorMaskCreationResult {
  std::string error;
  if (!ApplyPipelineEditBatch(document, batch, PipelineEditApplyDirection::Forward, &error))
    return {.error = error};
  try {
    if (settle(batch, &error)) return {.accepted = true, .committed = true};
  } catch (const std::exception& ex) {
    error = ex.what();
  }
  std::string restore;
  if (!ApplyPipelineEditBatch(document, batch, PipelineEditApplyDirection::Inverse, &restore))
    error += ". Cannot restore mask: " + restore;
  return {.error = error};
}

/// Construct one reversible change per effective field. Source bytes never enter field edits.
auto UpdateMask(const EditorMaskEdit& edit, const MaskModel& mask, PipelineDocument& document,
                const Settle& settle) -> EditorMaskCreationResult {
  std::optional<PipelineEditBatch> batch;
  if (edit.geometry) {
    auto source = *edit.geometry;
    if (source.index() != mask.source.index() ||
        !(std::holds_alternative<RadialMaskSource>(source) ||
          std::holds_alternative<LinearGradientMaskSource>(source)))
      return {.error = "Geometry must match the stored analytic mask kind"};
    // Endpoints change the transition geometry. Coverage values belong to the stored gradient.
    if (auto* gradient = std::get_if<LinearGradientMaskSource>(&source)) {
      const auto& current   = std::get<LinearGradientMaskSource>(mask.source);
      gradient->start_value = current.start_value;
      gradient->end_value   = current.end_value;
    }
    if (source != mask.source)
      batch = MakeReplaceMaskSourceBatch(edit.grade, edit.mask, MaskSourceToJson(mask.source),
                                         MaskSourceToJson(source));
  }
  const auto append = [&](std::string key, nlohmann::json before, nlohmann::json after) {
    if (before == after) return;
    if (!batch) {
      batch = MakeSetMaskFieldBatch(edit.grade, edit.mask, std::move(key), std::move(before),
                                    std::move(after));
    } else {
      batch->changes.emplace_back(SetMaskFieldChange{edit.grade, edit.mask, std::move(key),
                                                     std::move(before), std::move(after)});
    }
  };
  auto mode = mask.range_mode;
  for (const auto& [key, value] : edit.fields.items()) {
    if (key == "display_name")
      append(key, mask.display_name, value);
    else if (key == "enabled")
      append(key, mask.enabled, value);
    else if (key == "invert")
      append(key, mask.invert, value);
    else if (key == "deletion_protected")
      append(key, mask.deletion_protected, value);
    else if (key == "opacity")
      append(key, mask.opacity, value.get<float>());
    else if (key == "color_range") {
      const auto next = ColorRangeFromJson(value);
      if (!next) mode = ModeAfterRangeReset(mode, key);
      append(key, ColorRangeToJson(mask.color_range), ColorRangeToJson(next));
    } else if (key == "luminance_range") {
      const auto next = LuminanceRangeFromJson(value);
      if (!next) mode = ModeAfterRangeReset(mode, key);
      append(key, LuminanceRangeToJson(mask.luminance_range), LuminanceRangeToJson(next));
    } else if (key != "range_mode")
      throw std::invalid_argument("Unknown mask field: " + key);
  }
  if (edit.fields.contains("range_mode"))
    mode = MaskRangeModeFromJson(edit.fields.at("range_mode"));
  append("range_mode", std::string(MaskRangeModeText(mask.range_mode)),
         std::string(MaskRangeModeText(mode)));
  if (!batch) return {.accepted = true};
  return PublishUpdate(document, *batch, settle);
}

#ifdef ALCEDO_ENABLE_BRUSH_MASK
/// Drain ordered releases on a private tool. Local steps remain reversible until the journal
/// accepts their combined batch. No draft or local undo cursor escapes the request.
auto CommitBrushStrokes(const EditorMaskEdit& edit, const MaskModel* mask, BrushProject project,
                        PipelineDocument& document, EditorMaskCreationController& controller,
                        const Settle& settle, EditorSessionIdentity image)
    -> EditorMaskCreationResult {
  if (mask && !std::holds_alternative<BrushMaskSource>(mask->source))
    return {.error = "Strokes require a Brush mask"};
  BrushEditHistory steps(edit.grade, edit.mask);
  controller.SetSettlePublisher([&](const PipelineEditBatch& batch, std::string*) {
    steps.Record(batch);
    return true;
  });
  try {
    const auto publish = [&](const std::optional<MaskId>& id, const BrushMaskSource& source,
                             std::uint64_t) {
      auto result = controller.CommitBrushSource(edit.grade, id, source, image);
      if (!result.committed) throw std::runtime_error(result.error);
      return result.mask_id;
    };
    BrushEditSession tool(project, edit.reference, mask ? std::optional{edit.mask} : std::nullopt,
                          mask ? std::get<BrushMaskSource>(mask->source) : BrushMaskSource{},
                          publish, [] {});
    (void)SubmitBrushInput(tool, edit.strokes, 1);
    tool.Poll(true);
    if (tool.Drawing()) throw std::invalid_argument("Unfinished Brush stroke");
    const auto batch = steps.Finish(document, &project);
    if (!batch) {
      if (edit.mask.Empty()) return {.error = "The strokes leave no Brush coverage"};
      return {.accepted = true};
    }
    std::string error;
    if (!settle(*batch, &error)) throw std::runtime_error(error);
    return {.accepted = true, .committed = true, .mask_id = steps.Mask()};
  } catch (const std::exception& ex) {
    while (steps.CanUndo()) steps.Step(document, true);
    return {.error = ex.what()};
  }
}
#endif
}  // namespace

auto ApplyEditorMaskEdit(const EditorMaskEdit& edit, PipelineDocument& document,
                         MiniGitWorkingHistory& history, const Settle& settle,
                         IEditorMaskAssetPort* assets, EditorSessionIdentity image)
    -> EditorMaskCreationResult {
  try {
    using Action = EditorMaskEdit::Action;
    const auto* grade =
        dynamic_cast<const ColorGradeNodeModel*>(document.Graph().FindNode(edit.grade));
    if (!grade) return {.error = "Expected a Color Grade in the open image"};
    const auto* mask = grade->FindMask(edit.mask);
    if (edit.action != Action::Add && !mask)
      return {.error = "The Grade does not contain this mask"};
    EditorMaskCreationController controller;
    controller.Bind(document, history);
    controller.SetSettlePublisher(settle);
#ifdef ALCEDO_ENABLE_BRUSH_MASK
    if (edit.empty_brush) {
      if (edit.action != Action::Add || !edit.strokes.empty() || edit.geometry ||
          !edit.fields.empty() || edit.reference.Empty())
        return {.error = "Invalid empty Brush request"};
      if (!assets) return {.error = "Brush storage is unavailable"};
      const auto project = assets->OpenBrushProject();
      if (!project.put_empty) return {.error = "Cannot store an empty Brush"};
      return controller.CommitBrushSource(
          edit.grade, std::nullopt, BrushMaskSource{project.put_empty(edit.reference)}, image);
    }
    if (!edit.strokes.empty()) {
      if (!assets) return {.error = "Brush storage is unavailable"};
      return CommitBrushStrokes(edit, mask, assets->OpenBrushProject(), document, controller,
                                settle, image);
    }
#endif
    switch (edit.action) {
      case Action::Add:
        if (!edit.geometry) return {.error = "Missing mask geometry"};
        return controller.AddAnalyticMask(edit.grade, *edit.geometry);
      case Action::Update:
        return UpdateMask(edit, *mask, document, settle);
      case Action::Remove:
        if (mask->deletion_protected) return {.error = "Unlock the mask before removal"};
        return controller.RemoveMask(edit.grade, edit.mask);
      case Action::Move:
      case Action::Operation:
        return controller.SetMaskExpression(
            edit.grade,
            MakeMaskRowEdit(document, edit.grade, edit.mask, edit.operation, edit.destination));
    }
    return {.error = "Unknown mask action"};
  } catch (const std::exception& ex) {
    return {.error = ex.what()};
  }
}
}  // namespace altraw
