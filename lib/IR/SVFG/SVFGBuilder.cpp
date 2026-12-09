//===- SVFGBuilder.cpp -- SVFG Builder Implementation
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

#include "IR/SVFG/SVFGBuilder.h"

#include "Alias/InclusionBased/AserPTA/PointerAnalysis/Context/NoCtx.h"
#include "Alias/InclusionBased/AserPTA/PointerAnalysis/Graph/ConstraintGraph/CGObjNode.h"
#include "Alias/InclusionBased/AserPTA/PointerAnalysis/Models/LanguageModel/DefaultLangModel/DefaultLangModel.h"
#include "Alias/InclusionBased/AserPTA/PointerAnalysis/Models/MemoryModel/FieldSensitive/FSMemModel.h"
#include "Alias/InclusionBased/AserPTA/PointerAnalysis/Solver/DeepPropagation.h"
#include "IR/ICFG/ICFG.h"
#include "IR/SVFG/NormalizedGep.h"
#include "IR/SVFG/SVFG.h"
#include "IR/SVFG/SVFGEdge.h"
#include "IR/SVFG/SVFGNode.h"

#include <algorithm>
#include <limits>
#include <map>
#include <optional>
#include <queue>
#include <set>

#include <llvm/ADT/ScopeExit.h>
#include <llvm/ADT/Statistic.h>
#include <llvm/Analysis/CaptureTracking.h>
#include <llvm/Analysis/MemoryBuiltins.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Operator.h>

// Define DEBUG_TYPE after including AserPTA headers to avoid redefinition
// warning
#ifdef DEBUG_TYPE
#undef DEBUG_TYPE
#endif
#define DEBUG_TYPE "SVFGBuilder"
#include "Alias/InclusionBased/AserPTA/PointerAnalysis/Solver/PartialUpdateSolver.h"
#include "Alias/InclusionBased/AserPTA/PointerAnalysis/Solver/SolverBase.h"
#include "Alias/InclusionBased/AserPTA/PointerAnalysis/Solver/WavePropagation.h"

#include <llvm/IR/IntrinsicInst.h>

#undef DEBUG_TYPE

using namespace lotus::analysis;
using namespace llvm;
using namespace aser;

// Type aliases for AserPTA solver configurations
template <typename ctx> using FSModel = DefaultLangModel<ctx, FSMemModel<ctx>>;

using CIWaveSolver = WavePropagation<FSModel<NoCtx>>;
using CIDeepSolver = DeepPropagation<FSModel<NoCtx>>;
using CIBasicSolver = PartialUpdateSolver<FSModel<NoCtx>>;

// Type alias for Object type
using FSObjectTy = FSObject<NoCtx>;
using ObjNodeTy = CGObjNode<FSMemModel<NoCtx>>;
using LangModelTy = FSModel<NoCtx>;
using LMT = LangModelTrait<LangModelTy>;

namespace {

static bool svfgDebugEnabled() {
  static const bool enabled = (::getenv("LOTUS_SVFG_DEBUG") != nullptr);
  return enabled;
}

static bool isSingletonObjectValue(const Value *val) {
  if (!val)
    return false;
  if (isa<Function, GlobalValue>(val))
    return true;
  if (const auto *inst = dyn_cast<Instruction>(val)) {
    if (isa<AllocaInst>(inst) || isAllocationFn(inst, nullptr)) {
      const Function *F = inst->getFunction();
      return F && F->getName() == "main" &&
             inst->getParent() == &F->getEntryBlock();
    }
  }
  return false;
}

static bool isConcreteHeapAllocationSite(const Value *val) {
  const auto *inst = dyn_cast_or_null<Instruction>(val);
  if (!inst)
    return false;
  return !PointerMayBeCaptured(inst, /*ReturnCaptures=*/true,
                               /*StoreCaptures=*/true);
}

static SVFG::ObjectInfo inferObjectInfoFromValue(const Value *val) {
  SVFG::ObjectInfo info;
  if (!val)
    return info;
  if (const auto *F = dyn_cast<Function>(val)) {
    info.isFunction = true;
    info.isSingleton = true;
    return info;
  }
  if (const auto *GV = dyn_cast<GlobalVariable>(val)) {
    info.isGlobal = true;
    info.isConstant = GV->isConstant();
    info.isSingleton = true;
  } else if (isa<GlobalValue>(val)) {
    info.isGlobal = true;
    info.isSingleton = true;
  }
  if (const auto *inst = dyn_cast<Instruction>(val)) {
    if (isa<AllocaInst>(inst)) {
      info.isStack = true;
      info.isSingleton =
          inst->getFunction()->getName() == "main" &&
          inst->getParent() == &inst->getFunction()->getEntryBlock();
    }
    if (isAllocationFn(inst, nullptr)) {
      info.isHeap = true;
      info.isConcreteHeap = isConcreteHeapAllocationSite(inst);
      info.isSingleton =
          inst->getFunction()->getName() == "main" &&
          inst->getParent() == &inst->getFunction()->getEntryBlock();
    }
  }
  if (isa<Constant>(val) && !isa<GlobalValue>(val))
    info.isConstant = true;
  if (val->getType()->isPointerTy()) {
    if (const Type *elemTy = val->getType()->getPointerElementType())
      info.isArray = elemTy->isArrayTy();
  }
  return info;
}

static NormalizedGepOffset
getInstructionGepOffset(const GetElementPtrInst *gep) {
  if (!gep || !gep->getModule())
    return {};
  return getNormalizedGepOffset(cast<GEPOperator>(gep),
                                gep->getModule()->getDataLayout());
}

} // namespace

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

// Implement SolverWrapper::destroy()
void SVFGBuilder::SolverWrapper::destroy() {
  if (solver) {
    switch (kind) {
    case SolverKind::Wave:
      delete static_cast<CIWaveSolver *>(solver);
      break;
    case SolverKind::Deep:
      delete static_cast<CIDeepSolver *>(solver);
      break;
    case SolverKind::Basic:
      delete static_cast<CIBasicSolver *>(solver);
      break;
    }
    solver = nullptr;
  }
}

SVFGBuilder::~SVFGBuilder() = default;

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

static std::vector<const Function *>
filterCalleesByICFG(const ICFG *icfg, const CallBase *call,
                    const std::vector<const Function *> &ptaCallees) {
  if (!icfg || !call || ptaCallees.empty())
    return ptaCallees;

  const ICFGNode *callerNode =
      const_cast<ICFG *>(icfg)->getIntraBlockNode(call->getParent());
  if (!callerNode)
    return ptaCallees;

  llvm::SmallDenseSet<const ICFGNode *, 16> icfgTargets;
  for (const auto *edge : callerNode->getOutEdges()) {
    const auto *callEdge = llvm::dyn_cast<CallCFGEdge>(edge);
    if (callEdge && callEdge->getCallSite() == call && callEdge->getDstNode())
      icfgTargets.insert(callEdge->getDstNode());
  }
  if (icfgTargets.empty())
    return ptaCallees;

  std::vector<const Function *> filtered;
  filtered.reserve(ptaCallees.size());
  ICFG *mutableICFG = const_cast<ICFG *>(icfg);
  for (const Function *callee : ptaCallees) {
    if (!callee || callee->isDeclaration())
      continue;
    if (const ICFGNode *entry = mutableICFG->getFunEntryICFGNode(callee)) {
      if (icfgTargets.count(entry))
        filtered.push_back(callee);
    }
  }

  // Keep PTA resolution if ICFG does not expose matching call edges.
  return filtered.empty() ? ptaCallees : filtered;
}

const std::vector<const Function *> &
SVFGBuilder::getFilteredIndirectCallTargets(const CallBase *call) {
  static const std::vector<const Function *> kEmpty;
  if (!call)
    return kEmpty;
  auto it = filteredIndirectCallTargetsCache.find(call);
  if (it != filteredIndirectCallTargetsCache.end())
    return it->second;
  std::vector<const Function *> filtered =
      filterCalleesByICFG(icfg, call, getIndirectCallTargets(call));
  return filteredIndirectCallTargetsCache
      .try_emplace(call, std::move(filtered))
      .first->second;
}

void SVFGBuilder::initializeIndirectCallReverseIndex() {
  if (!svfg || !config.usePointerAnalysis || !ptaSolverWrapper ||
      !ptaSolverWrapper->solver || !icfg)
    return;

  const Module *M = getModuleFromICFG(icfg);
  if (!M)
    return;

  ICFG *mutableICFG = const_cast<ICFG *>(icfg);
  for (const Function &F : *M) {
    if (F.isDeclaration() || F.isIntrinsic())
      continue;
    for (const BasicBlock &BB : F) {
      bool builtBlockMap = false;
      llvm::SmallDenseMap<const Instruction *,
                          llvm::SmallDenseSet<const ICFGNode *, 8>, 4>
          callEdgeTargets;
      for (const Instruction &I : BB) {
        const auto *call = dyn_cast<CallBase>(&I);
        if (!call || call->getCalledFunction())
          continue;

        if (!builtBlockMap) {
          builtBlockMap = true;
          if (const ICFGNode *callerNode = mutableICFG->getIntraBlockNode(&BB)) {
            for (const auto *edge : callerNode->getOutEdges()) {
              const auto *callEdge = llvm::dyn_cast<CallCFGEdge>(edge);
              if (callEdge && callEdge->getCallSite() && callEdge->getDstNode())
                callEdgeTargets[callEdge->getCallSite()].insert(
                    callEdge->getDstNode());
            }
          }
        }

        const std::vector<const Function *> ptaCallees =
            getIndirectCallTargets(call);
        std::vector<const Function *> callees;
        auto edgeIt = callEdgeTargets.find(call);
        if (edgeIt != callEdgeTargets.end() && !edgeIt->second.empty()) {
          callees.reserve(ptaCallees.size());
          for (const Function *callee : ptaCallees) {
            if (!callee || callee->isDeclaration())
              continue;
            if (const ICFGNode *entry = mutableICFG->getFunEntryICFGNode(callee)) {
              if (edgeIt->second.count(entry))
                callees.push_back(callee);
            }
          }
        }
        if (callees.empty())
          callees = ptaCallees;

        for (const Function *callee : callees) {
          if (!callee || callee->isDeclaration())
            continue;
          svfg->addCalleeToIndCallSite(callee, call);
        }
        filteredIndirectCallTargetsCache.try_emplace(call, std::move(callees));
      }
    }
  }
}

