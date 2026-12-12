/*
 * Copyright 2026 Lotus contributors
 */
#include "Analysis/Loop/Dependence/LoopDependenceBuilder.h"

#include "Alias/Infrastructure/Spec/AliasSpecManager.h"
#include "Analysis/CFG/Dominator.h"
#include "Analysis/Loop/Dependence/LoopCarriedDependencies.h"
#include "Analysis/Loop/LoopEnvironment.h"
#include "Analysis/Loop/Memory/LoopIterationSpaceAnalysis.h"
#include "Analysis/Loop/Memory/MemoryCloningAnalysis.h"
#include "Analysis/Loop/Scalar/InductionVariables.h"
#include "Analysis/Loop/Scalar/LoopInvariants.h"
#include "IR/PDG/Core/Graph.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/ModuleSlotTracker.h"
#include "llvm/Support/raw_ostream.h"

#include <algorithm>
#include <cassert>
#include <string>

namespace lotus {
namespace analysis {
namespace loop {

namespace {

using ReachableBBMap =
    llvm::DenseMap<llvm::BasicBlock *, llvm::SmallPtrSet<llvm::BasicBlock *, 16>>;

bool canInstructionReachWithinSameIteration(const LoopStructure *loopStructure,
                                            llvm::Instruction *from,
                                            llvm::Instruction *to,
                                            ReachableBBMap &reachCache) {
  if (loopStructure == nullptr || from == nullptr || to == nullptr) {
    return false;
  }
  if (!loopStructure->isIncluded(from) || !loopStructure->isIncluded(to)) {
    return false;
  }

  auto *fromBB = from->getParent();
  auto *toBB = to->getParent();
  if (fromBB == toBB) {
    return from != to && from->comesBefore(to);
  }

  auto cacheIt = reachCache.find(fromBB);
  if (cacheIt == reachCache.end()) {
    auto &reachable = reachCache[fromBB];
    llvm::SmallVector<llvm::BasicBlock *, 16> worklist;
    worklist.push_back(fromBB);
    auto *header = loopStructure->getHeader();

    while (!worklist.empty()) {
      auto *current = worklist.pop_back_val();
      for (auto *succ : llvm::successors(current)) {
        if (!loopStructure->isIncluded(succ) || succ == header) {
          continue;
        }
        if (reachable.insert(succ).second) {
          worklist.push_back(succ);
        }
      }
    }
    return reachable.contains(toBB);
  }

  return cacheIt->second.contains(toBB);
}

bool isReadOnlyInstruction(const llvm::Instruction *instruction) {
  if (instruction == nullptr) {
    return false;
  }
  if (llvm::isa<llvm::LoadInst>(instruction)) {
    return true;
  }
  auto *call = llvm::dyn_cast<llvm::CallBase>(instruction);
  if (call == nullptr) {
    return !instruction->mayWriteToMemory();
  }
  return !call->mayWriteToMemory();
}

bool removeReadOnlyImportedMemoryDependences(LoopDependenceGraph &graph) {
  llvm::DenseSet<LoopDependenceEdge *> edgesToRemove;
  for (const auto &ownedEdge : graph.getOwnedEdgesRef()) {
    auto *edge = ownedEdge.get();
    if (edge->getKind() != LoopDependenceEdgeKind::Memory ||
        edge->getOrigin() != LoopDependenceEdgeOrigin::ImportedPDG) {
      continue;
    }

    auto *producer =
        llvm::dyn_cast_or_null<llvm::Instruction>(edge->getSrc()->getValue());
    auto *consumer =
        llvm::dyn_cast_or_null<llvm::Instruction>(edge->getDst()->getValue());
    if (producer == nullptr || consumer == nullptr) {
      continue;
    }

    if (edge->getMemoryKind() == LoopDependenceMemoryKind::ReadOnly ||
        (isReadOnlyInstruction(producer) && isReadOnlyInstruction(consumer))) {
      edge->setLoopCarried(false);
      edgesToRemove.insert(edge);
    }
  }

  if (edgesToRemove.empty()) {
    return false;
  }
  graph.removeEdges(edgesToRemove);
  return true;
}

bool removeLoopCarriedDependencesProvedDisjoint(
    LoopDependenceGraph &graph,
    LoopStructure *loopStructure,
    LoopIterationSpaceAnalysis &analysis) {
  llvm::DenseSet<LoopDependenceEdge *> edgesToRemove;
  ReachableBBMap reachCache;
  for (const auto &ownedEdge : graph.getOwnedEdgesRef()) {
    auto *edge = ownedEdge.get();
    if (!edge->isLoopCarried() ||
        edge->getKind() != LoopDependenceEdgeKind::Memory) {
      continue;
    }

    auto *from =
        llvm::dyn_cast_or_null<llvm::Instruction>(edge->getSrc()->getValue());
    auto *to =
        llvm::dyn_cast_or_null<llvm::Instruction>(edge->getDst()->getValue());
    if (from == nullptr || to == nullptr) {
      continue;
    }
    if (canInstructionReachWithinSameIteration(loopStructure, from, to,
                                               reachCache)) {
      continue;
    }
    if (!analysis
             .areInstructionsAccessingDisjointMemoryLocationsBetweenIterations(
                 from, to)) {
      continue;
    }

    edge->setLoopCarried(false);
    edgesToRemove.insert(edge);
  }

  if (edgesToRemove.empty()) {
    return false;
  }
  graph.removeEdges(edgesToRemove);
  return true;
}

bool isThreadSafeLibraryCall(llvm::CallBase *call) {
  if (call == nullptr) {
    return false;
  }
  auto *callee = call->getCalledFunction();
  if (callee == nullptr || !callee->empty()) {
    return false;
  }

  auto &specManager = LoopDependenceBuilder::getAliasSpecManager();
  if (specManager.isAllocator(callee) || specManager.isDeallocator(callee) ||
      specManager.getCategory(callee) ==
          lotus::alias::FunctionCategory::Reallocator) {
    return true;
  }

  llvm::StringRef name = callee->getName();
  return name == "malloc" || name == "calloc" || name == "realloc" ||
         name == "free";
}

bool isPseudoRandomValueGenerator(llvm::CallBase *call) {
  if (call == nullptr) {
    return false;
  }
  auto *callee = call->getCalledFunction();
  return callee != nullptr && callee->getName() == "rand";
}

bool removePRVGMemoryDependences(LoopDependenceGraph &graph) {
  llvm::DenseSet<LoopDependenceEdge *> edgesToRemove;
  for (const auto &ownedEdge : graph.getOwnedEdgesRef()) {
    auto *edge = ownedEdge.get();
    if (edge == nullptr || edge->getKind() != LoopDependenceEdgeKind::Memory) {
      continue;
    }

    auto *src =
        llvm::dyn_cast_or_null<llvm::CallBase>(edge->getSrc()->getValue());
    auto *dst =
        llvm::dyn_cast_or_null<llvm::CallBase>(edge->getDst()->getValue());
    if (!isPseudoRandomValueGenerator(src) &&
        !isPseudoRandomValueGenerator(dst)) {
      continue;
    }
    edge->setLoopCarried(false);
    edgesToRemove.insert(edge);
  }

  if (edgesToRemove.empty()) {
    return false;
  }
  graph.removeEdges(edgesToRemove);
  return true;
}

bool removeThreadSafeLibraryDependences(LoopDependenceGraph &graph) {
  llvm::DenseSet<LoopDependenceEdge *> edgesToRemove;
  for (const auto &ownedEdge : graph.getOwnedEdgesRef()) {
    auto *edge = ownedEdge.get();
    if (!edge->isLoopCarried() ||
        edge->getKind() != LoopDependenceEdgeKind::Memory) {
      continue;
    }

    auto *producer =
        llvm::dyn_cast_or_null<llvm::Instruction>(edge->getSrc()->getValue());
    auto *consumer =
        llvm::dyn_cast_or_null<llvm::Instruction>(edge->getDst()->getValue());
    if (producer == nullptr || consumer == nullptr || producer != consumer) {
      continue;
    }

    auto *call = llvm::dyn_cast<llvm::CallInst>(producer);
    if (!isThreadSafeLibraryCall(call)) {
      continue;
    }

    edge->setLoopCarried(false);
    edgesToRemove.insert(edge);
  }

  if (edgesToRemove.empty()) {
    return false;
  }
  graph.removeEdges(edgesToRemove);
  return true;
}

bool removeMemoryCloningNegatedDependences(LoopDependenceGraph &graph,
                                           MemoryCloningAnalysis &analysis) {
  llvm::DenseSet<LoopDependenceEdge *> edgesToRemove;
  for (const auto &ownedEdge : graph.getOwnedEdgesRef()) {
    auto *edge = ownedEdge.get();
    if (!edge->isLoopCarried() ||
        edge->getKind() != LoopDependenceEdgeKind::Memory) {
      continue;
    }

    auto *producer =
        llvm::dyn_cast_or_null<llvm::Instruction>(edge->getSrc()->getValue());
    auto *consumer =
        llvm::dyn_cast_or_null<llvm::Instruction>(edge->getDst()->getValue());
    if (producer == nullptr || consumer == nullptr) {
      continue;
    }

    auto locationsProducer = analysis.getClonableMemoryObjectsFor(producer);
    if (locationsProducer.empty()) {
      continue;
    }
    auto locationsConsumer = analysis.getClonableMemoryObjectsFor(consumer);
    if (locationsConsumer.empty()) {
      continue;
    }

    bool removable = false;
    for (auto *locationProducer : locationsProducer) {
      for (auto *locationConsumer : locationsConsumer) {
        if (locationProducer->getAllocation() !=
            locationConsumer->getAllocation()) {
          continue;
        }
        bool producerStores =
            locationProducer->isInstructionStoringLocation(producer);
        bool consumerStores =
            locationConsumer->isInstructionStoringLocation(consumer);
        bool producerLoads =
            locationProducer->isInstructionLoadingLocation(producer);
        bool consumerLoads =
            locationConsumer->isInstructionLoadingLocation(consumer);

        bool isRAW = producerStores && consumerLoads;
        bool isWAR = producerLoads && consumerStores;
        bool isWAW = producerStores && consumerStores;
        if (isRAW || isWAR || isWAW) {
          removable = true;
          break;
        }
      }
      if (removable) {
        break;
      }
    }

    if (!removable) {
      continue;
    }

    edge->setLoopCarried(false);
    edgesToRemove.insert(edge);
  }

  if (edgesToRemove.empty()) {
    return false;
  }
  graph.removeEdges(edgesToRemove);
  return true;
}

} // namespace

LoopDependenceBuilder::GraphBundle::~GraphBundle() = default;

lotus::alias::AliasSpecManager &LoopDependenceBuilder::getAliasSpecManager(
    void) {
  static lotus::alias::AliasSpecManager manager;
  return manager;
}

void LoopDependenceBuilderOptions::addLoopAwareRefinementPass(
    LoopDependenceRefinementPass *pass) {
  if (pass == nullptr) {
    return;
  }
  if (std::find(this->loopAwareRefinementPasses.begin(),
                this->loopAwareRefinementPasses.end(),
                pass) == this->loopAwareRefinementPasses.end()) {
    this->loopAwareRefinementPasses.push_back(pass);
  }
}

void LoopDependenceBuilderOptions::removeLoopAwareRefinementPass(
    LoopDependenceRefinementPass *pass) {
  this->loopAwareRefinementPasses.erase(
      std::remove(this->loopAwareRefinementPasses.begin(),
                  this->loopAwareRefinementPasses.end(), pass),
      this->loopAwareRefinementPasses.end());
}

void LoopDependenceBuilder::captureSnapshot(GraphBundle &bundle,
                                            const std::string &phase,
                                            const LoopDependenceGraph &graph) {
  bundle.debugSnapshots.emplace_back(phase, graph.renderStable());
}

void LoopDependenceBuilder::populateBaseLoopDependenceGraph(
    LoopDependenceGraph &graph, LoopTree *loopNode, pdg::ProgramGraph &pdg) {
  graph.initialize(loopNode, pdg);

  auto *loopStructure = graph.getLoopStructure();
  assert(loopStructure != nullptr);

  struct SortableInstruction {
    llvm::StringRef bbName;
    std::string valueDesc;
    llvm::Instruction *inst;
  };

  const llvm::Function *func = loopStructure->getFunction();
  const llvm::Module *mod = func ? func->getParent() : nullptr;
  std::unique_ptr<llvm::ModuleSlotTracker> tracker;
  if (mod != nullptr && func != nullptr) {
    tracker = std::make_unique<llvm::ModuleSlotTracker>(mod, false);
    tracker->incorporateFunction(*func);
  }

  std::vector<SortableInstruction> sortableInstructions;
  llvm::DenseSet<llvm::Value *> loopInternalValueSet;
  for (auto *block : loopStructure->getBasicBlocks()) {
    llvm::StringRef bbName = block->getName();
    for (auto &instruction : *block) {
      if (LoopDependenceGraph::shouldIgnoreInstruction(&instruction)) {
        continue;
      }
      loopInternalValueSet.insert(&instruction);
      std::string desc;
      if (instruction.hasName()) {
        desc = instruction.getName().str();
      } else {
        llvm::raw_string_ostream stream(desc);
        if (tracker != nullptr) {
          instruction.printAsOperand(stream, false, *tracker);
        } else {
          instruction.printAsOperand(stream, false);
        }
      }
      sortableInstructions.push_back(
          SortableInstruction{bbName, std::move(desc), &instruction});
    }
  }

  std::sort(sortableInstructions.begin(), sortableInstructions.end(),
            [](const SortableInstruction &lhs, const SortableInstruction &rhs) {
              if (lhs.bbName != rhs.bbName) {
                return lhs.bbName < rhs.bbName;
              }
              return lhs.valueDesc < rhs.valueDesc;
            });

  for (const auto &entry : sortableInstructions) {
    auto *pdgNode = pdg.getNode(*entry.inst);
    graph.fetchOrCreateNode(entry.inst, pdgNode, true);
  }

  llvm::DenseSet<pdg::Edge *> seenEdges;
  for (const auto &entry : sortableInstructions) {
    auto *pdgNode = pdg.getNode(*entry.inst);
    if (pdgNode == nullptr) {
      continue;
    }

    for (auto *edge : pdgNode->getOutEdgeSet()) {
      graph.importEdgeIfIncluded(edge, /*linkToExternal=*/true,
                                 loopInternalValueSet, seenEdges);
    }
    for (auto *edge : pdgNode->getInEdgeSet()) {
      graph.importEdgeIfIncluded(edge, /*linkToExternal=*/true,
                                 loopInternalValueSet, seenEdges);
    }
  }
}

LoopDependenceBuilder::GraphBundle
LoopDependenceBuilder::buildBaseLoopDependenceGraph(LoopTree *loopNode,
                                                   pdg::ProgramGraph &pdg) {
  GraphBundle bundle;
  bundle.graph = std::unique_ptr<LoopDependenceGraph>(new LoopDependenceGraph());
  populateBaseLoopDependenceGraph(*bundle.graph, loopNode, pdg);

  captureSnapshot(bundle, "base", *bundle.graph);
  bundle.sccdag = std::make_unique<LoopSCCDAG>(*bundle.graph);
  return bundle;
}

std::unique_ptr<LoopDependenceGraph>
LoopDependenceBuilder::createInternalSubgraph(const LoopDependenceGraph &graph) {
  return createInternalSubgraph(graph, /*includeControl=*/true,
                                /*includeVariable=*/true,
                                /*includeMemory=*/true);
}

std::unique_ptr<LoopDependenceGraph>
LoopDependenceBuilder::createInternalSubgraph(const LoopDependenceGraph &graph,
                                              bool includeControl,
                                              bool includeVariable,
                                              bool includeMemory) {
  const auto &internalNodes = graph.getInternalNodesRef();
  if (internalNodes.empty()) {
    return nullptr;
  }

  auto subgraph =
      std::unique_ptr<LoopDependenceGraph>(new LoopDependenceGraph());
  subgraph->loop = graph.loop;
  subgraph->pdg = graph.pdg;

  const size_t totalNodes = graph.getOwnedNodesRef().size();
  std::vector<LoopDependenceNode *> clonedByID(totalNodes, nullptr);
  subgraph->ownedNodes.reserve(internalNodes.size());
  subgraph->internalNodes.reserve(internalNodes.size());
  subgraph->nodesByValue.reserve(internalNodes.size());
  subgraph->nodesByPDGNode.reserve(internalNodes.size());

  for (auto *node : internalNodes) {
    auto *value = node->getValue();
    if (value == nullptr || LoopDependenceGraph::shouldIgnoreValue(value)) {
      continue;
    }
    auto *cloned = subgraph->fetchOrCreateNode(value, node->getPDGNode(), true);
    if (node->getID() < totalNodes) {
      clonedByID[node->getID()] = cloned;
    }
  }

  for (const auto &ownedEdge : graph.getOwnedEdgesRef()) {
    auto *edge = ownedEdge.get();
    bool keep = false;
    switch (edge->getKind()) {
    case LoopDependenceEdgeKind::Control:
      keep = includeControl;
      break;
    case LoopDependenceEdgeKind::Variable:
      keep = includeVariable;
      break;
    case LoopDependenceEdgeKind::Memory:
      keep = includeMemory;
      break;
    }
    if (!keep) {
      continue;
    }

    auto *srcOrig = edge->getSrc();
    auto *dstOrig = edge->getDst();
    if (srcOrig == nullptr || dstOrig == nullptr || !srcOrig->isInternal() ||
        !dstOrig->isInternal()) {
      continue;
    }
    auto *srcCloned = clonedByID[srcOrig->getID()];
    auto *dstCloned = clonedByID[dstOrig->getID()];
    if (srcCloned == nullptr || dstCloned == nullptr) {
      continue;
    }
    subgraph->addEdge(srcCloned, dstCloned, edge->getKind(),
                      edge->getMemoryKind(), edge->getOrigin(),
                      edge->getOriginalEdgeType(), edge->isLoopCarried());
  }

  return subgraph;
}

std::unique_ptr<LoopSCCDAG>
LoopDependenceBuilder::computeSCCDAGWithOnlyVariableAndControlDependences(
    const LoopDependenceGraph &graph) {
  auto variableControlGraph = createInternalSubgraph(
      graph, /*includeControl=*/true, /*includeVariable=*/true,
      /*includeMemory=*/false);
  if (variableControlGraph == nullptr) {
    return nullptr;
  }
  return std::make_unique<LoopSCCDAG>(*variableControlGraph);
}

LoopDependenceBuilder::GraphBundle
LoopDependenceBuilder::refineLoopDependenceGraph(
    std::unique_ptr<LoopDependenceGraph> graph,
    llvm::ScalarEvolution &SE,
    llvm::LoopInfo &LI,
    const noelle::DominatorSummary &DS,
    const LoopDependenceBuilderOptions &options) {
  GraphBundle bundle;
  bundle.graph = std::move(graph);
  auto &resolvedGraph = *bundle.graph;
  auto *loopNode = resolvedGraph.getLoopHierarchyStructures();
  assert(loopNode != nullptr);

  // Compute loop-carried flags once upfront; pure edge removals do not alter
  // whether remaining edges are loop-carried.
  LoopCarriedDependencies::setLoopCarriedDependencies(loopNode, DS,
                                                      resolvedGraph);

  if (options.assumePseudoRandomValueGeneratorsNonDeterministic) {
    removePRVGMemoryDependences(resolvedGraph);
  }

  bool graphModifiedAfterAffine = false;
  std::unique_ptr<InvariantManager> candidateInvariants;
  std::unique_ptr<LoopEnvironment> candidateEnvironment;
  std::unique_ptr<InductionVariableManager> candidateIVs;

  if (options.enableAffineIterationSpaceRefinement) {
    candidateInvariants = std::make_unique<InvariantManager>(
        loopNode->getLoop(), &resolvedGraph);
    auto ivGraph = createInternalSubgraph(resolvedGraph,
                                          /*includeControl=*/true,
                                          /*includeVariable=*/true,
                                          /*includeMemory=*/false);
    auto ivSCCDAG = std::make_unique<LoopSCCDAG>(*ivGraph);
    candidateEnvironment = std::make_unique<LoopEnvironment>(
        &resolvedGraph, loopNode->getLoop()->getLoopExitBasicBlocks());
    candidateIVs = std::make_unique<InductionVariableManager>(
        loopNode, *candidateInvariants, SE, LI, *ivSCCDAG,
        *candidateEnvironment);
    LoopIterationSpaceAnalysis temporaryIterationSpace(loopNode, *candidateIVs,
                                                       SE);

    if (removeLoopCarriedDependencesProvedDisjoint(
            resolvedGraph, loopNode->getLoop(), temporaryIterationSpace)) {
      graphModifiedAfterAffine = true;
    }

    if (options.loopAwareRefinementPasses.empty()) {
      bundle.ivGraph = std::move(ivGraph);
      bundle.ivSCCDAG = std::move(ivSCCDAG);
    }
  }
  captureSnapshot(bundle, "after_affine", resolvedGraph);

  bool customPassRan = false;
  if (options.enableLoopAwareDependenceAnalyses) {
    if (options.hasLoopAwareDependenceBackend &&
        removeReadOnlyImportedMemoryDependences(resolvedGraph)) {
      graphModifiedAfterAffine = true;
    }

    for (auto *pass : options.loopAwareRefinementPasses) {
      if (pass == nullptr) {
        continue;
      }
      pass->refine(resolvedGraph, loopNode, SE, LI, DS);
      LoopCarriedDependencies::setLoopCarriedDependencies(loopNode, DS,
                                                          resolvedGraph);
      customPassRan = true;
      graphModifiedAfterAffine = true;
    }
  }
  captureSnapshot(bundle, "after_loop_aware", resolvedGraph);

  if (options.enableMemoryCloningRefinement) {
    bundle.memoryCloningAnalysis = std::make_unique<MemoryCloningAnalysis>(
        loopNode->getLoop(), DS, &resolvedGraph);
    if (removeMemoryCloningNegatedDependences(resolvedGraph,
                                              *bundle.memoryCloningAnalysis)) {
      graphModifiedAfterAffine = true;
    }
  }
  captureSnapshot(bundle, "after_memory_cloning", resolvedGraph);

  if (options.enableThreadSafeLibraryRefinement) {
    if (removeThreadSafeLibraryDependences(resolvedGraph)) {
      graphModifiedAfterAffine = true;
    }
  }
  captureSnapshot(bundle, "after_thread_safe_library", resolvedGraph);

  // Reuse scalar analyses built during affine refinement when the dependence
  // graph and environment exclusion set were not invalidated afterwards.
  if (candidateInvariants != nullptr && !graphModifiedAfterAffine &&
      !customPassRan && !options.enableExtendedIVRecognition) {
    bool hasExcludedAllocas = false;
    if (bundle.memoryCloningAnalysis != nullptr) {
      for (auto *memoryObject :
           bundle.memoryCloningAnalysis->getClonableMemoryObjects()) {
        if (memoryObject != nullptr &&
            !memoryObject->doPrivateCopiesNeedToBeInitialized()) {
          hasExcludedAllocas = true;
          break;
        }
      }
    }
    if (!hasExcludedAllocas) {
      bundle.invariantManager = std::move(candidateInvariants);
      bundle.environment = std::move(candidateEnvironment);
      bundle.inductionVariables = std::move(candidateIVs);
    }
  }

  bundle.sccdag = std::make_unique<LoopSCCDAG>(resolvedGraph);
  captureSnapshot(bundle, "final", resolvedGraph);

  return bundle;
}

} // namespace loop
} // namespace analysis
} // namespace lotus
