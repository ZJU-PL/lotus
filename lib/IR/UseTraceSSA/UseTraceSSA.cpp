#include "IR/UseTraceSSA/UseTraceSSA.h"

#include <algorithm>
#include <cstdint>
#include <deque>
#include <ostream>
#include <sstream>
#include <stdexcept>
#include <utility>

#include <llvm/ADT/DenseSet.h>
#include <llvm/ADT/SmallVector.h>

namespace lotus {
namespace usetracessa {
namespace {

ID nextID(std::size_t size) {
  if (size >= InvalidID)
    throw std::length_error("UseTraceSSA: identifier space exhausted");
  return static_cast<ID>(size);
}

std::vector<ValueID> uniqueValues(std::vector<ValueID> values) {
  if (values.size() <= 1)
    return values;
  if (values.size() == 2) {
    if (values[0] == values[1])
      values.pop_back();
    return values;
  }
  std::vector<ValueID> result;
  result.reserve(values.size());
  if (values.size() > 8) {
    llvm::DenseSet<ValueID> seen;
    seen.reserve(values.size());
    for (auto value : values)
      if (seen.insert(value).second)
        result.push_back(value);
    return result;
  }
  for (ValueID v : values) {
    bool found = false;
    for (ValueID r : result) {
      if (r == v) {
        found = true;
        break;
      }
    }
    if (!found)
      result.push_back(v);
  }
  return result;
}

bool hasDuplicateValues(const std::vector<ValueID> &values) {
  if (values.size() <= 1)
    return false;
  if (values.size() == 2)
    return values[0] == values[1];
  if (values.size() <= 8) {
    for (std::size_t i = 0; i < values.size(); ++i)
      for (std::size_t j = i + 1; j < values.size(); ++j)
        if (values[i] == values[j])
          return true;
    return false;
  }
  llvm::DenseSet<ValueID> seen;
  seen.reserve(values.size());
  for (ValueID v : values)
    if (!seen.insert(v).second)
      return true;
  return false;
}

std::string escape(const std::string &text) {
  std::string result;
  result.reserve(text.size());
  for (unsigned char ch : text) {
    switch (ch) {
    case '"': result += "\\\""; break;
    case '\\': result += "\\\\"; break;
    case '\n': result += "\\n"; break;
    case '\r': result += "\\r"; break;
    case '\t': result += "\\t"; break;
    default: result += ch >= 32 ? static_cast<char>(ch) : '?'; break;
    }
  }
  return result;
}

const char *kindName(NodeKind kind) {
  switch (kind) {
  case NodeKind::Definition: return "def";
  case NodeKind::Psi: return "psi";
  case NodeKind::Phi: return "phi";
  }
  return "?";
}

} // namespace

ValueID Program::addValue(std::string name) {
  ValueID id = nextID(Values.size());
  Values.push_back(std::move(name));
  return id;
}

BlockID Program::addBlock(std::string name) {
  BlockID id = nextID(Blocks.size());
  Blocks.push_back({std::move(name), {}});
  if (Entry == InvalidID)
    Entry = id;
  return id;
}

void Program::setEntry(BlockID block) {
  if (block >= Blocks.size())
    throw std::out_of_range("UseTraceSSA: invalid entry block");
  Entry = block;
}

EdgeID Program::addEdge(BlockID from, BlockID to, std::string label) {
  if (from >= Blocks.size() || to >= Blocks.size())
    throw std::out_of_range("UseTraceSSA: invalid CFG edge endpoint");
  EdgeID id = nextID(Edges.size());
  Edges.push_back({from, to, std::move(label), {}});
  return id;
}

SiteID Program::makeOperation(std::string label, std::vector<ValueID> uses,
                              std::vector<ValueID> definitions) {
  const std::size_t numValues = Values.size();
  for (ValueID v : uses)
    if (v >= numValues)
      throw std::out_of_range("UseTraceSSA: invalid used value");
  for (ValueID v : definitions)
    if (v >= numValues)
      throw std::out_of_range("UseTraceSSA: invalid defined value");
  if (hasDuplicateValues(definitions))
    throw std::invalid_argument("UseTraceSSA: duplicate definition in an operation");
  SiteID id = nextID(Operations.size());
  Operations.push_back({id, std::move(label), uniqueValues(std::move(uses)),
                        std::move(definitions)});
  return id;
}

SiteID Program::addOperation(BlockID block, std::string label,
                             std::vector<ValueID> uses,
                             std::vector<ValueID> definitions) {
  if (block >= Blocks.size())
    throw std::out_of_range("UseTraceSSA: invalid block");
  SiteID id = makeOperation(std::move(label), std::move(uses),
                            std::move(definitions));
  Blocks[block].operations.push_back(id);
  return id;
}

SiteID Program::addEdgeOperation(EdgeID edge, std::string label,
                                 std::vector<ValueID> uses,
                                 std::vector<ValueID> definitions) {
  if (edge >= Edges.size())
    throw std::out_of_range("UseTraceSSA: invalid edge");
  SiteID id = makeOperation(std::move(label), std::move(uses),
                            std::move(definitions));
  Edges[edge].operations.push_back(id);
  return id;
}

VersionID Graph::addNode(NodeKind kind, ValueID value, RegionID region,
                         SiteID site) {
  VersionID id = nextID(Nodes.size());
  Nodes.push_back({id, kind, value, region, site, {}});
  return id;
}

bool Graph::dominates(RegionID a, RegionID b) const {
  return a < Regions.size() && b < Regions.size() &&
         Regions[a].reachable && Regions[b].reachable &&
         DomIn[a] <= DomIn[b] && DomOut[b] <= DomOut[a];
}

/// Pruned SSA construction applied to the history variable for each original
/// SSA value. A real definition and every psi are definitions of that history
/// variable. PHIs are placed in their live iterated dominance frontier.
class Constructor {
public:
  explicit Constructor(Graph &graph) : G(graph), P(graph.Input) {}
  void run() {
    expandEdges();
    if (G.Regions.empty()) {
      if (!P.values().empty())
        throw std::invalid_argument("UseTraceSSA: values in an empty function");
      return;
    }
    computeDominators();
    collectDefinitionsAndLivenessSeeds();
    checkOriginalSSA();
    placePhis();
    rename();
    // Nodes are iterated in strictly increasing node.id order, so each Users[v]
    // is already sorted; deduplicating adjacent identical IDs avoids sorting.
    G.Users.resize(G.Nodes.size());
    for (const Node &node : G.Nodes) {
      for (const Incoming &input : node.incoming) {
        auto &users = G.Users[input.version];
        if (users.empty() || users.back() != node.id)
          users.push_back(node.id);
      }
    }
    for (SiteID site = 0; site < G.Uses.size(); ++site) {
      if (G.Uses[site].size() <= 8)
        continue;
      auto &index = G.WideUses[site];
      index.reserve(G.Uses[site].size());
      for (ID i = 0; i < G.Uses[site].size(); ++i)
        index.push_back({G.Uses[site][i].value, i});
      std::sort(index.begin(), index.end());
    }
  }

private:
  Graph &G;
  const Program &P;
  std::vector<RegionID> RPO;
  std::vector<ID> RPOIndex;
  std::vector<std::vector<RegionID>> DomChildren;
  std::vector<ID> DomDepth;
  std::vector<std::vector<RegionID>> DefBlocks, LiveSeeds;
  std::vector<std::vector<std::pair<ValueID, VersionID>>> Phis;
  std::vector<std::vector<std::pair<ValueID, VersionID>>> Psis;
  std::vector<SiteID> OriginalDefs;
  std::size_t ReachableUseCount = 0;