std::size_t SVFGBuilder::connectPreAnalysisIndirectCalls(SVFG *graph) {
  if (!graph || !config.usePointerAnalysis || !ptaSolverWrapper ||
      !ptaSolverWrapper->solver || !icfg)
    return 0;

  const Module *module = getModuleFromICFG(icfg);
  if (!module)
    return 0;

  std::size_t connected = 0;
  for (const Function &function : *module) {
    if (function.isDeclaration() || function.isIntrinsic())
      continue;
    for (const BasicBlock &block : function) {
      for (const Instruction &instruction : block) {
        const auto *call = dyn_cast<CallBase>(&instruction);
        if (!call || call->getCalledFunction())
          continue;

        for (const Function *callee :
             getIndirectCallTargets(call)) {
          if (!callee || callee->isDeclaration() || callee->isIntrinsic())
            continue;
          std::vector<SVFGEdge *> newEdges;
          if (connectCallSiteToCalleeOnTheFly(graph, call, callee, newEdges))
            ++connected;
        }
      }
    }
  }
  return connected;
}

SVFG *SVFGBuilder::build(const ICFG *icfg) { return build(icfg, config); }

SVFG *SVFGBuilder::build(const ICFG *icfg, const SVFGBuilderConfig &cfg) {
  config = cfg;
  initialize(icfg);

  if (config.usePointerAnalysis) {
    runPointerAnalysis();
  }

  initializeIndirectCallReverseIndex();
  buildNodes();
  buildEdges();

  prepareExternalAllocations();

  if (config.buildMSSA) {
    buildMemorySSA();
    buildMemoryPHINodes();
    buildInterproceduralMemoryPHINodes();
    connectMemorySSAEdges();
  }

  buildInterproceduralEdges();

  if (config.includeGlobals) {
    connectFromGlobalToProgEntry();
  }

  lastBuiltSVFG = svfg.get();
  return svfg.release();
}

void SVFGBuilder::initialize(const ICFG *cfg) {
  icfg = cfg;
  svfg = std::make_unique<SVFG>();
  svfg->setICFG(icfg);
  const Module *M = getModuleFromICFG(icfg);
  externalSpecs = std::make_unique<lotus::alias::AliasSpecManager>();
  if (M)
    externalSpecs->initialize(*M);
  if (M)
    svfg->initializeRefinedCallGraph(*const_cast<Module *>(M));
  lastBuiltSVFG = nullptr;
  nextNodeId = 0;
  nextMemRegId = 1;
  nextValueId = kValueIdBase;
  // Clean up previous solver wrapper if exists
  ptaSolverWrapper.reset();

  valueToNode.clear();
  externalAllocations.clear();
  objectQueryStack.clear();
  objectQueryResults.clear();
  valueToValueId.clear();
  formalRetValueIds.clear();
  varArgValueIds.clear();
  allocaToMemReg.clear();
  globalToMemReg.clear();
  heapAllocToMemReg.clear();
  ptrValToMemReg.clear();
  loadToLoadNode.clear();
  storeToStoreNode.clear();
  memRegVerToNode.clear();
  funcEntryChi.clear();
  funcExitMu.clear();
  csActualIn.clear();
  csActualOut.clear();
  callToMuNodes.clear();
  callToChiNodes.clear();
  ptaObjectToObjId.clear();
  objIdToPTAObject.clear();
  baseObjToFIObjId.clear();
  unknownObjId = 0;
  nextObjId = kObjIdBase;
  objIdToMemReg.clear();
  memRegToObjId.clear();
  memRegToPts.clear();
  ptsToMemReg.clear();
  memoryRegionPartitioner.reset(config.memoryPartition);
  memRegVersion.clear();
  bbToMemPhi.clear();
  argToMemRegs.clear();
  previousPTSets.clear();
  funcEntryChiMemRegs.clear();
  globalEntryRegions.clear();
  vfEdgesAtIndCallSite.clear();
  indirectCallTargetsCache.clear();
  filteredIndirectCallTargetsCache.clear();
  mayReadCache.clear();
  mayModifyCache.clear();
  memRegToAlloca.clear();
}

void SVFGBuilder::recordRefinedCallEdge(const CallBase *call,
                                        const Function *callee) {
  if (!svfg || !call || !callee)
    return;
  (void)svfg->markConnectedCallee(call, callee);
}

void SVFGBuilder::runPointerAnalysis() {
  const Module *M = getModuleFromICFG(icfg);
  if (!M)
    return;

  // Create and run AserPTA solver based on configuration
  // Use type-safe wrapper for storage
  switch (config.solverType) {
  case SVFGBuilderConfig::SolverType::Andersen:
  case SVFGBuilderConfig::SolverType::PartialUpdate: {
    auto *solver = new CIBasicSolver();
    solver->analyze(const_cast<Module *>(M));
    ptaSolverWrapper = std::make_unique<SolverWrapper>(
        SolverWrapper::SolverKind::Basic, solver);
    break;
  }
  case SVFGBuilderConfig::SolverType::WavePropagation: {
    auto *solver = new CIWaveSolver();
    solver->analyze(const_cast<Module *>(M));
    ptaSolverWrapper = std::make_unique<SolverWrapper>(
        SolverWrapper::SolverKind::Wave, solver);
    break;
  }
  case SVFGBuilderConfig::SolverType::DeepPropagation: {
    auto *solver = new CIDeepSolver();
    solver->analyze(const_cast<Module *>(M));
    ptaSolverWrapper = std::make_unique<SolverWrapper>(
        SolverWrapper::SolverKind::Deep, solver);
    break;
  }
  default: {
    auto *solver = new CIWaveSolver();
    solver->analyze(const_cast<Module *>(M));
    ptaSolverWrapper = std::make_unique<SolverWrapper>(
        SolverWrapper::SolverKind::Wave, solver);
    break;
  }
  }
}

void SVFGBuilder::prepareMemoryRegionPartitioning() {
  // Address/GEP construction can refine AserPTA's objects. No MemorySSA nodes
  // exist yet, so discard provisional region IDs and freeze a partition over
  // the final canonical addresses rather than the auxiliary IDs alone.
  nextMemRegId = 1;
  allocaToMemReg.clear();
  globalToMemReg.clear();
  heapAllocToMemReg.clear();
  ptrValToMemReg.clear();
  objIdToMemReg.clear();
  memRegToObjId.clear();
  memRegToPts.clear();
  ptsToMemReg.clear();
  const Module *module = getModuleFromICFG(icfg);
  if (!module) {
    memoryRegionPartitioner.freeze();
    return;
  }

  std::unordered_map<const Value *, SVFGNodeBS> expandedCache;
  std::unordered_map<SVFGNodeBS, SVFGNodeBS, PointsToSetHash, PointsToSetEqual>
      ptsExpandedCache;
  auto observe = [&](const Value *pointer, const Function *scope) {
    if (!pointer || !pointer->getType()->isPointerTy())
      return;
    auto cachedIt = expandedCache.find(pointer);
    if (cachedIt != expandedCache.end()) {
      if (!cachedIt->second.empty())
        memoryRegionPartitioner.observe(scope, cachedIt->second);
      return;
    }
    const SVFGNodeBS objects = getObjectIdsForValue(pointer);
    if (objects.empty()) {
      expandedCache.emplace(pointer, SVFGNodeBS{});
      return;
    }
    auto ptsIt = ptsExpandedCache.find(objects);
    if (ptsIt == ptsExpandedCache.end()) {
      SVFGNodeBS expanded = objects;
      if (svfg) {
        for (uint32_t obj : objects) {
          if (svfg->isFieldInsensitiveObject(obj))
            svfg->uniteFieldObjects(obj, expanded);
        }
      }
      ptsIt = ptsExpandedCache.emplace(objects, std::move(expanded)).first;
    }
    if (!ptsIt->second.empty())
      memoryRegionPartitioner.observe(scope, ptsIt->second);
    expandedCache.emplace(pointer, ptsIt->second);
  };

  for (const GlobalVariable &global : module->globals()) {
    if (config.pointerOnly && !canTypeContainPointer(global.getValueType()))
      continue;
    observe(&global, nullptr);
  }

  for (const Function &function : *module) {
    if (function.isDeclaration())
      continue;
    for (const Argument &argument : function.args())
      observe(&argument, &function);
    for (const BasicBlock &block : function) {
      for (const Instruction &instruction : block) {
        if (const auto *load = dyn_cast<LoadInst>(&instruction)) {
          if (config.pointerOnly && !load->getType()->isPointerTy())
            continue;
          observe(load->getPointerOperand(), &function);
        } else if (const auto *store = dyn_cast<StoreInst>(&instruction)) {
          if (config.pointerOnly &&
              !store->getValueOperand()->getType()->isPointerTy())
            continue;
          observe(store->getPointerOperand(), &function);
        } else if (const auto *alloca = dyn_cast<AllocaInst>(&instruction)) {
          if (config.pointerOnly &&
              !canTypeContainPointer(alloca->getAllocatedType()))
            continue;
          observe(alloca, &function);
        }

        if (instruction.getType()->isPointerTy())
          observe(&instruction, &function);
        if (const auto *call = dyn_cast<CallBase>(&instruction))
          for (const Use &argument : call->args())
            observe(argument.get(), &function);
      }
    }
  }

  if (config.objectIdClustering ==
      SVFGBuilderConfig::ObjectIdClustering::Hierarchical) {
    (void)clusterObjectIds();
  }

  if (unknownObjId != 0)
    memoryRegionPartitioner.setUnknownObject(unknownObjId);
  memoryRegionPartitioner.freeze();
}

