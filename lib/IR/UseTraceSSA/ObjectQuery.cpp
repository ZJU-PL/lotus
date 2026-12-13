#include "IR/UseTraceSSA/Query.h"
#include "IR/UseTraceSSA/QueryContext.h"
#include "IR/UseTraceSSA/QueryMask.h"

#include <algorithm>
#include <cstdint>
#include <deque>
#include <memory>
#include <stdexcept>

#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/SmallVector.h>

namespace lotus {
namespace usetracessa {
ObjectUniverse::ObjectUniverse(std::vector<ObjectID> objects) : Objects(std::move(objects)) {
  if (Objects.size() > 1) {
    std::sort(Objects.begin(), Objects.end());
    Objects.erase(std::unique(Objects.begin(), Objects.end()), Objects.end());
  }
  if (Objects.size() >= InvalidID)
    throw std::length_error("UseTraceSSA: object universe too large");
}
std::size_t ObjectUniverse::index(ObjectID object) const {
  auto it = std::lower_bound(Objects.begin(), Objects.end(), object);
  if (it == Objects.end() || *it != object)
    throw std::out_of_range("UseTraceSSA: object outside query universe");
  return it - Objects.begin();
}
ObjectMask ObjectUniverse::mask(const ObjectSet &set) const {
  if (set.isUnknown()) return all();
  if (set.empty() || Objects.empty()) return none();
  const auto &objs = set.objects();
  if (objs.size() == Objects.size() && objs == Objects)
    return all();
  auto result = none();
  if (objs.size() * 4 >= Objects.size()) {
    std::size_t i = 0, j = 0;
    const std::size_t nObj = objs.size(), nUni = Objects.size();
    while (i < nObj && j < nUni) {
      if (objs[i] == Objects[j]) {
        result.set(j);
        ++i;
        ++j;
      } else if (objs[i] < Objects[j]) {
        ++i;
      } else {
        ++j;
      }
    }
  } else {
    auto lo = Objects.begin(), end = Objects.end();
    for (auto object : objs) {
      lo = std::lower_bound(lo, end, object);
      if (lo == end) break;
      if (*lo == object) {
        result.set(lo - Objects.begin());
        ++lo;
      }
    }
  }
  return result;
}
QueryStatus ObjectBatchResult::status(ObjectID object) const {
  auto bit = universe.index(object);
  return found.test(bit) ? QueryStatus::Found :
         unknown.test(bit) ? QueryStatus::Unknown : QueryStatus::NotFound;
}
namespace {
using Budget = detail::SearchBudgetExceeded;
// Query facts share arena-owned immutable masks. TOP, BOTTOM, and unchanged
// masks avoid refcount traffic and per-mask heap allocations.
using MaskBits = detail::AdaptiveMask;
using Mask = const MaskBits *;
struct MaskPool {
  std::deque<MaskBits> arena;
  Mask alloc(MaskBits &&bits) {
    arena.push_back(std::move(bits));
    return &arena.back();
  }
};
ObjectMask exportMask(const MaskBits &bits) { return bits.bitVector(); }
std::uint64_t key(ID a, ID b) { return (std::uint64_t(a) << 32) | b; }
struct ProductNode { FlowNodeID node; ID state; };
struct ProductEdge { ID from, to; FlowEdgeID original; ID transition; };
struct ProductTransition {
  FlowNodeID node;
  ID state;
  FlowEdgeID original;
  CallSiteID callSite;
  FlowKind kind;
  Mask objects;
  ID edge = InvalidID;
};
struct EffectClass { Mask objects; Event events; Certainty certainty; };
using EffectClassList = llvm::SmallVector<EffectClass, 2>;
using EffectTransList = llvm::SmallVector<std::pair<ID, Mask>, 2>;
struct Delta { ID id; Mask objects; bool positive = false; ID proof = InvalidID; };
struct Summary { ID from, to; Mask reachable, positive; };
} // namespace

struct ObjectWitnessData {
  static constexpr ID Choice = ID(1) << 31;
  struct Proof { ID parent; FlowEdgeID edge; FlowNodeID node; ID state; };
  struct ChoiceProof {
    ID before, after;
    Mask afterObjects;
  };
  struct Acceptance { Mask objects; ID proof; };
  std::shared_ptr<MaskPool> pool;
  std::vector<Proof> proofs;
  std::vector<ChoiceProof> choices;
  std::map<FlowNodeID, std::vector<Acceptance>> accepted;
  std::size_t maxEdges = 0;
};

QueryResult ObjectBatchResult::witness(FlowNodeID sink, ObjectID object) const {
  QueryResult result;
  result.completion = completion;
  result.status = QueryStatus::Unknown;
  result.message = "object witness provenance was not retained";
  if (!Witnesses) return result;
  auto bit = universe.index(object);
  auto accepted = Witnesses->accepted.find(sink);
  ID proof = InvalidID;
  if (accepted != Witnesses->accepted.end())
    for (const auto &candidate : accepted->second)
      if (candidate.objects->test(bit)) { proof = candidate.proof; break; }
  if (proof == InvalidID) {
    result.status = complete ? QueryStatus::NotFound : QueryStatus::Unknown;
    result.message = "no retained witness for this sink and object";
    return result;
  }
  result.status = QueryStatus::Found;
  result.message = "witness from symbolic object tabulation";
  result.productStates = statistics.productStates;
  result.edgesExamined = statistics.edgesExamined;
  result.summaryPairs = statistics.summaryPairs;
  llvm::SmallVector<ID, 32> path;
  for (ID id = proof; id != InvalidID;) {
    if (id & ObjectWitnessData::Choice) {
      const auto &choice = Witnesses->choices[id & ~ObjectWitnessData::Choice];
      id = choice.afterObjects->test(bit) ? choice.after : choice.before;
    } else {
      path.push_back(id);
      id = Witnesses->proofs[id].parent;
    }
  }
  std::reverse(path.begin(), path.end());
  result.nodes.reserve(path.size());
  result.automatonStates.reserve(path.size());
  if (path.size() > 1) result.edges.reserve(path.size() - 1);
  for (ID id : path) {
    const auto &step = Witnesses->proofs[id];
    if (step.parent != InvalidID) {
      if (Witnesses->maxEdges && result.edges.size() >= Witnesses->maxEdges) {
        result.witnessComplete = false;
        result.message += "; witness rendering truncated";
        break;
      }
      result.edges.push_back(step.edge);
    }
    result.nodes.push_back(step.node);
    result.automatonStates.push_back(step.state);
  }
  return result;
}

ObjectBatchResult QueryEngine::runObjects(const ObjectBatchQuery &request) const {
  const auto &q = request.query;
  const auto &u = request.universe;
  if (q.memoryObject)
    throw std::invalid_argument("UseTraceSSA: batch query cannot specify a fixed object");
  if (!q.automaton.states || q.automaton.initial >= q.automaton.states)
    throw std::invalid_argument("UseTraceSSA: invalid automaton initial state");
  ObjectBatchResult result;
  result.universe = u;
  result.found = result.notFound = result.unknown = u.none();
  auto &stats = result.statistics;
  const unsigned universeSize = static_cast<unsigned>(u.objects().size());
  stats.candidateObjects = universeSize;

  auto pool = std::make_shared<MaskPool>();
  Mask emptyMask = pool->alloc(MaskBits(universeSize, false));
  Mask allMask = universeSize == 0
                     ? emptyMask
                     : pool->alloc(MaskBits(universeSize, true));
  const bool smallUniverse = allMask->isSmall() && universeSize > 0;
  uintptr_t allSmallStorage = 0;
  const uintptr_t allSmallWord =
      smallUniverse ? allMask->getData(allSmallStorage)[0] : 0;
  constexpr uintptr_t EmptyWordSentinel = ~uintptr_t(0);
  constexpr uintptr_t TombstoneWordSentinel = ~uintptr_t(0) - 1;

  llvm::DenseMap<uintptr_t, Mask> smallMasks;
  auto makeMask = [&](MaskBits bits) -> Mask {
    if (bits.none())
      return emptyMask;
    if (bits.all())
      return allMask;
    bits.normalize();
    if (bits.isSmall()) {
      uintptr_t storage;
      uintptr_t word = bits.getData(storage)[0];
      if (word != EmptyWordSentinel && word != TombstoneWordSentinel) {
        auto cached = smallMasks.find(word);
        if (cached != smallMasks.end())
          return cached->second;
        Mask mask = pool->alloc(std::move(bits));
        // Bound interning memory even for adversarial combinations of guards.
        if (smallMasks.size() < 4096)
          smallMasks.try_emplace(word, mask);
        return mask;
      }
    }
    return pool->alloc(std::move(bits));
  };
  llvm::DenseMap<const std::vector<ObjectID> *, Mask> guardMasks;
  auto objectMask = [&](const ObjectSet &objects) -> Mask {
    if (objects.isUnknown()) return allMask;
    if (objects.empty() || universeSize == 0) return emptyMask;
    const auto &objs = objects.objects();
    auto cached = guardMasks.find(&objs);
    if (cached != guardMasks.end())
      return cached->second;
    const auto &uObjs = u.objects();
    Mask mask = nullptr;
    if (objs.size() == universeSize && objs == uObjs) {
      mask = allMask;
    } else if (universeSize > 256 && objs.size() <= universeSize / 128) {
      llvm::SmallVector<unsigned, 4> matched;
      matched.reserve(objs.size());
      auto lo = uObjs.begin(), end = uObjs.end();
      for (auto object : objs) {
        lo = std::lower_bound(lo, end, object);
        if (lo == end) break;
        if (*lo == object) {
          matched.push_back(static_cast<unsigned>(lo - uObjs.begin()));
          ++lo;
        }
      }
      mask = matched.empty()
                 ? emptyMask
                 : makeMask(MaskBits::sparseFromSorted(universeSize,
                                                       std::move(matched)));
    } else if (objs.size() * 4 >= universeSize) {
      MaskBits bits(universeSize, false);
      std::size_t i = 0, j = 0;
      const std::size_t nObj = objs.size();
      while (i < nObj && j < universeSize) {
        if (objs[i] == uObjs[j]) {
          bits.set(static_cast<unsigned>(j));
          ++i;
          ++j;
        } else if (objs[i] < uObjs[j]) {
          ++i;
        } else {
          ++j;
        }
      }
      mask = makeMask(std::move(bits));
    } else {
      MaskBits bits(universeSize, false);
      auto lo = uObjs.begin(), end = uObjs.end();
      for (auto object : objs) {
        lo = std::lower_bound(lo, end, object);
        if (lo == end) break;
        if (*lo == object) {
          bits.set(static_cast<unsigned>(lo - uObjs.begin()));
          ++lo;
        }
      }
      mask = makeMask(std::move(bits));
    }
    guardMasks.try_emplace(&objs, mask);
    return mask;
  };
  auto intersect = [&](Mask a, Mask b) -> Mask {
    ++stats.maskIntersections;
    if (a == b || b == allMask || a == emptyMask) return a;
    if (a == allMask || b == emptyMask) return b;
    if (smallUniverse) {
      uintptr_t sa, sb;
      uintptr_t wa = a->getData(sa)[0], wb = b->getData(sb)[0];
      uintptr_t w = wa & wb;
      if (w == 0) return emptyMask;
      if (w == wa) return a;
      if (w == wb) return b;
      if (w != EmptyWordSentinel && w != TombstoneWordSentinel) {
        auto cached = smallMasks.find(w);
        if (cached != smallMasks.end())
          return cached->second;
      }
      MaskBits bits = *a;
      bits &= *b;
      return makeMask(std::move(bits));
    }
    if (!a->anyCommon(*b))
      return emptyMask;
    MaskBits bits = *a;
    bits &= *b;
    if (bits == *a) return a;
    if (bits == *b) return b;
    return makeMask(std::move(bits));
  };
  auto unite = [&](Mask &a, Mask b) {
    ++stats.maskUnions;
    if (a == b || a == allMask || b == emptyMask) return;
    if (a == emptyMask || b == allMask) { a = b; return; }
    if (smallUniverse) {
      uintptr_t sa, sb;
      uintptr_t wa = a->getData(sa)[0], wb = b->getData(sb)[0];
      uintptr_t w = wa | wb;
      if (w == wa) return;
      if (w == wb) { a = b; return; }
      if (w == allSmallWord) { a = allMask; return; }
      if (w != EmptyWordSentinel && w != TombstoneWordSentinel) {
        auto cached = smallMasks.find(w);
        if (cached != smallMasks.end()) {
          a = cached->second;
          return;
        }
      }
      MaskBits bits = *a;
      bits |= *b;
      a = makeMask(std::move(bits));
      return;
    }
    if (!b->test(*a))
      return;
    MaskBits bits = *a;
    bits |= *b;
    if (bits == *b) { a = b; return; }
    a = makeMask(std::move(bits));
  };
  auto difference = [&](Mask a, Mask b) -> Mask {
    if (a == b || b == allMask || a == emptyMask) return emptyMask;
    if (b == emptyMask) return a;
    if (smallUniverse) {
      uintptr_t sa, sb;
      uintptr_t wa = a->getData(sa)[0], wb = b->getData(sb)[0];
      uintptr_t w = wa & ~wb;
      if (w == 0) return emptyMask;
      if (w == wa) return a;
      if (w != EmptyWordSentinel && w != TombstoneWordSentinel) {
        auto cached = smallMasks.find(w);
        if (cached != smallMasks.end())
          return cached->second;
      }
      MaskBits bits = *a;
      bits.reset(*b);
      return makeMask(std::move(bits));
    }
    if (a == allMask)
      return makeMask(b->complemented());
    if (!a->anyCommon(*b))
      return a;
    if (!a->test(*b))
      return emptyMask;
    MaskBits bits = *a;
    bits.reset(*b);
    return makeMask(std::move(bits));
  };

  Mask foundObjects = emptyMask;
  std::map<FlowNodeID, Mask> foundAt;
  auto bound = detail::checkSearchBudget;
  const std::size_t numNodes = G.nodes().size();
  llvm::SmallVector<std::uint8_t, 8> accepts(q.automaton.states, 0);
  llvm::SmallVector<std::uint8_t, 64> sinks(numNodes, 0);
  llvm::SmallVector<std::uint8_t, 64> traps(numNodes, 0);
  for (auto state : q.automaton.accepting) {
    if (state >= accepts.size()) throw std::invalid_argument("UseTraceSSA: accepting state");
    accepts[state] = 1;
  }
  for (auto n : q.sources) G.node(n);
  for (auto n : q.sinks) { G.node(n); sinks[n] = 1; }
  for (auto n : q.traps) { G.node(n); traps[n] = 1; }

  const auto &allNodes = G.nodes();
  const auto &allEdges = G.edges();

  // Cached only for this invocation: graph revision and universe are immutable
  // for its lifetime. Split by effect guards, never by individual object IDs.
  llvm::DenseMap<FlowNodeID, EffectClassList> partitions;
  auto partition = [&](FlowNodeID id) -> const EffectClassList & {
    auto found = partitions.find(id);
    if (found != partitions.end()) return found->second;
    const auto &n = allNodes[id];
    EffectClassList classes;
    if (!traps[id] && universeSize != 0)
      classes.push_back({allMask, n.events, n.certainty});
    if (!n.effects.empty() && !classes.empty()) {
      EffectClassList next;
      EffectClassList merged;
      for (const auto &effect : n.effects) {
        Mask guard = objectMask(effect.objects);
        next.clear();
        for (const auto &c : classes) {
          Mask yes = intersect(c.objects, guard);
          Mask no = difference(c.objects, guard);
          if (no != emptyMask) next.push_back({no, c.events, c.certainty});
          if (yes != emptyMask) {
            next.push_back({yes, c.events | effect.events,
                c.certainty == Certainty::May || effect.certainty == Certainty::May ||
                effect.objects.isUnknown() ? Certainty::May : Certainty::Must});
          }
        }
        // Equal semantics may be reunited; distinct effects remain intact in IR.
        merged.clear();
        for (const auto &c : next) {
          bool foundClass = false;
          for (auto &m : merged) {
            if (m.events == c.events && m.certainty == c.certainty) {
              unite(m.objects, c.objects);
              foundClass = true;
              break;
            }
          }
          if (!foundClass)
            merged.push_back(c);
        }
        classes.swap(merged);
      }
    }
    return partitions.try_emplace(id, std::move(classes)).first->second;
  };

  // Fast path for the common case: ordinary history nodes with no events,
  // no guarded effects, Must certainty, and not trapped.
  llvm::SmallVector<std::uint8_t, 8> neutralReady(q.automaton.states, 0);
  llvm::SmallVector<EffectTransList, 8> neutralEffects(q.automaton.states);
  const EffectTransList emptyEffectTrans;

  llvm::DenseMap<detail::FlowStateKey, EffectTransList, detail::FlowStateKeyInfo>
      effectCache;
  auto effects = [&](FlowNodeID node, ID state) -> const EffectTransList & {
    if (traps[node] || universeSize == 0)
      return emptyEffectTrans;
    const auto &n = allNodes[node];
    if (n.events == Event::None && n.effects.empty() &&
        n.certainty == Certainty::Must) {
      if (!neutralReady[state]) {
        neutralReady[state] = 1;
        ID next = q.automaton.transition
                      ? q.automaton.transition(state, Event::None)
                      : state;
        if (next >= q.automaton.states)
          throw std::invalid_argument("UseTraceSSA: automaton transition out of range");
        neutralEffects[state].push_back({next, allMask});
      }
      return neutralEffects[state];
    }
    detail::FlowStateKey k{node, state};
    auto cached = effectCache.find(k);
    if (cached != effectCache.end()) return cached->second;
    EffectTransList trans;
    auto add = [&](ID next, Mask objects) {
      if (next >= q.automaton.states)
        throw std::invalid_argument("UseTraceSSA: automaton transition out of range");
      for (auto &entry : trans) {
        if (entry.first == next) {
          unite(entry.second, objects);
          return;
        }
      }
      trans.push_back({next, objects});
    };
    for (const auto &c : partition(node)) {
      if (!hasEvent(c.events, q.trapEvents))
        add(q.automaton.transition ? q.automaton.transition(state, c.events) : state, c.objects);
      if (c.certainty == Certainty::May) add(state, c.objects);
    }
    if (trans.size() > 1) {
      std::sort(trans.begin(), trans.end(),
                [](const auto &a, const auto &b) { return a.first < b.first; });
    }
    return effectCache.try_emplace(k, std::move(trans)).first->second;
  };

  // Both modes use precisely (FlowNodeID, AutomatonState). Masks are payloads,
  // not a third product dimension. Incoming deltas intersect transition labels.
  llvm::SmallVector<ProductNode, 64> pn;
  llvm::SmallVector<ProductEdge, 64> pe;
  std::vector<llvm::SmallVector<ID, 2>> pout;
  // Transition labels are compiled once and shared with materialized edges.
  // A target product is created only when a reachable delta uses its label.
  llvm::SmallVector<llvm::SmallVector<ProductTransition, 1>, 64> transitions;
  llvm::SmallVector<Mask, 64> omittedThreads;
  llvm::SmallVector<Mask, 64> reached;
  llvm::SmallVector<std::uint8_t, 64> expanded;
  std::vector<Mask> edgeMasks(allEdges.size(), nullptr);
  const std::size_t denseProductSlots =
      numNodes <= 1024 ? numNodes * static_cast<std::size_t>(q.automaton.states)
                       : 1025;
  const bool useDenseProducts = denseProductSlots <= 1024;
  llvm::SmallVector<ID, 256> denseProducts;
  if (useDenseProducts)
    denseProducts.assign(denseProductSlots, InvalidID);
  llvm::DenseMap<detail::FlowStateKey, ID, detail::FlowStateKeyInfo> products;
  std::map<ID, Mask> roots;
  llvm::SmallVector<Delta, 64> pending;
  std::size_t pendingHead = 0;
  const bool boundedContext =
      q.contextLimit && q.context != ContextMode::Insensitive;
  const bool directTraversal =
      boundedContext || q.context == ContextMode::Insensitive;
  Mask incomplete = G.complete() ? emptyMask : allMask;
  bool limited = false, hasContext = false;
  auto product = [&](FlowNodeID node, ID state) -> ID {
    if (useDenseProducts) {
      ID &slot = denseProducts[node * q.automaton.states + state];
      if (slot != InvalidID) return slot;
      bound(pn.size(), q.maxProductStates, SearchStopReason::ProductStates);
      if (pn.size() >= InvalidID / 4) throw std::length_error("UseTraceSSA: product too large");
      ID id = static_cast<ID>(pn.size());
      slot = id;
      pn.push_back({node, state});
      if (!directTraversal) {
        pout.emplace_back();
        reached.push_back(emptyMask);
      }
      transitions.emplace_back();
      omittedThreads.push_back(emptyMask);
      expanded.push_back(0);
      return id;
    }
    detail::FlowStateKey k{node, state};
    auto it = products.find(k);
    if (it != products.end()) return it->second;
    bound(pn.size(), q.maxProductStates, SearchStopReason::ProductStates);
    if (pn.size() >= InvalidID / 4) throw std::length_error("UseTraceSSA: product too large");
    ID id = static_cast<ID>(pn.size());
    products.try_emplace(k, id);
    pn.push_back({node, state});
    if (!directTraversal) {
      pout.emplace_back();
      reached.push_back(emptyMask);
    }
    transitions.emplace_back();
    omittedThreads.push_back(emptyMask);
    expanded.push_back(0);
    return id;
  };
  auto reach = [&](ID id, Mask objects) {
    Mask delta = difference(objects, reached[id]);
    if (delta == emptyMask) return;
    unite(reached[id], delta); ++stats.nonemptyDeltas;
    pending.push_back({id, delta});
  };
  auto productMask = [&](const ProductEdge &edge) -> Mask {
    return transitions[edge.from][edge.transition].objects;
  };
  auto expand = [&](ID id) {
    if (expanded[id])
      return;
    expanded[id] = 1;
    ProductNode n = pn[id];
    auto &outTrans = transitions[id];
    for (auto eid : G.outgoing(n.node)) {
      ++stats.edgesExamined;
      const auto &e = allEdges[eid];
      if (!e.enabled || e.objects.empty() || (q.edgeFilter && !q.edgeFilter(e)))
        continue;
      Mask edgeMask = edgeMasks[eid];
      if (!edgeMask) {
        edgeMask = objectMask(e.objects);
        edgeMasks[eid] = edgeMask;
      }
      if (e.kind == FlowKind::Thread && !q.includeThreadEdges) {
        unite(omittedThreads[id], edgeMask);
        continue;
      }
      for (const auto &t : effects(e.to, n.state)) {
        Mask label = intersect(edgeMask, t.second);
        if (label != emptyMask)
          outTrans.push_back({e.to, t.first, eid, e.callSite, e.kind, label, InvalidID});
      }
    }
  };
  auto materialize = [&](ID from, std::size_t index) -> ID {
    ID id = transitions[from][index].edge;
    if (id != InvalidID)
      return id;
    // product() can grow the transition vector; copy the fields first.
    const auto node = transitions[from][index].node;
    const auto state = transitions[from][index].state;
    const auto original = transitions[from][index].original;
    const auto kind = transitions[from][index].kind;
    ID target = product(node, state);
    id = static_cast<ID>(pe.size());
    pe.push_back({from, target, original, static_cast<ID>(index)});
    transitions[from][index].edge = id;
    if (!directTraversal)
      pout[from].push_back(id);
    hasContext |= kind == FlowKind::Call || kind == FlowKind::Return;
    return id;
  };
  try {
    for (auto source : q.sources) {
      for (const auto &t : effects(source, q.automaton.initial)) {
        auto p = product(source, t.first);
        unite(roots.emplace(p, emptyMask).first->second, t.second);
        if (!directTraversal)
          reach(p, t.second);
      }
    }
    while (pendingHead < pending.size()) {
      Delta delta = pending[pendingHead++];
      expand(delta.id);
      if (omittedThreads[delta.id] != emptyMask)
        unite(incomplete, intersect(delta.objects, omittedThreads[delta.id]));
      const std::size_t tCount = transitions[delta.id].size();
      for (std::size_t i = 0; i < tCount; ++i) {
        Mask arriving = intersect(delta.objects, transitions[delta.id][i].objects);
        if (arriving == emptyMask) continue;
        ID id = materialize(delta.id, i);
        reach(pe[id].to, arriving);
      }
    }
  } catch (const Budget &budget) {
    limited = true;
    result.completion.stop(budget.reason, budget.limit, budget.observed);
  }
  stats.productStates = pn.size(); stats.productEdges = pe.size();
  const bool context = hasContext && q.context != ContextMode::Insensitive;
  if (request.retainWitnesses && (q.contextLimit || !context)) {
    result.Witnesses = std::make_shared<ObjectWitnessData>();
    result.Witnesses->pool = pool;
    result.Witnesses->maxEdges = q.maxWitnessEdges;
  }
  auto proof = [&](ID parent, FlowEdgeID edge, ID product) -> ID {
    if (!result.Witnesses) return InvalidID;
    auto &proofs = result.Witnesses->proofs;
    if (proofs.size() >= ObjectWitnessData::Choice)
      throw std::length_error("UseTraceSSA: witness provenance too large");
    ID id = static_cast<ID>(proofs.size());
    proofs.push_back({parent, edge, pn[product].node, pn[product].state});
    return id;
  };
  llvm::DenseMap<FlowNodeID, Mask> sinkMasks;
  auto accept = [&](FlowNodeID sink, const Delta &delta) {
    Mask objects = delta.objects;
    if (q.sinkEvents != Event::None) {
      auto cached = sinkMasks.find(sink);
      if (cached == sinkMasks.end()) {
        Mask relevant = emptyMask;
        for (const auto &effect : partition(sink))
          if (hasEvent(effect.events, q.sinkEvents))
            unite(relevant, effect.objects);
        cached = sinkMasks.try_emplace(sink, relevant).first;
      }
      objects = intersect(objects, cached->second);
    }
    if (objects == emptyMask)
      return;
    Mask &accepted = foundAt.emplace(sink, emptyMask).first->second;
    if (result.Witnesses) {
      // A delta's objects all follow its parent's proof. Only acceptance needs
      // a mask: the immutable parent chain is already compatible with every bit.
      Mask fresh = difference(objects, accepted);
      if (fresh != emptyMask)
        result.Witnesses->accepted[sink].push_back({fresh, delta.proof});
    }
    unite(foundObjects, objects);
    unite(accepted, objects);
    if (request.stopAfterFirstFinding) {
      limited = true;
      result.completion.stop(SearchStopReason::FirstFinding);
    }
  };
  auto exportResult = [&] {
    Mask unknown = difference(limited ? allMask : incomplete, foundObjects);
    result.found = exportMask(*foundObjects);
    result.unknown = exportMask(*unknown);
    result.notFound =
        exportMask(*difference(difference(allMask, foundObjects), unknown));
    result.completion.modelComplete = G.complete() && incomplete == emptyMask;
    result.complete = result.completion.complete();
    result.sinks.reserve(foundAt.size());
    for (const auto &sink : foundAt) {
      auto bit = sink.second->find_first();
      result.sinks.push_back(
          {sink.first, u.objects()[bit], sink.second->count()});
      if (request.retainSinkMasks)
        result.foundAt.emplace(sink.first, exportMask(*sink.second));
    }
    stats.foundObjects = result.found.count();
    stats.notFoundObjects = result.notFound.count();
    stats.unknownObjects = result.unknown.count();
  };

  if (directTraversal) {
    using ContextState = detail::InternedContextState;
    detail::CallStrings calls(q.contextLimit.value_or(0));
    llvm::DenseMap<ContextState, ID, detail::InternedContextStateInfo> known;
    llvm::SmallVector<std::pair<ID, ID>, 64> baseCtx;
    llvm::SmallVector<ContextState, 64> states;
    llvm::SmallVector<Mask, 64> visited, queued;
    llvm::SmallVector<ID, 64> queuedProof;
    llvm::SmallVector<ID, 64> queue;
    std::size_t qHead = 0;
    auto push = [&](ContextState state, Mask objects,
                    ID parent = InvalidID, FlowEdgeID edge = InvalidFlowID) {
      if (objects == emptyMask) return;
      ID id;
      if (state.stack == 0 && !state.truncated) {
        if (baseCtx.size() <= state.product)
          baseCtx.resize(pn.size(), {InvalidID, InvalidID});
        ID &slot = state.positive ? baseCtx[state.product].second
                                  : baseCtx[state.product].first;
        if (slot == InvalidID) {
          bound(states.size(), q.maxSummaryPairs, SearchStopReason::SummaryPairs);
          if (states.size() >= InvalidID)
            throw std::length_error("UseTraceSSA: context state identifier overflow");
          id = static_cast<ID>(states.size());
          slot = id;
          states.push_back(state);
          visited.push_back(emptyMask);
          queued.push_back(emptyMask);
          queuedProof.push_back(InvalidID);
        } else {
          id = slot;
        }
      } else {
        auto found = known.find(state);
        if (found == known.end()) {
          bound(states.size(), q.maxSummaryPairs, SearchStopReason::SummaryPairs);
          if (states.size() >= InvalidID)
            throw std::length_error("UseTraceSSA: context state identifier overflow");
          id = static_cast<ID>(states.size());
          known.try_emplace(state, id);
          states.push_back(state);
          visited.push_back(emptyMask);
          queued.push_back(emptyMask);
          queuedProof.push_back(InvalidID);
        } else {
          id = found->second;
        }
      }
      Mask delta = difference(objects, visited[id]);
      if (delta == emptyMask) return;
      unite(visited[id], delta);
      ++stats.nonemptyDeltas;
      ID evidence = proof(parent, edge, states[id].product);
      if (queued[id] == emptyMask) {
        queue.push_back(id);
        queuedProof[id] = evidence;
      } else if (result.Witnesses) {
        auto &choices = result.Witnesses->choices;
        if (choices.size() >= ObjectWitnessData::Choice - 1)
          throw std::length_error(
              "UseTraceSSA: witness choice identifier overflow");
        ID choice = static_cast<ID>(choices.size()) | ObjectWitnessData::Choice;
        choices.push_back({queuedProof[id], evidence, delta});
        queuedProof[id] = choice;
      }
      unite(queued[id], delta);
    };
    const bool sensitive = q.context != ContextMode::Insensitive;
    const bool balanced = q.context == ContextMode::Balanced;
    try {
      for (const auto &root : roots)
        push({root.first, 0, false, false}, root.second);
      while (qHead < queue.size()) {
        ID id = queue[qHead++];
        Delta delta{id, queued[id], false, queuedProof[id]};
        queued[id] = emptyMask;
        queuedProof[id] = InvalidID;
        ContextState current = states[delta.id];
        ProductNode point = pn[current.product];
        if (sinks[point.node] && accepts[point.state] &&
            (!q.requireNonEmpty || current.positive) &&
            (!balanced || calls.empty(current.stack))) {
          accept(point.node, delta);
          if (request.stopAfterFirstFinding && !foundAt.empty())
            break;
        }
        expand(current.product);
        if (omittedThreads[current.product] != emptyMask)
          unite(incomplete,
                intersect(delta.objects, omittedThreads[current.product]));
        const std::size_t tCount = transitions[current.product].size();
        for (std::size_t index = 0; index < tCount; ++index) {
          const auto &tr = transitions[current.product][index];
          Mask permitted = intersect(delta.objects, tr.objects);
          if (permitted == emptyMask) continue;
          const FlowEdgeID original = tr.original;
          const FlowKind eKind = tr.kind;
          const CallSiteID eCallSite = tr.callSite;
          ContextState next = current;
          next.positive = q.requireNonEmpty;
          if (sensitive && eKind == FlowKind::Call) {
            next.stack = calls.push(next.stack, eCallSite, next.truncated);
          } else if (sensitive && eKind == FlowKind::Return) {
            if (calls.empty(next.stack)) {
              if (balanced && !next.truncated) continue;
            } else {
              if (calls.top(next.stack) != eCallSite)
                continue;
              next.stack = calls.pop(next.stack);
            }
          }
          ID edgeID = materialize(current.product, index);
          next.product = pe[edgeID].to;
          push(next, permitted, delta.proof, original);
        }
      }
    } catch (const Budget &budget) {
      limited = true;
      result.completion.stop(budget.reason, budget.limit, budget.observed);
    }
    stats.summaryPairs = states.size();
    stats.productStates = pn.size();
    stats.productEdges = pe.size();
    exportResult();
    result.message =
        result.completion.stopReason == SearchStopReason::FirstFinding
            ? "first valid finding; sink enumeration stopped"
        : limited                 ? "bounded-context query budget exhausted"
        : incomplete != emptyMask ? "incomplete model or omitted thread edges"
                                  : "bounded-context mask tabulation complete";
    return result;
  }

  // D ::= epsilon | local | D D | call_c D return_c. Sequential composition
  // intersects; alternative derivations union for the SAME relation pair.
  // Separate positive masks retain nonempty cycles even when epsilon exists.
  std::vector<Summary> summaries;
  std::vector<llvm::SmallVector<ID, 2>> rout(pn.size());
  std::size_t bodyFacts = 0;
  if (context) {
    // Tabulate balanced reachability only from demanded callee entries. Local
    // steps and discovered matched calls propagate each entry's row. The
    // quotient needs matched-call edges, not an all-pairs transitive closure.
    std::vector<Summary> facts;
    std::vector<llvm::SmallVector<ID, 2>> factsAt(pn.size()), callsIn(pn.size());
    llvm::DenseMap<ID, llvm::SmallDenseMap<CallSiteID, llvm::SmallVector<ID, 2>, 2>>
        returnsBySite;
    llvm::DenseMap<std::uint64_t, ID> rows, matched;
    std::vector<Delta> queue;
    std::size_t qHead = 0;
    auto insert = [&](ID entry, ID node, Mask objects) {
      if (objects == emptyMask)
        return;
      auto k = key(entry, node);
      auto found = rows.find(k);
      if (found == rows.end()) {
        bound(facts.size() + summaries.size(), q.maxSummaryPairs,
              SearchStopReason::SummaryPairs);
        ID id = static_cast<ID>(facts.size());
        found = rows.try_emplace(k, id).first;
        facts.push_back({entry, node, emptyMask, emptyMask});
        factsAt[node].push_back(id);
      }
      Mask &old = facts[found->second].reachable;
      Mask delta = difference(objects, old);
      if (delta == emptyMask)
        return;
      unite(old, delta);
      ++stats.nonemptyDeltas;
      queue.push_back({found->second, delta});
    };
    auto match = [&](ID from, ID to, Mask objects) {
      if (objects == emptyMask)
        return;
      auto k = key(from, to);
      auto found = matched.find(k);
      if (found == matched.end()) {
        bound(facts.size() + summaries.size(), q.maxSummaryPairs,
              SearchStopReason::SummaryPairs);
        ID id = static_cast<ID>(summaries.size());
        found = matched.try_emplace(k, id).first;
        summaries.push_back({from, to, emptyMask, emptyMask});
        rout[from].push_back(id);
      }
      Mask delta = difference(objects, summaries[found->second].reachable);
      if (delta == emptyMask)
        return;
      unite(summaries[found->second].reachable, delta);
      summaries[found->second].positive = summaries[found->second].reachable;
      const auto count = factsAt[from].size();
      for (std::size_t i = 0; i < count; ++i) {
        auto fact = facts[factsAt[from][i]];
        insert(fact.from, to, intersect(fact.reachable, delta));
      }
    };
    try {
      for (ID i = 0; i < pe.size(); ++i) {
        const auto &e = pe[i];
        const auto &orig = allEdges[e.original];
        if (orig.kind == FlowKind::Call) {
          callsIn[e.to].push_back(i);
          insert(e.to, e.to, allMask);
        } else if (orig.kind == FlowKind::Return) {
          returnsBySite[e.from][orig.callSite].push_back(i);
        }
      }
      while (qHead < queue.size()) {
        Delta d = queue[qHead++];
        ID entry = facts[d.id].from, node = facts[d.id].to;
        for (auto edgeID : pout[node]) {
          const auto &edge = pe[edgeID];
          auto kind = allEdges[edge.original].kind;
          if (kind != FlowKind::Call && kind != FlowKind::Return)
            insert(entry, edge.to, intersect(d.objects, productMask(edge)));
        }
        auto count = rout[node].size();
        for (std::size_t i = 0; i < count; ++i) {
          auto summary = summaries[rout[node][i]];
          insert(entry, summary.to, intersect(d.objects, summary.reachable));
        }
        auto retNodeIt = returnsBySite.find(node);
        if (retNodeIt != returnsBySite.end()) {
          const auto &retMap = retNodeIt->second;
          for (auto call : callsIn[entry]) {
            auto site = allEdges[pe[call].original].callSite;
            auto returns = retMap.find(site);
            if (returns == retMap.end())
              continue;
            Mask callAndBody = intersect(productMask(pe[call]), d.objects);
            if (callAndBody == emptyMask) continue;
            for (auto ret : returns->second)
              match(pe[call].from, pe[ret].to,
                    intersect(callAndBody, productMask(pe[ret])));
          }
        }
      }
    } catch (const Budget &budget) {
      limited = true;
      result.completion.stop(budget.reason, budget.limit, budget.observed);
    }
    bodyFacts = facts.size();
  }
  stats.summaryPairs = bodyFacts + summaries.size();

  // Existing realizable quotient: unmatched returns precede unmatched calls.
  // Delta masks belong to logical (product, phase, positive) states; no object
  // creates a separate search state or a per-object witness recipe.
  std::vector<Mask> visited(pn.size() * 4, emptyMask);
  llvm::SmallVector<Delta, 64> queue;
  std::size_t qHead = 0;
  auto push = [&](ID state, Mask objects,
                  ID parent = InvalidID, FlowEdgeID edge = InvalidFlowID) {
    Mask delta = difference(objects, visited[state]);
    if (delta == emptyMask) return;
    unite(visited[state], delta); ++stats.nonemptyDeltas;
    queue.push_back({state, delta, false, proof(parent, edge, state / 4)});
  };
  for (const auto &root : roots) push(root.first * 4, root.second);
  while (qHead < queue.size()) {
    Delta d = queue[qHead++];
    ID p = d.id / 4; unsigned phase = (d.id % 4) / 2; bool positive = d.id % 2;
    if (sinks[pn[p].node] && accepts[pn[p].state] && (!q.requireNonEmpty || positive)) {
      accept(pn[p].node, d);
      if (request.stopAfterFirstFinding && !foundAt.empty())
        break;
    }
    auto step = [&](ID target, unsigned nextPhase, bool nonempty,
                    Mask mask, FlowEdgeID edge = InvalidFlowID) {
      push(target * 4 + nextPhase * 2 +
               unsigned(q.requireNonEmpty && (positive || nonempty)),
           intersect(d.objects, mask), d.proof, edge);
    };
    if (context) for (auto id : rout[p]) {
      const auto &s = summaries[id];
      step(s.to, phase, true, s.reachable);
    }
    for (auto id : pout[p]) {
      const auto &e = pe[id]; auto kind = allEdges[e.original].kind;
      if (!context || (kind != FlowKind::Call && kind != FlowKind::Return))
        step(e.to, phase, true, productMask(e), e.original);
      else if (q.context == ContextMode::Realizable) {
        if (kind == FlowKind::Call) step(e.to, 1, true, productMask(e), e.original);
        else if (kind == FlowKind::Return && !phase)
          step(e.to, 0, true, productMask(e), e.original);
      }
    }
  }
  exportResult();
  result.message =
      result.completion.stopReason == SearchStopReason::FirstFinding
          ? "first valid finding; sink enumeration stopped"
      : limited ? "symbolic query budget exhausted; remaining objects unknown"
      : incomplete != emptyMask ? "incomplete model or omitted thread edges"
                                : "symbolic same-object reachability complete";
  return result;
}
} // namespace usetracessa
} // namespace lotus