  void expandEdges() {
    const std::size_t numBlocks = P.blocks().size();
    const std::size_t numEdges = P.edges().size();
    const std::size_t numRegions = numBlocks + numEdges;
    nextID(numRegions);
    G.Regions.resize(numRegions);
    G.Uses.resize(P.operations().size());
    G.Definitions.assign(P.values().size(), InvalidID);
    G.SiteRegion.assign(P.operations().size(), InvalidID);
    G.SitePosition.assign(P.operations().size(), InvalidID);
    for (BlockID b = 0; b < numBlocks; ++b) {
      G.Regions[b].block = b;
      G.Regions[b].operations = P.blocks()[b].operations;
    }
    for (EdgeID e = 0; e < numEdges; ++e) {
      const Edge &edge = P.edges()[e];
      RegionID r = static_cast<RegionID>(numBlocks) + e;
      G.Regions[r].edge = e;
      G.Regions[r].operations = edge.operations;
      G.Regions[edge.from].successors.push_back(r);
      G.Regions[r].predecessors.push_back(edge.from);
      G.Regions[r].successors.push_back(edge.to);
      G.Regions[edge.to].predecessors.push_back(r);
    }
    for (RegionID r = 0; r < numRegions; ++r) {
      const auto &ops = G.Regions[r].operations;
      for (ID pos = 0; pos < ops.size(); ++pos) {
        SiteID s = ops[pos];
        G.SiteRegion[s] = r;
        G.SitePosition[s] = pos;
      }
    }
    if (!G.Regions.empty() && P.entry() >= numBlocks)
      throw std::invalid_argument("UseTraceSSA: missing entry block");
  }

