//===- SVFGBuilderMemorySSA.cpp -- SVFG Memory SSA Implementation
//---------------------------//
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with this program.  If not, see <http://www.gnu.org/licenses/>.
//
//===----------------------------------------------------------------------===//
//
// This file contains Memory SSA construction and interprocedural edge methods
//
//===----------------------------------------------------------------------===//

#include "IR/ICFG/ICFG.h"
#include "IR/SVFG/SVFGBuilder.h"

#include <deque>
#include <functional>
#include <queue>

#include <llvm/ADT/BitVector.h>
#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/PostOrderIterator.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/Analysis/DominanceFrontier.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Operator.h>

using namespace lotus::analysis;
using namespace llvm;

// Helper function to get Module from ICFG
static const Module *getModuleFromICFG(const ICFG *icfg) {
  if (!icfg)
    return nullptr;

  // Iterate through ICFG nodes to find a function
  for (auto &pair : *icfg) {
    ICFGNode *node = pair.second;
    if (const Function *F = node->getFunction()) {
      return F->getParent();
    }
  }
  return nullptr;
}

static const ICFGNode *findICFGNodeForBlock(const ICFG *icfg,
                                            const BasicBlock *bb) {
  if (!icfg || !bb)
    return nullptr;
  return const_cast<ICFG *>(icfg)->getIntraBlockNode(bb);
}

static const ICFGNode *findReturnSiteICFGNode(const ICFG *icfg,
                                              const CallBase *call) {
  if (!icfg || !call)
    return nullptr;
  return const_cast<ICFG *>(icfg)->getRetICFGNode(call);
}

static const ICFGNode *findFunctionExitICFGNode(const ICFG *icfg,
                                                const Function *F) {
  if (!icfg || !F || F->isDeclaration())
    return nullptr;
  return const_cast<ICFG *>(icfg)->getFunExitICFGNode(F);
}

static const Function *getProgramEntryFunction(const ICFG *icfg) {
  if (!icfg)
    return nullptr;
  const GlobalInitBlockNode *globalInit =
      const_cast<ICFG *>(icfg)->getGlobalInitICFGNode();
  if (!globalInit)
    return nullptr;

  const Function *soleRoot = nullptr;
  for (const ICFGEdge *edge : globalInit->getOutEdges()) {
    const ICFGNode *dst = edge ? edge->getDstNode() : nullptr;
    const auto *entry = dyn_cast_or_null<FunEntryBlockNode>(dst);
    const Function *F = entry ? entry->getFunction() : nullptr;
    if (!F)
      continue;
    if (F->getName() == "main")
      return F;
    if (!soleRoot)
      soleRoot = F;
    else if (soleRoot != F)
      soleRoot = nullptr;
  }
  return soleRoot;
}

static void ensureICFGInterEdges(ICFG *mutableICFG, ICFGNode *callerNode,
                                 ICFGNode *returnSiteNode, const CallBase *call,
                                 const Function *callee) {
  if (!mutableICFG || !callerNode || !call || !callee ||
      callee->isDeclaration())
    return;

  ICFGNode *calleeEntryNode = mutableICFG->getFunEntryICFGNode(callee);
  if (!calleeEntryNode)
    return;

  (void)mutableICFG->addCallEdge(callerNode, calleeEntryNode, call);

  if (!returnSiteNode)
    return;

  if (ICFGNode *calleeExitNode = mutableICFG->getFunExitICFGNode(callee))
    (void)mutableICFG->addRetEdge(calleeExitNode, returnSiteNode, call);
}

static void ensureICFGInterEdges(const ICFG *icfg, const CallBase *call,
                                 const Function *callee) {
  if (!icfg || !call || !callee || callee->isDeclaration())
    return;

  ICFG *mutableICFG = const_cast<ICFG *>(icfg);
  ensureICFGInterEdges(mutableICFG,
                       mutableICFG->getIntraBlockNode(call->getParent()),
                       mutableICFG->getRetICFGNode(call), call, callee);
}

static bool pointsToSetsOverlap(const SVFGNodeBS &lhs, const SVFGNodeBS &rhs,
                                uint32_t unknownObjId,
                                bool wildcardUnknown = true) {
  if (lhs.empty() || rhs.empty())
    return false;
  if (wildcardUnknown && unknownObjId != 0 &&
      (lhs.count(unknownObjId) != 0 || rhs.count(unknownObjId) != 0))
    return true;
  return lhs.intersects(rhs);
}

static SVFGNodeBS intersectPointsToSets(const SVFGNodeBS &lhs,
                                        const SVFGNodeBS &rhs,
                                        uint32_t unknownObjId,
                                        bool wildcardUnknown = true) {
  // Empty means "no objects".
  if (lhs.empty() || rhs.empty())
    return SVFGNodeBS{};

  if (wildcardUnknown && unknownObjId != 0) {
    const bool lhsHasUnknown = lhs.count(unknownObjId) != 0;
    const bool rhsHasUnknown = rhs.count(unknownObjId) != 0;
    if (lhsHasUnknown && rhsHasUnknown)
      return SVFGNodeBS{unknownObjId};
    if (lhsHasUnknown)
      return rhs;
    if (rhsHasUnknown)
      return lhs;
  }

  return lhs.intersectedWith(rhs);
}

static void connectUnmodifiedCallMemoryImpl(
    SVFG *graph, const CallBase *call, const SVFGNodeSet &actualIns,
    const SVFGNodeSet &actualOuts, const SVFGNodeBS &modified,
    uint32_t unknownObjId, std::vector<SVFGEdge *> *edges) {
  static const SVFGNodeBS kEmptyPts;
  for (SVFGNode *actualOutNode : actualOuts) {
    auto *actualOut = dyn_cast<ActualOutSVFGNode>(actualOutNode);
    if (!actualOut)
      continue;
    const SVFGNodeBS *aOutPtsPtr = actualOut->getPointsTo();
    const SVFGNodeBS &aOutPts = aOutPtsPtr ? *aOutPtsPtr : kEmptyPts;
    SVFGNodeBS preserved;
    for (uint32_t object : aOutPts)
      if (modified.count(object) == 0)
        preserved.insert(object);
    if (preserved.empty())
      continue;
    for (SVFGNode *actualInNode : actualIns) {
      auto *actualIn = dyn_cast<ActualInSVFGNode>(actualInNode);
      if (!actualIn)
        continue;
      if (actualIn->getMemReg() != 0 &&
          actualIn->getMemReg() != actualOut->getMemReg())
        continue;
      const SVFGNodeBS *aInPtsPtr = actualIn->getPointsTo();
      const SVFGNodeBS &aInPts = aInPtsPtr ? *aInPtsPtr : kEmptyPts;
      SVFGNodeBS guard =
          intersectPointsToSets(preserved, aInPts, unknownObjId);
      if (guard.empty())
        continue;
      if (SVFGEdge *edge = graph->addEdge(
              actualIn, actualOut, SVFGEdgeK::IntraIndirect, call, guard)) {
        if (edges)
          edges->push_back(edge);
      }
    }
  }
}