bool SVFGBuilder::clusterObjectIds() {
  objectIdClusteringStats = utils::ClusterStatistics{};
  if (!svfg)
    return false;

  // Object universe: everything the graph references plus builder-side
  // caches that may not have been materialised in the graph yet.
  std::vector<uint32_t> universe = svfg->collectReferencedObjectIds();
  auto addId = [&](uint32_t id) {
    if (id != 0)
      universe.push_back(id);
  };
  addId(unknownObjId);
  for (const auto &entry : ptaObjectToObjId)
    addId(entry.second);
  for (const auto &entry : objIdToPTAObject)
    addId(entry.first);
  for (const auto &entry : baseObjToFIObjId) {
    addId(entry.first);
    addId(entry.second);
  }
  std::sort(universe.begin(), universe.end());
  universe.erase(std::unique(universe.begin(), universe.end()), universe.end());

  std::vector<utils::ClusterSet> sets;
  for (const SVFGNodeBS &set : svfg->collectPointsToSets()) {
    utils::ClusterSet input;
    input.objects.assign(set.begin(), set.end());
    if (!input.objects.empty())
      sets.push_back(std::move(input));
  }

  utils::ClusterOptions options;
  options.idBase = kObjIdBase;
  options.linkage = config.objectIdLinkage;
  const utils::ClusterResult result =
      utils::HierarchicalClusterer::cluster(sets, universe, options);
  objectIdClusteringStats = result.stats;

  if (result.oldToNew.size() != universe.size()) {
    objectIdClusteringStats.fellBackToIdentity = true;
    return false;
  }

  std::string error;
  if (!svfg->remapObjectIds(result.oldToNew, &error)) {
    objectIdClusteringStats.fellBackToIdentity = true;
    return false;
  }
  memoryRegionPartitioner.remapObjectIds(result.oldToNew);

  auto mapId = [&](uint32_t id) -> uint32_t {
    if (id == 0)
      return 0;
    const auto it = result.oldToNew.find(id);
    return it == result.oldToNew.end() ? id : it->second;
  };

  for (auto &entry : ptaObjectToObjId)
    entry.second = mapId(entry.second);
  std::unordered_map<uint32_t, const void *> newReverse;
  newReverse.reserve(objIdToPTAObject.size());
  for (const auto &entry : objIdToPTAObject)
    newReverse.emplace(mapId(entry.first), entry.second);
  objIdToPTAObject = std::move(newReverse);

  std::unordered_map<uint32_t, uint32_t> newFieldInsensitive;
  newFieldInsensitive.reserve(baseObjToFIObjId.size());
  for (const auto &entry : baseObjToFIObjId)
    newFieldInsensitive.emplace(mapId(entry.first), mapId(entry.second));
  baseObjToFIObjId = std::move(newFieldInsensitive);

  unknownObjId = mapId(unknownObjId);
  // The memoised object queries and provisional memory regions were computed
  // with the old IDs; both are safe to discard because no memory-SSA node or
  // edge references them yet.
  objectQueryResults.clear();
  objectQueryStack.clear();
  nextMemRegId = 1;
  allocaToMemReg.clear();
  globalToMemReg.clear();
  heapAllocToMemReg.clear();
  ptrValToMemReg.clear();
  objIdToMemReg.clear();
  memRegToObjId.clear();
  memRegToPts.clear();
  ptsToMemReg.clear();
  memRegVersion.clear();

  uint32_t maxNew = 0;
  for (const auto &entry : result.oldToNew)
    maxNew = std::max(maxNew, entry.second);
  nextObjId = std::max<uint32_t>(maxNew == std::numeric_limits<uint32_t>::max()
                                     ? maxNew
                                     : maxNew + 1,
                                 kObjIdBase);
  return true;
}

uint32_t SVFGBuilder::getOrCreateNode(const Value *val) {
  auto it = valueToNode.find(val);
  if (it != valueToNode.end()) {
    return it->second;
  }

  uint32_t id = nextNode();
  valueToNode[val] = id;
  if (svfg)
    svfg->setValueNode(val, id);
  return id;
}

uint32_t SVFGBuilder::getOrCreateValueId(const Value *val) {
  if (!val)
    return 0;
  auto it = valueToValueId.find(val);
  if (it != valueToValueId.end())
    return it->second;
  const uint32_t id = nextValueId++;
  valueToValueId.try_emplace(val, id);
  return id;
}

uint32_t SVFGBuilder::getOrCreateFormalRetValueId(const Function *F) {
  if (!F)
    return 0;
  auto it = formalRetValueIds.find(F);
  if (it != formalRetValueIds.end())
    return it->second;
  const uint32_t id = nextValueId++;
  formalRetValueIds.emplace(F, id);
  return id;
}

uint32_t SVFGBuilder::getOrCreateVarArgValueId(const Function *F) {
  if (!F)
    return 0;
  auto it = varArgValueIds.find(F);
  if (it != varArgValueIds.end())
    return it->second;
  const uint32_t id = nextValueId++;
  varArgValueIds.emplace(F, id);
  return id;
}

uint32_t SVFGBuilder::getOrCreateMemReg(const AllocaInst *alloca) {
  auto it = allocaToMemReg.find(alloca);
  if (it != allocaToMemReg.end()) {
    return it->second;
  }

  uint32_t memRegId = nextMemRegId++;
  allocaToMemReg[alloca] = memRegId;
  memRegToAlloca[memRegId] = alloca;
  return memRegId;
}

uint32_t SVFGBuilder::getOrCreateMemReg(const GlobalVariable *global) {
  auto it = globalToMemReg.find(global);
  if (it != globalToMemReg.end()) {
    return it->second;
  }

  uint32_t memRegId = nextMemRegId++;
  globalToMemReg[global] = memRegId;
  return memRegId;
}

uint32_t SVFGBuilder::getOrCreateMemReg(const Instruction *heapAlloc) {
  auto it = heapAllocToMemReg.find(heapAlloc);
  if (it != heapAllocToMemReg.end()) {
    return it->second;
  }

  uint32_t memRegId = nextMemRegId++;
  heapAllocToMemReg[heapAlloc] = memRegId;
  return memRegId;
}

uint32_t SVFGBuilder::getOrCreateMemReg(const Value *ptrVal) {
  if (!ptrVal)
    return 0;

  if (const auto *alloca = dyn_cast<AllocaInst>(ptrVal)) {
    return getOrCreateMemReg(alloca);
  }

  if (const auto *gv = dyn_cast<GlobalVariable>(ptrVal)) {
    return getOrCreateMemReg(gv);
  }

  if (const auto *arg = dyn_cast<Argument>(ptrVal)) {
    auto argIt = argToMemRegs.find(arg);
    if (argIt != argToMemRegs.end() && argIt->second.size() == 1) {
      return argIt->second.front();
    }
  }

  if (const auto *inst = dyn_cast<Instruction>(ptrVal)) {
    if (isHeapAllocation(inst)) {
      return getOrCreateMemReg(inst);
    }
  }

  auto it = ptrValToMemReg.find(ptrVal);
  if (it != ptrValToMemReg.end()) {
    return it->second;
  }

  const uint32_t memRegId = nextMemRegId++;
  ptrValToMemReg[ptrVal] = memRegId;
  return memRegId;
}

const Function *SVFGBuilder::getMemoryRegionScope(const Value *value) {
  if (const auto *instruction = dyn_cast_or_null<Instruction>(value))
    return instruction->getFunction();
  if (const auto *argument = dyn_cast_or_null<Argument>(value))
    return argument->getParent();
  return nullptr;
}

uint32_t SVFGBuilder::getOrCreateMemRegForPointsTo(const SVFGNodeBS &pts,
                                                   const Function *scope) {
  if (pts.empty()) {
    // Callers should avoid using a points-to derived region for empty/unknown.
    return 0;
  }

  const SVFGNodeBS canonical = memoryRegionPartitioner.canonicalize(scope, pts);
  auto it = ptsToMemReg.find(canonical);
  if (it != ptsToMemReg.end()) {
    return it->second;
  }

  const uint32_t memRegId = nextMemRegId++;
  ptsToMemReg.emplace(canonical, memRegId);
  memRegToPts.emplace(memRegId, canonical);
  return memRegId;
}

uint32_t SVFGBuilder::getOrCreateMemRegForObject(uint32_t objId) {
  if (objId == 0)
    return 0;
  auto it = objIdToMemReg.find(objId);
  if (it != objIdToMemReg.end())
    return it->second;
  const uint32_t memRegId = getOrCreateMemRegForPointsTo(SVFGNodeBS{objId});
  objIdToMemReg.emplace(objId, memRegId);
  memRegToObjId.emplace(memRegId, objId);
  return memRegId;
}

SVFGNodeBS SVFGBuilder::convertPTAObjectsToObjIDs(
    const std::vector<const void *> &ptaObjects, bool keepFunctions) {
  SVFGNodeBS result;

  if (config.memModelType ==
      SVFGBuilderConfig::MemModelType::FieldInsensitive) {
    if (!ptaObjects.empty()) {
      if (unknownObjId == 0) {
        unknownObjId = allocateObjectId();
        if (svfg) {
          svfg->setObjectDebug(unknownObjId, "FI_ANY_OBJECT");
          SVFG::ObjectInfo info;
          info.isFieldInsensitive = true;
          info.isUnknown = true;
          svfg->setObjectInfo(unknownObjId, info);
        }
      }
      result.insert(unknownObjId);
    }
    return result;
  }

  auto buildInfoForObject = [&](const FSObjectTy *obj) -> SVFG::ObjectInfo {
    SVFG::ObjectInfo info;
    if (!obj)
      return info;
    info.isFunction = obj->isFunction();
    info.isHeap = obj->isHeapObj();
    if (info.isHeap)
      info.isConcreteHeap = isConcreteHeapAllocationSite(obj->getValue());
    info.isStack = obj->isStackObj();
    info.isGlobal = obj->isGlobalObj();
    info.isFieldInsensitive = obj->isFIObject();
    const Value *val = obj->getValue();
    if (val) {
      info.isSingleton = isSingletonObjectValue(val);
      if (const auto *gv = dyn_cast<GlobalVariable>(val))
        info.isConstant = gv->isConstant();
      else
        info.isConstant = isa<Constant>(val);
    }
    if (val && val->getType()->isPointerTy()) {
      if (const Type *elemTy = val->getType()->getPointerElementType()) {
        info.isArray = elemTy->isArrayTy();
      }
    }
    return info;
  };

  for (const void *v : ptaObjects) {
    const FSObjectTy *obj = static_cast<const FSObjectTy *>(v);
    if (!obj)
      continue;

    if (!keepFunctions && obj->isFunction()) {
      continue;
    }

    // Check cache.
    auto cachedIt = ptaObjectToObjId.find(v);
    if (cachedIt != ptaObjectToObjId.end()) {
      const uint32_t objId = cachedIt->second;
      result.insert(objId);
      if (svfg && !svfg->getObjectInfo(objId)) {
        if (objIdToPTAObject.find(objId) == objIdToPTAObject.end())
          objIdToPTAObject.emplace(objId, v);
        svfg->updateObjectInfo(objId, buildInfoForObject(obj));
        if (const Value *val = obj->getValue())
          svfg->setObjectValue(objId, val);
      }
      continue;
    }

    const uint32_t objId = allocateObjectId();
    ptaObjectToObjId.try_emplace(v, objId);
    objIdToPTAObject.emplace(objId, v);
    result.insert(objId);

    // Register stable debug label and objId <-> Value* for DDA.
    if (svfg) {
      SVFG::ObjectInfo info = buildInfoForObject(obj);
      if (info.baseObjId == 0)
        info.baseObjId = objId;
      svfg->setObjectDebug(objId, obj->toString(false));
      if (const Value *val = obj->getValue())
        svfg->setObjectValue(objId, val);
      svfg->setObjectInfo(objId, info);
    }
  }

  return result;
}

