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

/// Producers in declaration order. Creation assigns a fresh ID to each input.
struct CreateMixer {
  MixerKind           kind;
  std::vector<NodeId> producers;
};
struct RemoveMixer {};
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

/// One group edit. Supply the changed surrounding edges for a split or a merge.
/// The command owns the Mixer input bindings and removes incident edges on deletion.
/// Removal requires an explicit new producer for each former output consumer.
struct MixerEdit {
  NodeId id;
  std::variant<CreateMixer, RemoveMixer, AddMixerInput, RemoveMixerInput, ReconnectMixerInput,
               ReorderMixerInputs, ConvertMixer, SetLayerMode>
                                 operation;
  std::vector<PipelineSceneEdge> disconnect;
  std::vector<PipelineSceneEdge> connect;
};

/// Build one reversible edit against the current document on its owner thread.
/// Throws on an unchanged request, invalid endpoint or invalid resulting graph. Writes nothing.
[[nodiscard]] auto MakeMixerEdit(const PipelineDocument& document, const MixerEdit& edit)
    -> PipelineEditBatch;

}  // namespace altraw