void SVFGBuilder::buildMemorySSA() {
  if (!config.buildMSSA)
    return;

  const Module *M = getModuleFromICFG(icfg);
  if (!M)
    return;

  using MemRegPtsMap = std::unordered_map<uint32_t, SVFGNodeBS>;
  struct FunctionMemorySummary {
    std::unordered_set<unsigned> readArgs;
    std::unordered_set<unsigned> writeArgs;
    MemRegPtsMap readGlobals;
    MemRegPtsMap writeGlobals;
  };

  auto addRegion = [](MemRegPtsMap &dst, uint32_t memReg,
                      const SVFGNodeBS &pts) -> bool {
    auto &bucket = dst[memReg];
    if (bucket.empty()) {
      bucket = pts;
      return !pts.empty();
    }
    return bucket.unite(pts);
  };

  auto getPtsForMemReg = [&](uint32_t memReg) -> SVFGNodeBS {
    if (memReg == 0)
      return {};
    auto ptsIt = memRegToPts.find(memReg);
    if (ptsIt != memRegToPts.end())
      return ptsIt->second;
    auto objIt = memRegToObjId.find(memReg);
    if (objIt != memRegToObjId.end())
      return SVFGNodeBS{objIt->second};
    return SVFGNodeBS{getOrCreateUnknownObjId()};
  };

  auto getGlobalBase = [](const Value *pointer) -> const GlobalValue * {
    const Value *current = pointer;
    std::unordered_set<const Value *> visited;
    while (current && visited.insert(current).second) {
      current = current->stripPointerCasts();
      if (const auto *global = dyn_cast<GlobalValue>(current))
        return global;
      if (const auto *gep = dyn_cast<GEPOperator>(current)) {
        current = gep->getPointerOperand();
        continue;
      }
      break;
    }
    return nullptr;
  };

  std::unordered_map<const Function *, std::unique_ptr<DominatorTree>>
      dominanceCache;
  auto getDominance = [&](const Function *function) -> DominatorTree * {
    if (!function)
      return nullptr;
    auto &tree = dominanceCache[function];
    if (!tree)
      tree = std::make_unique<DominatorTree>(
          *const_cast<Function *>(function));
    return tree.get();
  };
  std::unordered_map<const LoadInst *, const Value *> domStoredValCache;
  auto getDominatingStoredValue = [&](const LoadInst *load) -> const Value * {
    if (!load || !load->getFunction())
      return nullptr;
    auto cached = domStoredValCache.find(load);
    if (cached != domStoredValCache.end())
      return cached->second;
    const Value *location = load->getPointerOperand()->stripPointerCasts();
    DominatorTree *dominance = getDominance(load->getFunction());
    if (!dominance)
      return nullptr;
    const StoreInst *nearest = nullptr;
    for (const User *user : location->users()) {
      const auto *store = dyn_cast<StoreInst>(user);
      if (!store || store->getFunction() != load->getFunction() ||
          store->getPointerOperand()->stripPointerCasts() != location ||
          !dominance->dominates(store, load))
        continue;
      if (!nearest || dominance->dominates(nearest, store))
        nearest = store;
    }
    const Value *res = nearest ? nearest->getValueOperand() : nullptr;
    domStoredValCache.emplace(load, res);
    return res;
  };

  auto getSpilledFormalOrigin = [&](const Value *value) -> const Argument * {
    const auto *instruction = dyn_cast_or_null<Instruction>(value);
    const Function *context =
        instruction ? instruction->getFunction() : nullptr;
    if (!context)
      return nullptr;
    std::unordered_set<const Value *> visited;
    std::unordered_set<const Argument *> origins;
    std::function<void(const Value *)> visit = [&](const Value *current) {
      if (!current || !current->getType()->isPointerTy())
        return;
      current = current->stripPointerCasts();
      if (!visited.insert(current).second)
        return;
      if (const auto *argument = dyn_cast<Argument>(current)) {
        if (argument->getParent() == context)
          origins.insert(argument);
        return;
      }
      if (const auto *load = dyn_cast<LoadInst>(current)) {
        if (const Value *stored = getDominatingStoredValue(load)) {
          visit(stored);
        } else {
          // A value loaded through a formally derived pointer is memory
          // reachable from that formal even when the defining store lives in a
          // different function (e.g. `o->in->arr` after `o->in` was assigned by
          // the caller or a callee).  Keep the origin so nested field accesses
          // are summarized instead of being treated as local to the callee.
          visit(load->getPointerOperand());
        }
        return;
      }
      if (const auto *phi = dyn_cast<PHINode>(current)) {
        for (const Value *incoming : phi->incoming_values())
          visit(incoming);
        return;
      }
      if (const auto *select = dyn_cast<SelectInst>(current)) {
        visit(select->getTrueValue());
        visit(select->getFalseValue());
        return;
      }
      if (const auto *gep = dyn_cast<GEPOperator>(current))
        visit(gep->getPointerOperand());
    };
    visit(value);
    return origins.size() == 1 ? *origins.begin() : nullptr;
  };

  std::unordered_map<const Value *, std::pair<uint32_t, SVFGNodeBS>>
      canonicalRegionCache;
  auto getCanonicalRegionForPointer =
      [&](const Value *ptr) -> std::pair<uint32_t, SVFGNodeBS> {
    if (!ptr || !ptr->getType()->isPointerTy())
      return {0, {}};
    auto cachedReg = canonicalRegionCache.find(ptr);
    if (cachedReg != canonicalRegionCache.end())
      return cachedReg->second;
    auto cacheAndReturn = [&](uint32_t memRegId, const SVFGNodeBS &pts)
        -> std::pair<uint32_t, SVFGNodeBS> {
      auto res = std::make_pair(memRegId, pts);
      canonicalRegionCache.emplace(ptr, res);
      return res;
    };
    if (isa<GetElementPtrInst>(ptr)) {
      const SVFGNodeBS &mapped = svfg->getObjectIds(ptr);
      if (!mapped.empty()) {
        SVFGNodeBS expanded = mapped;
        for (uint32_t obj : mapped) {
          if (svfg && svfg->isFieldInsensitiveObject(obj)) {
            expanded.unite(svfg->getFieldObjects(obj));
          }
        }
        const uint32_t memRegId =
            getOrCreateMemRegForPointsTo(expanded, getMemoryRegionScope(ptr));
        auto canonical = memRegToPts.find(memRegId);
        return cacheAndReturn(
            memRegId,
            canonical == memRegToPts.end() ? expanded : canonical->second);
      }
    }
    SVFGNodeBS objIds = getObjectIdsForValue(ptr);
    if (!objIds.empty()) {
      SVFGNodeBS expanded = objIds;
      for (uint32_t obj : objIds) {
        if (svfg && svfg->isFieldInsensitiveObject(obj)) {
          expanded.unite(svfg->getFieldObjects(obj));
        }
      }
      const uint32_t memRegId =
          getOrCreateMemRegForPointsTo(expanded, getMemoryRegionScope(ptr));
      auto canonical = memRegToPts.find(memRegId);
      return cacheAndReturn(
          memRegId,
          canonical == memRegToPts.end() ? expanded : canonical->second);
    }
    if (const Argument *origin = getSpilledFormalOrigin(ptr)) {
      SVFGNodeBS originObjects = getPointsToObjIDs(origin);
      if (!originObjects.empty()) {
        const uint32_t memRegId = getOrCreateMemRegForPointsTo(
            originObjects, getMemoryRegionScope(origin));
        auto canonical = memRegToPts.find(memRegId);
        return cacheAndReturn(
            memRegId,
            canonical == memRegToPts.end() ? originObjects : canonical->second);
      }
      return cacheAndReturn(getOrCreateMemReg(origin),
                            SVFGNodeBS{getOrCreateUnknownObjId()});
    }
    if (const GlobalValue *global = getGlobalBase(ptr)) {
      // AserPTA may omit a field object for ConstantExpr GEPs. Give that
      // global-derived location its own canonical object instead of merging
      // it into the universal black-hole object; otherwise an imprecise
      // function-pointer field contaminates unrelated stack regions.
      SVFG::ObjectInfo info;
      info.isGlobal = true;
      info.isSingleton = true;
      info.isConstant = isa<GlobalVariable>(global) &&
                        cast<GlobalVariable>(global)->isConstant();
      const uint32_t object = getOrCreateCanonicalObjectIdForValue(ptr, info);
      if (const auto *gep = dyn_cast<GEPOperator>(ptr)) {
        APInt offset(M->getDataLayout().getIndexTypeSizeInBits(
                         gep->getPointerOperandType()),
                     0);
        if (gep->accumulateConstantOffset(M->getDataLayout(), offset)) {
          const uint32_t baseObject =
              getOrCreateCanonicalObjectIdForValue(global, info);
          svfg->setObjectBase(object, baseObject);
          svfg->setObjectOffset(object, offset.getZExtValue());
          svfg->setOffsetObject(baseObject, offset.getZExtValue(), object);
        }
      }
      const SVFGNodeBS synthetic{object};
      const uint32_t memRegId = getOrCreateMemRegForPointsTo(synthetic);
      return cacheAndReturn(memRegId, synthetic);
    }
    const uint32_t unknown = getOrCreateUnknownObjId();
    return cacheAndReturn(getOrCreateMemReg(ptr), SVFGNodeBS{unknown});
  };

  auto mergeRegions = [&](MemRegPtsMap &dst, const MemRegPtsMap &src) -> bool {
    bool changed = false;
    for (const auto &entry : src)
      changed |= addRegion(dst, entry.first, entry.second);
    return changed;
  };

  // Region identifiers belong to a function's partition. Repartition a
  // callee's effects at the caller boundary instead of importing its IDs.
  // The partition is frozen, so cache translations across summary iterations.
  using RegionTranslation = std::pair<SVFGNodeBS, MemRegPtsMap>;
  std::unordered_map<const Function *,
                     std::unordered_map<uint32_t, RegionTranslation>>
      regionTranslations;
  auto mergeScopedRegions = [&](MemRegPtsMap &dst, const MemRegPtsMap &src,
                                const Function *scope) -> bool {
    bool changed = false;
    auto &translations = regionTranslations[scope];
    for (const auto &entry : src) {
      auto &cached = translations[entry.first];
      if (cached.first != entry.second) {
        cached.first = entry.second;
        cached.second.clear();
        for (uint32_t object : entry.second) {
          const uint32_t region =
              getOrCreateMemRegForPointsTo(SVFGNodeBS{object}, scope);
          if (region != 0)
            addRegion(cached.second, region, SVFGNodeBS{object});
        }
      }
      changed |= mergeRegions(dst, cached.second);
    }
    return changed;
  };

  auto regionMapsEqual = [](const MemRegPtsMap &lhs, const MemRegPtsMap &rhs) {
    if (lhs.size() != rhs.size())
      return false;
    for (const auto &entry : lhs) {
      auto it = rhs.find(entry.first);
      if (it == rhs.end() || it->second != entry.second)
        return false;
    }
    return true;
  };

  auto summariesEqual = [&](const FunctionMemorySummary &lhs,
                            const FunctionMemorySummary &rhs) {
    return lhs.readArgs == rhs.readArgs && lhs.writeArgs == rhs.writeArgs &&
           regionMapsEqual(lhs.readGlobals, rhs.readGlobals) &&
           regionMapsEqual(lhs.writeGlobals, rhs.writeGlobals);
  };

  std::function<bool(const Value *, std::unordered_set<const Value *> &)>
      isGlobalDerivedPointerRec =
          [&](const Value *value,
              std::unordered_set<const Value *> &visited) -> bool {
    if (!value || !value->getType()->isPointerTy())
      return false;

    const Value *base = value->stripPointerCasts();
    if (!visited.insert(base).second)
      return false;

    if (isa<GlobalVariable>(base) || isa<GlobalAlias>(base))
      return true;

    // Constant-expression GEPs are common in unoptimized IR for global
    // structure fields. They are GEPOperators but not Instructions, so they
    // must be peeled before the instruction-only cases below.
    if (const auto *gep = dyn_cast<GEPOperator>(base))
      return isGlobalDerivedPointerRec(gep->getPointerOperand(), visited);

    const auto *inst = dyn_cast<Instruction>(base);
    if (!inst)
      return false;

    if (const auto *load = dyn_cast<LoadInst>(inst))
      return isGlobalDerivedPointerRec(load->getPointerOperand(), visited);

    if (const auto *phi = dyn_cast<PHINode>(inst)) {
      for (const Value *incoming : phi->incoming_values()) {
        if (isGlobalDerivedPointerRec(incoming, visited))
          return true;
      }
      return false;
    }

    if (const auto *sel = dyn_cast<SelectInst>(inst)) {
      return isGlobalDerivedPointerRec(sel->getTrueValue(), visited) ||
             isGlobalDerivedPointerRec(sel->getFalseValue(), visited);
    }

    if (const auto *gep = dyn_cast<GetElementPtrInst>(inst))
      return isGlobalDerivedPointerRec(gep->getPointerOperand(), visited);

    if (const auto *castInst = dyn_cast<CastInst>(inst))
      return isGlobalDerivedPointerRec(castInst->getOperand(0), visited);

    return false;
  };

  std::unordered_map<const Value *, bool> globalDerivedCache;
  auto isGlobalDerivedPointer = [&](const Value *value) {
    if (!value)
      return false;
    auto cached = globalDerivedCache.find(value);
    if (cached != globalDerivedCache.end())
      return cached->second;
    std::unordered_set<const Value *> visited;
    const bool res = isGlobalDerivedPointerRec(value, visited);
    globalDerivedCache.emplace(value, res);
    return res;
  };

  SVFGNodeBS globalReachableObjIds;
  if (config.includeGlobals) {
    std::queue<uint32_t> worklist;
    auto enqueuePts = [&](const SVFGNodeBS &pts) {
      for (uint32_t objId : pts) {
        if (globalReachableObjIds.insert(objId).second)
          worklist.push(objId);
      }
    };

    for (const GlobalVariable &gv : M->globals()) {
      enqueuePts(getObjectIdsForValue(&gv));
      if (const uint32_t globalObjId = svfg->getObjectId(&gv))
        enqueuePts(SVFGNodeBS{globalObjId});
    }

    while (!worklist.empty()) {
      const uint32_t objId = worklist.front();
      worklist.pop();
      const Value *objValue = svfg->getObjectValue(objId);
      if (!objValue || !objValue->getType()->isPointerTy())
        continue;
      enqueuePts(getObjectIdsForValue(objValue));
    }
  }

  auto collectVisibleRegions = [&](const Value *ptr, uint64_t accessLen = 0,
                                   const SVFGNodeBS *preObjIds = nullptr) -> MemRegPtsMap {
    MemRegPtsMap regions;
    if (!ptr || !ptr->getType()->isPointerTy())
      return regions;

    const Value *base = ptr->stripPointerCasts();
    if (const auto *gv = dyn_cast<GlobalVariable>(base)) {
      if (config.pointerOnly && !canTypeContainPointer(gv->getValueType()))
        return regions;
    }

    SVFGNodeBS localObjIds;
    const SVFGNodeBS &objIds =
        preObjIds ? *preObjIds : (localObjIds = getPointsToObjIDs(ptr));
    const bool directlyGlobal =
        isa<GlobalVariable>(base) || isa<GlobalAlias>(base);
    bool globallyVisiblePointees =
        directlyGlobal || isGlobalDerivedPointer(ptr);
    if (!globallyVisiblePointees && !globalReachableObjIds.empty()) {
      for (uint32_t objId : objIds) {
        if (globalReachableObjIds.count(objId) != 0) {
          globallyVisiblePointees = true;
          break;
        }
      }
    }
    if (!globallyVisiblePointees && svfg) {
      for (uint32_t objId : objIds) {
        const auto *info = svfg->getObjectInfo(objId);
        const uint32_t b = info && info->baseObjId != 0 ? info->baseObjId : objId;
        if (svfg->isHeapObject(b)) {
          globallyVisiblePointees = true;
          break;
        }
      }
    }

    if (globallyVisiblePointees) {
      if (!objIds.empty()) {
        SVFGNodeBS allAccessed = objIds;
        if (svfg && accessLen > 0) {
          for (uint32_t obj : objIds) {
            const auto *info = svfg->getObjectInfo(obj);
            const uint32_t b = info && info->baseObjId != 0 ? info->baseObjId : obj;
            const uint64_t startOffset = info && info->hasFieldOffset ? info->fieldOffset : 0;
            const SVFGNodeBS allFields = svfg->getFieldObjects(b);
            for (uint32_t fObj : allFields) {
              const auto *fInfo = svfg->getObjectInfo(fObj);
              const uint64_t fOffset = fInfo && fInfo->hasFieldOffset ? fInfo->fieldOffset : 0;
              if (fOffset >= startOffset && fOffset < startOffset + accessLen)
                allAccessed.insert(fObj);
            }
          }
        }
        for (uint32_t obj : allAccessed) {
          const uint32_t region =
              getOrCreateMemRegForPointsTo(SVFGNodeBS{obj}, getMemoryRegionScope(ptr));
          addRegion(regions, region, SVFGNodeBS{obj});
        }
      } else {
        const auto region = getCanonicalRegionForPointer(ptr);
        if (region.first != 0)
          addRegion(regions, region.first, region.second);
      }
      return regions;
    }

    if (directlyGlobal) {
      addRegion(regions, getOrCreateMemReg(base),
                SVFGNodeBS{getOrCreateUnknownObjId()});
    }

    return regions;
  };

  auto collectFormalPointerOrigins = [&](const Function *context,
                                         const Value *value) {
    std::unordered_set<unsigned> origins;
    std::unordered_set<const Value *> visited;
    std::function<void(const Value *)> visit = [&](const Value *current) {
      if (!current || !current->getType()->isPointerTy())
        return;
      current = current->stripPointerCasts();
      if (!visited.insert(current).second)
        return;
      if (const auto *argument = dyn_cast<Argument>(current)) {
        if (argument->getParent() == context)
          origins.insert(argument->getArgNo());
        return;
      }
      if (const auto *load = dyn_cast<LoadInst>(current)) {
        if (const Value *stored = getDominatingStoredValue(load)) {
          visit(stored);
        } else {
          // A value loaded through a formally derived pointer is memory
          // reachable from that formal even when the defining store lives in a
          // different function (e.g. `o->in->arr` after `o->in` was assigned by
          // the caller or a callee).  Keep the origin so nested field accesses
          // are summarized instead of being treated as local to the callee.
          visit(load->getPointerOperand());
        }
        return;
      }
      if (const auto *phi = dyn_cast<PHINode>(current)) {
        for (const Value *incoming : phi->incoming_values())
          visit(incoming);
        return;
      }
      if (const auto *select = dyn_cast<SelectInst>(current)) {
        visit(select->getTrueValue());
        visit(select->getFalseValue());
        return;
      }
      if (const auto *gep = dyn_cast<GEPOperator>(current))
        visit(gep->getPointerOperand());
    };
    visit(value);
    return origins;
  };

  // Object-graph facts used to attribute accesses that are only reachable
  // through nested pointer fields.  Example: in
  //   s = bzalloc(...); strm->state = s; s->arr1 = bzalloc(...);
  // `s->arr1` is not syntactically derived from a formal, but it is memory
  // reachable from `strm` through the store into `strm->state`.  Likewise for
  // `o->in->arr` when `o->in` is loaded instead of stored locally.
  std::unordered_map<uint32_t, SVFGNodeBS> globalFieldsOfBase;
  if (svfg) {
    for (const auto &entry : svfg->getObjectDebugMap()) {
      const uint32_t object = entry.first;
      const auto *info = svfg->getObjectInfo(object);
      if (!info || info->baseObjId == 0 || info->baseObjId == object)
        continue;
      globalFieldsOfBase[info->baseObjId].insertBit(object);
    }
  }

  struct EscapeFacts {
    std::unordered_map<uint32_t, SVFGNodeBS> storedInto;
    std::unordered_map<const Argument *, SVFGNodeBS> formalReach;
  };
  std::unordered_map<const Function *, std::unique_ptr<EscapeFacts>>
      escapeFactsCache;
  auto getEscapeFacts = [&](const Function *F) -> EscapeFacts * {
    if (!F)
      return nullptr;
    auto cached = escapeFactsCache.find(F);
    if (cached != escapeFactsCache.end())
      return cached->second.get();

    auto facts = std::make_unique<EscapeFacts>();
    for (const BasicBlock &bb : *F) {
      for (const Instruction &inst : bb) {
        const auto *store = dyn_cast<StoreInst>(&inst);
        if (!store)
          continue;
        if (config.pointerOnly &&
            !store->getValueOperand()->getType()->isPointerTy())
          continue;
        const auto region =
            getCanonicalRegionForPointer(store->getPointerOperand());
        if (region.second.empty())
          continue;
        const SVFGNodeBS stored =
            getObjectIdsForValue(store->getValueOperand());
        if (stored.empty())
          continue;
        for (uint32_t object : region.second)
          facts->storedInto[object].unite(stored);
      }
    }
    EscapeFacts *raw = facts.get();
    escapeFactsCache.emplace(F, std::move(facts));
    return raw;
  };
  auto reachableFromFormal = [&](const Function *F,
                                 const Argument *arg) -> const SVFGNodeBS & {
    static const SVFGNodeBS kEmpty;
    EscapeFacts *facts = getEscapeFacts(F);
    if (!facts)
      return kEmpty;
    auto cached = facts->formalReach.find(arg);
    if (cached != facts->formalReach.end())
      return cached->second;

    SVFGNodeBS reachable = getPointsToObjIDs(arg);
    std::vector<uint32_t> worklist(reachable.begin(), reachable.end());
    // Bound the closure: pointer-heavy functions can have very large escape
    // graphs, and this is only a summary-attribution aid.
    size_t budget = 4096;
    while (!worklist.empty() && budget-- > 0) {
      const uint32_t object = worklist.back();
      worklist.pop_back();
      auto addAll = [&](const SVFGNodeBS &add) {
        for (uint32_t id : add)
          if (reachable.insertBit(id))
            worklist.push_back(id);
      };
      auto fieldsIt = globalFieldsOfBase.find(object);
      if (fieldsIt != globalFieldsOfBase.end())
        addAll(fieldsIt->second);
      auto storedIt = facts->storedInto.find(object);
      if (storedIt != facts->storedInto.end())
        addAll(storedIt->second);
    }
    return facts->formalReach.emplace(arg, std::move(reachable))
        .first->second;
  };

  static const bool debugEnabled = (::getenv("LOTUS_SVFG_DEBUG") != nullptr);
  auto recordVisibleAccess = [&](const Function *context, const Value *ptr,
                                 FunctionMemorySummary &summary, bool isRead,
                                 bool isWrite, uint64_t accessLen = 0) -> bool {
    if (!ptr || !ptr->getType()->isPointerTy())
      return false;

    const Value *base = ptr->stripPointerCasts();
    if (const auto *gv = dyn_cast<GlobalVariable>(base)) {
      if (gv->isConstant())
        isWrite = false;
      if (config.pointerOnly && !canTypeContainPointer(gv->getValueType()))
        return false;
    }

    if (const auto *arg = dyn_cast<Argument>(base)) {
      if (arg->getParent() == context) {
        bool changed = false;
        if (isRead)
          changed |= summary.readArgs.insert(arg->getArgNo()).second;
        if (isWrite)
          changed |= summary.writeArgs.insert(arg->getArgNo()).second;
        return changed;
      }
    }

    bool changed = false;
    const std::unordered_set<unsigned> syntacticOrigins =
        collectFormalPointerOrigins(context, ptr);
    bool matchedArgument = !syntacticOrigins.empty();
    if (!syntacticOrigins.empty()) {
      for (unsigned argument : syntacticOrigins) {
        if (isRead)
          changed |= summary.readArgs.insert(argument).second;
        if (isWrite)
          changed |= summary.writeArgs.insert(argument).second;
      }
    }

    const SVFGNodeBS accessObjects = getPointsToObjIDs(ptr);
    if (!matchedArgument && context && !accessObjects.empty()) {
      const uint32_t unknownId = getOrCreateUnknownObjId();
      for (const Argument &argument : context->args()) {
        if (!argument.getType()->isPointerTy())
          continue;
        const SVFGNodeBS &argumentObjects =
            reachableFromFormal(context, &argument);
        if (argumentObjects.empty())
          continue;
        if (!pointsToSetsOverlap(accessObjects, argumentObjects, unknownId))
          continue;
        if (isRead)
          changed |= summary.readArgs.insert(argument.getArgNo()).second;
        if (isWrite)
          changed |= summary.writeArgs.insert(argument.getArgNo()).second;
        matchedArgument = true;
      }
    }
    MemRegPtsMap visibleRegs =
        collectVisibleRegions(ptr, accessLen, &accessObjects);
    if (isRead)
      changed |= mergeRegions(summary.readGlobals, visibleRegs);
    if (isWrite)
      changed |= mergeRegions(summary.writeGlobals, visibleRegs);

    if (matchedArgument) {
      const auto region = getCanonicalRegionForPointer(ptr);
      if (debugEnabled) {
        auto label = [&](uint32_t id) -> std::string {
          auto it = svfg->getObjectDebugMap().find(id);
          return it == svfg->getObjectDebugMap().end() ? std::string("<none>")
                                                      : it->second;
        };
        llvm::errs() << "[svfg] access F=" << (context ? context->getName() : "")
                     << " ptr=";
        ptr->printAsOperand(llvm::errs(), false);
        llvm::errs() << " region=" << region.first << " pts={";
        for (uint32_t id : region.second)
          llvm::errs() << id << "[" << label(id) << "],";
        llvm::errs() << "}\n";
      }
      const uint32_t unknownId = getOrCreateUnknownObjId();
      const bool isSpecificRegion =
          region.first != 0 && !region.second.empty() &&
          region.second.count(unknownId) == 0;
      if (isSpecificRegion) {
        if (isRead)
          changed |= addRegion(summary.readGlobals, region.first, region.second);
        if (isWrite)
          changed |= addRegion(summary.writeGlobals, region.first, region.second);
      }
    }
    return changed;
  };

  llvm::DenseMap<const Function *, std::vector<const Function *>>
      directCalleeSingleton;
  auto getCallTargets = [&](const CallBase *call)
      -> const std::vector<const Function *> & {
    static const std::vector<const Function *> kEmptyCallees;
    if (!call)
      return kEmptyCallees;
    if (const Function *directCallee = call->getCalledFunction()) {
      if (directCallee->isDeclaration())
        return kEmptyCallees;
      auto it = directCalleeSingleton.find(directCallee);
      if (it != directCalleeSingleton.end())
        return it->second;
      return directCalleeSingleton
          .try_emplace(directCallee, std::vector<const Function *>{directCallee})
          .first->second;
    }
    if (config.usePointerAnalysis && ptaSolverWrapper &&
        ptaSolverWrapper->solver) {
      return getFilteredIndirectCallTargets(call);
    }
    return kEmptyCallees;
  };

  auto collectDirectSummary = [&](const Function &F) {
    FunctionMemorySummary summary;

    for (const BasicBlock &bb : F) {
      for (const Instruction &inst : bb) {
        if (const auto *load = dyn_cast<LoadInst>(&inst)) {
          if (config.pointerOnly && !load->getType()->isPointerTy())
            continue;
          if (isAddressTakenPointer(load->getPointerOperand()))
            recordVisibleAccess(&F, load->getPointerOperand(), summary, true,
                                false);
          continue;
        }
        if (const auto *store = dyn_cast<StoreInst>(&inst)) {
          if (config.pointerOnly &&
              !store->getValueOperand()->getType()->isPointerTy())
            continue;
          if (isAddressTakenPointer(store->getPointerOperand()))
            recordVisibleAccess(&F, store->getPointerOperand(), summary, false,
                                true);
          continue;
        }
        if (const auto *rmw = dyn_cast<AtomicRMWInst>(&inst)) {
          if (config.pointerOnly &&
              !rmw->getValOperand()->getType()->isPointerTy())
            continue;
          if (isAddressTakenPointer(rmw->getPointerOperand()))
            recordVisibleAccess(&F, rmw->getPointerOperand(), summary, true,
                                true);
          continue;
        }
        if (const auto *cmpxchg = dyn_cast<AtomicCmpXchgInst>(&inst)) {
          if (config.pointerOnly &&
              !cmpxchg->getNewValOperand()->getType()->isPointerTy())
            continue;
          if (isAddressTakenPointer(cmpxchg->getPointerOperand()))
            recordVisibleAccess(&F, cmpxchg->getPointerOperand(), summary, true,
                                true);
          continue;
        }
        const auto *call = dyn_cast<CallBase>(&inst);
        if (!call)
          continue;
        const auto *intrinsic = dyn_cast<IntrinsicInst>(call);
        if (!intrinsic) {
          auto extIt = externalAllocations.find(call);
          if (extIt != externalAllocations.end()) {
            for (const auto &effect : extIt->second)
              recordVisibleAccess(&F, effect.destination, summary, false, true);
          }
          continue;
        }
        switch (intrinsic->getIntrinsicID()) {
        case Intrinsic::memcpy:
        case Intrinsic::memmove: {
          const auto *lenConst =
              call->arg_size() >= 3
                  ? dyn_cast<ConstantInt>(call->getArgOperand(2))
                  : nullptr;
          const uint64_t copyLen = lenConst ? lenConst->getZExtValue() : 0;
          if (call->arg_size() >= 1 &&
              call->getArgOperand(0)->getType()->isPointerTy()) {
            recordVisibleAccess(&F, call->getArgOperand(0), summary, false,
                                true, copyLen);
          }
          if (call->arg_size() >= 2 &&
              call->getArgOperand(1)->getType()->isPointerTy()) {
            recordVisibleAccess(&F, call->getArgOperand(1), summary, true,
                                false, copyLen);
          }
          break;
        }
        case Intrinsic::memset: {
          const auto *lenConst =
              call->arg_size() >= 3
                  ? dyn_cast<ConstantInt>(call->getArgOperand(2))
                  : nullptr;
          const uint64_t copyLen = lenConst ? lenConst->getZExtValue() : 0;
          if (call->arg_size() >= 1 &&
              call->getArgOperand(0)->getType()->isPointerTy()) {
            recordVisibleAccess(&F, call->getArgOperand(0), summary, false,
                                true, copyLen);
          }
          break;
        }
        default:
          break;
        }
      }
    }
    return summary;
  };

  std::unordered_map<const Function *, FunctionMemorySummary> directSummaries;
  std::unordered_map<const Function *, FunctionMemorySummary> summaries;
  struct CallEdgeSummary {
    const CallBase *call = nullptr;
    bool mayRead = false;
    bool mayWrite = false;
    std::vector<const Function *> callees;
    std::vector<uint64_t> lastSeenEpoch;
    std::unordered_set<unsigned> processedReadArgs;
    std::unordered_set<unsigned> processedWriteArgs;
  };
  std::unordered_map<const Function *, std::vector<CallEdgeSummary>> callerEdges;
  std::unordered_map<const Function *, std::vector<const Function *>> callersOf;
  std::unordered_map<const Function *, uint64_t> summaryEpoch;

  auto isEmptySummary = [](const FunctionMemorySummary &s) {
    return s.readArgs.empty() && s.writeArgs.empty() && s.readGlobals.empty() &&
           s.writeGlobals.empty();
  };

  for (const Function &F : *M) {
    if (F.isDeclaration())
      continue;
    FunctionMemorySummary sum = collectDirectSummary(F);
    auto &edges = callerEdges[&F];
    for (const BasicBlock &bb : F) {
      for (const Instruction &inst : bb) {
        const auto *call = dyn_cast<CallBase>(&inst);
        if (!call || isa<IntrinsicInst>(call))
          continue;
        const bool mayRead = callMayReadMemory(call);
        const bool mayWrite = callMayModifyMemory(call);
        if (!mayRead && !mayWrite)
          continue;
        const std::vector<const Function *> &callees = getCallTargets(call);
        if (callees.empty()) {
          for (unsigned i = 0; i < call->arg_size(); ++i) {
            const Value *arg = call->getArgOperand(i);
            if (!arg->getType()->isPointerTy())
              continue;
            const Value *argBase = arg->stripPointerCasts();
            if (const auto *gv = dyn_cast<GlobalVariable>(argBase)) {
              if (config.pointerOnly &&
                  !canTypeContainPointer(gv->getValueType()))
                continue;
            }
            const bool argWrite =
                mayWrite && callArgMayModifyMemory(call, i) &&
                !(isa<GlobalVariable>(argBase) &&
                  cast<GlobalVariable>(argBase)->isConstant());
            recordVisibleAccess(&F, arg, sum,
                                mayRead && callArgMayReadMemory(call, i),
                                argWrite);
          }
          continue;
        }
        CallEdgeSummary edge;
        edge.call = call;
        edge.mayRead = mayRead;
        edge.mayWrite = mayWrite;
        edge.callees = callees;
        edge.lastSeenEpoch.assign(callees.size(), 0);
        edges.push_back(std::move(edge));
        for (const Function *callee : callees) {
          if (callee && !callee->isDeclaration())
            callersOf[callee].push_back(&F);
        }
      }
    }
    summaryEpoch[&F] = isEmptySummary(sum) ? 0 : 1;
    directSummaries.emplace(&F, sum);
    summaries.emplace(&F, std::move(sum));
  }
  for (auto &[callee, list] : callersOf) {
    std::sort(list.begin(), list.end());
    list.erase(std::unique(list.begin(), list.end()), list.end());
  }
  std::queue<const Function *> worklist;
  std::unordered_set<const Function *> inWorklist;
  for (const Function &F : *M) {
    if (F.isDeclaration())
      continue;
    auto it = callerEdges.find(&F);
    if (it != callerEdges.end() && !it->second.empty()) {
      worklist.push(&F);
      inWorklist.insert(&F);
    }
  }

  while (!worklist.empty()) {
    const Function *F = worklist.front();
    worklist.pop();
    inWorklist.erase(F);

    FunctionMemorySummary &curSummary = summaries[F];
    bool changed = false;
    for (CallEdgeSummary &edge : callerEdges[F]) {
      for (size_t cIdx = 0; cIdx < edge.callees.size(); ++cIdx) {
        const Function *callee = edge.callees[cIdx];
        auto calleeIt = summaries.find(callee);
        if (calleeIt == summaries.end())
          continue;
        const uint64_t curEpoch = summaryEpoch[callee];
        if (edge.lastSeenEpoch[cIdx] == curEpoch)
          continue;
        edge.lastSeenEpoch[cIdx] = curEpoch;
        const FunctionMemorySummary &calleeSummary = calleeIt->second;

        if (edge.mayRead) {
          for (unsigned argIdx : calleeSummary.readArgs) {
            if (argIdx >= edge.call->arg_size() ||
                !callArgMayReadMemory(edge.call, argIdx))
              continue;
            if (edge.processedReadArgs.insert(argIdx).second) {
              changed |= recordVisibleAccess(
                  F, edge.call->getArgOperand(argIdx), curSummary, true, false);
            }
          }
          changed |= mergeScopedRegions(curSummary.readGlobals,
                                        calleeSummary.readGlobals, F);
        }

        if (edge.mayWrite) {
          for (unsigned argIdx : calleeSummary.writeArgs) {
            if (argIdx >= edge.call->arg_size() ||
                !callArgMayModifyMemory(edge.call, argIdx))
              continue;
            if (edge.processedWriteArgs.insert(argIdx).second) {
              changed |= recordVisibleAccess(
                  F, edge.call->getArgOperand(argIdx), curSummary, false, true);
            }
          }
          changed |= mergeScopedRegions(curSummary.writeGlobals,
                                        calleeSummary.writeGlobals, F);
        }
      }
    }

    if (changed) {
      ++summaryEpoch[F];
      auto callersIt = callersOf.find(F);
      if (callersIt != callersOf.end()) {
        for (const Function *caller : callersIt->second) {
          if (inWorklist.insert(caller).second)
            worklist.push(caller);
        }
      }
    }
  }

  std::unordered_map<const CallBase *, MemRegPtsMap> callReadRegions;
  std::unordered_map<const CallBase *, MemRegPtsMap> callWriteRegions;
  for (const Function &F : *M) {
    if (F.isDeclaration())
      continue;
    for (const BasicBlock &bb : F) {
      for (const Instruction &inst : bb) {
        const auto *call = dyn_cast<CallBase>(&inst);
        if (!call)
          continue;

        const bool mayRead = callMayReadMemory(call);
        const bool mayWrite = callMayModifyMemory(call);
        if (!mayRead && !mayWrite)
          continue;

        MemRegPtsMap readRegs;
        MemRegPtsMap writeRegs;
        const auto *intrinsic = dyn_cast<IntrinsicInst>(call);
        if (intrinsic) {
          const auto *lenConst =
              call->arg_size() >= 3
                  ? dyn_cast<ConstantInt>(call->getArgOperand(2))
                  : nullptr;
          const uint64_t copyLen = lenConst ? lenConst->getZExtValue() : 0;

          auto addIntrinsicRegion = [&](unsigned argument, bool read,
                                        bool write) {
            if (argument >= call->arg_size())
              return;
            const Value *pointer = call->getArgOperand(argument);
            if (!pointer->getType()->isPointerTy())
              return;
            const auto region = getCanonicalRegionForPointer(pointer);
            if (region.first == 0)
              return;
            if (read)
              addRegion(readRegs, region.first, region.second);
            if (write)
              addRegion(writeRegs, region.first, region.second);

            if (svfg && copyLen > 0) {
              for (uint32_t obj : region.second) {
                const auto *info = svfg->getObjectInfo(obj);
                const uint32_t base = info && info->baseObjId != 0 ? info->baseObjId : obj;
                const uint64_t startOffset = info && info->hasFieldOffset ? info->fieldOffset : 0;
                const SVFGNodeBS allFields = svfg->getFieldObjects(base);
                for (uint32_t fObj : allFields) {
                  if (fObj == obj)
                    continue;
                  const auto *fInfo = svfg->getObjectInfo(fObj);
                  const uint64_t fOffset = fInfo && fInfo->hasFieldOffset ? fInfo->fieldOffset : 0;
                  if (fOffset >= startOffset && fOffset < startOffset + copyLen) {
                    const uint32_t fReg = getOrCreateMemRegForPointsTo(
                        SVFGNodeBS{fObj}, getMemoryRegionScope(pointer));
                    if (fReg != 0) {
                      if (read)
                        addRegion(readRegs, fReg, SVFGNodeBS{fObj});
                      if (write)
                        addRegion(writeRegs, fReg, SVFGNodeBS{fObj});
                    }
                  }
                }
              }
            }
          };
          switch (intrinsic->getIntrinsicID()) {
          case Intrinsic::memcpy:
          case Intrinsic::memmove:
            addIntrinsicRegion(0, false, true);
            addIntrinsicRegion(1, true, false);
            break;
          case Intrinsic::memset:
            addIntrinsicRegion(0, false, true);
            break;
          default:
            continue;
          }
        } else {
          const std::vector<const Function *> callees = getCallTargets(call);
          if (callees.empty()) {
            for (unsigned i = 0; i < call->arg_size(); ++i) {
              const Value *arg = call->getArgOperand(i);
              if (!arg->getType()->isPointerTy())
                continue;
              const Value *argBase = arg->stripPointerCasts();
              if (const auto *gv = dyn_cast<GlobalVariable>(argBase)) {
                if (config.pointerOnly &&
                    !canTypeContainPointer(gv->getValueType()))
                  continue;
              }
              MemRegPtsMap argRegs;
              const auto region = getCanonicalRegionForPointer(arg);
              const uint32_t memRegId = region.first;
              const SVFGNodeBS &pts = region.second;
              if (memRegId == 0)
                continue;
              addRegion(argRegs, memRegId, pts);
              if (mayRead && callArgMayReadMemory(call, i))
                mergeRegions(readRegs, argRegs);
              const bool argWrite =
                  mayWrite && callArgMayModifyMemory(call, i) &&
                  !(isa<GlobalVariable>(argBase) &&
                    cast<GlobalVariable>(argBase)->isConstant());
              if (argWrite)
                mergeRegions(writeRegs, argRegs);
            }
          } else {
            for (const Function *callee : callees) {
              auto calleeIt = summaries.find(callee);
              if (calleeIt == summaries.end())
                continue;
              const FunctionMemorySummary &calleeSummary = calleeIt->second;

              if (mayRead) {
                for (unsigned argIdx : calleeSummary.readArgs) {
                  if (argIdx >= call->arg_size() ||
                      !callArgMayReadMemory(call, argIdx))
                    continue;
                  const Value *arg = call->getArgOperand(argIdx);
                  if (!arg->getType()->isPointerTy())
                    continue;
                  const auto region = getCanonicalRegionForPointer(arg);
                  const uint32_t memRegId = region.first;
                  const SVFGNodeBS &pts = region.second;
                  if (memRegId != 0)
                    addRegion(readRegs, memRegId, pts);
                }
                mergeScopedRegions(readRegs, calleeSummary.readGlobals, &F);
              }

              if (mayWrite) {
                for (unsigned argIdx : calleeSummary.writeArgs) {
                  if (argIdx >= call->arg_size() ||
                      !callArgMayModifyMemory(call, argIdx))
                    continue;
                  const Value *arg = call->getArgOperand(argIdx);
                  if (!arg->getType()->isPointerTy())
                    continue;
                  const auto region = getCanonicalRegionForPointer(arg);
                  const uint32_t memRegId = region.first;
                  const SVFGNodeBS &pts = region.second;
                  if (memRegId != 0)
                    addRegion(writeRegs, memRegId, pts);
                }
                mergeScopedRegions(writeRegs, calleeSummary.writeGlobals, &F);
              }
            }
          }
        }

        auto extIt = externalAllocations.find(call);
        if (extIt != externalAllocations.end()) {
          for (const auto &effect : extIt->second) {
            const auto region = getCanonicalRegionForPointer(effect.destination);
            if (region.first != 0)
              addRegion(writeRegs, region.first, region.second);
          }
        }

        // Preserve the true read-only set for ModRef queries before adding
        // may-write regions to ActualIn for weak-update ordering.
        if (svfg) {
          SVFGNodeBS readOnly;
          for (const auto &entry : readRegs)
            readOnly.unite(entry.second);
          SVFGNodeBS writeOnly;
          for (const auto &entry : writeRegs)
            writeOnly.unite(entry.second);
          svfg->setCallReadOnlyObjects(call, readOnly);
          svfg->setCallWriteObjects(call, writeOnly);
        }

        // A may-write region is also an input to the callee: weak updates and
        // untouched objects must see the reaching memory version. Model the
        // SVF ActualIn/FormalIn side for MOD regions even when the callee does
        // not explicitly read the old value, while ActualOut remains limited
        // to the may-write set.
        mergeRegions(readRegs, writeRegs);
        if (!readRegs.empty())
          callReadRegions.emplace(call, std::move(readRegs));
        if (!writeRegs.empty())
          callWriteRegions.emplace(call, std::move(writeRegs));
      }
    }
  }

  for (const Function &F : *M) {
    if (F.isDeclaration())
      continue;
    DominatorTree *lazyDominance = nullptr;

    // Canonical MemorySSA surface:
    //   - Load/store statements carry the direct memory use/def metadata.
    //   - ActualIn/FormalOut are memory uses.
    //   - FormalIn/ActualOut/IntraMSSAPhi are versioned memory defs.
    for (const BasicBlock &bb : F) {
      for (const Instruction &inst : bb) {
        if (const LoadInst *load = dyn_cast<LoadInst>(&inst)) {
          if (config.pointerOnly && !load->getType()->isPointerTy())
            continue;
          const Value *ptr = load->getPointerOperand();
          if (!isAddressTakenPointer(ptr))
            continue;
          auto loadIt = loadToLoadNode.find(load);
          if (loadIt == loadToLoadNode.end())
            continue;
          auto *loadNode =
              dyn_cast<LoadSVFGNode>(svfg->getNode(loadIt->second));
          if (!loadNode)
            continue;
          const auto region = getCanonicalRegionForPointer(ptr);
          const uint32_t memRegId = region.first;
          const SVFGNodeBS &pts = region.second;
          if (memRegId != 0) {
            loadNode->setMemoryUse(memRegId, 0, pts);
            if (isa<GetElementPtrInst>(ptr) && !pts.empty()) {
              svfg->setObjectsForValue(ptr, pts);
              canonicalRegionCache.erase(ptr);
            }
          }
        }

        if (const StoreInst *store = dyn_cast<StoreInst>(&inst)) {
          if (config.pointerOnly &&
              !store->getValueOperand()->getType()->isPointerTy())
            continue;
          const Value *ptr = store->getPointerOperand();
          if (!isAddressTakenPointer(ptr))
            continue;
          auto storeIt = storeToStoreNode.find(store);
          if (storeIt == storeToStoreNode.end())
            continue;
          auto *storeNode =
              dyn_cast<StoreSVFGNode>(svfg->getNode(storeIt->second));
          if (!storeNode)
            continue;
          const auto region = getCanonicalRegionForPointer(ptr);
          const uint32_t memRegId = region.first;
          const SVFGNodeBS &pts = region.second;
          if (memRegId == 0)
            continue;
          if (isa<GetElementPtrInst>(ptr) && !pts.empty()) {
            svfg->setObjectsForValue(ptr, pts);
            canonicalRegionCache.erase(ptr);
          }
          const uint32_t version = nextVersion(&F, memRegId);
          storeNode->setMemoryDef(memRegId, version, pts);
          svfg->setMSSADef(memRegId, storeNode, version);
        }

        if (const CallBase *call = dyn_cast<CallBase>(&inst)) {
          auto readRegsIt = callReadRegions.find(call);
          auto writeRegsIt = callWriteRegions.find(call);
          if (readRegsIt == callReadRegions.end() &&
              writeRegsIt == callWriteRegions.end())
            continue;

          // Find ICFG node
          const ICFGNode *icfgNode = findICFGNodeForBlock(icfg, &bb);

          auto &muVec = callToMuNodes[call];
          auto &chiVec = callToChiNodes[call];
          auto extIt = externalAllocations.find(call);
          const bool hasExtAllocs =
              extIt != externalAllocations.end() && !extIt->second.empty();
          if (readRegsIt != callReadRegions.end()) {
            muVec.reserve(readRegsIt->second.size());
            for (const auto &entry : readRegsIt->second) {
              const uint32_t memRegId = entry.first;
              const SVFGNodeBS pts = getPtsForMemReg(memRegId);
              const uint32_t actualInId = nextNode();
              auto *actualIn = new ActualInSVFGNode(actualInId, icfgNode, call,
                                                    memRegId, pts);
              svfg->addNode(actualIn);
              svfg->addActualIn(call, actualIn);
              muVec.push_back(actualInId);
            }
          }
          if (writeRegsIt != callWriteRegions.end()) {
            chiVec.reserve(writeRegsIt->second.size());
            for (const auto &entry : writeRegsIt->second) {
              const uint32_t memRegId = entry.first;
              const SVFGNodeBS pts = getPtsForMemReg(memRegId);
              const uint32_t actualOutId = nextNode();
              const uint32_t actualOutVersion = nextVersion(&F, memRegId);
              auto *actualOut = new ActualOutSVFGNode(
                  actualOutId, findReturnSiteICFGNode(icfg, call), call,
                  memRegId, pts, actualOutVersion);
              if (hasExtAllocs) {
                for (const auto &effect : extIt->second)
                  actualOut->addAllocation(effect);
              }
              svfg->addNode(actualOut);
              svfg->addActualOut(call, actualOut);
              chiVec.push_back(actualOutId);
              svfg->setMSSADef(memRegId, actualOut, actualOutVersion);
            }
          }

          if (hasExtAllocs) {
            for (uint32_t chiId : chiVec) {
              SVFGNode *output = svfg->getNode(chiId);
              for (uint32_t muId : muVec) {
                SVFGNode *input = svfg->getNode(muId);
                const auto guard = intersectPointsToSets(
                    input->getDefSVFVars(), output->getDefSVFVars(), unknownObjId);
                if (!guard.empty())
                  svfg->addEdge(input, output, SVFGEdgeK::IntraIndirect, call,
                                guard);
              }
              for (const auto &effect : extIt->second)
                if (SVFGNode *pointer = svfg->getValueNode(effect.destination))
                  svfg->addEdge(pointer, output, SVFGEdgeK::IntraCopy, call);
            }
          }

          // Memory-transfer intrinsics have no callee body whose FormalIn/
          // FormalOut edges could order their source MU before destination
          // CHI. Add explicit sparse dependencies so the fspta transfer for
          // memcpy/memmove can consume every ActualIn state and re-run when a
          // source fact changes.
          if (const auto *intrinsic = dyn_cast<IntrinsicInst>(call)) {
            if (intrinsic->getIntrinsicID() == Intrinsic::memcpy ||
                intrinsic->getIntrinsicID() == Intrinsic::memmove) {
              for (uint32_t muId : muVec) {
                SVFGNode *muNode = svfg->getNode(muId);
                SVFGNodeBS muGuard = muNode && muNode->getPointsTo() ? *muNode->getPointsTo() : SVFGNodeBS{};
                if (muGuard.empty())
                  muGuard.insert(getOrCreateUnknownObjId());
                for (uint32_t chiId : chiVec)
                  svfg->addEdge(muNode, svfg->getNode(chiId),
                                SVFGEdgeK::IntraIndirect, call, muGuard);
              }

              auto underlyingBase = [](const Value *value) {
                const Value *current = value;
                std::unordered_set<const Value *> visited;
                while (current && visited.insert(current).second) {
                  current = current->stripPointerCasts();
                  if (const auto *gep = dyn_cast<GEPOperator>(current)) {
                    current = gep->getPointerOperand();
                    continue;
                  }
                  break;
                }
                return current;
              };
              const Value *destinationBase =
                  underlyingBase(intrinsic->getArgOperand(0));
              const Value *sourceBase =
                  underlyingBase(intrinsic->getArgOperand(1));
              const auto sourceRegion =
                  getCanonicalRegionForPointer(intrinsic->getArgOperand(1));
              std::unordered_set<uint32_t> sourceObjectBases;
              for (uint32_t object : sourceRegion.second) {
                const SVFG::ObjectInfo *info = svfg->getObjectInfo(object);
                sourceObjectBases.insert(
                    info && info->baseObjId != 0 ? info->baseObjId : object);
              }
              if (!lazyDominance)
                lazyDominance = getDominance(&F);
              for (const auto &[store, storeNodeId] : storeToStoreNode) {
                if (store->getFunction() != &F)
                  continue;
                const bool sameSourceBase =
                    underlyingBase(store->getPointerOperand()) == sourceBase;
                bool sameSourceObject = false;
                if (const auto *storeNode = dyn_cast_or_null<StoreSVFGNode>(
                        svfg->getNode(storeNodeId))) {
                  for (uint32_t object : storeNode->getMemoryPointsTo()) {
                    const SVFG::ObjectInfo *info = svfg->getObjectInfo(object);
                    const uint32_t base =
                        info && info->baseObjId != 0 ? info->baseObjId : object;
                    sameSourceObject |= sourceObjectBases.count(base) != 0;
                  }
                }
                if ((!sameSourceBase && !sameSourceObject) ||
                    !lazyDominance->dominates(store, intrinsic))
                  continue;
                SVFGNode *storeNode = svfg->getNode(storeNodeId);
                auto *st = dyn_cast_or_null<StoreSVFGNode>(storeNode);
                SVFGNodeBS stGuard = st ? st->getMemoryPointsTo() : SVFGNodeBS{};
                if (stGuard.empty())
                  stGuard.insert(getOrCreateUnknownObjId());
                for (uint32_t chiId : chiVec)
                  svfg->addEdge(storeNode,
                                svfg->getNode(chiId), SVFGEdgeK::IntraIndirect, call, stGuard);
              }
              for (const auto &[load, loadNodeId] : loadToLoadNode) {
                if (load->getFunction() != &F)
                  continue;
                if (underlyingBase(load->getPointerOperand()) !=
                    destinationBase)
                  continue;
                const auto loadRegion =
                    getCanonicalRegionForPointer(load->getPointerOperand());
                SVFGNodeBS guard = loadRegion.second;
                if (guard.empty())
                  guard.insert(getOrCreateUnknownObjId());
                for (uint32_t chiId : chiVec)
                  svfg->addEdge(svfg->getNode(chiId), svfg->getNode(loadNodeId),
                                SVFGEdgeK::IntraIndirect, nullptr, guard);
              }
            }
          }

          if (readRegsIt == callReadRegions.end())
            callToMuNodes.erase(call);
          if (writeRegsIt == callWriteRegions.end())
            callToChiNodes.erase(call);
        }
      }
    }
  }

  for (const Function &F : *M) {
    if (F.isDeclaration())
      continue;

    auto summaryIt = summaries.find(&F);
    if (summaryIt == summaries.end())
      continue;
    const FunctionMemorySummary &summary = summaryIt->second;
    const ICFGNode *entryICFGNode =
        findICFGNodeForBlock(icfg, &F.getEntryBlock());

    std::unordered_map<uint32_t, SVFGNodeBS> formalInRegs;
    std::unordered_map<uint32_t, SVFGNodeBS> formalOutRegs;

    // Compute upwards-exposed usedRegs in F to prune dead FormalIn nodes
    std::unordered_set<uint32_t> usedRegs;
    for (const BasicBlock &bb : F) {
      std::unordered_set<uint32_t> varKills;
      auto recordUse = [&](uint32_t reg) {
        if (reg != 0 && varKills.count(reg) == 0)
          usedRegs.insert(reg);
      };
      auto recordDef = [&](uint32_t reg) {
        if (reg != 0)
          varKills.insert(reg);
      };
      for (const Instruction &inst : bb) {
        if (const auto *load = dyn_cast<LoadInst>(&inst)) {
          if (config.pointerOnly && !load->getType()->isPointerTy())
            continue;
          if (isAddressTakenPointer(load->getPointerOperand())) {
            const auto region =
                getCanonicalRegionForPointer(load->getPointerOperand());
            if (region.first != 0)
              recordUse(region.first);
          }
          continue;
        }
        if (const auto *store = dyn_cast<StoreInst>(&inst)) {
          if (config.pointerOnly &&
              !store->getValueOperand()->getType()->isPointerTy())
            continue;
          if (isAddressTakenPointer(store->getPointerOperand())) {
            const auto region =
                getCanonicalRegionForPointer(store->getPointerOperand());
            if (region.first != 0) {
              recordUse(region.first);
              recordDef(region.first);
            }
          }
          continue;
        }
        if (const auto *call = dyn_cast<CallBase>(&inst)) {
          auto muIt = callToMuNodes.find(call);
          if (muIt != callToMuNodes.end()) {
            for (uint32_t muId : muIt->second) {
              if (auto *actualIn =
                      dyn_cast<ActualInSVFGNode>(svfg->getNode(muId)))
                recordUse(actualIn->getMemReg());
            }
          }
          auto chiIt = callToChiNodes.find(call);
          if (chiIt != callToChiNodes.end()) {
            for (uint32_t chiId : chiIt->second) {
              if (auto *actualOut =
                      dyn_cast<ActualOutSVFGNode>(svfg->getNode(chiId))) {
                recordUse(actualOut->getMemReg());
                recordDef(actualOut->getMemReg());
              }
            }
          }
          continue;
        }
      }
    }

    auto addFormalArgRegions = [&](unsigned argIdx, MemRegPtsMap &dst) {
      if (argIdx >= F.arg_size())
        return;
      const Argument *arg = F.getArg(argIdx);
      if (!arg || !arg->getType()->isPointerTy())
        return;

      const auto region = getCanonicalRegionForPointer(arg);
      const uint32_t memRegId = region.first;
      const SVFGNodeBS &pts = region.second;
      if (memRegId != 0)
        addRegion(dst, memRegId, pts);
    };

    for (const auto &entry : summary.readGlobals) {
      if (usedRegs.count(entry.first))
        addRegion(formalInRegs, entry.first, entry.second);
    }
    for (const auto &entry : summary.writeGlobals) {
      if (usedRegs.count(entry.first))
        addRegion(formalInRegs, entry.first, entry.second);
      addRegion(formalOutRegs, entry.first, entry.second);
    }

    for (unsigned argIdx : summary.readArgs) {
      if (argIdx < F.arg_size()) {
        const Argument *arg = F.getArg(argIdx);
        if (arg && arg->getType()->isPointerTy()) {
          const auto region = getCanonicalRegionForPointer(arg);
          if (region.first != 0 && usedRegs.count(region.first))
            addRegion(formalInRegs, region.first, region.second);
        }
      }
    }
    for (unsigned argIdx : summary.writeArgs) {
      if (argIdx < F.arg_size()) {
        const Argument *arg = F.getArg(argIdx);
        if (arg && arg->getType()->isPointerTy()) {
          const auto region = getCanonicalRegionForPointer(arg);
          if (region.first != 0) {
            if (usedRegs.count(region.first))
              addRegion(formalInRegs, region.first, region.second);
            addRegion(formalOutRegs, region.first, region.second);
          }
        }
      }
    }

    auto entryRegIt = funcEntryChiMemRegs.find(&F);
    if (entryRegIt != funcEntryChiMemRegs.end()) {
      for (uint32_t memReg : entryRegIt->second) {
        if (formalInRegs.find(memReg) == formalInRegs.end())
          formalInRegs.emplace(memReg, getPtsForMemReg(memReg));
      }
    }

    for (const auto &entry : formalInRegs) {
      const uint32_t formalInId = nextNode();
      const uint32_t formalInVersion = nextVersion(&F, entry.first);
      auto *formalIn =
          new FormalInSVFGNode(formalInId, entryICFGNode, &F, entry.first,
                               getPtsForMemReg(entry.first), formalInVersion);
      svfg->addNode(formalIn);
      svfg->addFormalIn(&F, formalIn);
      funcEntryChi[&F].push_back(formalInId);
      svfg->setMSSADef(entry.first, formalIn, formalInVersion);
    }

    for (const auto &entry : formalOutRegs) {
      const uint32_t formalOutId = nextNode();
      auto *formalOut =
          new FormalOutSVFGNode(formalOutId, findFunctionExitICFGNode(icfg, &F),
                                &F, entry.first, getPtsForMemReg(entry.first));
      svfg->addNode(formalOut);
      svfg->addFormalOut(&F, formalOut);
    }
  }
}