uint32_t
SVFGBuilder::getOrCreateCanonicalObjectIdForValue(const Value *v,
                                                  SVFG::ObjectInfo info) {
  if (!svfg || !v)
    return 0;
  if (const uint32_t existing = svfg->getObjectId(v))
    return existing;

  if (config.usePointerAnalysis && ptaSolverWrapper &&
      ptaSolverWrapper->solver && v->getType()->isPointerTy()) {
    SVFGNodeBS canonicalIds = getObjectIdsForValue(v);
    if (canonicalIds.size() == 1) {
      const uint32_t objId = *canonicalIds.begin();
      if (info.baseObjId == 0)
        info.baseObjId = objId;
      svfg->updateObjectInfo(objId, info);
      svfg->setObjectValue(objId, v);
      (void)getOrCreateMemRegForObject(objId);
      return objId;
    }
  }

  const uint32_t objId = allocateObjectId();
  if (info.baseObjId == 0)
    info.baseObjId = objId;
  svfg->setObjectInfo(objId, info);
  svfg->setObjectValue(objId, v);
  if (const auto *F = dyn_cast<Function>(v))
    svfg->setObjectDebug(objId, ("FUN:" + F->getName()).str());
  else if (const auto *GV = dyn_cast<GlobalValue>(v))
    svfg->setObjectDebug(objId, ("GV:" + GV->getName()).str());
  else if (v->hasName())
    svfg->setObjectDebug(objId, ("OBJ:" + v->getName()).str());
  else
    svfg->setObjectDebug(objId, "OBJ");
  (void)getOrCreateMemRegForObject(objId);
  return objId;
}

uint32_t SVFGBuilder::getCanonicalBaseObjId(uint32_t objId) const {
  SVFG *graph = getActiveSVFG();
  if (objId == 0 || !graph)
    return objId;
  if (const auto *info = graph->getObjectInfo(objId)) {
    if (info->baseObjId != 0)
      return info->baseObjId;
  }
  return objId;
}

SVFGNodeBS SVFGBuilder::getPreAnalysisPointsTo(const Value *ptr) const {
  if (!ptr || !ptr->getType()->isPointerTy() || !config.usePointerAnalysis ||
      !ptaSolverWrapper || !ptaSolverWrapper->solver)
    return {};
  // Version labelling invokes the provider concurrently. All pointer values
  // of interest were observed while constructing the graph, so return that
  // immutable canonical snapshot rather than rerunning mutable normalization.
  const SVFG *graph = getActiveSVFG();
  return graph ? graph->getObjectIds(ptr) : SVFGNodeBS{};
}

SVFGNodeBS SVFGBuilder::getObjectIdsForValue(const Value *ptr) {
  SVFGNodeBS result;
  SVFG *graph = getActiveSVFG();
  if (!ptr)
    return result;
  if (graph && isa<GetElementPtrInst, ConstantExpr, ExtractValueInst>(ptr)) {
    const SVFGNodeBS &mapped = graph->getObjectIds(ptr);
    if (!mapped.empty())
      return mapped;
  }
  // Memoize within one recursive query: shared select/phi operands must not
  // turn a linear pointer-expression DAG into an exponential traversal.
  // Start fresh on the next query because address construction can refine
  // the graph between queries.
  if (objectQueryStack.empty())
    objectQueryResults.clear();
  const auto previous = objectQueryResults.find(ptr);
  if (previous != objectQueryResults.end())
    return previous->second;
  const bool normalize = objectQueryStack.insert(ptr).second;
  auto cleanup = make_scope_exit([&] {
    if (normalize)
      objectQueryStack.erase(ptr);
  });
  if (normalize && graph) {
    auto addOperand = [&](const Value *operand) {
      if (operand && operand->getType()->isPointerTy()) {
        result.unite(getObjectIdsForValue(operand));
      }
    };
    bool merge = false;
    if (const auto *select = dyn_cast<SelectInst>(ptr)) {
      merge = true;
      addOperand(select->getTrueValue());
      addOperand(select->getFalseValue());
    } else if (const auto *phi = dyn_cast<PHINode>(ptr)) {
      merge = true;
      for (const Value *incoming : phi->incoming_values())
        addOperand(incoming);
    } else if (const auto *cast = dyn_cast<CastInst>(ptr)) {
      merge = cast->getOperand(0)->getType()->isPointerTy();
      if (merge)
        addOperand(cast->getOperand(0));
    } else if (const auto *call = dyn_cast<CallBase>(ptr)) {
      const Function *callee = call->getCalledFunction();
      const auto *spec = callee && callee->isDeclaration() && externalSpecs
                             ? externalSpecs->getAPISpec().get(
                                   callee->getName().str())
                             : nullptr;
      if (spec)
        for (const auto &effect : spec->copies)
          if (effect.dst.kind == lotus::SelectorKind::Ret &&
              effect.dstQualifier == lotus::QualifierKind::Value &&
              effect.src.kind == lotus::SelectorKind::Arg &&
              effect.srcQualifier == lotus::QualifierKind::Value &&
              effect.src.index >= 0 &&
              static_cast<unsigned>(effect.src.index) < call->arg_size()) {
            merge = true;
            addOperand(call->getArgOperand(effect.src.index));
          }
      if (merge) {
        // Return aliases (notably realloc's original allocation) must also
        // bound the graph's memory regions and variant-GEP collapses. The
        // auxiliary solver may model only the fresh allocation alternative.
        result.unite(getPointsToObjIDs(ptr));
      }
    }
    if (merge && !result.empty()) {
      graph->setObjectsForValue(ptr, result);
      objectQueryResults[ptr] = result;
      return result;
    }
  }
  if (config.usePointerAnalysis && ptaSolverWrapper &&
      ptaSolverWrapper->solver && ptr->getType()->isPointerTy()) {
    result = getPointsToObjIDs(ptr, true);
    auto isCanonicalObjectValue = [&](const Value *v) {
      if (!v)
        return false;
      if (isa<Function, GlobalValue, GetElementPtrInst, AllocaInst>(v))
        return true;
      if (const auto *inst = dyn_cast<Instruction>(v))
        return isHeapAllocation(inst);
      return false;
    };
    if (result.size() == 1 && graph && isCanonicalObjectValue(ptr)) {
      const uint32_t objId = *result.begin();
      graph->setObjectValue(objId, ptr);
      graph->updateObjectInfo(objId, inferObjectInfoFromValue(ptr));
    }
  }
  if (result.empty() && graph) {
    const uint32_t objId = graph->getObjectId(ptr);
    if (objId != 0)
      result.insert(objId);
  }
  if (graph && !result.empty())
    graph->addObjectsForValue(ptr, result);
  if (normalize)
    objectQueryResults[ptr] = result;
  return result;
}

uint32_t SVFGBuilder::getGepObjectId(uint32_t baseObjId,
                                     const GetElementPtrInst *gep) {
  if (!gep || baseObjId == 0)
    return 0;
  const NormalizedGepOffset normalized = getInstructionGepOffset(gep);
  bool hasConstantIndices = true;
  for (auto &idx : gep->indices()) {
    if (!isa<ConstantInt>(idx)) {
      hasConstantIndices = false;
      break;
    }
  }
  return getGepObjectIdImpl(baseObjId, gep, normalized, hasConstantIndices,
                            nullptr);
}

