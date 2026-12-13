#include "IR/UseTraceSSA/TraceFlowGraph.h"

#include <algorithm>
#include <cstdio>
#include <ostream>
#include <sstream>
#include <stdexcept>

#include <llvm/ADT/DenseSet.h>

namespace lotus {
namespace usetracessa {
namespace {
FlowNodeID checkedID(std::size_t n) {
  if (n >= InvalidFlowID) throw std::length_error("UseTraceSSA: flow graph too large");
  return static_cast<FlowNodeID>(n);
}
std::string quoted(const std::string &s) {
  std::string out;
  out.reserve(s.size() + 2);
  out.push_back('"');
  for (unsigned char c : s) {
    switch (c) {
    case '"': out.append("\\\""); break;
    case '\\': out.append("\\\\"); break;
    case '\n': out.append("\\n"); break;
    case '\r': out.append("\\r"); break;
    case '\t': out.append("\\t"); break;
    default:
      if (c < 32) {
        char buf[7];
        std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
        out.append(buf);
      } else {
        out.push_back(static_cast<char>(c));
      }
    }
  }
  out.push_back('"');
  return out;
}
void printObjects(std::ostream &out, const ObjectSet &objects) {
  if (objects.isUnknown()) { out << "null"; return; }
  out << '[';
  bool first = true;
  for (auto object : objects.objects()) {
    if (!first) out << ',';
    first = false; out << '"' << object << '"';
  }
  out << ']';
}
const char *kindName(FlowKind kind) {
  switch (kind) {
  case FlowKind::History: return "history";
  case FlowKind::Direct: return "direct";
  case FlowKind::Memory: return "memory";
  case FlowKind::Call: return "call";
  case FlowKind::Return: return "return";
  case FlowKind::Summary: return "summary";
  case FlowKind::Dependence: return "dependence";
  case FlowKind::Thread: return "thread";
  }
  return "invalid";
}
} // namespace

TraceFlowGraph::TraceFlowGraph(const TraceFlowGraph &other)
    : Nodes(other.Nodes), Edges(other.Edges), Out(other.Out), In(other.In),
      LayerStorage(other.LayerStorage), Issues(other.Issues),
      ResourceUniverse(other.ResourceUniverse), Revision(other.Revision) {
  rebuildLayerIndices();
}

TraceFlowGraph &TraceFlowGraph::operator=(const TraceFlowGraph &other) {
  if (this == &other)
    return *this;
  Nodes = other.Nodes;
  Edges = other.Edges;
  Out = other.Out;
  In = other.In;
  LayerStorage = other.LayerStorage;
  Issues = other.Issues;
  ResourceUniverse = other.ResourceUniverse;
  Revision = other.Revision;
  rebuildLayerIndices();
  return *this;
}

void TraceFlowGraph::rebuildLayerIndices() {
  DenseLayers.clear();
  SparseLayers.clear();
  for (HistoryLayer &entry : LayerStorage) {
    if (entry.function < DenseLayerLimit) {
      if (DenseLayers.size() <= entry.function)
        DenseLayers.resize(entry.function + 1, nullptr);
      DenseLayers[entry.function] = &entry;
    } else {
      SparseLayers[entry.function] = &entry;
    }
  }
}

const HistoryLayer *TraceFlowGraph::findLayer(FunctionID function) const {
  if (function < DenseLayers.size())
    return DenseLayers[function];
  if (function < DenseLayerLimit)
    return nullptr;
  auto it = SparseLayers.find(function);
  return it == SparseLayers.end() ? nullptr : it->second;
}

ObjectSet ObjectSet::unknown() { return {}; }
ObjectSet ObjectSet::known(std::vector<ObjectID> objects) {
  if (objects.size() > 1) {
    std::sort(objects.begin(), objects.end());
    objects.erase(std::unique(objects.begin(), objects.end()), objects.end());
  }
  ObjectSet result;
  result.Unknown = false;
  if (!objects.empty())
    result.Objects =
        std::make_shared<const std::vector<ObjectID>>(std::move(objects));
  return result;
}
const std::vector<ObjectID> &ObjectSet::objects() const {
  static const std::vector<ObjectID> empty;
  return Objects ? *Objects : empty;
}
bool ObjectSet::contains(ObjectID object) const {
  if (Unknown) return true;
  if (!Objects) return false;
  const auto &v = *Objects;
  if (v.size() <= 8) {
    for (ObjectID id : v) {
      if (id == object) return true;
      if (id > object) return false;
    }
    return false;
  }
  return std::binary_search(v.begin(), v.end(), object);
}
bool ObjectSet::intersects(const ObjectSet &other) const {
  if (empty() || other.empty()) return false;
  if (Unknown || other.Unknown) return true;
  const auto &left = *Objects, &right = *other.Objects;
  std::size_t i = 0, j = 0;
  while (i < left.size() && j < right.size()) {
    if (left[i] == right[j])
      return true;
    if (left[i] < right[j])
      ++i;
    else
      ++j;
  }
  return false;
}
FlowNodeID TraceFlowGraph::addNode(FlowNode node) {
  node.id = checkedID(Nodes.size());
  Nodes.push_back(std::move(node));
  ResourceUniverse.reset();
  Out.emplace_back(); In.emplace_back(); ++Revision;
  return Nodes.back().id;
}
FlowEdgeID TraceFlowGraph::addEdge(FlowEdge edge) {
  if (edge.from >= Nodes.size() || edge.to >= Nodes.size())
    throw std::out_of_range("UseTraceSSA: invalid flow edge endpoint");
  if ((edge.kind == FlowKind::Call || edge.kind == FlowKind::Return) &&
      edge.callSite == NoNativeID)
    throw std::invalid_argument("UseTraceSSA: call/return edge needs a call-site ID");
  edge.id = checkedID(Edges.size());
  Edges.push_back(std::move(edge));
  ResourceUniverse.reset();
  Out[Edges.back().from].push_back(Edges.back().id);
  In[Edges.back().to].push_back(Edges.back().id);
  ++Revision;
  return Edges.back().id;
}
void TraceFlowGraph::addHistory(FunctionID function, std::string name, Graph history) {
  if (function == InvalidID || findLayer(function) != nullptr)
    throw std::invalid_argument("UseTraceSSA: duplicate/invalid layer ID");
  // Graph::build verifies before returning. Graph's representation is private
  // and immutable afterwards, so importing it must not repeat that full pass.
  HistoryLayer entry;
  entry.function = function; entry.name = std::move(name);
  entry.history = std::move(history);
  const auto &histNodes = entry.history.nodes();
  const auto &values = entry.history.program().values();
  const auto &ops = entry.history.program().operations();
  const std::size_t numNewNodes = histNodes.size();
  std::size_t numNewEdges = 0;
  for (const Node &n : histNodes)
    numNewEdges += n.incoming.size();

  checkedID(Nodes.size() + numNewNodes);
  checkedID(Edges.size() + numNewEdges);
  Nodes.reserve(Nodes.size() + numNewNodes);
  Out.reserve(Out.size() + numNewNodes);
  In.reserve(In.size() + numNewNodes);
  Edges.reserve(Edges.size() + numNewEdges);
  entry.versions.reserve(numNewNodes);

  char numBuf[32];
  for (const Node &n : histNodes) {
    FlowNode node;
    node.id = static_cast<FlowNodeID>(Nodes.size());
    node.function = function;
    node.version = n.id;
    const std::string &valName = values[n.value];
    int numLen = std::snprintf(numBuf, sizeof(numBuf), "%u", n.id);
    const std::string *siteLabel = n.site != InvalidID ? &ops[n.site].label : nullptr;
    std::size_t labelLen = entry.name.size() + 1 + valName.size() + 1 + numLen +
                           (siteLabel ? 1 + siteLabel->size()
                                      : (n.kind == NodeKind::Phi ? 12 : 0));
    node.label.reserve(labelLen);
    node.label.append(entry.name);
    node.label.push_back(':');
    node.label.append(valName);
    node.label.push_back('.');
    node.label.append(numBuf, static_cast<std::size_t>(numLen));
    if (siteLabel) {
      node.label.push_back(' ');
      node.label.append(*siteLabel);
    } else if (n.kind == NodeKind::Phi) {
      node.label.append(" history-phi");
    }
    entry.versions.push_back(node.id);
    Nodes.push_back(std::move(node));
    Out.emplace_back();
    In.emplace_back();
  }
  for (const Node &n : histNodes) {
    const FlowNodeID toID = entry.versions[n.id];
    for (const auto &pred : n.incoming) {
      FlowEdge edge;
      edge.id = static_cast<FlowEdgeID>(Edges.size());
      edge.from = entry.versions[pred.version];
      edge.to = toID;
      edge.kind = FlowKind::History;
      edge.predecessor = pred.predecessor;
      Out[edge.from].push_back(edge.id);
      In[toID].push_back(edge.id);
      Edges.push_back(std::move(edge));
    }
  }
  LayerStorage.push_back(std::move(entry));
  HistoryLayer *stored = &LayerStorage.back();
  if (function < DenseLayerLimit) {
    if (DenseLayers.size() <= function)
      DenseLayers.resize(function + 1, nullptr);
    DenseLayers[function] = stored;
  } else {
    SparseLayers[function] = stored;
  }
  ResourceUniverse.reset();
  ++Revision;
}
const HistoryLayer &TraceFlowGraph::layer(FunctionID function) const {
  if (const HistoryLayer *found = findLayer(function))
    return *found;
  throw std::out_of_range("UseTraceSSA: unknown history layer");
}
FlowNodeID TraceFlowGraph::version(FunctionID f, VersionID v) const {
  return layer(f).versions.at(v);
}
FlowNodeID TraceFlowGraph::definition(FunctionID f, ValueID v) const {
  const HistoryLayer &l = layer(f);
  auto d = l.history.definition(v);
  if (d == InvalidID) throw std::invalid_argument("UseTraceSSA: unreachable definition port");
  return l.versions.at(d);
}
FlowNodeID TraceFlowGraph::before(FunctionID f, SiteID s, ValueID v) const {
  const HistoryLayer &l = layer(f);
  auto *u = l.history.use(s, v);
  if (!u) throw std::invalid_argument("UseTraceSSA: missing before-use port");
  return l.versions.at(u->before);
}
FlowNodeID TraceFlowGraph::after(FunctionID f, SiteID s, ValueID v) const {
  const HistoryLayer &l = layer(f);
  auto *u = l.history.use(s, v);
  if (!u) throw std::invalid_argument("UseTraceSSA: missing after-use port");
  return l.versions.at(u->after);
}
void TraceFlowGraph::annotate(FlowNodeID id, Event e, Certainty c) {
  auto &n = Nodes.at(id);
  if (n.events != Event::None && n.certainty != c)
    throw std::invalid_argument("UseTraceSSA: split events with different certainties into nodes");
  n.events = n.events | e; n.certainty = c; ++Revision;
  ResourceUniverse.reset();
}
void TraceFlowGraph::annotate(FlowNodeID id, Event events, ObjectSet objects, Certainty c) {
  if (events == Event::None) throw std::invalid_argument("UseTraceSSA: empty guarded effect");
  if (c != Certainty::Must && c != Certainty::May)
    throw std::invalid_argument("UseTraceSSA: invalid effect certainty");
  Nodes.at(id).effects.push_back({events, std::move(objects), c});
  ResourceUniverse.reset();
  ++Revision;
}
EffectiveEvent TraceFlowGraph::effectiveEvent(FlowNodeID id, ObjectID object) const {
  const auto &n = Nodes.at(id);
  EffectiveEvent result{n.events, n.certainty};
  for (const auto &effect : n.effects) {
    if (effect.objects.contains(object)) {
      result.events = result.events | effect.events;
      if (effect.certainty == Certainty::May || effect.objects.isUnknown())
        result.certainty = Certainty::May;
    }
  }
  return result;
}
std::vector<ObjectID> TraceFlowGraph::resourceCandidates() const {
  if (ResourceUniverse) return *ResourceUniverse;
  std::vector<ObjectID> result;
  llvm::DenseSet<const std::vector<ObjectID> *> guards;
  bool unknown = false;
  for (const auto &n : Nodes) {
    for (const auto &effect : n.effects) {
      if (effect.objects.isUnknown())
        unknown = true;
      else if (!effect.objects.empty() &&
               guards.insert(&effect.objects.objects()).second) {
        const auto &objs = effect.objects.objects();
        result.insert(result.end(), objs.begin(), objs.end());
      }
    }
  }
  for (const auto &edge : Edges) {
    if (!edge.objects.isUnknown() && !edge.objects.empty() &&
        guards.insert(&edge.objects.objects()).second) {
      const auto &objs = edge.objects.objects();
      result.insert(result.end(), objs.begin(), objs.end());
    }
  }
  if (unknown)
    result.push_back(UnknownResource);
  if (result.size() > 1) {
    std::sort(result.begin(), result.end());
    result.erase(std::unique(result.begin(), result.end()), result.end());
  }
  return result;
}
void TraceFlowGraph::setResourceUniverse(std::vector<ObjectID> objects) {
  if (objects.size() > 1) {
    std::sort(objects.begin(), objects.end());
    objects.erase(std::unique(objects.begin(), objects.end()), objects.end());
  }
  ResourceUniverse = std::move(objects);
  ++Revision;
}
FlowStatistics TraceFlowGraph::statistics() const {
  FlowStatistics s;
  s.flowEdges = Edges.size();
  for (const auto &layer : LayerStorage) {
    for (const auto &n : layer.history.nodes()) {
      ++s.historyNodes;
      s.historyPsiNodes += n.kind == NodeKind::Psi;
      s.historyPhiNodes += n.kind == NodeKind::Phi;
    }
  }
  auto count = [&](const ObjectSet &objects) {
    if (objects.isUnknown()) ++s.unknownObjectSets;
    else s.knownObjectCardinality += objects.objects().size();
  };
  for (const auto &n : Nodes) {
    for (const auto &effect : n.effects) {
      ++s.guardedEffects;
      count(effect.objects);
    }
  }
  for (const auto &e : Edges) count(e.objects);
  return s;
}
void TraceFlowGraph::setNative(FlowNodeID id, NativeID native) {
  auto &n = Nodes.at(id);
  if (n.native != NoNativeID && n.native != native)
    throw std::invalid_argument("UseTraceSSA: conflicting native node provenance");
  n.native = native; ++Revision;
}
void TraceFlowGraph::setSourceLocation(FlowNodeID id, std::string location) {
  Nodes.at(id).sourceLocation = std::move(location);
  ++Revision;
}
void TraceFlowGraph::disableEdge(FlowEdgeID id) {
  Edges.at(id).enabled = false; ResourceUniverse.reset(); ++Revision;
}
void TraceFlowGraph::addIssue(std::string issue) { Issues.push_back(std::move(issue)); ++Revision; }
std::vector<FlowNodeID> TraceFlowGraph::select(Event events) const {
  std::vector<FlowNodeID> result;
  for (const auto &n : Nodes) {
    if (hasEvent(n.events, events)) {
      result.push_back(n.id);
      continue;
    }
    for (const auto &effect : n.effects) {
      if (!effect.objects.empty() && hasEvent(effect.events, events)) {
        result.push_back(n.id);
        break;
      }
    }
  }
  return result;
}
bool TraceFlowGraph::hasAnyEvent(Event events) const {
  for (const auto &n : Nodes) {
    if (hasEvent(n.events, events))
      return true;
    for (const auto &effect : n.effects) {
      if (!effect.objects.empty() && hasEvent(effect.events, events))
        return true;
    }
  }
  return false;
}
bool TraceFlowGraph::verify(std::string *error) const {
  auto fail = [&](const char *s) { if (error) *error = s; return false; };
  if (Nodes.size() != Out.size() || Nodes.size() != In.size()) return fail("adjacency size");
  std::vector<unsigned> seenOut(Edges.size()), seenIn(Edges.size());
  for (std::size_t i = 0; i < Nodes.size(); ++i) {
    if (Nodes[i].id != i) return fail("node ID mismatch");
    if (Nodes[i].certainty != Certainty::Must && Nodes[i].certainty != Certainty::May)
      return fail("invalid certainty");
    for (const auto &effect : Nodes[i].effects) {
      if (effect.events == Event::None) return fail("empty guarded effect");
      if (effect.certainty != Certainty::Must && effect.certainty != Certainty::May)
        return fail("invalid guarded certainty");
      const auto &objects = effect.objects.objects();
      if ((effect.objects.isUnknown() && !objects.empty()) ||
          !std::is_sorted(objects.begin(), objects.end()) ||
          std::adjacent_find(objects.begin(), objects.end()) != objects.end())
        return fail("malformed guarded object set");
    }
    for (auto e : Out[i]) {
      if (e >= Edges.size() || Edges[e].from != i) return fail("outgoing edge mismatch");
      ++seenOut[e];
    }
    for (auto e : In[i]) {
      if (e >= Edges.size() || Edges[e].to != i) return fail("incoming edge mismatch");
      ++seenIn[e];
    }
  }
  for (std::size_t i = 0; i < Edges.size(); ++i) {
    const auto &e = Edges[i];
    if (e.id != i || seenOut[i] != 1 || seenIn[i] != 1) return fail("edge ID/adjacency mismatch");
    if ((e.kind == FlowKind::Call || e.kind == FlowKind::Return) && e.callSite == NoNativeID)
      return fail("missing call-site ID");
  }
  if (error) error->clear();
  return true;
}
void TraceFlowGraph::printDOT(std::ostream &out) const {
  out << "digraph UseTraceSSA {\n";
  for (const auto &n : Nodes) {
    std::ostringstream label;
    label << n.label << "\nevents=" << static_cast<std::uint32_t>(n.events)
          << " " << (n.certainty == Certainty::Must ? "must" : "may");
    for (const auto &effect : n.effects) {
      label << "\neffect=" << static_cast<std::uint32_t>(effect.events)
            << " " << (effect.certainty == Certainty::Must ? "must" : "may") << " @";
      printObjects(label, effect.objects);
    }
    out << "  n" << n.id << " [label=" << quoted(label.str()) << "];\n";
  }
  for (const auto &e : Edges) if (e.enabled) {
    std::ostringstream label;
    label << kindName(e.kind);
    if (!e.guard.empty()) label << ':' << e.guard;
    label << " @";
    printObjects(label, e.objects);
    out << "  n" << e.from << " -> n" << e.to << " [label="
        << quoted(label.str())
        << "];\n";
  }
  out << "}\n";
}
void TraceFlowGraph::printJSON(std::ostream &out) const {
  out << "{\"schema\":\"lotus-usetracessa-2\",\"complete\":" << (complete() ? "true" : "false")
      << ",\"issues\":[";
  for (std::size_t i = 0; i < Issues.size(); ++i) out << (i ? "," : "") << quoted(Issues[i]);
  out << "],\"resource_universe\":";
  if (!ResourceUniverse) out << "null";
  else {
    out << '[';
    for (std::size_t i = 0; i < ResourceUniverse->size(); ++i)
      out << (i ? "," : "") << '"' << (*ResourceUniverse)[i] << '"';
    out << ']';
  }
  out << ",\"nodes\":[";
  for (const auto &n : Nodes) {
    out << (n.id ? "," : "") << "{\"id\":" << n.id
        << ",\"label\":" << quoted(n.label)
        << ",\"source_location\":" << quoted(n.sourceLocation)
        << ",\"function\":" << n.function << ",\"version\":" << n.version
        << ",\"native\":\"" << n.native << '"'
        << ",\"events\":" << static_cast<std::uint32_t>(n.events)
        << ",\"certainty\":"
        << (n.certainty == Certainty::Must ? "\"must\"" : "\"may\"")
        << ",\"effects\":[";
    bool first = true;
    for (const auto &effect : n.effects) {
      if (!first) out << ',';
      first = false;
      out << "{\"events\":" << static_cast<std::uint32_t>(effect.events)
          << ",\"certainty\":"
          << (effect.certainty == Certainty::Must ? "\"must\"" : "\"may\"")
          << ",\"objects\":";
      printObjects(out, effect.objects);
      out << '}';
    }
    out << "]}";
  }
  out << "],\"edges\":[";
  for (const auto &e : Edges) {
    out << (e.id ? "," : "") << "{\"id\":" << e.id << ",\"from\":" << e.from
        << ",\"to\":" << e.to << ",\"kind\":\"" << kindName(e.kind) << '"'
        << ",\"callsite\":\"" << e.callSite << '"'
        << ",\"native\":\"" << e.native << '"'
        << ",\"native_kind\":" << e.nativeKind << ",\"predecessor\":" << e.predecessor
        << ",\"enabled\":" << (e.enabled ? "true" : "false")
        << ",\"guard\":" << quoted(e.guard) << ",\"objects\":";
    printObjects(out, e.objects);
    out << '}';
  }
  out << "]}\n";
}
} // namespace usetracessa
} // namespace lotus