  void computeDominators() {
    const std::size_t numRegions = G.Regions.size();
    // Nonrecursive DFS: very deep generated CFGs must not exhaust the stack.
    std::vector<std::pair<RegionID, std::size_t>> stack;
    stack.reserve(numRegions);
    RegionID entry = P.entry();
    G.Regions[entry].reachable = true;
    stack.push_back({entry, 0});
    std::vector<RegionID> postorder;
    postorder.reserve(numRegions);
    while (!stack.empty()) {
      auto &frame = stack.back();
      Region &r = G.Regions[frame.first];
      if (frame.second < r.successors.size()) {
        RegionID child = r.successors[frame.second++];
        if (!G.Regions[child].reachable) {
          G.Regions[child].reachable = true;
          stack.push_back({child, 0});
        }
      } else {
        postorder.push_back(frame.first);
        stack.pop_back();
      }
    }
    // Like an LLVM function entry, the external entry is not a loop header.
    for (RegionID pred : G.Regions[entry].predecessors)
      if (G.Regions[pred].reachable)
        throw std::invalid_argument("UseTraceSSA: entry has a reachable predecessor; "
                                    "add a pre-entry block");
    RPO.assign(postorder.rbegin(), postorder.rend());
    RPOIndex.assign(numRegions, InvalidID);
    for (ID i = 0; i < RPO.size(); ++i)
      RPOIndex[RPO[i]] = i;
    G.IDom.assign(numRegions, InvalidID);
    G.IDom[entry] = entry;
    auto intersect = [&](RegionID a, RegionID b) {
      while (a != b) {
        while (RPOIndex[a] > RPOIndex[b]) a = G.IDom[a];
        while (RPOIndex[b] > RPOIndex[a]) b = G.IDom[b];
      }
      return a;
    };
    // Cooper-style immediate dominators. Single-predecessor regions (including
    // every virtual edge region) bypass intersect().
    bool changed = true;
    while (changed) {
      changed = false;
      for (std::size_t i = 1; i < RPO.size(); ++i) {
        RegionID r = RPO[i], newIDom = InvalidID;
        const auto &preds = G.Regions[r].predecessors;
        if (preds.size() == 1) {
          RegionID pred = preds[0];
          if (G.IDom[pred] != InvalidID)
            newIDom = pred;
        } else {
          for (RegionID pred : preds)
            if (G.IDom[pred] != InvalidID)
              newIDom = newIDom == InvalidID ? pred : intersect(pred, newIDom);
        }
        if (G.IDom[r] != newIDom) {
          G.IDom[r] = newIDom;
          changed = true;
        }
      }
    }
    DomChildren.resize(numRegions);
    DomDepth.resize(numRegions);
    for (RegionID r : RPO)
      if (r != entry) {
        DomChildren[G.IDom[r]].push_back(r);
        DomDepth[r] = DomDepth[G.IDom[r]] + 1;
      }
    G.DomIn.assign(numRegions, InvalidID);
    G.DomOut.assign(numRegions, InvalidID);
    ID clock = 0;
    stack.push_back({entry, 0});
    G.DomIn[entry] = clock++;
    while (!stack.empty()) {
      auto &f = stack.back();
      if (f.second < DomChildren[f.first].size()) {
        RegionID child = DomChildren[f.first][f.second++];
        G.DomIn[child] = clock++;
        stack.push_back({child, 0});
      } else {
        // Half-open DFS intervals need only one tick per region.
        G.DomOut[f.first] = clock;
        stack.pop_back();
      }
    }
  }