uint32_t SVFGBuilder::getGepObjectIdImpl(uint32_t baseObjId,
                                         const GetElementPtrInst *gep,
                                         const NormalizedGepOffset &normalized,
                                         bool hasConstantIndices,
                                         bool *recordedAccess) {
  if (!gep || baseObjId == 0)
    return 0;
  SVFG *graph = getActiveSVFG();
  const uint32_t canonicalBaseObjId = getCanonicalBaseObjId(baseObjId);
  if (svfgDebugEnabled()) {
    auto label = [&](uint32_t id) -> std::string {
      if (!graph)
        return "<no-graph>";
      auto it = graph->getObjectDebugMap().find(id);
      return it == graph->getObjectDebugMap().end() ? std::string("<none>")
                                                    : it->second;
    };
    llvm::errs() << "[svfg] gep-entry ";
    gep->printAsOperand(llvm::errs(), false);
    llvm::errs() << " base=" << baseObjId << "[" << label(baseObjId)
                 << "] canon=" << canonicalBaseObjId
                 << " off=" << normalized.offset << "\n";
  }

  if (graph && graph->isUnknownObject(baseObjId))
    return baseObjId;
  if (graph && graph->isFieldInsensitiveObject(baseObjId))
    return getOrCreateFIObjId(canonicalBaseObjId);
  if (config.memModelType ==
      SVFGBuilderConfig::MemModelType::FieldInsensitive)
    return baseObjId;

  auto queryAserFieldObject = [&]() -> uint32_t {
    if (!config.usePointerAnalysis || !ptaSolverWrapper ||
        !ptaSolverWrapper->solver ||
        config.memModelType ==
            SVFGBuilderConfig::MemModelType::FieldInsensitive)
      return 0;
    auto baseIt = objIdToPTAObject.find(baseObjId);
    if (baseIt == objIdToPTAObject.end())
      baseIt = objIdToPTAObject.find(canonicalBaseObjId);
    if (baseIt == objIdToPTAObject.end())
      return 0;
    const auto *baseObject = static_cast<const FSObjectTy *>(baseIt->second);
    ObjNodeTy *objectNode = baseObject ? baseObject->getObjNode() : nullptr;
    if (!objectNode)
      return 0;
    CGNodeBase<NoCtx> *fieldNode = nullptr;
    switch (ptaSolverWrapper->kind) {
    case SolverWrapper::SolverKind::Wave:
      fieldNode = LMT::indexObjectForClients(
          static_cast<CIWaveSolver *>(ptaSolverWrapper->solver)
              ->getLangModelForClients(),
          objectNode, gep);
      break;
    case SolverWrapper::SolverKind::Deep:
      fieldNode = LMT::indexObjectForClients(
          static_cast<CIDeepSolver *>(ptaSolverWrapper->solver)
              ->getLangModelForClients(),
          objectNode, gep);
      break;
    case SolverWrapper::SolverKind::Basic:
      fieldNode = LMT::indexObjectForClients(
          static_cast<CIBasicSolver *>(ptaSolverWrapper->solver)
              ->getLangModelForClients(),
          objectNode, gep);
      break;
    }
    auto *fieldObjectNode = static_cast<ObjNodeTy *>(fieldNode);
    const FSObjectTy *fieldObject =
        fieldObjectNode ? fieldObjectNode->getObject() : nullptr;
    if (!fieldObject)
      return 0;
    // Field-insensitive/collapsed models can answer with the base object
    // itself. Do not adopt that object as a distinct field: doing so would
    // overwrite the base's metadata with a member offset.
    if (fieldObject == baseObject)
      return 0;
    auto cached = ptaObjectToObjId.find(fieldObject);
    if (cached != ptaObjectToObjId.end())
      return cached->second;
    const SVFGNodeBS ids = convertPTAObjectsToObjIDs({fieldObject}, true);
    return ids.empty() ? 0 : *ids.begin();
  };

  if (graph && normalized.valid) {
    if (!recordedAccess || !*recordedAccess) {
      graph->setGepAccess(gep, normalized.offset, normalized.traversesArray);
      if (recordedAccess)
        *recordedAccess = true;
    }
    uint64_t baseOffset = 0;
    if (const SVFG::ObjectInfo *baseInfo = graph->getObjectInfo(baseObjId))
      if (baseInfo->hasFieldOffset)
        baseOffset = baseInfo->fieldOffset;
    if (normalized.offset >
        std::numeric_limits<uint64_t>::max() - baseOffset)
      return baseObjId;
    const uint64_t totalOffset = baseOffset + normalized.offset;
    if (totalOffset == 0) {
      if (normalized.traversesArray) {
        SVFG::ObjectInfo arrayInfo;
        arrayInfo.isArray = true;
        graph->updateObjectInfo(canonicalBaseObjId, arrayInfo);
      }
      return canonicalBaseObjId;
    }
    if (const uint32_t existing =
            graph->getOffsetObject(canonicalBaseObjId, totalOffset)) {
      if (normalized.traversesArray) {
        SVFG::ObjectInfo arrayInfo;
        arrayInfo.isArray = true;
        graph->updateObjectInfo(existing, arrayInfo);
      }
      return existing;
    }

    uint32_t fieldObjId = queryAserFieldObject();
    if (svfgDebugEnabled()) {
      auto label = [&](uint32_t id) -> std::string {
        auto it = graph->getObjectDebugMap().find(id);
        return it == graph->getObjectDebugMap().end() ? std::string("<none>")
                                                      : it->second;
      };
      llvm::errs() << "  [svfg] query=" << fieldObjId << "[" << label(fieldObjId)
                   << "] base=" << canonicalBaseObjId << " off=" << totalOffset
                   << "\n";
    }
    // The auxiliary analysis may collapse an array to its base. Reusing
    // that ID here would overwrite the base's metadata with a member offset
    // and conflate every member's initializer with that field.
    if (fieldObjId == canonicalBaseObjId)
      fieldObjId = 0;
    // Objects materialized directly from PTA points-to sets become their own
    // base (baseObjId == objId) because their allocation-site value alone does
    // not say which field they represent.  When the GEP query above identifies
    // such an object as the field at `totalOffset`, adopt it instead of
    // synthesizing a second object for the same location.  Reject objects that
    // are already bound to another base/offset, or that are field-insensitive.
    if (const auto *existing = graph->getObjectInfo(fieldObjId)) {
      const bool isUnbound =
          existing->baseObjId == 0 || existing->baseObjId == fieldObjId;
      if ((!isUnbound && existing->baseObjId != canonicalBaseObjId) ||
          (existing->hasFieldOffset && existing->fieldOffset != totalOffset) ||
          existing->isFieldInsensitive)
        fieldObjId = 0;
    }
    if (fieldObjId == 0)
      fieldObjId = allocateObjectId();
    SVFG::ObjectInfo info;
    if (const SVFG::ObjectInfo *baseInfo =
            graph->getObjectInfo(canonicalBaseObjId))
      info = *baseInfo;
    info.baseObjId = canonicalBaseObjId;
    info.fieldOffset = totalOffset;
    info.hasFieldOffset = true;
    info.isArray = info.isArray || normalized.traversesArray;
    graph->setObjectInfo(fieldObjId, info);
    graph->setObjectValue(fieldObjId, gep);
    graph->setObjectBase(fieldObjId, canonicalBaseObjId);
    graph->setObjectOffset(fieldObjId, totalOffset);
    graph->setObjectDebug(
        fieldObjId, "FIELD(" + std::to_string(canonicalBaseObjId) + "," +
                        std::to_string(totalOffset) + ")");
    graph->setOffsetObject(canonicalBaseObjId, totalOffset, fieldObjId);
    return fieldObjId;
  }

  // Early return if PTA is unavailable
  if (!config.usePointerAnalysis || !ptaSolverWrapper ||
      !ptaSolverWrapper->solver)
    return baseObjId;

  // GEP with non-constant indices falls back to base object (array element
  // tracking)
  if (!hasConstantIndices) {
    // Arrays: treat as field-insensitive when indices are symbolic.
    return getOrCreateFIObjId(canonicalBaseObjId);
  }

  auto it = objIdToPTAObject.find(canonicalBaseObjId);
  if (it == objIdToPTAObject.end())
    return baseObjId;

  const FSObjectTy *baseObj = static_cast<const FSObjectTy *>(it->second);
  if (!baseObj)
    return baseObjId;

  ObjNodeTy *objNode = baseObj->getObjNode();
  if (!objNode)
    return 0;

  CGNodeBase<NoCtx> *fieldNode = nullptr;
  switch (ptaSolverWrapper->kind) {
  case SolverWrapper::SolverKind::Wave: {
    auto *solver = static_cast<CIWaveSolver *>(ptaSolverWrapper->solver);
    if (solver)
      fieldNode = LMT::indexObjectForClients(solver->getLangModelForClients(),
                                             objNode, gep);
    break;
  }
  case SolverWrapper::SolverKind::Deep: {
    auto *solver = static_cast<CIDeepSolver *>(ptaSolverWrapper->solver);
    if (solver)
      fieldNode = LMT::indexObjectForClients(solver->getLangModelForClients(),
                                             objNode, gep);
    break;
  }
  case SolverWrapper::SolverKind::Basic: {
    auto *solver = static_cast<CIBasicSolver *>(ptaSolverWrapper->solver);
    if (solver)
      fieldNode = LMT::indexObjectForClients(solver->getLangModelForClients(),
                                             objNode, gep);
    break;
  }
  }
  if (!fieldNode)
    return 0;
  auto *fieldObjNode = static_cast<ObjNodeTy *>(fieldNode);
  if (!fieldObjNode)
    return 0;
  const FSObjectTy *fieldObj = fieldObjNode->getObject();
  if (!fieldObj)
    return 0;

  auto cached = ptaObjectToObjId.find(fieldObj);
  if (cached != ptaObjectToObjId.end()) {
    if (graph) {
      graph->setObjectValue(cached->second, gep);
      graph->setObjectBase(cached->second, canonicalBaseObjId);
    }
    return cached->second;
  }

  // Create a new objId for the field object if needed.
  SVFGNodeBS tmp = convertPTAObjectsToObjIDs({fieldObj}, true);
  if (tmp.empty())
    return 0;
  const uint32_t objId = *tmp.begin();
  if (graph) {
    graph->setObjectValue(objId, gep);
    graph->setObjectBase(objId, canonicalBaseObjId);
  }
  return objId;
}

uint32_t SVFGBuilder::getOrCreateFIObjId(uint32_t baseObjId) {
  if (baseObjId == 0)
    return 0;
  SVFG *graph = getActiveSVFG();
  if (graph && graph->isUnknownObject(baseObjId))
    return baseObjId;

  const uint32_t canonicalBaseObjId = getCanonicalBaseObjId(baseObjId);
  auto it = baseObjToFIObjId.find(canonicalBaseObjId);
  if (it != baseObjToFIObjId.end())
    return it->second;
  if (graph && graph->isFieldInsensitiveObject(baseObjId) &&
      canonicalBaseObjId != baseObjId) {
    baseObjToFIObjId[canonicalBaseObjId] = baseObjId;
    return baseObjId;
  }
  const uint32_t fiObjId = allocateObjectId();
  baseObjToFIObjId[canonicalBaseObjId] = fiObjId;
  if (graph) {
    SVFG::ObjectInfo baseUpdate;
    baseUpdate.isFieldInsensitive = true;
    baseUpdate.baseObjId = canonicalBaseObjId;
    graph->updateObjectInfo(canonicalBaseObjId, baseUpdate);

    SVFG::ObjectInfo info;
    if (const auto *baseInfo = graph->getObjectInfo(canonicalBaseObjId))
      info = *baseInfo;
    info.isFieldInsensitive = true;
    info.baseObjId = canonicalBaseObjId;
    graph->setObjectInfo(fiObjId, info);
    const Value *val = graph->getObjectValue(canonicalBaseObjId);
    if (val)
      graph->setObjectValue(fiObjId, val);
    std::string label = "FI_OBJ(" + std::to_string(canonicalBaseObjId) + ")";
    graph->setObjectDebug(fiObjId, std::move(label));
  }
  return fiObjId;
}

