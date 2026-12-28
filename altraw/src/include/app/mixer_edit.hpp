//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#pragma once

#include <variant>
#include <vector>

#include "edit/graph/graph_ids.hpp"
#include "edit/graph/mixer_node_model.hpp"
#include "edit/graph/pipeline_document.hpp"
#include "edit/history/pipeline_edit_batch.hpp"

namespace altraw {

enum class MixerKind { Parallel, Layer };
enum class ConnectedNodeAction { Serial, Parallel, Layer };

/// The source is MixerEdit::id. Require the exact output and destination binding on submission.
struct InsertConnectedNode {
  ConnectedNodeAction action;
  PortId              output;
  NodeId              consumer;
  PortId              input;
};

/// Append a clean Grade at the existing Mixer's split, independent of its output readers.
struct AddCleanMixerInput {};

/// Change exactly the listed edges and validate the complete graph once.
struct RewireScene {};
/// Allocate one Grade with no input or output bindings.
struct AddDetachedGrade {};
/// Duplicate the named Grade on this photo without changing any existing connections.
struct DuplicateGrade {};
/// Move the Grade to the position of another Grade in the same serial run.
struct MoveSerialGrade {
  NodeId target;
};

/// Producers in declaration order. Creation assigns a fresh ID to each input.
struct CreateMixer {
  MixerKind           kind;
  std::vector<NodeId> producers;
};
/// Only explicitly selected Mixers may be removed together. Bypass every surviving consumer.
struct RemoveMixer {
  std::vector<NodeId> additional_mixers;
};
struct AddMixerInput {
  NodeId producer;
};
struct RemoveMixerInput {
  PortId port;
};
struct ReconnectMixerInput {
  PortId port;
  NodeId producer;
};
struct ReorderMixerInputs {
  std::vector<PortId> order;
};
struct ConvertMixer {
  MixerKind kind;
};
struct SetLayerMode {
  LayerMode mode;
};

/// One group edit. Supply the changed surrounding edges for an explicit split or merge.
/// The command owns the Mixer input bindings and removes incident edges on deletion.
/// Removal requires an explicit new producer for each former output consumer.
struct MixerEdit {
  NodeId id;
  std::variant<CreateMixer, RemoveMixer, AddMixerInput, RemoveMixerInput, ReconnectMixerInput,
               ReorderMixerInputs, ConvertMixer, SetLayerMode, InsertConnectedNode,
               AddCleanMixerInput, RewireScene, AddDetachedGrade, DuplicateGrade, MoveSerialGrade>
                                 operation;
  std::vector<PipelineSceneEdge> disconnect;
  std::vector<PipelineSceneEdge> connect;

  /// Capture only the chosen binding. The session owner allocates the new identities.
  [[nodiscard]] static auto      Insert(ConnectedNodeAction action, const PipelineSceneEdge& edge)
      -> MixerEdit {
    return {edge.from_node,
            InsertConnectedNode{action, edge.from_port, edge.to_node, edge.to_port}};
  }
};

struct MixerChange {
  NodeGraphTopologyChange topology;
  NodeId inserted_grade;  ///< Last new Grade for selection after publication, empty otherwise.
};

/// Resolve the request against the live document without mutating it. Throws on invalid topology.
[[nodiscard]] auto MakeMixerChange(const PipelineDocument& document, const MixerEdit& edit)
    -> MixerChange;

/// Build one reversible edit against the current document on its owner thread.
/// Throws on an unchanged request, invalid endpoint or invalid resulting graph. Writes nothing.
[[nodiscard]] auto MakeMixerEdit(const PipelineDocument& document, const MixerEdit& edit)
    -> PipelineEditBatch;

}  // namespace altraw