void SVFGBuilder::buildMemoryPHINodes() {
  if (!config.buildMSSA)
    return;

  const Module *M = getModuleFromICFG(icfg);
  if (!M)
    return;

  auto getPtsForMemReg = [&](uint32_t memReg) -> SVFGNodeBS {
    if (memReg == 0)
      return {};
    auto ptsIt = memRegToPts.find(memReg);
    if (ptsIt != memRegToPts.end())
      return ptsIt->second;
    auto objIt = memRegToObjId.find(memReg);
    if (objIt != memRegToObjId.end())
      return SVFGNodeBS{objIt->second};
    return SVFGNodeBS{getOrCreateUnknownObjId()};
  };

  auto getDefInfoRef = [&](SVFGNode *node, uint32_t &memReg, uint32_t &version,
                           const SVFGNodeBS *&pts) -> bool {
    if (!node)
      return false;
    if (auto *store = dyn_cast<StoreSVFGNode>(node)) {
      memReg = store->getMemoryDefReg();
      version = store->getMemoryDefVersion();
      pts = &store->getMemoryPointsTo();
      return memReg != 0;
    }
    if (auto *mem = dyn_cast<MSSASVFGNode>(node)) {
      if (!isMemDefSVFGNode(mem->getNodeKind()) &&
          mem->getNodeKind() != SVFGK::MIntraPhi) {
        return false;
      }
      memReg = mem->getMemReg();
      version = mem->getSSAVersion();
      pts = mem->getPointsTo();
      return memReg != 0 && pts != nullptr;
    }
    return false;
  };

  for (const Function &F : *M) {
    if (F.isDeclaration())
      continue;

    uint32_t numBBs = 0;
    llvm::DenseMap<const BasicBlock *, uint32_t> bbToIdx;
    std::vector<const BasicBlock *> bbList;
    for (const BasicBlock &bb : F) {
      bbToIdx.try_emplace(&bb, numBBs++);
      bbList.push_back(&bb);
    }
    if (numBBs == 0)
      continue;

    std::vector<std::vector<uint32_t>> predsIdx(numBBs), succsIdx(numBBs);
    std::vector<uint8_t> isRetBB(numBBs, 0);
    for (uint32_t b = 0; b < numBBs; ++b) {
      const BasicBlock *bb = bbList[b];
      if (isa<ReturnInst>(bb->getTerminator()))
        isRetBB[b] = 1;
      for (const BasicBlock *pred : predecessors(bb)) {
        auto it = bbToIdx.find(pred);
        if (it != bbToIdx.end())
          predsIdx[b].push_back(it->second);
      }
      for (const BasicBlock *succ : successors(bb)) {
        auto it = bbToIdx.find(succ);
        if (it != bbToIdx.end())
          succsIdx[b].push_back(it->second);
      }
    }

    llvm::DenseMap<uint32_t, SVFGNode *> formalInByReg;
    for (uint32_t formalInId : funcEntryChi[&F]) {
      if (auto *formalIn =
              dyn_cast<FormalInSVFGNode>(svfg->getNode(formalInId))) {
        formalInByReg[formalIn->getMemReg()] = formalIn;
      }
    }

    llvm::DenseMap<uint32_t, uint32_t> regToIdx;
    std::vector<uint32_t> idxToReg;
    std::vector<llvm::BitVector> liveIn;
    std::vector<llvm::BitVector> kills;
    std::vector<std::vector<uint32_t>> reg2BBIdx;
    std::vector<uint32_t> varKillStamp;
    std::vector<llvm::DenseMap<uint32_t, SVFGNode *>> localDefsByIdx(numBBs);
    llvm::BitVector usedRegBits;

    auto getRegIdx = [&](uint32_t reg) -> uint32_t {
      auto it = regToIdx.find(reg);
      if (it != regToIdx.end())
        return it->second;
      const uint32_t rIdx = static_cast<uint32_t>(idxToReg.size());
      regToIdx.try_emplace(reg, rIdx);
      idxToReg.push_back(reg);
      liveIn.emplace_back(numBBs);
      kills.emplace_back(numBBs);
      reg2BBIdx.emplace_back();
      varKillStamp.push_back(0);
      usedRegBits.resize(rIdx + 1);
      return rIdx;
    };

    for (uint32_t b = 0; b < numBBs; ++b) {
      const BasicBlock &bb = *bbList[b];
      const uint32_t curStamp = b + 1;
      auto &blockDefs = localDefsByIdx[b];
      auto recordUse = [&](uint32_t reg) {
        if (reg == 0)
          return;
        const uint32_t rIdx = getRegIdx(reg);
        if (varKillStamp[rIdx] != curStamp) {
          usedRegBits.set(rIdx);
          liveIn[rIdx].set(b);
        }
      };
      auto recordDef = [&](uint32_t reg) {
        if (reg == 0)
          return;
        const uint32_t rIdx = getRegIdx(reg);
        varKillStamp[rIdx] = curStamp;
        if (!kills[rIdx].test(b)) {
          kills[rIdx].set(b);
          reg2BBIdx[rIdx].push_back(b);
        }
      };

      for (const Instruction &inst : bb) {
        if (const auto *load = dyn_cast<LoadInst>(&inst)) {
          if (config.pointerOnly && !load->getType()->isPointerTy())
            continue;
          if (!config.pointerOnly && !load->getType()->isPointerTy()) {
            const Value *ptr = load->getPointerOperand();
            const SVFGNodeBS objects = getObjectIdsForValue(ptr);
            recordUse(objects.empty()
                          ? getOrCreateMemReg(ptr)
                          : getOrCreateMemRegForPointsTo(objects, &F));
          }
          auto it = loadToLoadNode.find(load);
          if (it != loadToLoadNode.end()) {
            if (auto *loadNode =
                    dyn_cast<LoadSVFGNode>(svfg->getNode(it->second))) {
              if (loadNode->getMemoryUseReg() != 0)
                recordUse(loadNode->getMemoryUseReg());
            }
          }
          continue;
        }
        if (const auto *store = dyn_cast<StoreInst>(&inst)) {
          if (config.pointerOnly &&
              !store->getValueOperand()->getType()->isPointerTy())
            continue;
          auto it = storeToStoreNode.find(store);
          if (it != storeToStoreNode.end()) {
            if (auto *storeNode =
                    dyn_cast<StoreSVFGNode>(svfg->getNode(it->second))) {
              const uint32_t defReg = storeNode->getMemoryDefReg();
              if (defReg != 0) {
                blockDefs[defReg] = storeNode;
                recordUse(defReg);
                recordDef(defReg);
              }
            }
          }
          continue;
        }
        if (const auto *call = dyn_cast<CallBase>(&inst)) {
          for (SVFGNode *actualIn : svfg->getActualIns(call)) {
            if (auto *ai = dyn_cast<ActualInSVFGNode>(actualIn))
              recordUse(ai->getMemReg());
          }
          for (SVFGNode *actualOut : svfg->getActualOuts(call)) {
            if (auto *ao = dyn_cast<ActualOutSVFGNode>(actualOut)) {
              const uint32_t defReg = ao->getMemReg();
              if (defReg != 0)
                blockDefs[defReg] = ao;
              recordUse(defReg);
              recordDef(defReg);
            }
          }
          continue;
        }
      }
    }

    // Return mus are real uses even when there is no local load.
    const auto &formalOuts = svfg->getFormalOuts(&F);
    if (!formalOuts.empty()) {
      for (uint32_t b = 0; b < numBBs; ++b) {
        if (!isRetBB[b])
          continue;
        for (SVFGNode *node : formalOuts) {
          const auto *out = dyn_cast<FormalOutSVFGNode>(node);
          if (!out || out->getMemReg() == 0)
            continue;
          const uint32_t rIdx = getRegIdx(out->getMemReg());
          if (!kills[rIdx].test(b)) {
            usedRegBits.set(rIdx);
            liveIn[rIdx].set(b);
          }
        }
      }
    }

    // Propagate upward-exposed uses backwards, stopping at definitions.
    std::vector<uint32_t> work;
    for (int rIdx : usedRegBits.set_bits()) {
      work.clear();
      llvm::BitVector &live = liveIn[rIdx];
      const llvm::BitVector &kill = kills[rIdx];
      for (int b : live.set_bits())
        work.push_back(static_cast<uint32_t>(b));
      while (!work.empty()) {
        const uint32_t b = work.back();
        work.pop_back();
        for (uint32_t pred : predsIdx[b]) {
          if (!kill.test(pred) && !live.test(pred)) {
            live.set(pred);
            work.push_back(pred);
          }
        }
      }
    }

    bool anyCandidateDefs = false;
    for (int rIdx : usedRegBits.set_bits()) {
      if (!reg2BBIdx[rIdx].empty()) {
        anyCandidateDefs = true;
        break;
      }
    }
    if (!anyCandidateDefs)
      continue;

    DominatorTree dominance(const_cast<Function &>(F));
    DominanceFrontier DF;
    DF.analyze(dominance);

    std::vector<uint32_t> phiStamp(numBBs, 0);
    std::vector<uint32_t> phiRegIndices;
    std::vector<std::pair<uint32_t, IntraMSSAPhiSVFGNode *>> placedPhis;

    for (int rIdxInt : usedRegBits.set_bits()) {
      const uint32_t rIdx = static_cast<uint32_t>(rIdxInt);
      if (reg2BBIdx[rIdx].empty())
        continue;
      const uint32_t mr = idxToReg[rIdx];
      const llvm::BitVector &live = liveIn[rIdx];
      const uint32_t curStamp = rIdx + 1;
      bool placedForReg = false;

      std::vector<uint32_t> bbs = reg2BBIdx[rIdx];
      while (!bbs.empty()) {
        const uint32_t b = bbs.back();
        bbs.pop_back();

        auto dfIt = DF.find(const_cast<BasicBlock *>(bbList[b]));
        if (dfIt == DF.end())
          continue;

        for (const BasicBlock *pbb : dfIt->second) {
          auto pIdxIt = bbToIdx.find(pbb);
          if (pIdxIt == bbToIdx.end())
            continue;
          const uint32_t pIdx = pIdxIt->second;
          if (!live.test(pIdx) || predsIdx[pIdx].size() < 2)
            continue;
          if (phiStamp[pIdx] != curStamp) {
            phiStamp[pIdx] = curStamp;
            const uint32_t phiNodeId = createMemoryPHI(mr, pbb);
            auto *phiNode =
                dyn_cast<IntraMSSAPhiSVFGNode>(svfg->getNode(phiNodeId));
            if (phiNode && phiNode->getDefSVFVars().empty()) {
              if (auto *phiPts =
                      const_cast<SVFGNodeBS *>(phiNode->getPointsTo())) {
                *phiPts = getPtsForMemReg(mr);
              }
            }
            if (phiNode)
              placedPhis.emplace_back(pIdx, phiNode);
            placedForReg = true;
            bbs.push_back(pIdx);
          }
        }
      }
      if (placedForReg)
        phiRegIndices.push_back(rIdx);
    }

    if (phiRegIndices.empty())
      continue;

    // Build reverse-postorder basic block ordering once per function.
    std::vector<uint32_t> rpoBlocks;
    rpoBlocks.reserve(numBBs);
    llvm::ReversePostOrderTraversal<const Function *> RPOT(&F);
    for (const BasicBlock *bb : RPOT) {
      auto it = bbToIdx.find(bb);
      if (it != bbToIdx.end())
        rpoBlocks.push_back(it->second);
    }
    const uint32_t entryIdx = bbToIdx[&F.getEntryBlock()];

    using NodeVec = llvm::SmallVector<SVFGNode *, 2>;
    std::vector<NodeVec> outDefs(numBBs);
    std::vector<SVFGNode *> fixedExitDef(numBBs, nullptr);
    llvm::BitVector inQueue(numBBs);
    std::deque<uint32_t> q;

    const uint32_t unknownId = getOrCreateUnknownObjId();
    for (uint32_t rIdx : phiRegIndices) {
      const uint32_t memReg = idxToReg[rIdx];
      SVFGNode *entryDef = formalInByReg.lookup(memReg);

      std::fill(fixedExitDef.begin(), fixedExitDef.end(), nullptr);
      for (uint32_t b = 0; b < numBBs; ++b) {
        outDefs[b].clear();
        auto locIt = localDefsByIdx[b].find(memReg);
        if (locIt != localDefsByIdx[b].end() && locIt->second)
          fixedExitDef[b] = locIt->second;
      }

      std::vector<std::pair<uint32_t, IntraMSSAPhiSVFGNode *>> regPhis;
      for (const auto &phiPair : placedPhis) {
        if (phiPair.second->getMemReg() == memReg) {
          regPhis.push_back(phiPair);
          if (!fixedExitDef[phiPair.first])
            fixedExitDef[phiPair.first] = phiPair.second;
        }
      }

      // Per-memReg reaching-defs fixed point over RPO blocks.
      inQueue.reset();
      q.clear();
      for (uint32_t b : rpoBlocks) {
        q.push_back(b);
        inQueue.set(b);
      }
      NodeVec current;
      while (!q.empty()) {
        const uint32_t b = q.front();
        q.pop_front();
        inQueue.reset(b);

        current.clear();
        if (SVFGNode *fixed = fixedExitDef[b]) {
          current.push_back(fixed);
        } else if (b == entryIdx) {
          if (entryDef)
            current.push_back(entryDef);
        } else {
          for (uint32_t pred : predsIdx[b]) {
            for (SVFGNode *def : outDefs[pred]) {
              if (std::find(current.begin(), current.end(), def) ==
                  current.end())
                current.push_back(def);
            }
          }
          std::sort(current.begin(), current.end());
        }

        if (current != outDefs[b]) {
          outDefs[b] = current;
          for (uint32_t succ : succsIdx[b]) {
            if (!inQueue.test(succ)) {
              inQueue.set(succ);
              q.push_back(succ);
            }
          }
        }
      }

      for (const auto &[phiBBIdx, phi] : regPhis) {
        uint32_t position = 0;
        for (uint32_t predIdx : predsIdx[phiBBIdx]) {
          const NodeVec &predOut = outDefs[predIdx];
          if (predOut.empty()) {
            if (entryDef) {
              uint32_t defReg = 0, version = 0;
              const SVFGNodeBS *objects = nullptr;
              if (getDefInfoRef(entryDef, defReg, version, objects)) {
                const SVFGNodeBS &phiVars = phi->getDefSVFVars();
                SVFGNodeBS guard =
                    intersectPointsToSets(*objects, phiVars, unknownId);
                if (guard.empty())
                  guard = phiVars;
                if (guard.empty())
                  guard = *objects;
                if (guard.empty())
                  guard.insertBit(unknownId);
                svfg->addEdge(entryDef, phi, SVFGEdgeK::IntraIndirect, nullptr,
                              guard);
                phi->setOpVer(position, defReg, version);
              }
            }
          } else {
            for (SVFGNode *definition : predOut) {
              uint32_t defReg = 0, version = 0;
              const SVFGNodeBS *objects = nullptr;
              if (!getDefInfoRef(definition, defReg, version, objects))
                continue;
              const SVFGNodeBS &phiVars = phi->getDefSVFVars();
              SVFGNodeBS guard =
                  intersectPointsToSets(*objects, phiVars, unknownId);
              if (guard.empty())
                guard = phiVars;
              if (guard.empty())
                guard = *objects;
              if (guard.empty())
                guard.insertBit(unknownId);
              svfg->addEdge(definition, phi, SVFGEdgeK::IntraIndirect, nullptr,
                            guard);
              phi->setOpVer(position, defReg, version);
            }
          }
          ++position;
        }
      }
    }
  }
}