uint32_t SVFGBuilder::getOrCreateUnknownObjId() {
  if (unknownObjId != 0)
    return unknownObjId;
  unknownObjId = allocateObjectId();
  if (SVFG *graph = getActiveSVFG()) {
    graph->setObjectDebug(unknownObjId, "ANY_OBJECT");
    SVFG::ObjectInfo info;
    info.isUnknown = true;
    graph->setObjectInfo(unknownObjId, info);
  }
  return unknownObjId;
}

uint32_t SVFGBuilder::allocateObjectId() {
  uint32_t objId;
  if (SVFG *graph = getActiveSVFG()) {
    objId = graph->allocateObjectId();
  } else {
    objId = nextObjId;
  }
  if (objId >= nextObjId)
    nextObjId = objId + 1;
  return objId;
}

uint32_t SVFGBuilder::getUnknownObjId() { return getOrCreateUnknownObjId(); }

std::vector<const void *> SVFGBuilder::getPointsToSet(const Value *ptr) {
  std::vector<const FSObjectTy *> ptsResult;
  std::vector<const void *> result;

  if (!config.usePointerAnalysis || !ptaSolverWrapper ||
      !ptaSolverWrapper->solver) {
    // Conservative fallback: return all known memory regions
    // This is a sound but imprecise approximation
    for (auto &p : allocaToMemReg) {
      // Note: We can't create actual FSObject pointers here without PTA
      // So we return empty set, which will be handled conservatively by callers
    }
    for (auto &p : heapAllocToMemReg) {
      // Same for heap allocations
    }
    return result;
  }

  // Use AserPTA to get points-to set
  switch (ptaSolverWrapper->kind) {
  case SolverWrapper::SolverKind::Wave: {
    auto *solver = static_cast<CIWaveSolver *>(ptaSolverWrapper->solver);
    if (solver)
      solver->getPointsTo(nullptr, ptr, ptsResult);
    break;
  }
  case SolverWrapper::SolverKind::Deep: {
    auto *solver = static_cast<CIDeepSolver *>(ptaSolverWrapper->solver);
    if (solver)
      solver->getPointsTo(nullptr, ptr, ptsResult);
    break;
  }
  case SolverWrapper::SolverKind::Basic: {
    auto *solver = static_cast<CIBasicSolver *>(ptaSolverWrapper->solver);
    if (solver)
      solver->getPointsTo(nullptr, ptr, ptsResult);
    break;
  }
  }

  // Convert to void* vector for opaque interface.
  result.reserve(ptsResult.size());
  for (const auto *obj : ptsResult) {
    result.push_back(static_cast<const void *>(obj));
  }

  if (result.empty() && ptr->getType()->isPointerTy()) {
    const Value *base = ptr->stripPointerCasts();
    const bool isKnownAddressTaken =
        isa<AllocaInst>(base) || isa<GlobalVariable>(base) ||
        (isa<Instruction>(base) && isHeapAllocation(cast<Instruction>(base)));
    if (isKnownAddressTaken) {
      // Return empty — callers check for empty and create unknownObjId nodes.
      // (The unknownObjId sentinel is created lazily by
      // getOrCreateUnknownObjId.) Returning empty here is correct: callers
      // already handle the empty case by calling getOrCreateUnknownObjId(). The
      // old bug was that the no-PTA fallback returned empty AND callers did
      // nothing with it. Now that callers handle empty correctly (Bug #5 was in
      // the no-PTA branch), we just return empty and let callers do the right
      // thing.
    }
  }

  return result;
}

SVFGNodeBS SVFGBuilder::getPointsToObjIDs(const Value *ptr, bool keepFunctions) {
  if (!config.usePointerAnalysis || !ptaSolverWrapper ||
      !ptaSolverWrapper->solver) {
    return {};
  }

  static thread_local std::vector<const FSObjectTy *> ptsResult;
  ptsResult.clear();
  switch (ptaSolverWrapper->kind) {
  case SolverWrapper::SolverKind::Wave: {
    auto *solver = static_cast<CIWaveSolver *>(ptaSolverWrapper->solver);
    if (solver)
      solver->getPointsTo(nullptr, ptr, ptsResult);
    break;
  }
  case SolverWrapper::SolverKind::Deep: {
    auto *solver = static_cast<CIDeepSolver *>(ptaSolverWrapper->solver);
    if (solver)
      solver->getPointsTo(nullptr, ptr, ptsResult);
    break;
  }
  case SolverWrapper::SolverKind::Basic: {
    auto *solver = static_cast<CIBasicSolver *>(ptaSolverWrapper->solver);
    if (solver)
      solver->getPointsTo(nullptr, ptr, ptsResult);
    break;
  }
  }
  if (ptsResult.empty())
    return {};

  static thread_local std::vector<const void *> voidScratch;
  voidScratch.clear();
  voidScratch.reserve(ptsResult.size());
  for (const auto *obj : ptsResult)
    voidScratch.push_back(static_cast<const void *>(obj));
  return convertPTAObjectsToObjIDs(voidScratch, keepFunctions);
}

std::vector<const Function *>
SVFGBuilder::getIndirectCallTargets(const CallBase *call) {
  if (call) {
    auto cacheIt = indirectCallTargetsCache.find(call);
    if (cacheIt != indirectCallTargetsCache.end())
      return cacheIt->second;
  }
  std::vector<const Function *> targets;

  if (!config.usePointerAnalysis || !ptaSolverWrapper ||
      !ptaSolverWrapper->solver)
    return targets;

  if (const Function *directCallee =
          call ? call->getCalledFunction() : nullptr) {
    if (!directCallee->isDeclaration())
      targets.push_back(directCallee);
    return targets;
  }
  if (call) {
    if (const Value *called = call->getCalledOperand()) {
      if (const Function *directTarget =
              dyn_cast<Function>(called->stripPointerCasts())) {
        if (!directTarget->isDeclaration())
          targets.push_back(directTarget);
        return targets;
      }
    }
  }

  auto addUniqueTarget = [&](const Function *F) {
    if (!F)
      return;
    if (std::find(targets.begin(), targets.end(), F) == targets.end())
      targets.push_back(F);
  };

  auto collectResolvedTargets = [&](auto *solver) {
    if (!solver || !call)
      return;
    if (const auto *indCS =
            solver->getInDirectCallSite(nullptr, cast<Instruction>(call))) {
      for (const Function *F : indCS->getResolvedTarget())
        addUniqueTarget(F);
    }
  };

  switch (ptaSolverWrapper->kind) {
  case SolverWrapper::SolverKind::Wave:
    collectResolvedTargets(
        static_cast<CIWaveSolver *>(ptaSolverWrapper->solver));
    break;
  case SolverWrapper::SolverKind::Deep:
    collectResolvedTargets(
        static_cast<CIDeepSolver *>(ptaSolverWrapper->solver));
    break;
  case SolverWrapper::SolverKind::Basic:
    collectResolvedTargets(
        static_cast<CIBasicSolver *>(ptaSolverWrapper->solver));
    break;
  }

  if (targets.empty()) {
    const Value *calledVal = call->getCalledOperand();
    if (!calledVal || !calledVal->getType()->isPointerTy())
      return targets;

    // Get points-to set of the called value
    std::vector<const void *> ptsVoid = getPointsToSet(calledVal);
    std::vector<const FSObjectTy *> pts;
    pts.reserve(ptsVoid.size());
    for (const void *v : ptsVoid) {
      pts.push_back(static_cast<const FSObjectTy *>(v));
    }

    // Filter for Function pointers
    // In AserPTA, function objects have getValue() that returns the Function*.
    for (const FSObjectTy *obj : pts) {
      if (!obj)
        continue;

      const Value *val = obj->getValue();
      if (!val)
        continue;

      if (const Function *F = dyn_cast<Function>(val))
        addUniqueTarget(F);

      if (val->getType()->isPointerTy()) {
        if (dyn_cast<FunctionType>(val->getType()->getPointerElementType())) {
          if (const Function *F = dyn_cast<Function>(val->stripPointerCasts()))
            addUniqueTarget(F);
        }
      }
    }

    // Conservative field-sensitive fallback for struct/array-held function
    // pointers.
    if (const LoadInst *load = dyn_cast<LoadInst>(calledVal)) {
      const Value *srcPtr = load->getPointerOperand();
      std::vector<const void *> srcPtsVoid = getPointsToSet(srcPtr);
      for (const void *v : srcPtsVoid) {
        const FSObjectTy *srcObj = static_cast<const FSObjectTy *>(v);
        if (!srcObj)
          continue;

        const Value *srcVal = srcObj->getValue();
        if (srcVal && srcVal->getType()->isPointerTy()) {
          if (const Function *F =
                  dyn_cast<Function>(srcVal->stripPointerCasts()))
            addUniqueTarget(F);
        }
      }
    }

    if (targets.empty()) {
      if (const Function *F =
              dyn_cast<Function>(calledVal->stripPointerCasts()))
        addUniqueTarget(F);
    }
  }

  // Recover field-initialized function pointers when the auxiliary solver
  // loses the aggregate field object. Match the source aggregate type and
  // normalized byte offset, rather than just the final field number.
  if (targets.empty() && call) {
    const auto *calledLoad = dyn_cast<LoadInst>(call->getCalledOperand());
    const auto *callGep =
        calledLoad ? dyn_cast<GEPOperator>(calledLoad->getPointerOperand())
                   : nullptr;
    const NormalizedGepOffset callAccess = callGep
                                               ? getNormalizedGepOffset(
                                                     callGep,
                                                     call->getModule()
                                                         ->getDataLayout())
                                               : NormalizedGepOffset{};
    if (callGep && callAccess.valid) {
      const Module *module = call->getModule();
      Type *aggregateType = callGep->getSourceElementType();
      auto basesMayAlias = [&](const Value *lhs, const Value *rhs) {
        const std::vector<const void *> left = getPointsToSet(lhs);
        const std::vector<const void *> right = getPointsToSet(rhs);
        if (left.empty() || right.empty())
          return true;
        std::unordered_set<const void *> leftObjects(left.begin(), left.end());
        return std::any_of(right.begin(), right.end(), [&](const void *object) {
          return leftObjects.count(object) != 0;
        });
      };
      const Value *callBase = callGep->getPointerOperand();
      for (const GlobalVariable &global : module->globals()) {
        if (!global.hasInitializer() || global.getValueType() != aggregateType)
          continue;
        if (!basesMayAlias(callBase, &global))
          continue;
        const auto *aggregate = dyn_cast<ConstantStruct>(global.getInitializer());
        auto *structure = dyn_cast<StructType>(aggregateType);
        if (!aggregate || !structure)
          continue;
        const StructLayout *layout = module->getDataLayout().getStructLayout(
            structure);
        for (unsigned field = 0; field < aggregate->getNumOperands(); ++field) {
          if (layout->getElementOffset(field) != callAccess.offset)
            continue;
          const auto *target = dyn_cast<Function>(
              aggregate->getOperand(field)->stripPointerCasts());
          if (target && !target->isDeclaration() &&
              target->getFunctionType() == call->getFunctionType())
            addUniqueTarget(target);
        }
      }
      for (const Function &function : *module) {
        for (const BasicBlock &block : function) {
          for (const Instruction &instruction : block) {
            const auto *store = dyn_cast<StoreInst>(&instruction);
            const auto *storeGep =
                store ? dyn_cast<GEPOperator>(store->getPointerOperand())
                      : nullptr;
            const NormalizedGepOffset storeAccess =
                getNormalizedGepOffset(storeGep, module->getDataLayout());
            if (!storeGep || !storeAccess.valid ||
                storeGep->getSourceElementType() != aggregateType ||
                storeAccess.offset != callAccess.offset)
              continue;
            if (!basesMayAlias(callBase, storeGep->getPointerOperand()))
              continue;
            const auto *target = dyn_cast<Function>(
                store->getValueOperand()->stripPointerCasts());
            if (target && !target->isDeclaration() &&
                target->getFunctionType() == call->getFunctionType())
              addUniqueTarget(target);
          }
        }
      }
    }
  }

  if (svfg && call && !call->getCalledFunction()) {
    for (const Function *target : targets)
      svfg->addCalleeToIndCallSite(target, call);
  }
  if (call)
    indirectCallTargetsCache.try_emplace(call, targets);

  return targets;
}

