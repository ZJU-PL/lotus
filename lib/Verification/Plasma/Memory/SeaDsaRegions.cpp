//===-- SeaDsaRegions.cpp - PLASMA typed call and object regions ----------===//

#include "Verification/Plasma/Memory/SeaDsaRegions.h"

#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/InstIterator.h"

#include "Alias/Infrastructure/AliasAnalysisWrapper/AliasAnalysisWrapper.h"
#include "Alias/UnificationBased/seadsa/CallSite.hh"
#include "Alias/UnificationBased/seadsa/Global.hh"
#include "Verification/SymAbsAI/Core/Integration/HeapRegionOracle.h"
#include "Verification/SymAbsAI/Core/Integration/SeaDsaMapping.h"

#include <algorithm>
#include <map>
#include <mutex>
#include <unordered_set>

namespace lotus::plasma {
namespace {
using namespace llvm;
using seadsa::Cell;
using seadsa::Graph;
using seadsa::Node;
using symabs_ai::RegionKey;
using Field = SeaDsaRegions::Field;
using Kind = SeaDsaRegions::Kind;
using Effect = SeaDsaRegions::Effect;
using Nodes = std::unordered_set<const Node *>;

// An object belongs to a cycle only when it can reach itself. Compute SCCs
// once for a whole graph, rather than walking the same links for every field.
Nodes cyclicNodes(const Graph &graph) {
  Nodes seen, cyclic;
  std::unordered_map<const Node *, SmallVector<const Node *, 2>> reverse;
  std::vector<const Node *> order;
  SmallVector<std::pair<const Node *, bool>, 32> stack;
  for (const Node &root : graph) {
    stack.emplace_back(root.getNode(), false);
    while (!stack.empty()) {
      auto [node, finished] = stack.pop_back_val();
      if (finished) {
        order.push_back(node);
        continue;
      }
      if (!seen.insert(node).second)
        continue;
      stack.emplace_back(node, true);
      for (const auto &edge : node->links()) {
        if (auto *next = edge.second->getNode()) {
          if (node == next)
            cyclic.insert(node);
          reverse[next].push_back(node);
          stack.emplace_back(next, false);
        }
      }
    }
  }
  SmallVector<const Node *, 16> component;
  while (!order.empty()) {
    const Node *root = order.back();
    order.pop_back();
    if (!seen.erase(root))
      continue;
    component.clear();
    component.push_back(root);
    for (std::size_t i = 0; i < component.size(); ++i)
      for (const Node *prev : reverse[component[i]])
        if (seen.erase(prev))
          component.push_back(prev);
    if (component.size() > 1)
      cyclic.insert(component.begin(), component.end());
  }
  return cyclic;
}

void markReachable(const Node *root, Nodes &nodes,
                   const Nodes *exclude = nullptr) {
  if (!root || (exclude && exclude->count(root)) || !nodes.insert(root).second)
    return;
  SmallVector<const Node *, 16> work{root};
  while (!work.empty()) {
    for (const auto &edge : work.pop_back_val()->links()) {
      const Node *next = edge.second->getNode();
      if (next && (!exclude || !exclude->count(next)) &&
          nodes.insert(next).second)
        work.push_back(next);
    }
  }
}

// A typed region has one uniform storage width and one kind of value. As in
// CLAM, use the narrowest integer bit width *within* that storage width.
uint64_t classify(const Graph::Set &types, const DataLayout &dl, Field &field) {
  uint64_t bytes = 0;
  bool mixed = false;
  for (const Type *type : types) {
    if (!type || !type->isSized())
      return 0;
    const TypeSize size = dl.getTypeStoreSize(const_cast<Type *>(type));
    if (size.isScalable() || (bytes && size.getFixedSize() != bytes))
      return 0;
    Kind kind = Kind::Untyped;
    unsigned bits = 0;
    if (type->isIntegerTy()) {
      bits = type->getIntegerBitWidth();
      kind = bits == 1 ? Kind::Bool : Kind::Integer;
    } else if (type->isPointerTy()) {
      bits = dl.getPointerSizeInBits(type->getPointerAddressSpace());
      kind = Kind::Pointer;
    }
    if (bytes && field.kind != kind)
      mixed = true;
    field.kind = kind;
    field.bitWidth = bytes ? std::min(field.bitWidth, bits) : bits;
    bytes = size.getFixedSize();
  }
  if (mixed || !bytes)
    field.kind = Kind::Untyped;
  return bytes;
}

struct GraphInfo {
  Nodes globalReach;
  std::vector<SeaDsaRegions::Binding> sharedBindings;
  SeaDsaRegions::BindingIndex::Index sharedIndex;
};

using Fields = std::vector<Field>;
const Field *findField(const Fields &fields, unsigned offset) {
  auto it =
      std::lower_bound(fields.begin(), fields.end(), offset,
                       [](const Field &f, unsigned o) { return f.offset < o; });
  return it != fields.end() && it->offset == offset ? &*it : nullptr;
}

Fields describeNode(const symabs_ai::HeapRegionOracle &oracle,
                    const Function &fn, const Node &node, bool cyclic) {
  const auto &sites = node.getAllocSites();
  const Value *site = sites.size() == 1 ? *sites.begin() : nullptr;
  // A shared CI graph contains other functions' stack and heap objects.
  // Let the oracle see the allocating function when creating metadata.
  const auto *inst = dyn_cast_or_null<Instruction>(site);
  const auto rid =
      oracle.getSeaDsaRegionId(inst ? *inst->getFunction() : fn, node);
  const auto origin =
      site ? oracle.getSeaDsaObjectOrigin(fn, node) : std::optional<int64_t>(0);
  const bool precise =
      rid && origin && !node.isArray() && !node.isOffsetCollapsed();
  const bool singleton =
      precise && site && oracle.isSingleLiveObjectRegion(*rid);

  Fields fields;
  if (!node.isOffsetCollapsed()) {
    for (const auto &entry : node.types()) {
      Field field;
      field.offset = entry.first;
      field.key.size = classify(entry.second, oracle.getDataLayout(), field);
      fields.push_back(field);
    }
    std::sort(fields.begin(), fields.end(), [](const Field &a, const Field &b) {
      return a.offset < b.offset;
    });
  }
  if (fields.empty())
    fields.emplace_back();

  // A cell with an unknown width could extend over any later field.
  uint64_t previousEnd = 0;
  for (std::size_t i = 0; i < fields.size(); ++i) {
    Field &f = fields[i];
    f.objectId = node.getId();
    f.isCyclic = cyclic;
    f.isHeap = node.isHeap();
    f.isSequence = node.isArray();
    f.key.regionId = rid.value_or(0);
    const auto end = f.key.size ? uint64_t(f.offset) + f.key.size : UINT64_MAX;
    const bool disjoint =
        f.offset >= previousEnd && f.key.size &&
        (i + 1 == fields.size() || fields[i + 1].offset >= end);
    previousEnd = std::max(previousEnd, end);
    // Type-collapsed links do not imply untyped cells. In SeaDSA's default
    // mode the link graph ignores pointee types but n.types() is populated.
    if (!disjoint || !rid || (!node.isRead() && !node.isModified()) ||
        f.offset >= node.size() || node.isOffsetCollapsed() ||
        node.isExternal() || node.isUnknown() || node.isIncomplete() ||
        node.isIntToPtr() || node.isPtrToInt()) {
      f.kind = Kind::Untyped;
    }
    if (!f.typed())
      f.bitWidth = 0;
    // For sequences the SeaDSA offset is modulo stride, not a displacement
    // from a unique allocation. Retain the element type but not an exact key.
    const auto relative = static_cast<__int128>(f.offset) - origin.value_or(0);
    f.key.offset = precise && disjoint && relative >= 0 && relative <= INT64_MAX
                       ? static_cast<int64_t>(relative)
                       : -1;
    f.key.isSummary = !singleton || f.key.offset < 0 || !f.typed();
    if (f.key.isSingletonScalar() && f.key.offset == 0 &&
        (f.kind == Kind::Integer || f.kind == Kind::Bool)) {
      const auto *gv = dyn_cast_or_null<GlobalVariable>(node.getUniqueScalar());
      if (gv && gv == site && gv->getValueType()->isIntegerTy(f.bitWidth))
        f.singleton = gv;
    }
  }
  return fields;
}
} // namespace

struct SeaDsaRegions::Impl {
  using Signature = std::vector<std::pair<const Field *, Effect>>;