void SVFGBuilder::buildInterproceduralMemoryPHINodes() {
  // DISABLED – this function used to insert InterMSSAPhiSVFGNode nodes
  // between FormalIn and FormalOut (and between ActualIn and ActualOut),
  // which is INCORRECT:
  //
  //   FormalIn → [InterPhi] → FormalOut
  //
  // FormalIn represents the memory state AT ENTRY; FormalOut represents the
  // state AT EXIT after all stores in the body.  Inserting a synthetic
  // inter-procedural PHI between them would bypass all intra-procedural
  // StoreChi/PHI nodes and create direct def-use edges that skip the actual
  // program flow, producing spurious value-flow paths.
  //
  // The correct inter-procedural memory flow is already established by:
  //   • buildCallEdges:   ActualIn  → FormalIn  (CallAIn edge)
  //   • buildReturnEdges: FormalOut → ActualOut (RetAOut edge)
  //   • connectMemorySSAEdges: stores/loads connected inside each function
  //
  // If you need to model a callee that passes memory through unchanged, that
  // is correctly handled by having no StoreChi in the callee body, which
  // means the reaching-def chain continues from FormalIn through FormalOut
  // without any additional node.  No synthetic PHI is needed.
  return;
}

void SVFGBuilder::connectMemorySSAEdges() {
  if (!config.buildMSSA)
    return;

  const Module *M = getModuleFromICFG(icfg);
  if (!M)
    return;

  auto getLoadStmtNode = [&](const llvm::LoadInst *li) -> SVFGNode * {
    if (!li)
      return nullptr;
    auto it = loadToLoadNode.find(li);
    return (it != loadToLoadNode.end()) ? svfg->getNode(it->second) : nullptr;
  };

  auto getStoreStmtNode = [&](const llvm::StoreInst *si) -> SVFGNode * {
    if (!si)
      return nullptr;
    auto it = storeToStoreNode.find(si);
    return (it != storeToStoreNode.end()) ? svfg->getNode(it->second) : nullptr;
  };

  auto getDefInfoRef = [&](SVFGNode *node, uint32_t &memReg, uint32_t &version,
                           const SVFGNodeBS *&pts) -> bool {
    if (!node)
      return false;
    if (auto *store = dyn_cast<StoreSVFGNode>(node)) {
      memReg = store->getMemoryDefReg();
      version = store->getMemoryDefVersion();
      pts = &store->getMemoryPointsTo();
      return memReg != 0;
    }
    if (auto *mem = dyn_cast<MSSASVFGNode>(node)) {
      if (!isMemDefSVFGNode(mem->getNodeKind()) &&
          mem->getNodeKind() != SVFGK::MIntraPhi)
        return false;
      memReg = mem->getMemReg();
      version = mem->getSSAVersion();
      pts = mem->getPointsTo();
      return memReg != 0 && pts != nullptr;
    }
    return false;
  };

  const uint32_t unknownId = getOrCreateUnknownObjId();
  auto buildGuard = [&](const SVFGNodeBS &lhs, const SVFGNodeBS &rhs) {
    SVFGNodeBS pts = intersectPointsToSets(lhs, rhs, unknownId);
    if (!pts.empty())
      return pts;
    if (!rhs.empty())
      return rhs;
    if (!lhs.empty())
      return lhs;
    return SVFGNodeBS{unknownId};
  };

  for (const Function &F : *M) {
    if (F.isDeclaration())
      continue;

    uint32_t numBBs = 0;
    llvm::DenseMap<const BasicBlock *, uint32_t> bbToIdx;
    std::vector<const BasicBlock *> bbList;
    for (const BasicBlock &bb : F) {
      bbToIdx.try_emplace(&bb, numBBs++);
      bbList.push_back(&bb);
    }
    if (numBBs == 0)
      continue;

    llvm::DenseMap<uint32_t, SVFGNode *> entryChiMap;
    for (uint32_t formalInId : funcEntryChi[&F]) {
      SVFGNode *formalInNode = svfg->getNode(formalInId);
      if (auto *formalIn = dyn_cast<FormalInSVFGNode>(formalInNode))
        entryChiMap[formalIn->getMemReg()] = formalInNode;
    }

    std::vector<std::vector<uint32_t>> predsIdx(numBBs), succsIdx(numBBs);
    std::vector<uint32_t> returnBlockIndices;
    std::vector<const llvm::DenseMap<uint32_t, SVFGNode *> *> bbPhiMaps(
        numBBs, nullptr);
    std::deque<llvm::DenseMap<uint32_t, SVFGNode *>> ownedPhiMaps;
    // Map global bbToMemPhi once per block without inserting empty maps.
    for (uint32_t b = 0; b < numBBs; ++b) {
      const BasicBlock *bb = bbList[b];
      if (isa<ReturnInst>(bb->getTerminator()))
        returnBlockIndices.push_back(b);
      for (const BasicBlock *pred : predecessors(bb)) {
        auto it = bbToIdx.find(pred);
        if (it != bbToIdx.end())
          predsIdx[b].push_back(it->second);
      }
      for (const BasicBlock *succ : successors(bb)) {
        auto it = bbToIdx.find(succ);
        if (it != bbToIdx.end())
          succsIdx[b].push_back(it->second);
      }
      auto phiIt = bbToMemPhi.find(bb);
      if (phiIt != bbToMemPhi.end() && !phiIt->second.empty()) {
        ownedPhiMaps.emplace_back();
        auto &m = ownedPhiMaps.back();
        for (const auto &kv : phiIt->second)
          m.try_emplace(kv.first, svfg->getNode(kv.second));
        bbPhiMaps[b] = &m;
      }
    }

    std::vector<llvm::DenseMap<uint32_t, SVFGNode *>> lastDefAtBlock(numBBs);
    const uint32_t entryIdx = bbToIdx[&F.getEntryBlock()];
    for (auto &pair : entryChiMap)
      lastDefAtBlock[entryIdx][pair.first] = pair.second;

    std::deque<uint32_t> worklist;
    llvm::BitVector inQueue(numBBs);
    llvm::ReversePostOrderTraversal<const Function *> RPOT(&F);
    for (const BasicBlock *bb : RPOT) {
      auto it = bbToIdx.find(bb);
      if (it != bbToIdx.end()) {
        worklist.push_back(it->second);
        inQueue.set(it->second);
      }
    }

    llvm::DenseMap<uint32_t, SVFGNode *> lastDef;
    llvm::SmallVector<std::pair<uint32_t, SVFGNode *>, 8> callIns;
    llvm::SmallVector<std::pair<uint32_t, SVFGNode *>, 8> callOuts;

    while (!worklist.empty()) {
      const uint32_t b = worklist.front();
      worklist.pop_front();
      inQueue.reset(b);

      const BasicBlock *bb = bbList[b];
      const auto *phiMap = bbPhiMaps[b];
      lastDef.clear();
      if (b == entryIdx) {
        for (auto &pair : entryChiMap)
          lastDef[pair.first] = pair.second;
      } else {
        for (uint32_t pred : predsIdx[b]) {
          for (const auto &pair : lastDefAtBlock[pred]) {
            const uint32_t memReg = pair.first;
            SVFGNode *def = pair.second;
            if (phiMap) {
              auto phiIt = phiMap->find(memReg);
              if (phiIt != phiMap->end()) {
                lastDef[memReg] = phiIt->second;
                continue;
              }
            }
            auto existing = lastDef.find(memReg);
            if (existing == lastDef.end() ||
                def->getId() < existing->second->getId())
              lastDef[memReg] = def;
          }
        }
      }

      for (const Instruction &inst : *bb) {
        if (const LoadInst *load = dyn_cast<LoadInst>(&inst)) {
          if (config.pointerOnly && !load->getType()->isPointerTy())
            continue;
          auto *loadNode =
              dyn_cast_or_null<LoadSVFGNode>(getLoadStmtNode(load));
          if (!loadNode || loadNode->getMemoryUseReg() == 0)
            continue;
          const uint32_t memReg = loadNode->getMemoryUseReg();
          SVFGNode *reachingDef = nullptr;
          auto defIt = lastDef.find(memReg);
          if (defIt != lastDef.end() && defIt->second) {
            reachingDef = defIt->second;
          } else if (phiMap) {
            auto phiIt = phiMap->find(memReg);
            if (phiIt != phiMap->end())
              reachingDef = phiIt->second;
          }
          if (!reachingDef) {
            auto entryIt = entryChiMap.find(memReg);
            if (entryIt != entryChiMap.end())
              reachingDef = entryIt->second;
          }

          if (!reachingDef)
            continue;
          uint32_t defReg = 0;
          uint32_t defVersion = 0;
          const SVFGNodeBS *defPts = nullptr;
          if (!getDefInfoRef(reachingDef, defReg, defVersion, defPts))
            continue;
          loadNode->setMemoryUse(memReg, defVersion,
                                 loadNode->getMemoryPointsTo());
          svfg->addEdge(reachingDef, loadNode, SVFGEdgeK::IntraIndirect,
                        nullptr,
                        buildGuard(*defPts, loadNode->getMemoryPointsTo()));
        } else if (const StoreInst *store = dyn_cast<StoreInst>(&inst)) {
          if (config.pointerOnly &&
              !store->getValueOperand()->getType()->isPointerTy())
            continue;
          auto *storeNode = dyn_cast<StoreSVFGNode>(getStoreStmtNode(store));
          if (!storeNode || storeNode->getMemoryDefReg() == 0)
            continue;
          const uint32_t memReg = storeNode->getMemoryDefReg();
          auto prevIt = lastDef.find(memReg);
          if (prevIt != lastDef.end() && prevIt->second &&
              prevIt->second != storeNode) {
            uint32_t prevReg = 0;
            uint32_t prevVersion = 0;
            const SVFGNodeBS *prevPts = nullptr;
            if (getDefInfoRef(prevIt->second, prevReg, prevVersion, prevPts)) {
              svfg->addEdge(
                  prevIt->second, storeNode, SVFGEdgeK::IntraIndirect, nullptr,
                  buildGuard(*prevPts, storeNode->getMemoryPointsTo()));
            }
          }
          lastDef[memReg] = storeNode;
        } else if (const auto *call = dyn_cast<CallBase>(&inst)) {
          auto muIt = callToMuNodes.find(call);
          auto chiIt = callToChiNodes.find(call);
          if (muIt == callToMuNodes.end() && chiIt == callToChiNodes.end())
            continue;

          callIns.clear();
          callOuts.clear();
          if (muIt != callToMuNodes.end()) {
            for (uint32_t muId : muIt->second) {
              SVFGNode *muNode = svfg->getNode(muId);
              if (auto *actualIn = dyn_cast<ActualInSVFGNode>(muNode))
                callIns.emplace_back(actualIn->getMemReg(), muNode);
            }
            std::sort(callIns.begin(), callIns.end(),
                      [](const auto &a, const auto &b) {
                        return a.first < b.first;
                      });
          }
          if (chiIt != callToChiNodes.end()) {
            for (uint32_t chiId : chiIt->second) {
              SVFGNode *chiNode = svfg->getNode(chiId);
              if (auto *actualOut = dyn_cast<ActualOutSVFGNode>(chiNode))
                callOuts.emplace_back(actualOut->getMemReg(), chiNode);
            }
            std::sort(callOuts.begin(), callOuts.end(),
                      [](const auto &a, const auto &b) {
                        return a.first < b.first;
                      });
          }

          size_t i = 0, j = 0;
          while (i < callIns.size() || j < callOuts.size()) {
            uint32_t memReg = 0;
            SVFGNode *actualInNode = nullptr;
            SVFGNode *actualOutNode = nullptr;
            if (j == callOuts.size() ||
                (i < callIns.size() && callIns[i].first < callOuts[j].first)) {
              memReg = callIns[i].first;
              actualInNode = callIns[i].second;
              ++i;
            } else if (i == callIns.size() ||
                       callOuts[j].first < callIns[i].first) {
              memReg = callOuts[j].first;
              actualOutNode = callOuts[j].second;
              ++j;
            } else {
              memReg = callIns[i].first;
              actualInNode = callIns[i].second;
              actualOutNode = callOuts[j].second;
              ++i;
              ++j;
            }

            if (actualInNode) {
              auto defIt = lastDef.find(memReg);
              SVFGNode *reachingDef =
                  (defIt != lastDef.end()) ? defIt->second : nullptr;
              if (reachingDef) {
                auto *actualIn = static_cast<ActualInSVFGNode *>(actualInNode);
                uint32_t defReg = 0;
                uint32_t defVersion = 0;
                const SVFGNodeBS *defPts = nullptr;
                if (getDefInfoRef(reachingDef, defReg, defVersion, defPts)) {
                  actualIn->setSSAVersion(defVersion);
                  svfg->addEdge(
                      reachingDef, actualInNode, SVFGEdgeK::IntraIndirect,
                      nullptr, buildGuard(*defPts, actualIn->getDefSVFVars()));
                }
              }
            }
            if (actualOutNode)
              lastDef[memReg] = actualOutNode;
          }
        }
      }

      auto &prevOut = lastDefAtBlock[b];
      const bool changed = (prevOut.size() != lastDef.size()) || prevOut != lastDef;
      if (changed) {
        prevOut = lastDef;
        for (uint32_t succ : succsIdx[b]) {
          if (!inQueue.test(succ)) {
            inQueue.set(succ);
            worklist.push_back(succ);
          }
        }
      }
    }

    for (auto *formalOut : svfg->getFormalOuts(&F)) {
      if (auto *formalOutMem = dyn_cast<FormalOutSVFGNode>(formalOut)) {
        const uint32_t memReg = formalOutMem->getMemReg();
        llvm::SmallVector<SVFGNode *, 4> exitDefs;
        for (uint32_t retIdx : returnBlockIndices) {
          auto memDefIt = lastDefAtBlock[retIdx].find(memReg);
          if (memDefIt != lastDefAtBlock[retIdx].end() && memDefIt->second) {
            if (std::find(exitDefs.begin(), exitDefs.end(),
                          memDefIt->second) == exitDefs.end())
              exitDefs.push_back(memDefIt->second);
          }
        }
        std::sort(exitDefs.begin(), exitDefs.end());

        if (exitDefs.empty()) {
          auto memEntryIt = entryChiMap.find(memReg);
          if (memEntryIt != entryChiMap.end())
            exitDefs.push_back(memEntryIt->second);
        }

        if (exitDefs.empty())
          continue;

        SVFGNode *formalOutDef = nullptr;
        if (exitDefs.size() == 1) {
          formalOutDef = exitDefs.front();
        } else {
          const uint32_t exitPhiId = nextNode();
          const uint32_t exitPhiVersion = nextVersion(&F, memReg);
          auto *exitPhi = new IntraMSSAPhiSVFGNode(
              exitPhiId, findFunctionExitICFGNode(icfg, &F), memReg,
              exitPhiVersion, formalOutMem->getDefSVFVars());
          svfg->addNode(exitPhi);
          svfg->setMSSADef(memReg, exitPhi, exitPhiVersion);
          uint32_t predIdx = 0;
          for (SVFGNode *exitDef : exitDefs) {
            uint32_t defReg = 0;
            uint32_t defVersion = 0;
            const SVFGNodeBS *defPts = nullptr;
            if (!getDefInfoRef(exitDef, defReg, defVersion, defPts))
              continue;
            exitPhi->setOpVer(predIdx++, defReg, defVersion);
            svfg->addEdge(exitDef, exitPhi, SVFGEdgeK::IntraIndirect, nullptr,
                          buildGuard(*defPts, exitPhi->getDefSVFVars()));
          }
          formalOutDef = exitPhi;
        }

        uint32_t defReg = 0;
        uint32_t defVersion = 0;
        const SVFGNodeBS *defPts = nullptr;
        if (!getDefInfoRef(formalOutDef, defReg, defVersion, defPts))
          continue;
        formalOutMem->setSSAVersion(defVersion);
        svfg->addEdge(formalOutDef, formalOutMem, SVFGEdgeK::IntraIndirect,
                      nullptr,
                      buildGuard(*defPts, formalOutMem->getDefSVFVars()));
      }
    }
  }
}