std::optional<bool> SVFGBuilder::isIndirectCallTargetAllowed(
    const CallBase *call, const Function *target) {
  if (!config.usePointerAnalysis || !ptaSolverWrapper ||
      !ptaSolverWrapper->solver)
    return std::nullopt;
  const auto targets = getIndirectCallTargets(call);
  return std::find(targets.begin(), targets.end(), target) != targets.end();
}

bool SVFGBuilder::isHeapAllocation(const Instruction *inst) const {
  if (!inst)
    return false;

  if (const CallBase *call = dyn_cast<CallBase>(inst)) {
    if (const Value *calledOperand = call->getCalledOperand()) {
      if (isAllocationFn(calledOperand, nullptr))
        return true;
    }
    if (const Function *callee = call->getCalledFunction()) {
      if (isAllocationFn(callee, nullptr))
        return true;
      StringRef name = callee->getName();
      if (name == "malloc" || name == "calloc" || name == "aligned_alloc" ||
          name == "valloc" || name == "memalign" || name == "_Znwm" ||
          name == "_Znam" || name == "_Znwj" || name == "_Znaj")
        return true;
    }
  }

  return false;
}

bool SVFGBuilder::isAddressTakenPointer(const Value *ptr) const {
  if (!ptr || !ptr->getType()->isPointerTy())
    return false;

  const Value *base = ptr->stripPointerCasts();
  while (const auto *gep = dyn_cast<GEPOperator>(base))
    base = gep->getPointerOperand()->stripPointerCasts();
  if (isa<AllocaInst>(base) || isa<GlobalVariable>(base))
    return true;
  if (const auto *arg = dyn_cast<Argument>(base)) {
    auto it = argToMemRegs.find(arg);
    return it != argToMemRegs.end() && !it->second.empty();
  }
  if (const auto *inst = dyn_cast<Instruction>(base)) {
    if (isHeapAllocation(inst))
      return true;
  }

  // Without pointer analysis, be conservative for memory SSA: treat pointers
  // appearing in memory operations as address-taken so DDA has a sound
  // (wildcard-guarded) memory value-flow to traverse.
  if (!config.usePointerAnalysis || !ptaSolverWrapper ||
      !ptaSolverWrapper->solver)
    return true;

  // A preliminary PTA empty set is not proof that a load/store operand is not
  // memory-backed. In particular, the auxiliary AserPTA can miss values
  // loaded through spilled parameters or global ConstantExpr fields. Keep the
  // access and let MemorySSA assign a wildcard region when no object is known;
  // dropping it here would make exhaustive flow-sensitive analysis unsound.
  return true;
}

bool SVFGBuilder::mayAliasMemoryNodes(const MSSASVFGNode *lhs,
                                      const MSSASVFGNode *rhs) const {
  if (!lhs || !rhs)
    return false;

  if (lhs->getMemReg() != 0 && rhs->getMemReg() != 0 &&
      lhs->getMemReg() == rhs->getMemReg())
    return true;

  static const SVFGNodeBS kEmpty;
  const SVFGNodeBS *lhsPtr = lhs->getPointsTo();
  const SVFGNodeBS *rhsPtr = rhs->getPointsTo();
  const SVFGNodeBS &lhsPts = lhsPtr ? *lhsPtr : kEmpty;
  const SVFGNodeBS &rhsPts = rhsPtr ? *rhsPtr : kEmpty;

  if (lhsPts.empty() || rhsPts.empty())
    return !config.usePointerAnalysis;

  if (unknownObjId != 0 &&
      (lhsPts.count(unknownObjId) != 0 || rhsPts.count(unknownObjId) != 0))
    return true;

  return lhsPts.intersects(rhsPts);
}

uint32_t SVFGBuilder::createMemRegVerNode(uint32_t memReg, uint32_t version,
                                          const ICFGNode *icfgNode) {
  MemRegVer mrv{memReg, version};
  auto it = memRegVerToNode.find(mrv);
  if (it != memRegVerToNode.end()) {
    return it->second;
  }

  uint32_t nodeId = nextNode();
  SVFGNodeBS pts;

  // Get points-to information from the memory region
  // Find the alloca or heap allocation that created this region
  const AllocaInst *alloca = nullptr;
  auto allocaIt = memRegToAlloca.find(memReg);
  if (allocaIt != memRegToAlloca.end())
    alloca = allocaIt->second;

  if (alloca) {
    pts = getPointsToObjIDs(alloca);
  }

  auto *phiNode =
      new IntraMSSAPhiSVFGNode(nodeId, icfgNode, memReg, version, pts);
  svfg->addNode(phiNode);
  memRegVerToNode[mrv] = nodeId;

  return nodeId;
}

uint32_t SVFGBuilder::createMemoryPHI(uint32_t memReg, const BasicBlock *bb) {
  // Create a memory PHI node at a control flow merge point
  // This is called when multiple definitions of a memory region reach a basic
  // block

  // Check if PHI already exists for this memory region at this block
  auto phiIt = bbToMemPhi[bb].find(memReg);
  if (phiIt != bbToMemPhi[bb].end()) {
    return phiIt->second;
  }

  uint32_t nodeId = nextNode();
  const Function *F = bb->getParent();
  // Use per-function versioning to avoid collisions across functions
  uint32_t version = nextVersion(F, memReg);
  SVFGNodeBS pts;

  // Get points-to set from the function entry def for this memory region.
  for (uint32_t formalInId : funcEntryChi[F]) {
    SVFGNode *formalInNode = svfg->getNode(formalInId);
    if (auto *formalIn = dyn_cast<FormalInSVFGNode>(formalInNode)) {
      if (formalIn->getMemReg() == memReg) {
        pts = formalIn->getDefSVFVars();
        break;
      }
    }
  }

  // Find ICFG node for this basic block
  const ICFGNode *icfgNode = findICFGNodeForBlock(icfg, bb);

  auto *phiNode =
      new IntraMSSAPhiSVFGNode(nodeId, icfgNode, memReg, version, pts);
  svfg->addNode(phiNode);
  bbToMemPhi[bb][memReg] = nodeId;

  return nodeId;
}

bool SVFGBuilder::updateSVFG(SVFG *existingSVFG) {
  if (!existingSVFG || !icfg) {
    return false;
  }

  // For semantic fidelity we rebuild the graph and atomically swap contents.
  std::unique_ptr<SVFG> rebuilt(build(icfg, config));
  if (!rebuilt) {
    return false;
  }
  existingSVFG->swapWith(*rebuilt);
  lastBuiltSVFG = existingSVFG;
  return true;
}

void SVFGBuilder::updateMemorySSAEdges(SVFG *svfg) {
  if (!svfg || !config.buildMSSA) {
    return;
  }

  // Keep update behavior semantically equivalent to the full builder.
  (void)updateSVFG(svfg);
}

bool SVFGBuilder::mayModifyMemory(const Function *F) {
  if (!F)
    return true;
  auto cached = mayModifyCache.find(F);
  if (cached != mayModifyCache.end())
    return cached->second;
  std::unordered_set<const Function *> visited;
  const bool result = mayModifyMemory(F, visited);
  mayModifyCache.emplace(F, result);
  return result;
}