  const symabs_ai::HeapRegionOracle &oracle;
  DenseMap<const Function *, Graph *> graphs;
  std::unordered_map<Graph *, GraphInfo> info;
  std::unordered_map<const Node *, Fields> fields;
  DenseMap<uint64_t, const Node *> objects;
  std::map<RegionKey, const Field *> byKey;
  DenseMap<uint32_t, std::vector<uint32_t>> aliases;

  // CI uses one graph for every function. Do not duplicate its entire
  // interface at every instruction. Compute all edges of a callee together,
  // and share identical bindings between calls.
  std::mutex mutex;
  DenseMap<const CallBase *, const Function *> targets;
  DenseMap<const Function *, SmallVector<const CallBase *, 4>> callers;
  DenseMap<const CallBase *, std::shared_ptr<CallInterface>> calls;
  std::unordered_map<const Function *, FunctionInterface> interfaces;

  explicit Impl(const symabs_ai::HeapRegionOracle &oracle) : oracle(oracle) {
    auto *aa = oracle.getAliasAnalysis();
    auto *dsa = aa ? aa->getSeaDsaGlobalAnalysis() : nullptr;
    if (!dsa)
      return;

    DenseMap<const Value *, SmallVector<uint32_t, 2>> siteObjects;
    for (const Function &fn : oracle.getModule()) {
      if (fn.isDeclaration() || fn.getName().startswith("shadow.mem") ||
          !dsa->hasGraph(fn))
        continue;
      Graph &graph = dsa->getGraph(fn);
      graphs[&fn] = &graph;
      auto [it, added] = info.try_emplace(&graph);
      if (!added)
        continue;
      GraphInfo &data = it->second;
      for (const auto &g : graph.globals())
        markReachable(g.second->getNode(), data.globalReach);
      Nodes cyclic = cyclicNodes(graph);
      for (const Node &node : graph) {
        if (node.isForwarding())
          continue;
        objects[node.getId()] = &node;
        auto &slots = fields[&node];
        slots = describeNode(oracle, fn, node, cyclic.count(&node));
        for (const auto &field : slots) {
          if (!field.key.isValid())
            continue;
          auto [pos, first] = byKey.emplace(field.key, &field);
          // Distinct CS graphs can describe one canonical global. Do not
          // promote through a disagreement in their typed views.
          if (!first && pos->second &&
              (pos->second->kind != field.kind ||
               pos->second->bitWidth != field.bitWidth ||
               pos->second->singleton != field.singleton ||
               pos->second->offset != field.offset))
            pos->second = nullptr;
        }
        const uint32_t id = slots.front().key.regionId;
        if (id)
          for (const Value *site : node.getAllocSites())
            siteObjects[site].push_back(id);
        if (data.globalReach.count(&node) &&
            (node.isRead() || node.isModified())) {
          const auto effect =
              node.isModified() ? Effect::Modified : Effect::ReadOnly;
          for (const auto &slot : slots) {
            if (id)
              data.sharedIndex[id].push_back(data.sharedBindings.size());
            data.sharedBindings.push_back({slot, slot, effect, true});
          }
        }
      }
    }
    // Only objects sharing an allocation site can be peers here. Do not
    // close this relation transitively: a summary {a,b} does not make a
    // and b the same allocation.
    for (auto &item : siteObjects) {
      auto &ids = item.second;
      llvm::sort(ids);
      ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
      for (uint32_t id : ids)
        for (uint32_t peer : ids)
          if (id != peer)
            aliases[id].push_back(peer);
    }
    for (auto &item : aliases) {
      auto &ids = item.second;
      llvm::sort(ids);
      ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    }

    for (const Function &fn : oracle.getModule()) {
      if (fn.isDeclaration())
        continue;
      for (const Instruction &inst : instructions(fn)) {
        auto *cb = dyn_cast<CallBase>(&inst);
        if (!cb || cb->isInlineAsm())
          continue;
        const auto *callee = seadsa::DsaCallSite(*cb).getCallee();
        if (!callee) {
          const auto resolved = oracle.resolveCallTargets(*cb);
          if (resolved.isClosed && resolved.targets.size() == 1)
            callee = resolved.targets.front();
        }
        if (callee && graphs.count(callee)) {
          targets[cb] = callee;
          callers[callee].push_back(cb);
        }
      }
    }
  }