void SVFGBuilder::buildInterproceduralEdges() {
  struct CalleeFormalIndex {
    llvm::DenseMap<unsigned, std::vector<FormalParmSVFGNode *>> parmByIdx;
    std::vector<VarArgSVFGNode *> varArgs;
    std::vector<FormalInSVFGNode *> allFormalIns;
    llvm::DenseMap<uint32_t, std::vector<uint32_t>> formalInByReg;
    llvm::DenseMap<uint32_t, std::vector<uint32_t>> formalInByObj;
    std::vector<uint32_t> formalInWildcards;
    std::vector<FormalOutSVFGNode *> allFormalOuts;
    llvm::DenseMap<uint32_t, std::vector<uint32_t>> formalOutByReg;
    llvm::DenseMap<uint32_t, std::vector<uint32_t>> formalOutByObj;
    std::vector<uint32_t> formalOutWildcards;
    SVFGNodeBS formalOutModified;
    bool formalOutHasUnknown = false;
    std::vector<FormalRetSVFGNode *> formalRets;
  };
  llvm::DenseMap<const Function *, CalleeFormalIndex> calleeIndexCache;
  auto getCalleeIndex = [&](const Function *callee) -> const CalleeFormalIndex & {
    auto it = calleeIndexCache.find(callee);
    if (it != calleeIndexCache.end())
      return it->second;
    CalleeFormalIndex idx;
    for (SVFGNode *formal : svfg->getFormalParms(callee)) {
      if (auto *fp = dyn_cast<FormalParmSVFGNode>(formal))
        idx.parmByIdx[fp->getParamIndex()].push_back(fp);
      else if (auto *va = dyn_cast<VarArgSVFGNode>(formal))
        idx.varArgs.push_back(va);
    }
    for (SVFGNode *formal : svfg->getFormalIns(callee)) {
      auto *fi = dyn_cast<FormalInSVFGNode>(formal);
      if (!fi)
        continue;
      const uint32_t pos = static_cast<uint32_t>(idx.allFormalIns.size());
      idx.allFormalIns.push_back(fi);
      if (fi->getMemReg() != 0)
        idx.formalInByReg[fi->getMemReg()].push_back(pos);
      const SVFGNodeBS *ptsPtr = fi->getPointsTo();
      static const SVFGNodeBS kEmptyPts;
      const SVFGNodeBS &pts = ptsPtr ? *ptsPtr : kEmptyPts;
      if ((pts.empty() && !config.usePointerAnalysis) ||
          (unknownObjId != 0 && pts.count(unknownObjId) != 0)) {
        idx.formalInWildcards.push_back(pos);
      } else {
        for (uint32_t obj : pts)
          idx.formalInByObj[obj].push_back(pos);
      }
    }
    for (SVFGNode *formal : svfg->getFormalOuts(callee)) {
      auto *fo = dyn_cast<FormalOutSVFGNode>(formal);
      if (!fo)
        continue;
      const uint32_t pos = static_cast<uint32_t>(idx.allFormalOuts.size());
      idx.allFormalOuts.push_back(fo);
      if (fo->getMemReg() != 0)
        idx.formalOutByReg[fo->getMemReg()].push_back(pos);
      const SVFGNodeBS *ptsPtr = fo->getPointsTo();
      static const SVFGNodeBS kEmptyPts;
      const SVFGNodeBS &pts = ptsPtr ? *ptsPtr : kEmptyPts;
      if ((pts.empty() && !config.usePointerAnalysis) ||
          (unknownObjId != 0 && pts.count(unknownObjId) != 0)) {
        idx.formalOutWildcards.push_back(pos);
      } else {
        for (uint32_t obj : pts)
          idx.formalOutByObj[obj].push_back(pos);
      }
      if (!pts.empty()) {
        idx.formalOutModified.unite(pts);
        if (svfg->isUnknownObject(*pts.begin()) ||
            (unknownObjId != 0 && pts.count(unknownObjId) != 0))
          idx.formalOutHasUnknown = true;
      }
    }
    if (!idx.formalOutHasUnknown) {
      for (uint32_t object : idx.formalOutModified) {
        if (svfg->isUnknownObject(object)) {
          idx.formalOutHasUnknown = true;
          break;
        }
      }
    }
    for (SVFGNode *formal : svfg->getFormalRets(callee)) {
      if (auto *fr = dyn_cast<FormalRetSVFGNode>(formal))
        idx.formalRets.push_back(fr);
    }
    return calleeIndexCache.try_emplace(callee, std::move(idx)).first->second;
  };

  std::vector<uint32_t> candStamp;
  uint32_t stampEpoch = 0;
  std::vector<uint32_t> candidates;
  ICFG *mutableICFG = const_cast<ICFG *>(icfg);
  llvm::DenseMap<const Function *, std::vector<const Function *>>
      directCalleeVecs;

  for (auto &pair : *icfg) {
    auto *blockNode = dyn_cast<IntraBlockNode>(pair.second);
    if (!blockNode || !blockNode->getBasicBlock())
      continue;

    for (const Instruction &inst : *blockNode->getBasicBlock()) {
      const auto *call = dyn_cast<CallBase>(&inst);
      if (!call)
        continue;

      static const std::vector<const Function *> kEmptyCallees;
      const Function *directCallee = call->getCalledFunction();
      const std::vector<const Function *> *calleesPtr = &kEmptyCallees;
      if (directCallee) {
        if (!directCallee->isDeclaration()) {
          auto it = directCalleeVecs.find(directCallee);
          if (it == directCalleeVecs.end())
            it = directCalleeVecs
                     .try_emplace(directCallee,
                                  std::vector<const Function *>{directCallee})
                     .first;
          calleesPtr = &it->second;
        }
      } else if (config.usePointerAnalysis && ptaSolverWrapper &&
                 ptaSolverWrapper->solver && config.resolveIndirectCalls) {
        calleesPtr = &getFilteredIndirectCallTargets(call);
      }

      const std::vector<const Function *> &callees = *calleesPtr;
      if (callees.empty())
        continue;

      ICFGNode *returnSiteNode =
          mutableICFG ? mutableICFG->getRetICFGNode(call) : nullptr;
      for (const Function *callee : callees)
        ensureICFGInterEdges(mutableICFG, blockNode, returnSiteNode, call,
                             callee);

      const auto &actualParms = svfg->getActualParms(call);
      const auto &actualIns = svfg->getActualIns(call);
      const auto &actualRets = svfg->getActualRets(call);
      const auto &actualOuts = svfg->getActualOuts(call);
      const bool hasAnyCallNodes = !actualParms.empty() || !actualIns.empty() ||
                                   !actualRets.empty() || !actualOuts.empty();
      if (hasAnyCallNodes) {
        for (const Function *callee : callees) {
          svfg->markConnectedCallee(call, callee);
          recordRefinedCallEdge(call, callee);
        }
      }

      for (const Function *callee : callees) {
        const CalleeFormalIndex &idx = getCalleeIndex(callee);
        const bool isDirectEdge = (directCallee && directCallee == callee &&
                                   !directCallee->isDeclaration());

        if (!actualParms.empty()) {
          const SVFGEdgeK parmKind =
              isDirectEdge ? SVFGEdgeK::CallDir : SVFGEdgeK::CallInd;
          for (SVFGNode *actualNode : actualParms) {
            auto *actualParm = dyn_cast<ActualParmSVFGNode>(actualNode);
            if (!actualParm)
              continue;
            const unsigned actualIdx = actualParm->getParamIndex();
            const bool isVarArgExtra =
                callee->isVarArg() && actualIdx >= callee->arg_size();
            if (isVarArgExtra) {
              for (VarArgSVFGNode *varArgNode : idx.varArgs) {
                if (SVFGEdge *e =
                        svfg->addEdge(actualParm, varArgNode, parmKind, call)) {
                  if (!isDirectEdge)
                    vfEdgesAtIndCallSite.insert(e);
                }
              }
            } else {
              auto fIt = idx.parmByIdx.find(actualIdx);
              if (fIt != idx.parmByIdx.end()) {
                for (FormalParmSVFGNode *formalParm : fIt->second) {
                  if (SVFGEdge *e = svfg->addEdge(actualParm, formalParm,
                                                  parmKind, call)) {
                    if (!isDirectEdge)
                      vfEdgesAtIndCallSite.insert(e);
                  }
                }
              }
            }
          }
        }

        if (!actualIns.empty() && !idx.allFormalIns.empty()) {
          if (candStamp.size() < idx.allFormalIns.size())
            candStamp.resize(idx.allFormalIns.size(), 0);
          for (SVFGNode *actualNode : actualIns) {
            auto *actualIn = dyn_cast<ActualInSVFGNode>(actualNode);
            if (!actualIn)
              continue;
            static const SVFGNodeBS kEmptyPts;
            const SVFGNodeBS *aPtsPtr = actualIn->getPointsTo();
            const SVFGNodeBS &aPts = aPtsPtr ? *aPtsPtr : kEmptyPts;
            const bool scanAll =
                (aPts.empty() && !config.usePointerAnalysis) ||
                (unknownObjId != 0 && aPts.count(unknownObjId) != 0);
            auto emitCallAIn = [&](FormalInSVFGNode *formalIn) {
              const SVFGNodeBS *fPtsPtr = formalIn->getPointsTo();
              const SVFGNodeBS &fPts = fPtsPtr ? *fPtsPtr : kEmptyPts;
              SVFGNodeBS edgePts =
                  intersectPointsToSets(aPts, fPts, unknownObjId);
              if (edgePts.empty() && actualIn->getMemReg() != 0 &&
                  actualIn->getMemReg() == formalIn->getMemReg()) {
                edgePts = aPts.empty() ? fPts : aPts;
              }
              if (edgePts.empty())
                return;
              if (SVFGEdge *e = svfg->addEdge(
                      actualIn, formalIn, SVFGEdgeK::CallAIn, call, edgePts)) {
                if (!directCallee)
                  vfEdgesAtIndCallSite.insert(e);
              }
            };
            if (scanAll) {
              for (FormalInSVFGNode *formalIn : idx.allFormalIns) {
                if (mayAliasMemoryNodes(actualIn, formalIn))
                  emitCallAIn(formalIn);
              }
            } else {
              ++stampEpoch;
              if (stampEpoch == 0) {
                std::fill(candStamp.begin(), candStamp.end(), 0);
                stampEpoch = 1;
              }
              candidates.clear();
              auto pushCand = [&](uint32_t pos) {
                if (candStamp[pos] != stampEpoch) {
                  candStamp[pos] = stampEpoch;
                  candidates.push_back(pos);
                }
              };
              if (actualIn->getMemReg() != 0) {
                auto rIt = idx.formalInByReg.find(actualIn->getMemReg());
                if (rIt != idx.formalInByReg.end())
                  for (uint32_t pos : rIt->second)
                    pushCand(pos);
              }
              for (uint32_t pos : idx.formalInWildcards)
                pushCand(pos);
              for (uint32_t obj : aPts) {
                auto oIt = idx.formalInByObj.find(obj);
                if (oIt != idx.formalInByObj.end())
                  for (uint32_t pos : oIt->second)
                    pushCand(pos);
              }
              for (uint32_t pos : candidates)
                emitCallAIn(idx.allFormalIns[pos]);
            }
          }
        }

        if (!actualRets.empty() && !idx.formalRets.empty()) {
          const SVFGEdgeK retKind =
              isDirectEdge ? SVFGEdgeK::RetDir : SVFGEdgeK::RetInd;
          for (SVFGNode *actualNode : actualRets) {
            auto *actualRet = dyn_cast<ActualRetSVFGNode>(actualNode);
            if (!actualRet)
              continue;
            for (FormalRetSVFGNode *formalRet : idx.formalRets) {
              if (SVFGEdge *e =
                      svfg->addEdge(formalRet, actualRet, retKind, call)) {
                if (!isDirectEdge)
                  vfEdgesAtIndCallSite.insert(e);
              }
            }
          }
        }

        if (!actualOuts.empty() && !idx.allFormalOuts.empty()) {
          if (candStamp.size() < idx.allFormalOuts.size())
            candStamp.resize(idx.allFormalOuts.size(), 0);
          for (SVFGNode *actualNode : actualOuts) {
            auto *actualOut = dyn_cast<ActualOutSVFGNode>(actualNode);
            if (!actualOut)
              continue;
            static const SVFGNodeBS kEmptyPts;
            const SVFGNodeBS *aPtsPtr = actualOut->getPointsTo();
            const SVFGNodeBS &aPts = aPtsPtr ? *aPtsPtr : kEmptyPts;
            const bool scanAll =
                (aPts.empty() && !config.usePointerAnalysis) ||
                (unknownObjId != 0 && aPts.count(unknownObjId) != 0);
            auto emitRetAOut = [&](FormalOutSVFGNode *formalOut) {
              const SVFGNodeBS *fPtsPtr = formalOut->getPointsTo();
              const SVFGNodeBS &fPts = fPtsPtr ? *fPtsPtr : kEmptyPts;
              SVFGNodeBS edgePts =
                  intersectPointsToSets(fPts, aPts, unknownObjId);
              if (edgePts.empty() && formalOut->getMemReg() != 0 &&
                  formalOut->getMemReg() == actualOut->getMemReg()) {
                edgePts = fPts.empty() ? aPts : fPts;
              }
              if (edgePts.empty())
                return;
              if (SVFGEdge *e = svfg->addEdge(
                      formalOut, actualOut, SVFGEdgeK::RetAOut, call, edgePts)) {
                if (!directCallee)
                  vfEdgesAtIndCallSite.insert(e);
              }
            };
            if (scanAll) {
              for (FormalOutSVFGNode *formalOut : idx.allFormalOuts) {
                if (mayAliasMemoryNodes(formalOut, actualOut))
                  emitRetAOut(formalOut);
              }
            } else {
              ++stampEpoch;
              if (stampEpoch == 0) {
                std::fill(candStamp.begin(), candStamp.end(), 0);
                stampEpoch = 1;
              }
              candidates.clear();
              auto pushCand = [&](uint32_t pos) {
                if (candStamp[pos] != stampEpoch) {
                  candStamp[pos] = stampEpoch;
                  candidates.push_back(pos);
                }
              };
              if (actualOut->getMemReg() != 0) {
                auto rIt = idx.formalOutByReg.find(actualOut->getMemReg());
                if (rIt != idx.formalOutByReg.end())
                  for (uint32_t pos : rIt->second)
                    pushCand(pos);
              }
              for (uint32_t pos : idx.formalOutWildcards)
                pushCand(pos);
              for (uint32_t obj : aPts) {
                auto oIt = idx.formalOutByObj.find(obj);
                if (oIt != idx.formalOutByObj.end())
                  for (uint32_t pos : oIt->second)
                    pushCand(pos);
              }
              for (uint32_t pos : candidates)
                emitRetAOut(idx.allFormalOuts[pos]);
            }
          }
        }

        if (!directCallee && !actualOuts.empty() && !actualIns.empty() &&
            !idx.formalOutHasUnknown) {
          connectUnmodifiedCallMemoryImpl(svfg.get(), call, actualIns,
                                          actualOuts, idx.formalOutModified,
                                          unknownObjId, nullptr);
        }
      }
    }
  }
}