  void collectDefinitionsAndLivenessSeeds() {
    DefBlocks.resize(P.values().size());
    LiveSeeds.resize(P.values().size());
    OriginalDefs.assign(P.values().size(), InvalidID);
    Psis.resize(P.operations().size());
    Phis.resize(G.Regions.size());
    // Region order, not hash iteration order, controls all generated IDs.
    std::vector<std::uint8_t> defined(P.values().size(), 0);
    std::vector<ValueID> reset_defined;
    for (RegionID r = 0; r < G.Regions.size(); ++r) {
      if (!G.Regions[r].reachable) continue;
      for (SiteID s : G.Regions[r].operations) {
        const Operation &op = P.operations()[s];
        ReachableUseCount += op.uses.size();
        for (ValueID v : op.uses) {
          if (!defined[v]) {
            if (LiveSeeds[v].empty() || LiveSeeds[v].back() != r)
              LiveSeeds[v].push_back(r);
            defined[v] = 1;
            reset_defined.push_back(v);
          }
          if (DefBlocks[v].empty() || DefBlocks[v].back() != r)
            DefBlocks[v].push_back(r);
        }
        for (ValueID v : op.definitions) {
          if (OriginalDefs[v] != InvalidID)
            throw std::invalid_argument("UseTraceSSA: multiple SSA definitions of " +
                                        P.values()[v]);
          OriginalDefs[v] = s;
          if (DefBlocks[v].empty() || DefBlocks[v].back() != r)
            DefBlocks[v].push_back(r);
          if (!defined[v]) {
            defined[v] = 1;
            reset_defined.push_back(v);
          }
        }
      }
      for (ValueID v : reset_defined) defined[v] = 0;
      reset_defined.clear();
    }
  }

  void checkOriginalSSA() {
    for (RegionID r : RPO)
      for (SiteID s : G.Regions[r].operations)
        for (ValueID v : P.operations()[s].uses) {
          SiteID def = OriginalDefs[v];
          if (def == InvalidID || !G.dominates(G.SiteRegion[def], r) ||
              (G.SiteRegion[def] == r &&
               G.SitePosition[def] >= G.SitePosition[s]))
            throw std::invalid_argument("UseTraceSSA: definition does not dominate use "
                                        "of " + P.values()[v] + " at " +
                                        P.operations()[s].label);
        }
    G.Nodes.reserve(P.values().size() + ReachableUseCount);
    for (ValueID v = 0; v < P.values().size(); ++v) {
      SiteID s = OriginalDefs[v];
      if (s != InvalidID)
        G.Definitions[v] =
            G.addNode(NodeKind::Definition, v, G.SiteRegion[s], s);
    }
  }