  const Field *lookup(const Cell &cell) const {
    const Node *node = cell.getNode();
    auto it = fields.find(node);
    if (it == fields.end() || (node->isArray() && !node->size()))
      return nullptr;
    return findField(it->second, cell.getOffset());
  }

  Signature signature(const Function &fn, bool shared) const {
    Graph &g = *graphs.lookup(&fn);
    const auto &data = info.at(&g);
    Nodes inputs;
    if (!shared)
      inputs = data.globalReach;
    for (const auto &arg : fn.args())
      if (arg.getType()->isPointerTy())
        if (const Cell *cell = g.findCell(arg))
          markReachable(cell->getNode(), inputs, &data.globalReach);
    Nodes returns;
    if (g.hasRetCell(fn))
      markReachable(g.getRetCell(fn).getNode(), returns, &data.globalReach);

    Signature slots;
    auto append = [&](const Node *n, Effect effect) {
      auto it = fields.find(n);
      if (it != fields.end())
        for (const auto &field : it->second)
          slots.emplace_back(&field, effect);
    };
    for (const Node *n : inputs) {
      if (n->isRead() || n->isModified())
        append(n, n->isModified() ? Effect::Modified : Effect::ReadOnly);
    }
    for (const Node *n : returns)
      if (!inputs.count(n))
        append(n, Effect::New);
    llvm::sort(slots, [](auto a, auto b) {
      return std::tie(a.second, a.first->objectId, a.first->offset) <
             std::tie(b.second, b.first->objectId, b.first->offset);
    });
    return slots;
  }

