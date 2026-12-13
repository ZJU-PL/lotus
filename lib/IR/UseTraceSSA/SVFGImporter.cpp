#include "IR/UseTraceSSA/SVFGImporter.h"

#include <algorithm>
#include <stdexcept>

#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/DenseSet.h>

namespace lotus {
namespace usetracessa {

// ---------------------------------------------------------------------------
// Port resolution
// ---------------------------------------------------------------------------

Port Port::definition(FunctionID f, ValueID v) {
  Port p; p.function = f; p.value = v; return p;
}
Port Port::afterUse(FunctionID f, SiteID s, ValueID v) {
  Port p; p.kind = PortKind::AfterUse; p.function = f; p.site = s; p.value = v; return p;
}
Port Port::flowNode(FlowNodeID id) {
  Port p; p.kind = PortKind::FlowNode; p.node = id; return p;
}
FlowNodeID Port::resolve(const TraceFlowGraph &g) const {
  switch (kind) {
  case PortKind::Definition: return g.definition(function, value);
  case PortKind::BeforeUse: return g.before(function, site, value);
  case PortKind::AfterUse: return g.after(function, site, value);
  case PortKind::Version: return g.version(function, version);
  case PortKind::FlowNode: g.node(node); return node;
  }
  throw std::invalid_argument("UseTraceSSA: invalid port kind");
}

// ---------------------------------------------------------------------------
// Snapshot import (formerly SVFGAdapter::append)
// ---------------------------------------------------------------------------

SVFGImportResult SVFGImporter::append(TraceFlowGraph &graph, const SVFGSnapshot &view) {
  SVFGImportResult result;
  llvm::DenseMap<NativeID, FlowNodeID> resolvedNodes;
  resolvedNodes.reserve(view.nodes.size());
  for (const auto &n : view.nodes) {
    if (n.id == NoNativeID)
      throw std::invalid_argument("UseTraceSSA: duplicate/invalid SVFG node ID");
    FlowNodeID resolved = n.output.resolve(graph);
    if (!resolvedNodes.try_emplace(n.id, resolved).second)
      throw std::invalid_argument("UseTraceSSA: duplicate/invalid SVFG node ID");
    result.nodes.emplace(n.id, resolved);
  }
  llvm::DenseSet<NativeID> seenEdges;
  seenEdges.reserve(view.edges.size());
  std::vector<std::pair<NativeID, FlowEdge>> pending;
  pending.reserve(view.edges.size());
  for (const auto &e : view.edges) {
    if (e.id == NoNativeID || !seenEdges.insert(e.id).second)
      throw std::invalid_argument("UseTraceSSA: duplicate/invalid SVFG edge ID");
    auto fromIt = resolvedNodes.find(e.from);
    auto toIt = resolvedNodes.find(e.to);
    if (fromIt == resolvedNodes.end() || toIt == resolvedNodes.end())
      throw std::invalid_argument("UseTraceSSA: SVFG edge references an unmapped node");
    FlowNodeID from = fromIt->second, to = toIt->second;
    if (e.consumption) {
      const Port &use = *e.consumption;
      if (use.kind != PortKind::AfterUse)
        throw std::invalid_argument("UseTraceSSA: a consumer must bind an AFTER-use port");
      const FlowNodeID originNode = from;
      from = use.resolve(graph);
      auto def = graph.definition(use.function, use.value);
      if (originNode != def)
        throw std::invalid_argument("UseTraceSSA: consumer uses a different source channel");
    } else if (!e.sourceIsBoundary) {
      throw std::invalid_argument("UseTraceSSA: missing consumer binding; raw def-use bypass forbidden");
    }
    if ((e.kind == FlowKind::Call || e.kind == FlowKind::Return) &&
        e.callSite == NoNativeID)
      throw std::invalid_argument("UseTraceSSA: missing SVFG call-site context");
    FlowEdge edge;
    edge.from = from; edge.to = to; edge.kind = e.kind; edge.callSite = e.callSite;
    edge.objects = e.objects; edge.native = e.id; edge.nativeKind = e.nativeKind;
    edge.guard = e.guard;
    pending.emplace_back(e.id, std::move(edge));
  }
  std::sort(pending.begin(), pending.end(),
            [](const auto &a, const auto &b) { return a.first < b.first; });
  for (auto &p : pending)
    result.edges.emplace(p.first, graph.addEdge(std::move(p.second)));
  for (const auto &issue : view.issues) graph.addIssue(issue);
  return result;
}

// ---------------------------------------------------------------------------
// Full history construction (formerly SVFGHistoryBuilder::build)
// ---------------------------------------------------------------------------

SVFGHistoryResult SVFGImporter::build(const SVFGConstructionInput &in) {
  SVFGHistoryResult out;
  llvm::DenseMap<FunctionID, const FunctionLayout *> functions;
  functions.reserve(in.functions.size());
  std::vector<const FunctionLayout *> sortedFunctions;
  sortedFunctions.reserve(in.functions.size());
  for (const auto &f : in.functions) {
    if (f.id == InvalidID || !functions.try_emplace(f.id, &f).second)
      throw std::invalid_argument("UseTraceSSA: duplicate/invalid function layout");
    sortedFunctions.push_back(&f);
  }
  std::sort(sortedFunctions.begin(), sortedFunctions.end(),
            [](const FunctionLayout *a, const FunctionLayout *b) {
              return a->id < b->id;
            });

  llvm::DenseMap<NativeID, const LocatedSVFGNode *> nodes;
  nodes.reserve(in.nodes.size());
  std::vector<const LocatedSVFGNode *> sortedNodes;
  sortedNodes.reserve(in.nodes.size());
  for (const auto &n : in.nodes) {
    auto fnIt = functions.find(n.function);
    if (n.id == NoNativeID || fnIt == functions.end() ||
        !nodes.try_emplace(n.id, &n).second)
      throw std::invalid_argument("UseTraceSSA: invalid located SVFG node");
    if (n.definitionSite != InvalidID &&
        n.definitionSite >= fnIt->second->control.operations().size())
      throw std::invalid_argument("UseTraceSSA: definition site outside function");
    sortedNodes.push_back(&n);
  }
  std::sort(sortedNodes.begin(), sortedNodes.end(),
            [](const LocatedSVFGNode *a, const LocatedSVFGNode *b) {
              return a->id < b->id;
            });

  llvm::DenseMap<FunctionID, std::vector<const LocatedSVFGNode *>> functionNodes;
  for (const LocatedSVFGNode *n : sortedNodes)
    functionNodes[n->function].push_back(n);

  llvm::DenseSet<NativeID> edgeIDs;
  edgeIDs.reserve(in.edges.size());
  llvm::DenseMap<NativeID, SiteID> consumers;
  llvm::DenseMap<FunctionID, std::vector<const LocatedSVFGEdge *>> functionEdges;
  for (const auto &e : in.edges) {
    if (e.id == NoNativeID || !edgeIDs.insert(e.id).second)
      throw std::invalid_argument("UseTraceSSA: invalid located SVFG edge");
    auto fromIt = nodes.find(e.from);
    auto toIt = nodes.find(e.to);
    if (fromIt == nodes.end() || toIt == nodes.end())
      throw std::invalid_argument("UseTraceSSA: invalid located SVFG edge");
    const auto &from = *fromIt->second, &to = *toIt->second;
    if (!e.boundary) {
      if (from.function != to.function)
        throw std::invalid_argument("UseTraceSSA: cross-function edge lacks boundary semantics");
      SiteID site = e.consumerSite == InvalidID ? to.definitionSite : e.consumerSite;
      if (site == InvalidID || site >= functions[to.function]->control.operations().size())
        throw std::invalid_argument("UseTraceSSA: local transfer has no consumer site");
      consumers.try_emplace(e.id, site);
      functionEdges[from.function].push_back(&e);
    } else if (e.useEvents != Event::None || !e.useEffects.empty()) {
      throw std::invalid_argument("UseTraceSSA: boundary edge cannot invent a local use event");
    }
  }

  llvm::DenseMap<NativeID, ValueID> fastChannels;
  fastChannels.reserve(sortedNodes.size());
  llvm::DenseMap<FunctionID, std::vector<SiteID>> fastSites;

  for (const FunctionLayout *fPtr : sortedFunctions) {
    const auto &f = *fPtr;
    Program p;
    for (const auto &b : f.control.blocks()) p.addBlock(b.name);
    if (!f.control.blocks().empty()) p.setEntry(f.control.entry());
    for (const auto &e : f.control.edges()) p.addEdge(e.from, e.to, e.label);
    const std::size_t numOps = f.control.operations().size();
    std::vector<std::vector<ValueID>> definitions(numOps);
    std::vector<std::vector<ValueID>> uses(numOps);
    std::vector<ValueID> entry;
    auto fnNodesIt = functionNodes.find(f.id);
    if (fnNodesIt != functionNodes.end()) {
      for (const auto *node : fnNodesIt->second) {
        const auto &n = *node;
        auto value = p.addValue(n.label.empty() ? "svfg:" + std::to_string(n.id) : n.label);
        out.channels.emplace(n.id, value);
        fastChannels.try_emplace(n.id, value);
        if (n.definitionSite == InvalidID) entry.push_back(value);
        else definitions[n.definitionSite].push_back(value);
      }
    }
    if (p.blocks().empty() && !entry.empty())
      throw std::invalid_argument("UseTraceSSA: entry definitions in an empty layout");
    if (!p.blocks().empty()) p.addOperation(p.entry(), "SVFG live-on-entry", {}, std::move(entry));
    auto fnEdgesIt = functionEdges.find(f.id);
    if (fnEdgesIt != functionEdges.end()) {
      for (const auto *e : fnEdgesIt->second)
        uses[consumers[e->id]].push_back(fastChannels[e->from]);
    }
    auto &siteMap = out.sites[f.id];
    auto &denseSiteMap = fastSites[f.id];
    denseSiteMap.assign(numOps, InvalidID);
    auto add = [&](SiteID old, BlockID block, EdgeID edge) {
      const auto &label = f.control.operations()[old].label;
      auto now = edge == InvalidID
                     ? p.addOperation(block, label, std::move(uses[old]),
                                      std::move(definitions[old]))
                     : p.addEdgeOperation(edge, label, std::move(uses[old]),
                                          std::move(definitions[old]));
      siteMap.emplace(old, now);
      denseSiteMap[old] = now;
    };
    for (BlockID b = 0; b < f.control.blocks().size(); ++b)
      for (auto s : f.control.blocks()[b].operations) add(s, b, InvalidID);
    for (EdgeID e = 0; e < f.control.edges().size(); ++e)
      for (auto s : f.control.edges()[e].operations) add(s, InvalidID, e);
    out.graph.addHistory(f.id, f.name, Graph::build(std::move(p)));
  }

  SVFGSnapshot snapshot;
  snapshot.nodes.reserve(sortedNodes.size());
  snapshot.edges.reserve(in.edges.size());
  llvm::DenseSet<NativeID> reachable;
  reachable.reserve(sortedNodes.size());
  for (const LocatedSVFGNode *np : sortedNodes) {
    const auto &n = *np;
    ValueID value = fastChannels[n.id];
    const HistoryLayer &layer = out.graph.layer(n.function);
    VersionID defVer = layer.history.definition(value);
    if (defVer == InvalidID) continue;
    reachable.insert(n.id);
    Port port = Port::definition(n.function, value);
    snapshot.nodes.push_back({n.id, port});
    FlowNodeID nodeID = layer.versions[defVer];
    out.graph.setNative(nodeID, n.id);
    if (n.definitionEvents != Event::None)
      out.graph.annotate(nodeID, n.definitionEvents, n.certainty);
    for (const auto &effect : n.definitionEffects)
      out.graph.annotate(nodeID, effect.events, effect.objects, effect.certainty);
  }
  for (const auto &e : in.edges) {
    if (!reachable.count(e.from) || !reachable.count(e.to)) continue;
    SVFGEdgeRecord edge;
    edge.id = e.id; edge.from = e.from; edge.to = e.to; edge.kind = e.kind;
    edge.callSite = e.callSite; edge.objects = e.objects; edge.nativeKind = e.nativeKind;
    edge.guard = e.guard; edge.sourceIsBoundary = e.boundary;
    if (!e.boundary) {
      FunctionID function = nodes[e.from]->function;
      SiteID site = fastSites[function][consumers[e.id]];
      ValueID value = fastChannels[e.from];
      const HistoryLayer &layer = out.graph.layer(function);
      const UseVersion *u = layer.history.use(site, value);
      if (!u) continue; // proven dead CFG site
      edge.consumption = Port::afterUse(function, site, value);
      FlowNodeID afterNode = layer.versions[u->after];
      if (e.useEvents != Event::None)
        out.graph.annotate(afterNode, e.useEvents, e.certainty);
      for (const auto &effect : e.useEffects)
        out.graph.annotate(afterNode, effect.events, effect.objects, effect.certainty);
    }
    snapshot.edges.push_back(std::move(edge));
  }
  snapshot.issues = in.issues;
  out.native = SVFGImporter::append(out.graph, snapshot);
  return out;
}
} // namespace usetracessa
} // namespace lotus