  void placePhis() {
    const std::size_t numRegions = G.Regions.size();
    // Generation stamps avoid per-value reset loops and bool-vector bit-packing.
    std::vector<std::uint32_t> defStamp(numRegions, 0);
    std::vector<std::uint32_t> liveStamp(numRegions, 0);
    std::vector<std::uint32_t> treeStamp(numRegions, 0);
    std::vector<std::uint32_t> phiStamp(numRegions, 0);
    std::uint32_t gen = 0;

    using Priority = std::pair<ID, RegionID>;
    std::vector<Priority> pending;
    std::vector<RegionID> liveWork;
    std::vector<RegionID> work;

    for (ValueID v = 0; v < P.values().size(); ++v) {
      // If a value is never live across a region entry, no history phi can be
      // live for it.
      if (LiveSeeds[v].empty())
        continue;

      ++gen;
      if (gen == 0) {
        std::fill(defStamp.begin(), defStamp.end(), 0);
        std::fill(liveStamp.begin(), liveStamp.end(), 0);
        std::fill(treeStamp.begin(), treeStamp.end(), 0);
        std::fill(phiStamp.begin(), phiStamp.end(), 0);
        gen = 1;
      }

      // Sparse backward liveness, killed by original definitions and psis.
      for (RegionID r : DefBlocks[v]) defStamp[r] = gen;
      liveWork.clear();
      for (RegionID r : LiveSeeds[v]) {
        liveStamp[r] = gen;
        liveWork.push_back(r);
      }

      for (std::size_t i = 0; i < liveWork.size(); ++i) {
        for (RegionID pred : G.Regions[liveWork[i]].predecessors)
          if (G.Regions[pred].reachable && defStamp[pred] != gen &&
              liveStamp[pred] != gen) {
            liveStamp[pred] = gen;
            liveWork.push_back(pred);
          }
      }

      // Compute the live iterated frontier directly, bottom-up on the
      // dominator tree.
      pending.clear();
      for (auto r : DefBlocks[v]) {
        pending.push_back({DomDepth[r], r});
        treeStamp[r] = gen;
      }
      std::make_heap(pending.begin(), pending.end());

      while (!pending.empty()) {
        std::pop_heap(pending.begin(), pending.end());
        auto root = pending.back();
        pending.pop_back();
        work.clear();
        work.push_back(root.second);
        while (!work.empty()) {
          auto current = work.back();
          work.pop_back();
          for (auto join : G.Regions[current].successors) {
            if (!G.Regions[join].reachable || DomDepth[join] > root.first ||
                phiStamp[join] == gen)
              continue;
            phiStamp[join] = gen;
            if (liveStamp[join] != gen)
              continue;
            VersionID phi = G.addNode(NodeKind::Phi, v, join, InvalidID);
            Phis[join].push_back({v, phi});
            if (defStamp[join] != gen) {
              pending.push_back({DomDepth[join], join});
              std::push_heap(pending.begin(), pending.end());
            }
          }
          for (auto child : DomChildren[current])
            if (treeStamp[child] != gen) {
              treeStamp[child] = gen;
              work.push_back(child);
            }
        }
      }
    }
    // Preallocate psis; renaming fills operands, including backedge operands.
    for (RegionID r = 0; r < numRegions; ++r)
      if (G.Regions[r].reachable)
        for (SiteID s : G.Regions[r].operations) {
          const auto &uses = P.operations()[s].uses;
          if (uses.empty()) continue;
          Psis[s].reserve(uses.size());
          for (ValueID v : uses)
            Psis[s].push_back({v, G.addNode(NodeKind::Psi, v, r, s)});
        }
  }