  bool isIdentity(const CallBase &cb, const Function &fn, Graph &g) const {
    if (cb.arg_size() < fn.arg_size())
      return false;
    auto same = [&](const Cell &formal, const Value &actual) {
      const Cell *other = g.findCell(actual);
      return actual.getType()->isPointerTy() && other &&
             other->getNode() == formal.getNode() &&
             other->getOffset() == formal.getOffset();
    };
    for (const auto &arg : fn.args()) {
      if (!arg.getType()->isPointerTy())
        continue;
      const Cell *formal = g.findCell(arg);
      if (formal && !formal->isNull() &&
          !same(*formal, *cb.getArgOperand(arg.getArgNo())))
        return false;
    }
    return !g.hasRetCell(fn) || g.getRetCell(fn).isNull() ||
           same(g.getRetCell(fn), cb);
  }

  void buildEdges(const Function &fn) {
    auto sites = callers.find(&fn);
    if (sites == callers.end() || sites->second.empty() ||
        calls.count(sites->second.front()))
      return;
    Graph &callee = *graphs.lookup(&fn);
    const bool shared = llvm::all_of(sites->second, [&](const CallBase *cb) {
      return graphs.lookup(cb->getFunction()) == &callee;
    });
    const auto slots = signature(fn, shared);
    std::vector<bool> consistent(slots.size(), true);
    SmallVector<CallInterface *, 4> built;
    std::shared_ptr<CallInterface> identity;
    for (const CallBase *cb : sites->second) {
      Graph *caller = graphs.lookup(cb->getFunction());
      bool same = caller == &callee && isIdentity(*cb, fn, callee);
      if (same && identity) {
        calls[cb] = identity;
        continue;
      }
      auto edge = std::make_shared<CallInterface>();
      calls[cb] = edge;
      built.push_back(edge.get());
      edge->callee = &fn;
      if (shared) {
        const auto &data = info.at(&callee);
        edge->bindings.globals = data.sharedBindings;
        edge->byActual.globals = edge->byFormal.globals = &data.sharedIndex;
      }
      seadsa::SimulationMapper mapper;
      if (same)
        identity = edge;
      const bool mappedRoots =
          same ||
          (caller && symabs_ai::mapCallCells(*cb, fn, callee, *caller, mapper));
      edge->complete = mappedRoots;
      edge->bindings.local.reserve(slots.size());
      for (const auto &[formal, effect] : slots) {
        const auto local = edge->bindings.local.size();
        const Field *actual = same ? formal : nullptr;
        if (!same && mappedRoots) {
          auto *node = const_cast<Node *>(objects.lookup(formal->objectId));
          auto mapped = mapper.get(Cell(node, formal->offset));
          actual = lookup(mapped);
        }
        // A field known in only one namespace cannot justify restoring an
        // unrelated-looking caller cell after an unresolved write.
        if (!actual || formal->key.isValid() != actual->key.isValid()) {
          edge->complete = false;
          consistent[local] = false;
        } else if (!formal->compatibleWith(*actual)) {
          consistent[local] = false;
        }
        auto addIndex = [&](BindingIndex &index, uint32_t id) {
          auto [pos, first] = index.local.try_emplace(id);
          if (first && index.globals) {
            auto g = index.globals->find(id);
            if (g != index.globals->end())
              pos->second = g->second;
          }
          pos->second.push_back(edge->bindings.size());
        };
        if (formal->key.isValid())
          addIndex(edge->byFormal, formal->key.regionId);
        if (actual && actual->key.isValid())
          addIndex(edge->byActual, actual->key.regionId);
        edge->bindings.local.push_back(
            {*formal, actual ? *actual : Field{}, effect});
      }
    }
    // A declaration has one ordered signature. Never translate a slot at
    // just some of its call sites if another edge disagrees on its type.
    for (auto *edge : built)
      for (std::size_t i = 0; i < consistent.size(); ++i)
        edge->bindings.local[i].compatible = consistent[i];
  }

