//  Copyright 2026 Yurun Zi
//  SPDX-License-Identifier: Apache-2.0

#include "ui/alcedo_main/album_backend/editor_node_graph_presentation.hpp"

#include <QCoreApplication>
#include <QString>
#include <QVariantMap>
#include <algorithm>
#include <map>
#include <set>
#include <stdexcept>
#include <utility>
#include <vector>

#include "ui/alcedo_main/album_backend/editor_node_layout_store.hpp"

namespace altraw::ui {
namespace {

auto Translate(const char* source) -> QString {
  return QCoreApplication::translate("EditorNodeGraphPresentation", source);
}

auto DetailText(std::string_view detail) -> QString {
  return QString::fromUtf8(detail.data(), static_cast<qsizetype>(detail.size()));
}

}  // namespace

auto PresentNodeGraphDraftIssue(NodeGraphDraftIssue issue, std::string_view technical_detail)
    -> QString {
  switch (issue) {
    case NodeGraphDraftIssue::DuplicateColorGradeIdentity:
      return Translate("A Color Grade with that identity already exists");
    case NodeGraphDraftIssue::NodeNotInGraph:
      return Translate("That node is not in the current graph");
    case NodeGraphDraftIssue::OnlyColorGradeCanBeDeleted:
      return Translate("Only a Color Grade can be deleted");
    case NodeGraphDraftIssue::SelfConnection:
      return Translate("A node cannot connect to itself");
    case NodeGraphDraftIssue::DevelopHasNoIncomingPort:
      return Translate("Develop has no incoming image port");
    case NodeGraphDraftIssue::DrtHasNoOutgoingPort:
      return Translate("DRT/Post has no outgoing image port");
    case NodeGraphDraftIssue::UnsupportedSourceType:
      return Translate("Unsupported source node type: %1").arg(DetailText(technical_detail));
    case NodeGraphDraftIssue::UnsupportedDestinationType:
      return Translate("Unsupported destination node type: %1").arg(DetailText(technical_detail));
    case NodeGraphDraftIssue::Cycle:
      return Translate("That connection would create a cycle");
    case NodeGraphDraftIssue::None:
      return DetailText(technical_detail);
  }
  return DetailText(technical_detail);
}

auto PresentLayers(const EditorNodeGraphSnapshot& graph, const EditorMaskGroupSnapshot& layers,
                   const QVariantList& grades) -> QVariantMap {
  using Kind            = EditorLayerRowKind;
  using Node            = EditorNodeKind;
  const auto& rows      = layers.rows;
  const auto  root      = rows.size();
  auto        ambiguous = [](const NodeId& id) -> QVariantMap {
    return {{"problem", NodeIdToQString(id)}, {"rows", QVariantList{}}};
  };
  std::map<NodeId, const EditorNodeProjection*> nodes;
  std::map<NodeId, std::map<PortId, NodeId>>    inputs;
  for (const auto& node : graph.nodes) {
    if (!nodes.emplace(node.node_id, &node).second) return ambiguous(node.node_id);
  }
  std::map<NodeId, int> readers;
  for (const auto& edge : graph.edges) {
    ++readers[edge.source_node_id];
    if (!inputs[edge.destination_node_id]
             .emplace(edge.destination_port_id, edge.source_node_id)
             .second)
      return ambiguous(edge.destination_node_id);
  }

  // Index occurrences before resolving forward references. Never expose a partial list.
  std::set<NodeId>                 owners;
  std::vector<std::vector<size_t>> children(root + 1);
  std::vector<int>                 grade_index(root);
  QVariantList                     detached;
  int                              grade = 0;
  for (size_t i = 0; i < root; ++i) {
    const auto& row = rows[i];
    const auto& id  = row.node_id;
    if (row.parent && (*row.parent >= i || rows[*row.parent].kind != Kind::Mixer))
      return ambiguous(id);
    const auto& group = row.parent ? rows[*row.parent].node_id : id;
    if (!nodes.contains(id) || (row.kind != Kind::Reference && !owners.insert(id).second))
      return ambiguous(group);
    const auto& node = *nodes.at(id);
    if (row.kind == Kind::Grade) {
      if (node.node_kind != Node::ColorGrade || grade >= grades.size() ||
          grade >= layers.groups.size() || layers.groups[grade].node_id != id ||
          layers.groups[grade].detached != node.detached)
        return ambiguous(group);
      grade_index[i] = grade++;
      if (node.detached) {
        if (row.parent || inputs.contains(id)) return ambiguous(group);
        detached.append(grades[grade - 1]);
        continue;
      }
    }
    children[row.parent.value_or(root)].push_back(i);
  }

  // Pop serial runs in processing order. Each run starts at the enclosing split.
  // The next row in that run must consume the preceding output, even across nested Mixers.
  auto part = [](const QString& id) { return QString::number(id.size()) + ":" + id; };
  struct Visit {
    size_t        index;
    QVariantList  path;
    const NodeId* source;
    bool          emit_row = false;
  };
  std::vector<Visit> pending;
  auto push_run = [&](const auto& run, size_t begin, size_t end, const QVariantList& path,
                      const NodeId* split) {
    for (auto j = begin; j < end; ++j)
      pending.push_back({run[j], path, j + 1 < end ? &rows[run[j + 1]].node_id : split});
  };
  const auto& main = children[root];
  if (main.empty() || rows[main.front()].kind != Kind::Drt ||
      rows[main.back()].kind != Kind::Develop)
    return ambiguous(NodeId{"drt"});
  push_run(main, 0, main.size(), {}, nullptr);
  QVariantList result;
  size_t       connections = 0;
  bool         serial      = true;
  while (!pending.empty()) {
    auto [i, path, source, emit_row] = std::move(pending.back());
    pending.pop_back();
    const auto& row   = rows[i];
    const auto& node  = *nodes.at(row.node_id);
    const auto& group = row.parent ? rows[*row.parent].node_id : row.node_id;
    const auto  id    = NodeIdToQString(row.node_id);
    const auto  key =
        (path.empty() ? QString{} : path.last().toMap().value("key").toString()) + part(id);
    const bool  layer    = node.node_kind == Node::LayerMixer;
    const auto& incoming = inputs[row.node_id];
    if (row.kind == Kind::Mixer && !emit_row) {
      serial            = false;
      const auto& ports = node.mixer_inputs;
      if (!source || (!layer && node.node_kind != Node::ParallelMixer) || ports.size() < 2 ||
          ports.size() != incoming.size())
        return ambiguous(row.node_id);
      pending.push_back({i, path, source, true});
      const auto& run = children[i];
      auto        end = run.size();
      for (auto n = ports.size(); n > 0; --n) {
        const auto& port  = ports[layer ? ports.size() - n : n - 1];
        auto        begin = end;
        while (begin && rows[run[begin - 1]].branch_port == port) --begin;
        if (begin == end || !incoming.contains(port) ||
            incoming.at(port) != rows[run[begin]].node_id)
          return ambiguous(row.node_id);
        const auto name   = DetailText(port.Value());
        auto       branch = path;
        QVariantMap input{
            {"owner", id}, {"port", name}, {"mixerKey", key}, {"key", key + part(name)}};
        if (layer) {
          if (n > 1) input.insert("up", DetailText(ports[ports.size() - n + 1].Value()));
          if (n < ports.size())
            input.insert("down", DetailText(ports[ports.size() - n - 1].Value()));
        }
        branch.append(input);
        push_run(run, begin, end, branch, source);
        ++connections;
        end = begin;
      }
      if (end) return ambiguous(row.node_id);
      continue;
    }
    if (row.kind == Kind::Reference) {
      if (!row.parent || !owners.contains(row.node_id) || node.detached || !source ||
          *source != row.node_id)
        return ambiguous(group);
    } else if (row.kind == Kind::Develop) {
      if (source || node.node_kind != Node::Develop || !incoming.empty()) return ambiguous(group);
    } else if (row.kind != Kind::Mixer) {
      if (!source || (row.kind == Kind::Drt && node.node_kind != Node::Drt) ||
          incoming.size() != 1 || incoming.begin()->second != *source)
        return ambiguous(group);
      ++connections;
    }
    QVariantMap item;
    if (row.kind == Kind::Grade) {
      const int g = grade_index[i];
      item        = grades[g].toMap();
      item.insert("gradeIndex", g);
      // A split supplies multiple branches. Moving it would change all of them.
      if (readers[row.node_id] == 1) {
        const auto previous = result.empty() ? QVariantMap{} : result.last().toMap();
        item.insert("segment", source && previous.value("nodeId") == NodeIdToQString(*source)
                                   ? previous.value("segment", id)
                                   : id);
      }
    } else {
      const auto kind = row.kind == Kind::Reference ? "reference"
                        : row.kind == Kind::Mixer   ? (layer ? "layer" : "parallel")
                                                    : "endpoint";
      item            = {{"kind", QString::fromLatin1(kind)},
                         {"nodeId", id},
                         {"displayName", QString::fromStdString(node.display_name)}};
    }
    item.insert("path", path);
    item.insert("key", key);
    result.append(item);
  }
  if (connections != graph.edges.size() || owners.size() != nodes.size() ||
      grade != grades.size() || grade != layers.groups.size())
    return ambiguous(rows[main.front()].node_id);
  result.append(detached);
  return {{"rows", result}, {"serial", serial}};
}

auto PresentMixer(const EditorNodeGraphSnapshot& graph, const EditorNodeProjection& mixer)
    -> QVariantMap {
  std::map<NodeId, const EditorNodeProjection*> nodes;
  std::map<std::string_view, int>               name_counts;
  for (const auto& node : graph.nodes) {
    nodes.emplace(node.node_id, &node);
    if (node.node_id != mixer.node_id) ++name_counts[node.display_name];
  }
  const auto describe = [&](const NodeId& id) {
    const auto& node  = *nodes.at(id);
    const bool  group = !node.mixer_inputs.empty();
    const auto  name =
        group ? (node.layer_mode ? Translate("Layer Mixer") : Translate("Parallel Mixer"))
               : QString::fromStdString(node.display_name);
    return QVariantMap{{"id", NodeIdToQString(id)},
                       {"label", name},
                       {"icon", group ? (node.layer_mode ? "nodes" : "columns-3")
                                : node.node_kind == EditorNodeKind::Develop ? "aperture"
                                                                            : "adjustments"}};
  };
  QVariantList             inputs, outputs, choices;
  std::map<PortId, NodeId> bindings;
  for (const auto& edge : graph.edges) {
    if (edge.destination_node_id == mixer.node_id)
      bindings.emplace(edge.destination_port_id, edge.source_node_id);
    if (edge.source_node_id != mixer.node_id) continue;
    auto        row   = describe(edge.destination_node_id);
    const auto& ports = nodes.at(edge.destination_node_id)->mixer_inputs;
    if (!ports.empty()) {
      const auto pos =
          std::find(ports.begin(), ports.end(), edge.destination_port_id) - ports.begin();
      row["label"] = Translate("%1 input %2").arg(row["label"].toString()).arg(pos + 1);
    }
    row["port"] = DetailText(edge.destination_port_id.Value());
    outputs.push_back(row);
  }
  for (const auto& port : mixer.mixer_inputs) {
    auto row    = describe(bindings.at(port));
    row["port"] = DetailText(port.Value());
    inputs.push_back(row);
  }
  if (mixer.layer_mode) std::reverse(inputs.begin(), inputs.end());
  for (const auto& node : graph.nodes) {
    if (node.node_id == mixer.node_id || node.detached || node.node_kind == EditorNodeKind::Drt)
      continue;
    auto row = describe(node.node_id);
    if (name_counts[node.display_name] > 1)
      row["label"] = Translate("%1 (%2)").arg(row["label"].toString(), row["id"].toString());
    choices.push_back(row);
  }
  return {{"id", NodeIdToQString(mixer.node_id)},
          {"mode", mixer.layer_mode ? int(*mixer.layer_mode) : -1},
          {"inputs", inputs},
          {"outputs", outputs},
          {"choices", choices}};
}

auto MixerCardEdit(const PipelineDocument& document, const NodeId& owner, const QString& action,
                   const QString& port, const QVariantList& sources) -> MixerEdit {
  const auto* mixer = dynamic_cast<const MixerNodeModel*>(document.Graph().FindNode(owner));
  if (!mixer) throw std::invalid_argument("Expected a Mixer");
  if (action == "parallel" || action == "layer")
    return {owner, ConvertMixer{action == "layer" ? MixerKind::Layer : MixerKind::Parallel}};
  if (action == "mode") {
    bool      ok   = false;
    const int mode = port.toInt(&ok);
    if (!ok || !mixer->Mode() || mode < 0 || mode > int(LayerMode::Difference) ||
        mode == int(*mixer->Mode()))
      throw std::invalid_argument("Invalid or unchanged composite mode");
    return {owner, SetLayerMode{static_cast<LayerMode>(mode)}};
  }
  if (action == "removeInput") return {owner, RemoveMixerInput{PortId{port.toStdString()}}};
  if (action == "remove") {
    MixerEdit edit{owner, RemoveMixer{}};
    for (const auto& edge : document.Graph().Edges()) {
      if (edge.from_node != owner) continue;
      const auto match = std::find_if(sources.begin(), sources.end(), [&](const QVariant& v) {
        const auto row = v.toMap();
        return row.value("id") == NodeIdToQString(edge.to_node) &&
               row.value("port") == DetailText(edge.to_port.Value());
      });
      if (match == sources.end())
        throw std::invalid_argument(Translate("Choose a source for every output").toStdString());
      edit.connect.push_back({NodeIdFromQString(match->toMap().value("source").toString()),
                              PortId{"image"}, edge.to_node, edge.to_port});
    }
    if (edit.connect.empty() || edit.connect.size() != static_cast<std::size_t>(sources.size()))
      throw std::invalid_argument("Unexpected Mixer output");
    return edit;
  }
  if (sources.size() == 1) {
    const auto id = NodeIdFromQString(sources.front().toString());
    if (action == "add") return {owner, AddMixerInput{id}};
    if (action == "reconnect") return {owner, ReconnectMixerInput{PortId{port.toStdString()}, id}};
  }
  throw std::invalid_argument("Invalid Mixer command");
}

}  // namespace altraw::ui