void SVFGBuilder::buildCallEdges() {}
void SVFGBuilder::buildReturnEdges() {}

void SVFGBuilder::connectUnmodifiedCallMemory(SVFG *graph, const CallBase *call,
                                              const Function *callee,
                                              std::vector<SVFGEdge *> &edges) {
  if (!graph || !call || !callee || callee->isDeclaration())
    return;
  // Direct calls have exactly one target whose write summary determined the
  // ActualOut set; bypassing memory across a direct call is never sound.
  if (call->getCalledFunction())
    return;

  const auto &actualOuts = graph->getActualOuts(call);
  const auto &actualIns = graph->getActualIns(call);
  if (actualOuts.empty() || actualIns.empty())
    return;

  SVFGNodeBS modified;
  for (const SVFGNode *formal : graph->getFormalOuts(callee)) {
    if (const SVFGNodeBS *pts = formal->getPointsTo())
      modified.unite(*pts);
  }
  for (uint32_t object : modified)
    if (graph->isUnknownObject(object))
      return;
  connectUnmodifiedCallMemoryImpl(graph, call, actualIns, actualOuts, modified,
                                  unknownObjId, &edges);
}

bool SVFGBuilder::connectCallSiteToCalleeOnTheFly(
    SVFG *g, const CallBase *cs, const Function *callee,
    std::vector<SVFGEdge *> &newEdges) {
  if (!g || !cs || !callee)
    return false;
  if (callee->isDeclaration()) {
    if (!g->markConnectedCallee(cs, callee))
      return false;
    connectExternalReturn(g, cs, callee, newEdges);
    // Activating an indirect external summary must wake its memory defs,
    // even when the external function has no pointer return.
    if (SVFGNode *pointer = g->getValueNode(cs->getCalledOperand()))
      for (SVFGNode *output : g->getActualOuts(cs))
        if (auto *actualOut = dyn_cast<ActualOutSVFGNode>(output))
          for (const auto &effect : actualOut->getAllocations())
            if (effect.callee == callee)
              if (SVFGEdge *edge = g->addEdge(pointer, output,
                                              SVFGEdgeK::IntraCopy, cs))
                newEdges.push_back(edge);
    return true;
  }

  ensureICFGInterEdges(icfg, cs, callee);

  // De-duplicate refinements per (callsite, callee).
  if (!g->markConnectedCallee(cs, callee))
    return false;
  recordRefinedCallEdge(cs, callee);

  const Function *directCallee = cs->getCalledFunction();
  const bool isDirectEdge = (directCallee && directCallee == callee &&
                             !directCallee->isDeclaration());

  bool created = false;

  // ActualParm -> FormalParm (top-level pointers)
  for (SVFGNode *actualNode : g->getActualParms(cs)) {
    auto *actualParm = dyn_cast<ActualParmSVFGNode>(actualNode);
    if (!actualParm)
      continue;

    const unsigned actualIdx = actualParm->getParamIndex();
    const bool isVarArgExtra =
        callee->isVarArg() && actualIdx >= callee->arg_size();

    if (isVarArgExtra) {
      // Connect extra arguments (beyond declared params) to VarArgSVFGNode
      for (SVFGNode *formalNode : g->getFormalParms(callee)) {
        auto *varArgNode = dyn_cast<VarArgSVFGNode>(formalNode);
        if (!varArgNode)
          continue;
        if (SVFGEdge *e = g->addEdge(
                actualParm, varArgNode,
                isDirectEdge ? SVFGEdgeK::CallDir : SVFGEdgeK::CallInd, cs)) {
          newEdges.push_back(e);
          created = true;
          if (!isDirectEdge)
            vfEdgesAtIndCallSite.insert(e);
        }
      }
    } else {
      // Normal parameter matching
      for (SVFGNode *formalNode : g->getFormalParms(callee)) {
        auto *formalParm = dyn_cast<FormalParmSVFGNode>(formalNode);
        if (!formalParm)
          continue;
        if (formalParm->getParamIndex() != actualIdx)
          continue;
        // Emit only CallDir/CallInd – ParamCall is a duplicate (see
        // buildCallEdges).
        if (SVFGEdge *e = g->addEdge(
                actualParm, formalParm,
                isDirectEdge ? SVFGEdgeK::CallDir : SVFGEdgeK::CallInd, cs)) {
          newEdges.push_back(e);
          created = true;
          if (!isDirectEdge)
            vfEdgesAtIndCallSite.insert(e);
        }
      }
    }
  }

  // ActualIn -> FormalIn (memory)
  for (SVFGNode *actualNode : g->getActualIns(cs)) {
    auto *actualIn = dyn_cast<ActualInSVFGNode>(actualNode);
    if (!actualIn)
      continue;
    for (SVFGNode *formalNode : g->getFormalIns(callee)) {
      auto *formalIn = dyn_cast<FormalInSVFGNode>(formalNode);
      if (!formalIn)
        continue;
      if (!mayAliasMemoryNodes(actualIn, formalIn))
        continue;
      SVFGNodeBS edgePts = intersectPointsToSets(
          actualIn->getDefSVFVars(), formalIn->getDefSVFVars(), unknownObjId);
      if (edgePts.empty() && actualIn->getMemReg() != 0 &&
          actualIn->getMemReg() == formalIn->getMemReg()) {
        edgePts = actualIn->getDefSVFVars().empty()
                      ? formalIn->getDefSVFVars()
                      : actualIn->getDefSVFVars();
      }
      if (edgePts.empty())
        continue;
      if (SVFGEdge *e =
              g->addEdge(actualIn, formalIn, SVFGEdgeK::CallAIn, cs, edgePts)) {
        newEdges.push_back(e);
        created = true;
        if (!isDirectEdge)
          vfEdgesAtIndCallSite.insert(e);
      }
    }
  }

  // FormalRet -> ActualRet (return values)
  for (SVFGNode *actualNode : g->getActualRets(cs)) {
    auto *actualRet = dyn_cast<ActualRetSVFGNode>(actualNode);
    if (!actualRet)
      continue;
    for (SVFGNode *formalNode : g->getFormalRets(callee)) {
      auto *formalRet = dyn_cast<FormalRetSVFGNode>(formalNode);
      if (!formalRet)
        continue;
      // Emit only RetDir/RetInd – ParamRet is a duplicate (see
      // buildReturnEdges).
      if (SVFGEdge *e = g->addEdge(
              formalRet, actualRet,
              isDirectEdge ? SVFGEdgeK::RetDir : SVFGEdgeK::RetInd, cs)) {
        newEdges.push_back(e);
        created = true;
        if (!isDirectEdge)
          vfEdgesAtIndCallSite.insert(e);
      }
    }
  }

  // FormalOut -> ActualOut (memory)
  for (SVFGNode *actualNode : g->getActualOuts(cs)) {
    auto *actualOut = dyn_cast<ActualOutSVFGNode>(actualNode);
    if (!actualOut)
      continue;
    for (SVFGNode *formalNode : g->getFormalOuts(callee)) {
      auto *formalOut = dyn_cast<FormalOutSVFGNode>(formalNode);
      if (!formalOut)
        continue;
      if (!mayAliasMemoryNodes(formalOut, actualOut))
        continue;
      SVFGNodeBS edgePts = intersectPointsToSets(
          formalOut->getDefSVFVars(), actualOut->getDefSVFVars(), unknownObjId);
      if (edgePts.empty() && formalOut->getMemReg() != 0 &&
          formalOut->getMemReg() == actualOut->getMemReg()) {
        edgePts = formalOut->getDefSVFVars().empty()
                      ? actualOut->getDefSVFVars()
                      : formalOut->getDefSVFVars();
      }
      if (edgePts.empty())
        continue;
      if (SVFGEdge *e = g->addEdge(formalOut, actualOut, SVFGEdgeK::RetAOut, cs,
                                   edgePts)) {
        newEdges.push_back(e);
        created = true;
        if (!isDirectEdge)
          vfEdgesAtIndCallSite.insert(e);
      }
    }
  }

  const std::size_t previousSize = newEdges.size();
  connectUnmodifiedCallMemory(g, cs, callee, newEdges);
  return created || newEdges.size() != previousSize;
}