  void rename() {
    std::vector<std::vector<VersionID>> versions(P.values().size());
    std::vector<ValueID> pushedStack;
    pushedStack.reserve(G.Nodes.size());
    struct Frame {
      RegionID region;
      std::size_t child = 0;
      std::size_t pushedMark = 0;
      bool entered = false;
    };
    std::vector<Frame> stack;
    stack.reserve(RPO.size());
    stack.push_back({P.entry(), 0, 0, false});
    while (!stack.empty()) {
      Frame &frame = stack.back();
      RegionID r = frame.region;
      if (!frame.entered) {
        frame.entered = true;
        frame.pushedMark = pushedStack.size();
        auto push = [&](ValueID v, VersionID n) {
          versions[v].push_back(n);
          pushedStack.push_back(v);
        };
        for (const auto &phi : Phis[r]) push(phi.first, phi.second);
        for (SiteID s : G.Regions[r].operations) {
          const Operation &op = P.operations()[s];
          if (!op.uses.empty()) {
            auto &siteUses = G.Uses[s];
            siteUses.reserve(op.uses.size());
            const auto &sitePsis = Psis[s];
            for (std::size_t index = 0; index < op.uses.size(); ++index) {
              ValueID v = op.uses[index];
              if (versions[v].empty())
                throw std::logic_error("UseTraceSSA: missing history during renaming");
              VersionID before = versions[v].back(),
                        after = sitePsis[index].second;
              G.Nodes[after].incoming.push_back({before, InvalidID});
              siteUses.push_back({s, v, before, after});
              push(v, after);
            }
          }
          for (ValueID v : op.definitions) push(v, G.Definitions[v]);
        }
        for (RegionID succ : G.Regions[r].successors)
          for (const auto &phi : Phis[succ]) {
            ValueID v = phi.first;
            if (versions[v].empty())
              throw std::logic_error("UseTraceSSA: undefined phi incoming history");
            G.Nodes[phi.second].incoming.push_back({versions[v].back(), r});
          }
      }
      if (frame.child < DomChildren[r].size()) {
        RegionID child = DomChildren[r][frame.child++];
        stack.push_back({child, 0, 0, false});
      } else {
        while (pushedStack.size() > frame.pushedMark) {
          versions[pushedStack.back()].pop_back();
          pushedStack.pop_back();
        }
        stack.pop_back();
      }
    }
    for (Node &node : G.Nodes) {
      if (node.kind == NodeKind::Phi && node.incoming.size() > 1) {
        std::sort(node.incoming.begin(), node.incoming.end(),
                  [](const Incoming &a, const Incoming &b) {
                    return a.predecessor < b.predecessor;
                  });
      }
    }
  }
};

Graph Graph::build(Program program) {
  Graph graph;
  graph.Input = std::move(program);
  Constructor(graph).run();
#ifndef NDEBUG
  std::string error;
  if (!graph.verify(&error))
    throw std::logic_error("UseTraceSSA construction invariant: " + error);
#endif
  return graph;
}

const UseVersion *Graph::use(SiteID site, ValueID value) const {
  if (site >= Uses.size()) return nullptr;
  const auto &siteUses = Uses[site];
  if (siteUses.size() > 8) {
    const auto &index = WideUses.at(site);
    auto found = std::lower_bound(index.begin(), index.end(),
                                  std::make_pair(value, ID(0)));
    return found != index.end() && found->first == value
               ? &siteUses[found->second]
               : nullptr;
  }
  for (const UseVersion &u : siteUses)
    if (u.value == value) return &u;
  return nullptr;
}

RegionID Graph::blockRegion(BlockID block) const {
  if (block >= Input.blocks().size())
    throw std::out_of_range("UseTraceSSA: invalid block");
  return block;
}

RegionID Graph::edgeRegion(EdgeID edge) const {
  if (edge >= Input.edges().size())
    throw std::out_of_range("UseTraceSSA: invalid edge");
  return static_cast<RegionID>(Input.blocks().size()) + edge;
}

std::vector<VersionID>
Graph::findPath(VersionID source, VersionID sink,
                const std::vector<VersionID> &traps) const {
  if (source >= Nodes.size() || sink >= Nodes.size())
    throw std::out_of_range("UseTraceSSA: invalid reachability endpoint");
  std::vector<std::uint8_t> blocked;
  if (!traps.empty()) {
    blocked.assign(Nodes.size(), 0);
    for (VersionID t : traps) {
      if (t >= Nodes.size()) throw std::out_of_range("UseTraceSSA: invalid trap");
      blocked[t] = 1;
    }
    if (blocked[source] || blocked[sink]) return {};
  }
  if (source == sink) return {source};
  std::vector<VersionID> parent(Nodes.size(), InvalidID);
  std::vector<VersionID> queue;
  queue.push_back(source);
  parent[source] = source;
  for (std::size_t i = 0; i < queue.size(); ++i) {
    VersionID current = queue[i];
    for (VersionID next : Users[current]) {
      if ((!blocked.empty() && blocked[next]) || parent[next] != InvalidID)
        continue;
      parent[next] = current;
      if (next == sink) {
        std::vector<VersionID> path{sink};
        while (path.back() != source) path.push_back(parent[path.back()]);
        std::reverse(path.begin(), path.end());
        return path;
      }
      queue.push_back(next);
    }
  }
  return {};
}

bool Graph::verify(std::string *error) const {
  if (error) error->clear();
  auto fail = [&](const std::string &message) {
    if (error) *error = message;
    return false;
  };
  if (Nodes.size() != Users.size() || Uses.size() != Input.operations().size() ||
      Definitions.size() != Input.values().size())
    return fail("inconsistent graph tables");
  std::vector<unsigned> psiBindings(Nodes.size(), 0);
  // Check reverse adjacency in-place by tracking the next expected cursor in
  // each Users[v] vector (Nodes are visited in ascending ID order).
  std::vector<std::size_t> userCursor(Nodes.size(), 0);
  llvm::SmallVector<RegionID, 8> expectedPreds;
  llvm::SmallVector<RegionID, 8> actualPreds;
  for (VersionID id = 0; id < Nodes.size(); ++id) {
    const Node &n = Nodes[id];
    if (n.id != id || n.value >= Input.values().size() ||
        n.region >= Regions.size() || !Regions[n.region].reachable)
      return fail("invalid node identity or location");
    if (n.kind != NodeKind::Phi &&
        (n.site >= Input.operations().size() || SiteRegion[n.site] != n.region))
      return fail("invalid definition/use site");
    if (n.kind == NodeKind::Definition &&
        (!n.incoming.empty() || Definitions[n.value] != id))
      return fail("definition must be the unique root");
    if (n.kind == NodeKind::Psi && n.incoming.size() != 1)
      return fail("psi must have one input");
    if (n.kind == NodeKind::Phi) {
      if (n.site != InvalidID) return fail("history phi has an original site");
      expectedPreds.clear();
      actualPreds.clear();
      for (RegionID p : Regions[n.region].predecessors)
        if (Regions[p].reachable) expectedPreds.push_back(p);
      for (const Incoming &in : n.incoming) actualPreds.push_back(in.predecessor);
      std::sort(expectedPreds.begin(), expectedPreds.end());
      std::sort(actualPreds.begin(), actualPreds.end());
      if (expectedPreds != actualPreds || expectedPreds.size() < 2)
        return fail("phi does not cover the reachable predecessor edges");
    }
    for (const Incoming &in : n.incoming) {
      if (in.version >= Nodes.size() || Nodes[in.version].value != n.value)
        return fail("invalid input or cross-value history edge");
      const Node &src = Nodes[in.version];
      RegionID target = n.kind == NodeKind::Phi ? in.predecessor : n.region;
      if (!dominates(src.region, target))
        return fail("version does not dominate its input use");
      if (n.kind == NodeKind::Psi) {
        if (in.predecessor != InvalidID)
          return fail("psi has an edge predecessor");
        if (src.region == target && src.kind != NodeKind::Phi &&
            SitePosition[src.site] >= SitePosition[n.site])
          return fail("psi reads a future version");
      }
      const auto &users = Users[in.version];
      std::size_t &cursor = userCursor[in.version];
      if (cursor > 0 && users[cursor - 1] == id)
        continue;
      if (cursor >= users.size() || users[cursor] != id)
        return fail("reverse adjacency mismatch");
      ++cursor;
    }
  }
  for (VersionID id = 0; id < Nodes.size(); ++id)
    if (userCursor[id] != Users[id].size())
      return fail("reverse adjacency mismatch");
  for (SiteID s = 0; s < Uses.size(); ++s) {
    if (!Regions[SiteRegion[s]].reachable) {
      if (!Uses[s].empty()) return fail("analyzed an unreachable use");
      continue;
    }
    const auto &expected = Input.operations()[s].uses;
    if (Uses[s].size() != expected.size()) return fail("missing use binding");
    for (std::size_t index = 0; index < expected.size(); ++index) {
      ValueID v = expected[index];
      const UseVersion *u = &Uses[s][index];
      if (u->value != v || u->site != s || u->before >= Nodes.size() ||
          u->after >= Nodes.size())
        return fail("invalid use binding");
      const Node &psi = Nodes[u->after];
      if (psi.kind != NodeKind::Psi || psi.site != s || psi.value != v ||
          psi.incoming[0].version != u->before)
        return fail("binding does not name its psi");
      ++psiBindings[u->after];
    }
  }
  for (const Node &n : Nodes)
    if (n.kind == NodeKind::Psi && psiBindings[n.id] != 1)
      return fail("psi has no unique use binding");
  return true;
}

void Graph::print(std::ostream &out) const {
  out << "UseTraceSSA: " << Input.values().size() << " values, " << Nodes.size()
      << " versions\n";
  for (RegionID r = 0; r < Regions.size(); ++r) {
    const Region &region = Regions[r];
    out << "region r" << r << " ";
    if (region.block != InvalidID)
      out << "block \"" << escape(Input.blocks()[region.block].name) << "\"";
    else {
      const Edge &e = Input.edges()[region.edge];
      out << "edge e" << region.edge << " (b" << e.from << " -> b" << e.to
          << ") \"" << escape(e.label) << "\"";
    }
    if (!region.reachable) out << " [unreachable]";
    out << '\n';
  }
  for (const Node &n : Nodes) {
    out << "n" << n.id << " [\"" << escape(Input.values()[n.value]) << "\"] = "
        << kindName(n.kind) << "(";
    for (std::size_t i = 0; i < n.incoming.size(); ++i) {
      if (i) out << ", ";
      out << "n" << n.incoming[i].version;
      if (n.kind == NodeKind::Phi)
        out << " @r" << n.incoming[i].predecessor;
    }
    out << ") @r" << n.region;
    if (n.site != InvalidID)
      out << " s" << n.site << " \"" << escape(Input.operations()[n.site].label)
          << "\"";
    out << '\n';
  }
}

void Graph::printDOT(std::ostream &out) const {
  out << "digraph UseTraceSSA {\n  rankdir=LR;\n";
  for (const Node &n : Nodes) {
    std::ostringstream label;
    label << 'n' << n.id << ' ' << Input.values()[n.value] << "\n"
          << kindName(n.kind) << " @r" << n.region;
    if (n.site != InvalidID) label << "\n" << Input.operations()[n.site].label;
    out << "  n" << n.id << " [shape="
        << (n.kind == NodeKind::Phi ? "diamond" : "box") << ",label=\""
        << escape(label.str()) << "\"];\n";
    for (const Incoming &in : n.incoming) {
      out << "  n" << in.version << " -> n" << n.id;
      if (n.kind == NodeKind::Phi) {
        out << " [label=\"r" << in.predecessor;
        const Region &pred = Regions[in.predecessor];
        if (pred.edge != InvalidID)
          out << ' ' << escape(Input.edges()[pred.edge].label);
        out << "\"]";
      }
      out << ";\n";
    }
  }
  out << "}\n";
}

} // namespace usetracessa
} // namespace lotus