bool SVFGBuilder::mayReadMemory(const Function *F) {
  if (!F)
    return true;
  auto cached = mayReadCache.find(F);
  if (cached != mayReadCache.end())
    return cached->second;
  std::unordered_set<const Function *> visited;
  const bool result = mayReadMemory(F, visited);
  mayReadCache.emplace(F, result);
  return result;
}

bool SVFGBuilder::mayReadMemory(const Function *F,
                                std::unordered_set<const Function *> &visited) {
  if (!F)
    return true;
  if (!visited.insert(F).second) {
    // Break recursion cycles conservatively.
    return true;
  }

  if (F->doesNotAccessMemory() || F->hasFnAttribute(Attribute::ReadNone))
    return false;
  if (F->hasFnAttribute(Attribute::WriteOnly))
    return false;

  if (F->isDeclaration()) {
    return true;
  }

  for (const BasicBlock &bb : *F) {
    for (const Instruction &inst : bb) {
      if (isa<LoadInst>(&inst) || isa<AtomicRMWInst>(&inst) ||
          isa<AtomicCmpXchgInst>(&inst)) {
        return true;
      }

      if (const auto *call = dyn_cast<CallBase>(&inst)) {
        if (const auto *intrinsic = dyn_cast<IntrinsicInst>(call)) {
          switch (intrinsic->getIntrinsicID()) {
          case Intrinsic::dbg_value:
          case Intrinsic::dbg_declare:
          case Intrinsic::dbg_label:
          case Intrinsic::lifetime_start:
          case Intrinsic::lifetime_end:
          case Intrinsic::invariant_start:
          case Intrinsic::invariant_end:
          case Intrinsic::memset:
            continue;
          default:
            return true;
          }
        }

        const Function *callee = call->getCalledFunction();
        if (!callee)
          return true;
        if (mayReadMemory(callee, visited))
          return true;
      }
    }
  }

  return false;
}

bool SVFGBuilder::mayModifyMemory(
    const Function *F, std::unordered_set<const Function *> &visited) {
  if (!F)
    return true; // Conservative: assume unknown functions modify memory
  if (!visited.insert(F).second) {
    // Break recursion cycles conservatively.
    return true;
  }

  // External/declaration functions: check LLVM attributes
  if (F->isDeclaration()) {
    // Check LLVM function attributes for memory behavior
    if (F->onlyReadsMemory()) {
      return false; // Known to only read memory
    }
    if (F->doesNotAccessMemory()) {
      return false; // Known to not access memory
    }
    // Conservative: assume external functions may modify memory
    // unless explicitly marked otherwise
    return true;
  }

  // For defined functions, check if they have any store instructions
  // or calls that might modify memory
  for (const BasicBlock &bb : *F) {
    for (const Instruction &inst : bb) {
      // Check for store instructions
      if (isa<StoreInst>(&inst)) {
        return true;
      }

      // Check for atomic operations that modify memory
      if (isa<AtomicRMWInst>(&inst) || isa<AtomicCmpXchgInst>(&inst)) {
        return true;
      }

      // Check for calls that might modify memory
      if (const CallBase *call = dyn_cast<CallBase>(&inst)) {
        // Skip LLVM intrinsics that don't modify memory
        if (const IntrinsicInst *intrinsic = dyn_cast<IntrinsicInst>(call)) {
          Intrinsic::ID id = intrinsic->getIntrinsicID();
          switch (id) {
          case Intrinsic::dbg_value:
          case Intrinsic::dbg_declare:
          case Intrinsic::dbg_label:
          case Intrinsic::lifetime_start:
          case Intrinsic::lifetime_end:
          case Intrinsic::invariant_start:
          case Intrinsic::invariant_end:
            continue; // These don't modify memory
          default:
            // Other intrinsics might modify memory
            return true;
          }
        }

        const Function *callee = call->getCalledFunction();
        if (!callee) {
          // Indirect call - conservative: assume it might modify
          return true;
        }

        if (callee->isDeclaration()) {
          // External function - check attributes
          if (callee->onlyReadsMemory() || callee->doesNotAccessMemory()) {
            continue; // Known to not modify memory
          }
          // Conservative: assume it might modify
          return true;
        }

        // Recursive check: if callee modifies memory, so does caller
        if (mayModifyMemory(callee, visited)) {
          return true;
        }
      }
    }
  }

  return false;
}

std::vector<const Function *> SVFGBuilder::getRootFunctionsFromICFG() const {
  std::vector<const Function *> roots;
  if (!icfg)
    return roots;
  const GlobalInitBlockNode *globalInit =
      const_cast<ICFG *>(icfg)->getGlobalInitICFGNode();
  if (!globalInit)
    return roots;
  std::unordered_set<const Function *> seen;
  for (const ICFGEdge *edge : globalInit->getOutEdges()) {
    const ICFGNode *dst = edge ? edge->getDstNode() : nullptr;
    const auto *entry = dyn_cast_or_null<FunEntryBlockNode>(dst);
    const Function *F = entry ? entry->getFunction() : nullptr;
    if (F && seen.insert(F).second)
      roots.push_back(F);
  }
  return roots;
}

static bool isAliasValidationCall(const CallBase *call) {
  const Function *callee = call ? call->getCalledFunction() : nullptr;
  if (!callee)
    return false;
  const StringRef name = callee->getName();
  return name == "__aser_alias__" || name == "__aser_no_alias__" ||
         name.startswith("EXPECTEDFAIL_MAYALIAS") ||
         name.startswith("EXPECTEDFAIL_NOALIAS");
}

bool SVFGBuilder::callMayReadMemory(const CallBase *call) {
  if (!call)
    return true;
  if (isAliasValidationCall(call))
    return false;

  if (call->doesNotAccessMemory() || call->hasFnAttr(Attribute::ReadNone))
    return false;
  if (call->hasFnAttr(Attribute::WriteOnly))
    return false;

  if (const Function *callee = call->getCalledFunction()) {
    if (callee->doesNotAccessMemory() ||
        callee->hasFnAttribute(Attribute::ReadNone))
      return false;
    if (callee->hasFnAttribute(Attribute::WriteOnly))
      return false;
    if (!callee->isDeclaration())
      return mayReadMemory(callee);
  }

  return true;
}

bool SVFGBuilder::callMayModifyMemory(const CallBase *call) {
  if (!call)
    return true;
  if (isAliasValidationCall(call))
    return false;

  if (call->doesNotAccessMemory() || call->onlyReadsMemory() ||
      call->hasFnAttr(Attribute::ReadNone) ||
      call->hasFnAttr(Attribute::ReadOnly)) {
    return false;
  }

  if (const Function *callee = call->getCalledFunction()) {
    if (callee->doesNotAccessMemory() || callee->onlyReadsMemory() ||
        callee->hasFnAttribute(Attribute::ReadNone) ||
        callee->hasFnAttribute(Attribute::ReadOnly)) {
      return false;
    }
    if (!callee->isDeclaration())
      return mayModifyMemory(callee);
  }

  return true;
}

// A pointer specification describes memory effects separately from passing
// pointer values. Unknown declarations retain the conservative fallback.
static bool specAccessesArgument(const lotus::FunctionSpec &spec,
                                 unsigned argument, bool write) {
  auto matches = [&](const lotus::ValueSelector &selector) {
    return (selector.kind == lotus::SelectorKind::Arg &&
            selector.index == static_cast<int>(argument)) ||
           (selector.kind == lotus::SelectorKind::AfterArg &&
            static_cast<int>(argument) > selector.index);
  };
  for (const auto &effect : spec.modref)
    if (effect.op == (write ? lotus::SpecOpKind::Mod : lotus::SpecOpKind::Ref) &&
        matches(effect.target))
      return true;
  for (const auto &effect : spec.copies) {
    const auto &selector = write ? effect.dst : effect.src;
    const auto qualifier = write ? effect.dstQualifier : effect.srcQualifier;
    if (qualifier != lotus::QualifierKind::Value && matches(selector))
      return true;
  }
  return false;
}

bool SVFGBuilder::callArgMayReadMemory(const CallBase *call,
                                       unsigned argNo) const {
  if (!call)
    return true;
  if (call->paramHasAttr(argNo, Attribute::ReadNone) ||
      call->paramHasAttr(argNo, Attribute::WriteOnly)) {
    return false;
  }
  if (config.pointerOnly && externalSpecs) {
    const Function *callee = call->getCalledFunction();
    if (callee && callee->isDeclaration()) {
      if (const auto *spec =
              externalSpecs->getAPISpec().get(callee->getName().str()))
        return specAccessesArgument(*spec, argNo, false);
    }
  }
  return true;
}

bool SVFGBuilder::callArgMayModifyMemory(const CallBase *call,
                                         unsigned argNo) const {
  if (!call)
    return true;
  if (call->paramHasAttr(argNo, Attribute::ReadNone) ||
      call->paramHasAttr(argNo, Attribute::ReadOnly)) {
    return false;
  }
  if (config.pointerOnly && externalSpecs) {
    const Function *callee = call->getCalledFunction();
    if (callee && callee->isDeclaration()) {
      if (const auto *spec =
              externalSpecs->getAPISpec().get(callee->getName().str()))
        return specAccessesArgument(*spec, argNo, true);
    }
  }
  return true;
}

bool SVFGBuilder::canTypeContainPointer(const Type *T) {
  if (!T)
    return false;
  if (T->isPointerTy())
    return true;
  if (const auto *AT = dyn_cast<ArrayType>(T))
    return canTypeContainPointer(AT->getElementType());
  if (const auto *ST = dyn_cast<StructType>(T)) {
    for (const auto *elem : ST->elements()) {
      if (canTypeContainPointer(elem))
        return true;
    }
    return false;
  }
  return false;
}

uint32_t SVFGBuilder::nextVersion(const Function *F, uint32_t memReg) {
  uint32_t &version = memRegVersion[F][memReg];
  const uint32_t current = version;

  if (version != std::numeric_limits<uint32_t>::max()) {
    ++version;
  }

  // Optional cap: callers can request a finite cap; default is unbounded.
  if (config.maxSSAVersion != std::numeric_limits<uint32_t>::max() &&
      version > config.maxSSAVersion) {
    version = config.maxSSAVersion;
  }

  return current;
}