void SVFGBuilder::connectFromGlobalToProgEntry() {
  if (!svfg)
    return;
  ICFG *mutableICFG = const_cast<ICFG *>(icfg);
  const ICFGNode *globalInitNode =
      mutableICFG ? mutableICFG->getGlobalInitICFGNode() : nullptr;
  if (!globalInitNode)
    return;
  std::vector<const Function *> entryFuncs = getRootFunctionsFromICFG();
  if (entryFuncs.empty())
    return;
  if (globalEntryRegions.empty())
    return;

  if (const Function *progEntry = getProgramEntryFunction(icfg)) {
    const auto &formalIns = svfg->getFormalIns(progEntry);
    if (!formalIns.empty() && !svfg->getGlobalStoreNodes().empty()) {
      bool hasInitializerStore = false;
      for (SVFGNode *storeNode : svfg->getGlobalStoreNodes()) {
        auto *store = dyn_cast<StoreSVFGNode>(storeNode);
        // The global-store index also tracks ordinary program stores for
        // checker clients. Only synthetic global-initialization stores may
        // feed program entry; a store inside main must not flow backwards
        // into its entry and into an unrelated branch.
        if (!store || store->getICFGNode() != globalInitNode)
          continue;
        hasInitializerStore = true;
        SVFGNodeBS storePts = store->getMemoryPointsTo();
        if (storePts.empty())
          storePts.insert(getOrCreateUnknownObjId());
        for (SVFGNode *formalInNode : formalIns) {
          auto *formalIn = dyn_cast_or_null<FormalInSVFGNode>(formalInNode);
          if (!formalIn)
            continue;
          SVFGNodeBS intersectPts = intersectPointsToSets(
              storePts, formalIn->getDefSVFVars(), getOrCreateUnknownObjId());
          if (!intersectPts.empty()) {
            svfg->addEdge(storeNode, formalInNode, SVFGEdgeK::IntraIndirect,
                          nullptr, intersectPts);
          }
        }
      }
      if (hasInitializerStore)
        return;
    }
  }

  std::unordered_map<uint32_t, SVFGNode *> memRegToEntryChi;
  for (const auto &entry : globalEntryRegions) {
    const uint32_t memReg = entry.first;
    SVFGNodeBS pts = entry.second;
    if (pts.empty())
      pts.insert(getOrCreateUnknownObjId());
    const uint32_t entryChiId = nextNode();
    auto *entryChi =
        new EntryChiSVFGNode(entryChiId, globalInitNode, nullptr, memReg, pts);
    svfg->addNode(entryChi);
    memRegToEntryChi[memReg] = entryChi;
  }

  for (const Function *entryFunc : entryFuncs) {
    auto entryChiIt = funcEntryChi.find(entryFunc);
    if (entryChiIt == funcEntryChi.end() || entryChiIt->second.empty())
      continue;

    for (uint32_t formalInId : entryChiIt->second) {
      SVFGNode *formalInNode = svfg->getNode(formalInId);
      auto *formalIn = dyn_cast_or_null<FormalInSVFGNode>(formalInNode);
      if (!formalIn)
        continue;
      auto globalIt = memRegToEntryChi.find(formalIn->getMemReg());
      if (globalIt == memRegToEntryChi.end())
        continue;

      SVFGNode *entryChiNode = globalIt->second;
      SVFGNodeBS entryPts = formalIn->getDefSVFVars();
      if (entryPts.empty())
        entryPts.insert(getOrCreateUnknownObjId());
      SVFGNodeBS intersectPts = intersectPointsToSets(
          entryChiNode->getDefSVFVars(), entryPts, getOrCreateUnknownObjId());
      if (!intersectPts.empty()) {
        svfg->addEdge(entryChiNode, formalInNode, SVFGEdgeK::IntraIndirect,
                      nullptr, intersectPts);
      }
    }
  }
}