  const FunctionInterface *function(const Function &fn) {
    Graph *g = graphs.lookup(&fn);
    if (!g)
      return nullptr;
    std::lock_guard<std::mutex> lock(mutex);
    auto [it, inserted] = interfaces.try_emplace(&fn);
    auto &result = it->second;
    if (!inserted)
      return &result;
    buildEdges(fn);
    const auto sites = callers.find(&fn);
    result.complete = true;
    if (sites != callers.end() && !sites->second.empty()) {
      for (auto *cb : sites->second)
        result.complete &= calls[cb]->complete;
    }
    auto push = [&](const Field &field, Effect effect) {
      switch (effect) {
      case Effect::ReadOnly:
        result.readOnly.push_back(field);
        break;
      case Effect::Modified:
        result.modified.push_back(field);
        break;
      case Effect::New:
        result.fresh.push_back(field);
        break;
      }
    };
    Nodes nodes;
    if (sites != callers.end() && !sites->second.empty()) {
      for (const auto &binding : calls[sites->second.front()]->bindings) {
        nodes.insert(objects.lookup(binding.formal.objectId));
        if (binding.compatible)
          push(binding.formal, binding.effect);
      }
    } else {
      for (const auto &[field, effect] : signature(fn, false)) {
        nodes.insert(objects.lookup(field->objectId));
        push(*field, effect);
      }
    }
    for (const auto &kv : g->scalars()) {
      const auto *inst = dyn_cast<Instruction>(kv.first);
      if (!inst || inst->getFunction() == &fn)
        markReachable(kv.second->getNode(), nodes);
    }
    for (const auto *node : nodes)
      if (fields.count(node))
        result.equivalenceClasses.push_back(fields.at(node));
    llvm::sort(result.equivalenceClasses, [](const Fields &a, const Fields &b) {
      return a.front().objectId < b.front().objectId;
    });
    return &result;
  }
};

SeaDsaRegions::SeaDsaRegions(const symabs_ai::HeapRegionOracle &oracle)
    : impl_(std::make_unique<Impl>(oracle)) {}
SeaDsaRegions::~SeaDsaRegions() = default;

const SeaDsaRegions::FunctionInterface *
SeaDsaRegions::function(const Function &fn) const {
  return impl_->function(fn);
}

const SeaDsaRegions::CallInterface *
SeaDsaRegions::call(const CallBase &cb) const {
  const auto *fn = impl_->targets.lookup(&cb);
  if (!fn)
    return nullptr;
  std::lock_guard<std::mutex> lock(impl_->mutex);
  impl_->buildEdges(*fn);
  return impl_->calls.lookup(&cb).get();
}

const SeaDsaRegions::Field *SeaDsaRegions::field(const Function &fn,
                                                 const Value &ptr) const {
  auto *g = impl_->graphs.lookup(&fn);
  if (!g || !ptr.getType()->isPointerTy())
    return nullptr;
  if (const Cell *cell = g->findCell(ptr))
    return impl_->lookup(*cell);
  const auto &dl = impl_->oracle.getDataLayout();
  APInt offset(dl.getIndexTypeSizeInBits(ptr.getType()), 0);
  const auto *base = ptr.stripAndAccumulateConstantOffsets(dl, offset, true);
  const Cell *cell = g->findCell(*base);
  if (!cell || cell->isNull() || offset.isNegative() ||
      offset.getActiveBits() > 32 ||
      offset.getZExtValue() > UINT32_MAX - cell->getOffset())
    return nullptr;
  return impl_->lookup(
      Cell(cell->getNode(), cell->getOffset() + offset.getZExtValue()));
}

const SeaDsaRegions::Field *
SeaDsaRegions::field(const symabs_ai::RegionKey &key) const {
  auto it = impl_->byKey.find(key);
  return it != impl_->byKey.end() ? it->second : nullptr;
}

ArrayRef<uint32_t> SeaDsaRegions::equivalentRegions(uint32_t id) const {
  auto it = impl_->aliases.find(impl_->oracle.canonicalizeRegionId(id));
  return it == impl_->aliases.end() ? ArrayRef<uint32_t>()
                                    : ArrayRef<uint32_t>(it->second);
}

} // namespace lotus::plasma
