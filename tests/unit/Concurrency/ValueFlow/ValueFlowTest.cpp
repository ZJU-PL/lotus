#include "Concurrency/LockSet/LockSetAnalysis.h"
#include "Concurrency/MHP/IMHPAnalysis.h"
#include "Concurrency/Thread/ThreadCreationTree.h"
#include "Concurrency/API/ThreadAPI.h"
#include "Concurrency/Core/ThreadFlowGraph.h"
#include "Concurrency/ValueFlow/MultiStageSlicer.h"
#include "Concurrency/ValueFlow/SparseValueFlowRefinement.h"
#include "Concurrency/ValueFlow/ThreadAwareSVFG.h"
#include "IR/ICFG/ICFGBuilder.h"
#include "IR/SVFG/SVFGBuilder.h"
#include "TestUtils/LLVMHelpers.h"

#include <gtest/gtest.h>

using namespace llvm;
using namespace lotus::analysis;
using namespace lotus::unittest;

namespace {

class FixedMHP : public mhp::IMHPAnalysis {
public:
  explicit FixedMHP(bool parallel) : parallel_(parallel) {}

  const mhp::ThreadFlowGraph &getThreadFlowGraph() const override {
    static mhp::ThreadFlowGraph dummy;
    return dummy;
  }
  size_t getAnalysisGeneration() const override { return 0; }
  lotus::AliasAnalysisWrapper *getAliasAnalysis() const override {
    return nullptr;
  }
  const OpenMP::OpenMPSemantics *getOpenMPSemantics() const override {
    return nullptr;
  }
  bool
  instructionMayExecuteMultipleTimes(const llvm::Instruction *) const override {
    return false;
  }
  bool joinEdgeMustOrderTarget(const mhp::SyncNode *,
                               const mhp::SyncNode *) const override {
    return false;
  }

  void analyze() override {}
  bool mayHappenInParallel(const Instruction *,
                           const Instruction *) const override {
    return parallel_;
  }
  bool isPrecomputedMHP(const Instruction *lhs,
                        const Instruction *rhs) const override {
    return mayHappenInParallel(lhs, rhs);
  }
  mhp::InstructionSet
  getParallelInstructions(const Instruction *) const override {
    return {};
  }
  bool mustBeSequential(const Instruction *lhs,
                        const Instruction *rhs) const override {
    return !mayHappenInParallel(lhs, rhs);
  }
  mhp::ThreadID getThreadID(const Instruction *) const override { return 0; }
  mhp::InstructionSet getInstructionsInThread(mhp::ThreadID) const override {
    return {};
  }
  size_t getMhpPairCount() const override { return 0; }
  void printStatistics(raw_ostream &) const override {}
  void printResults(raw_ostream &) const override {}

private:
  bool parallel_;
};

class ValueFlowTest : public LlvmModuleTest {};

/// MHP oracle that only reports accesses from different functions as
/// concurrent, which is the two-thread shape the overlay targets.
class CrossFunctionMHP final : public FixedMHP {
public:
  CrossFunctionMHP() : FixedMHP(true) {}

  bool mayHappenInParallel(const Instruction *lhs,
                           const Instruction *rhs) const override {
    return lhs && rhs && lhs->getFunction() != rhs->getFunction();
  }
};

TEST_F(ValueFlowTest, ThreadOverlayAddsAndClearsGuardedInterference) {
  auto module = parseModule(R"(
    @cell = global i8 0
    define void @writer() {
    entry:
      store i8 1, i8* @cell
      ret void
    }
    define i8 @reader() {
    entry:
      %value = load i8, i8* @cell
      ret i8 %value
    }
  )");
  ASSERT_NE(module, nullptr);

  StoreInst *store = nullptr;
  LoadInst *load = nullptr;
  for (Instruction &instruction : instructions(module->getFunction("writer")))
    store = dyn_cast<StoreInst>(&instruction) ? cast<StoreInst>(&instruction)
                                              : store;
  for (Instruction &instruction : instructions(module->getFunction("reader")))
    load =
        dyn_cast<LoadInst>(&instruction) ? cast<LoadInst>(&instruction) : load;
  ASSERT_NE(store, nullptr);
  ASSERT_NE(load, nullptr);

  SVFG graph;
  constexpr uint32_t cellObject = 900;
  auto *storeNode = new StoreSVFGNode(1, nullptr, store, 0);
  storeNode->setMemoryDef(1, 1, {cellObject});
  auto *loadNode = new LoadSVFGNode(2, nullptr, load, 0);
  loadNode->setMemoryUse(1, 1, {cellObject});
  auto *excludedLoadNode = new LoadSVFGNode(3, nullptr, load, 0);
  excludedLoadNode->setMemoryUse(1, 1, {cellObject});
  graph.addNode(storeNode);
  graph.addNode(loadNode);
  graph.addNode(excludedLoadNode);
  SVFG::ObjectInfo info;
  info.isGlobal = true;
  graph.setObjectInfo(cellObject, info);

  FixedMHP parallel(true);
  FilteredSVFGView::NodeSet retained{storeNode, loadNode};
  FilteredSVFGView scope(graph, std::move(retained));
  ThreadAwareSVFGBuilder overlay(graph, parallel, nullptr, &scope);
  const auto &stats = overlay.build();
  EXPECT_EQ(stats.edgesAdded, 1u);
  ASSERT_EQ(storeNode->getOutEdges().size(), 1u);
  EXPECT_EQ(storeNode->getOutEdges().front()->getEdgeKind(),
            SVFGEdgeK::ThreadMHPIndirectVF);
  EXPECT_EQ(storeNode->getOutEdges().front()->getPointsTo(),
            SVFGNodeBS({cellObject}));

  overlay.clear();
  EXPECT_TRUE(storeNode->getOutEdges().empty());
  EXPECT_TRUE(loadNode->getInEdges().empty());
  EXPECT_TRUE(excludedLoadNode->getInEdges().empty());
}

TEST_F(ValueFlowTest, ThreadOverlayRejectsSequentialPairs) {
  auto module = parseModule(R"(
    @cell = global i8 0
    define void @f() {
    entry:
      store i8 1, i8* @cell
      %value = load i8, i8* @cell
      ret void
    }
  )");
  ASSERT_NE(module, nullptr);
  Function *function = module->getFunction("f");
  auto it = function->getEntryBlock().begin();
  auto *store = cast<StoreInst>(&*it++);
  auto *load = cast<LoadInst>(&*it);

  SVFG graph;
  auto *storeNode = new StoreSVFGNode(1, nullptr, store, 0);
  storeNode->setMemoryDef(1, 1, {42});
  auto *loadNode = new LoadSVFGNode(2, nullptr, load, 0);
  loadNode->setMemoryUse(1, 1, {42});
  graph.addNode(storeNode);
  graph.addNode(loadNode);

  FixedMHP sequential(false);
  ThreadAwareSVFGBuilder overlay(graph, sequential);
  EXPECT_EQ(overlay.build().edgesAdded, 0u);
  EXPECT_TRUE(storeNode->getOutEdges().empty());
}

TEST_F(ValueFlowTest, LightweightRefinementKillsOverwrittenSingletonGlobal) {
  auto module = parseModule(R"(
    @slot = global i8* null
    @x = global i8 0
    @y = global i8 0
    define i8* @f() {
    entry:
      store i8* @x, i8** @slot
      store i8* @y, i8** @slot
      %result = load i8*, i8** @slot
      %through_result = load i8, i8* %result
      %direct_x = load i8, i8* @x
      ret i8* %result
    }
  )");
  ASSERT_NE(module, nullptr);
  Function *function = module->getFunction("f");
  auto it = function->getEntryBlock().begin();
  auto *firstStore = cast<StoreInst>(&*it++);
  auto *secondStore = cast<StoreInst>(&*it++);
  auto *load = cast<LoadInst>(&*it);
  auto *throughResult = cast<LoadInst>(&*++it);
  auto *directX = cast<LoadInst>(&*++it);

  constexpr uint32_t xObject = 100;
  constexpr uint32_t yObject = 101;
  constexpr uint32_t slotObject = 200;

  SVFG graph;
  auto *x =
      new AddrSVFGNode(1, nullptr, module->getGlobalVariable("x"), xObject);
  auto *y =
      new AddrSVFGNode(2, nullptr, module->getGlobalVariable("y"), yObject);
  auto *storeX = new StoreSVFGNode(3, nullptr, firstStore, 0);
  storeX->setMemoryDef(1, 1, {slotObject});
  auto *storeY = new StoreSVFGNode(4, nullptr, secondStore, 0);
  storeY->setMemoryDef(1, 2, {slotObject});
  auto *result = new LoadSVFGNode(5, nullptr, load, 0);
  result->setMemoryUse(1, 2, {slotObject});

  graph.addNode(x);
  graph.addNode(y);
  graph.addNode(storeX);
  graph.addNode(storeY);
  graph.addNode(result);
  graph.setValueNode(module->getGlobalVariable("x"), x->getId());
  graph.setValueNode(module->getGlobalVariable("y"), y->getId());
  graph.setValueNode(load, result->getId());
  graph.setDef(firstStore, storeX->getId());
  graph.setDef(secondStore, storeY->getId());
  graph.setDef(load, result->getId());

  SVFG::ObjectInfo global;
  global.isGlobal = true;
  global.isSingleton = true;
  graph.setObjectInfo(xObject, global);
  graph.setObjectInfo(yObject, global);
  graph.setObjectInfo(slotObject, global);
  graph.addEdge(storeX, storeY, SVFGEdgeK::IntraIndirect, nullptr,
                {slotObject});
  graph.addEdge(storeY, result, SVFGEdgeK::IntraIndirect, nullptr,
                {slotObject});

  SparseValueFlowRefinement solver(graph);
  solver.solve();

  ASSERT_TRUE(solver.hasCompletePointsTo(result));
  EXPECT_EQ(solver.pointsTo(result), SVFGNodeBS({yObject}));
  EXPECT_EQ(solver.pointsTo(result).count(xObject), 0u);
  ASSERT_TRUE(solver.pointsTo(load).has_value());
  EXPECT_EQ(*solver.pointsTo(load), SVFGNodeBS({yObject}));
  ASSERT_TRUE(solver.mayAliasAccesses(throughResult, directX).has_value());
  EXPECT_FALSE(*solver.mayAliasAccesses(throughResult, directX));
  EXPECT_GT(solver.statistics().strongUpdates, 0u);
  EXPECT_EQ(solver.backend(), lotus::alias::PointsToSetBackend::Mutable);
  EXPECT_EQ(solver.statistics().hashConsedUniqueSets, 0u);

  SparseValueFlowRefinement hashConsedSolver(
      graph, nullptr, lotus::alias::PointsToSetBackend::HashConsed);
  hashConsedSolver.solve();
  EXPECT_EQ(hashConsedSolver.pointsTo(result), SVFGNodeBS({yObject}));
  EXPECT_EQ(hashConsedSolver.pointsTo(result), solver.pointsTo(result));
  EXPECT_GT(hashConsedSolver.statistics().hashConsedUniqueSets, 0u);
  EXPECT_GT(hashConsedSolver.statistics().hashConsedUnionRequests, 0u);
}

TEST_F(ValueFlowTest, MultiStageSliceDropsUnrelatedValueFlow) {
  auto module = parseModule(R"(
    @shared = global i8 0
    @other = global i8 0
    define void @writer() {
    entry:
      store i8 1, i8* @shared
      ret void
    }
    define i8 @reader() {
    entry:
      %value = load i8, i8* @shared
      ret i8 %value
    }
    define void @unrelated() {
    entry:
      store i8 2, i8* @other
      ret void
    }
  )");
  ASSERT_NE(module, nullptr);

  auto findStore = [](llvm::Function *function) {
    for (llvm::Instruction &instruction : llvm::instructions(function))
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction))
        return store;
    return static_cast<llvm::StoreInst *>(nullptr);
  };
  auto findLoad = [](llvm::Function *function) {
    for (llvm::Instruction &instruction : llvm::instructions(function))
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction))
        return load;
    return static_cast<llvm::LoadInst *>(nullptr);
  };

  StoreInst *writer = findStore(module->getFunction("writer"));
  LoadInst *reader = findLoad(module->getFunction("reader"));
  StoreInst *unrelated = findStore(module->getFunction("unrelated"));
  ASSERT_NE(writer, nullptr);
  ASSERT_NE(reader, nullptr);
  ASSERT_NE(unrelated, nullptr);

  SVFG graph;
  auto *writerNode = new StoreSVFGNode(1, nullptr, writer, 0);
  writerNode->setMemoryDef(1, 1, {100});
  auto *readerNode = new LoadSVFGNode(2, nullptr, reader, 0);
  readerNode->setMemoryUse(1, 1, {100});
  auto *unrelatedNode = new StoreSVFGNode(3, nullptr, unrelated, 0);
  unrelatedNode->setMemoryDef(2, 1, {200});
  auto *sharedAddress =
      new AddrSVFGNode(4, nullptr, module->getGlobalVariable("shared"), 100);
  auto *otherAddress =
      new AddrSVFGNode(5, nullptr, module->getGlobalVariable("other"), 200);
  graph.addNode(writerNode);
  graph.addNode(readerNode);
  graph.addNode(unrelatedNode);
  graph.addNode(sharedAddress);
  graph.addNode(otherAddress);
  graph.addEdge(sharedAddress, writerNode, SVFGEdgeK::IntraDirect);
  graph.addEdge(writerNode, readerNode, SVFGEdgeK::ThreadMHPIndirectVF, nullptr,
                {100});
  graph.addEdge(otherAddress, unrelatedNode, SVFGEdgeK::IntraDirect);

  MultiStageSlicer slicer(graph);
  std::unique_ptr<FilteredSVFGView> slice = slicer.slice();
  ASSERT_NE(slice, nullptr);
  EXPECT_TRUE(slice->contains(writerNode));
  EXPECT_TRUE(slice->contains(readerNode));
  EXPECT_TRUE(slice->contains(sharedAddress));
  EXPECT_FALSE(slice->contains(unrelatedNode));
  EXPECT_FALSE(slice->contains(otherAddress));
  EXPECT_LT(slice->nodeCount(), graph.getNumNodes());
}

TEST_F(ValueFlowTest, ThreadCreationTreeResolvesForkContextAndJoinHandle) {
  auto module = parseModule(R"(
    declare i32 @pthread_create(i8*, i8*, i8* (i8*)*, i8*)
    declare i32 @pthread_join(i8*, i8**)
    define i8* @worker(i8* %arg) { ret i8* null }
    define void @spawn(i8* %tid) {
    entry:
      call i32 @pthread_create(i8* %tid, i8* null,
                               i8* (i8*)* @worker, i8* null)
      ret void
    }
    define i32 @main() {
    entry:
      %tid = alloca i8
      call void @spawn(i8* %tid)
      call i32 @pthread_join(i8* %tid, i8** null)
      ret i32 0
    }
  )");
  ASSERT_NE(module, nullptr);

  ThreadCreationTree tree(*module, *ThreadAPI::getThreadAPI(), 2);
  ASSERT_EQ(tree.nodes().size(), 2u);
  ASSERT_EQ(tree.forkRelations().size(), 1u);
  EXPECT_EQ(tree.forkRelations().front().target, module->getFunction("worker"));
  EXPECT_EQ(tree.nodes()[1].parent, 0u);
  EXPECT_EQ(tree.nodes()[1].context.size(), 2u);

  const CallBase *join = nullptr;
  for (Instruction &instruction : instructions(module->getFunction("main"))) {
    auto *call = dyn_cast<CallBase>(&instruction);
    if (call && call->getCalledFunction() &&
        call->getCalledFunction()->getName() == "pthread_join")
      join = call;
  }
  ASSERT_NE(join, nullptr);
  ASSERT_EQ(tree.joinedFunctions(join).size(), 1u);
  EXPECT_EQ(tree.joinedFunctions(join).front(), module->getFunction("worker"));
}

TEST_F(ValueFlowTest, ThreadCreationTreeMarksLoopForkAndSupportsSlicedRebuild) {
  auto module = parseModule(R"(
    declare i32 @pthread_create(i8*, i8*, i8* (i8*)*, i8*)
    define i8* @worker(i8* %arg) { ret i8* null }
    define i32 @main(i1 %again) {
    entry:
      %tid = alloca i8
      br label %loop
    loop:
      call i32 @pthread_create(i8* %tid, i8* null,
                               i8* (i8*)* @worker, i8* null)
      br i1 %again, label %loop, label %exit
    exit:
      ret i32 0
    }
  )");
  ASSERT_NE(module, nullptr);

  ThreadCreationTree full(*module, *ThreadAPI::getThreadAPI(), 2);
  ASSERT_EQ(full.nodes().size(), 2u);
  EXPECT_TRUE(full.nodes()[1].multiInstance);

  InstructionScope scope;
  for (Instruction &instruction : instructions(module->getFunction("main")))
    if (!isa<CallBase>(instruction))
      scope.insert(&instruction);
  ThreadCreationTree sliced(*module, *ThreadAPI::getThreadAPI(), 2, &scope);
  EXPECT_EQ(sliced.nodes().size(), 1u);
  EXPECT_TRUE(sliced.forkRelations().empty());
}

TEST_F(ValueFlowTest, ThreadCallGraphResolvesTypedIndirectForkTarget) {
  auto module = parseModule(R"(
    @start = global i8* (i8*)* @worker
    declare i32 @pthread_create(i8*, i8*, i8* (i8*)*, i8*)
    define i8* @worker(i8* %arg) { ret i8* null }
    define i32 @main() {
    entry:
      %tid = alloca i8
      %target = load i8* (i8*)*, i8* (i8*)** @start
      call i32 @pthread_create(i8* %tid, i8* null,
                               i8* (i8*)* %target, i8* null)
      ret i32 0
    }
  )");
  ASSERT_NE(module, nullptr);

  ThreadCreationTree tree(*module, *ThreadAPI::getThreadAPI(), 2);
  ASSERT_EQ(tree.forkRelations().size(), 1u);
  EXPECT_EQ(tree.forkRelations().front().target, module->getFunction("worker"));
}

TEST_F(ValueFlowTest, ThreadAwareMemorySSAConnectsForkInputsAndJoinOutputs) {
  auto module = parseModule(R"(
    @shared = global i8* null
    @x = global i8 0
    @y = global i8 0
    declare i32 @pthread_create(i8*, i8*, i8* (i8*)*, i8*)
    declare i32 @pthread_join(i8*, i8**)
    define i8* @worker(i8* %arg) {
    entry:
      %before = load i8*, i8** @shared
      store i8* @y, i8** @shared
      ret i8* null
    }
    define i32 @main() {
    entry:
      %tid = alloca i8
      store i8* @x, i8** @shared
      call i32 @pthread_create(i8* %tid, i8* null,
                               i8* (i8*)* @worker, i8* @x)
      call i32 @pthread_join(i8* %tid, i8** null)
      %after = load i8*, i8** @shared
      ret i32 0
    }
  )");
  ASSERT_NE(module, nullptr);

  ICFG icfg;
  ICFGBuilder icfgBuilder(&icfg);
  icfgBuilder.build(module.get());
  SVFGBuilderConfig config;
  config.usePointerAnalysis = true;
  config.memoryPartition = MemoryRegionPartitionStrategy::InterDisjoint;
  SVFGBuilder svfgBuilder(config);
  std::unique_ptr<SVFG> graph(svfgBuilder.build(&icfg));
  ASSERT_NE(graph, nullptr);

  ThreadCreationTree tree(*module, *ThreadAPI::getThreadAPI(), 2);
  FixedMHP parallel(true);
  ThreadAwareSVFGBuilder overlay(*graph, parallel, nullptr, nullptr, &tree);
  const auto &stats = overlay.build();

  EXPECT_GT(stats.forkParameterEdges, 0u);
  EXPECT_GT(stats.forkMemoryEdges, 0u);
  EXPECT_GT(stats.joinMemoryNodes, 0u);
  EXPECT_GT(stats.joinMemoryEdges, 0u);

  const CallBase *join = nullptr;
  const LoadInst *after = nullptr;
  for (Instruction &instruction : instructions(module->getFunction("main"))) {
    if (auto *call = dyn_cast<CallBase>(&instruction)) {
      if (call->getCalledFunction() &&
          call->getCalledFunction()->getName() == "pthread_join")
        join = call;
    }
    if (auto *load = dyn_cast<LoadInst>(&instruction))
      after = load;
  }
  ASSERT_NE(join, nullptr);
  ASSERT_NE(after, nullptr);
  ASSERT_FALSE(graph->getActualOuts(join).empty());
  SVFGNode *afterNode = graph->getDef(after);
  ASSERT_NE(afterNode, nullptr);
  bool sawJoinFlow = false;
  for (SVFGNode *actualOut : graph->getActualOuts(join))
    for (SVFGEdge *edge : actualOut->getOutEdges())
      sawJoinFlow |= edge->getDstNode() == afterNode &&
                     edge->getEdgeKind() == SVFGEdgeK::IntraIndirect;
  EXPECT_TRUE(sawJoinFlow);
}

namespace {

/// Owns the ICFG that a thread-aware SVFG points back into.
struct ThreadGraph {
  ICFG icfg;
  std::unique_ptr<SVFG> graph;
};

std::unique_ptr<ThreadGraph> buildThreadGraph(Module &module) {
  auto built = std::make_unique<ThreadGraph>();
  ICFGBuilder icfgBuilder(&built->icfg);
  icfgBuilder.build(&module);
  SVFGBuilderConfig config;
  config.usePointerAnalysis = true;
  config.memoryPartition = MemoryRegionPartitionStrategy::InterDisjoint;
  SVFGBuilder svfgBuilder(config);
  built->graph.reset(svfgBuilder.build(&built->icfg));
  return built;
}

template <typename NodeT>
NodeT *findAccessNode(SVFG &graph, const Instruction *instruction) {
  for (auto &entry : graph) {
    if (auto *node = dyn_cast<NodeT>(entry.second))
      if (node->getInstruction() == instruction)
        return node;
  }
  return nullptr;
}

bool hasInterferenceEdge(SVFGNode *source, SVFGNode *destination) {
  if (!source || !destination)
    return false;
  for (SVFGEdge *edge : source->getOutEdges())
    if (edge->getDstNode() == destination &&
        edge->getEdgeKind() == SVFGEdgeK::ThreadMHPIndirectVF)
      return true;
  return false;
}

const StoreInst *nthStore(Function &function, std::size_t index) {
  std::size_t seen = 0;
  for (Instruction &instruction : instructions(&function))
    if (auto *store = dyn_cast<StoreInst>(&instruction))
      if (seen++ == index)
        return store;
  return nullptr;
}

const LoadInst *firstLoad(Function &function) {
  for (Instruction &instruction : instructions(&function))
    if (auto *load = dyn_cast<LoadInst>(&instruction))
      return load;
  return nullptr;
}

} // namespace

TEST_F(ValueFlowTest, ThreadOverlayPrunesValueOverwrittenInsideTheLockSpan) {
  auto module = parseModule(R"(
    declare i32 @pthread_mutex_lock(i8*)
    declare i32 @pthread_mutex_unlock(i8*)

    @lock = global i8 0
    @slot = global i8* null
    @first = global i8 0
    @second = global i8 0

    define void @writer() {
    entry:
      call i32 @pthread_mutex_lock(i8* @lock)
      store i8* @first, i8** @slot
      store i8* @second, i8** @slot
      call i32 @pthread_mutex_unlock(i8* @lock)
      ret void
    }

    define i8* @reader() {
    entry:
      call i32 @pthread_mutex_lock(i8* @lock)
      %value = load i8*, i8** @slot
      call i32 @pthread_mutex_unlock(i8* @lock)
      ret i8* %value
    }
  )");
  ASSERT_NE(module, nullptr);

  auto built = buildThreadGraph(*module);
  ASSERT_NE(built->graph, nullptr);

  mhp::LockSetAnalysis locks(*module);
  locks.analyze();

  Function &writer = *module->getFunction("writer");
  const StoreInst *overwritten = nthStore(writer, 0);
  const StoreInst *spanTail = nthStore(writer, 1);
  const LoadInst *load = firstLoad(*module->getFunction("reader"));
  ASSERT_NE(overwritten, nullptr);
  ASSERT_NE(spanTail, nullptr);
  ASSERT_NE(load, nullptr);

  auto *overwrittenNode =
      findAccessNode<StoreSVFGNode>(*built->graph, overwritten);
  auto *spanTailNode = findAccessNode<StoreSVFGNode>(*built->graph, spanTail);
  auto *loadNode = findAccessNode<LoadSVFGNode>(*built->graph, load);
  ASSERT_NE(overwrittenNode, nullptr);
  ASSERT_NE(spanTailNode, nullptr);
  ASSERT_NE(loadNode, nullptr);

  CrossFunctionMHP parallel;
  ThreadAwareSVFGBuilder overlay(*built->graph, parallel, &locks);
  const auto &stats = overlay.build();

  // The first store's value is overwritten before the lock is released, so the
  // reading span can never observe it.
  EXPECT_FALSE(hasInterferenceEdge(overwrittenNode, loadNode));
  // The span tail still publishes the value to the reading span.
  EXPECT_TRUE(hasInterferenceEdge(spanTailNode, loadNode));
  EXPECT_GE(stats.lockProtectedCandidates, 2u);
  EXPECT_GE(stats.spanPrunedObjects, 1u);
  EXPECT_GE(stats.spanPrunedPairs, 1u);
  EXPECT_GE(stats.edgesAdded, 1u);
}

TEST_F(ValueFlowTest, ThreadOverlayKeepsRacingStoreThatLeavesTheLock) {
  auto module = parseModule(R"(
    declare i32 @pthread_mutex_lock(i8*)
    declare i32 @pthread_mutex_unlock(i8*)

    @lock = global i8 0
    @slot = global i8* null
    @first = global i8 0
    @second = global i8 0

    define void @writer() {
    entry:
      call i32 @pthread_mutex_lock(i8* @lock)
      store i8* @first, i8** @slot
      store i8* @second, i8** @slot
      call i32 @pthread_mutex_unlock(i8* @lock)
      ret void
    }

    define i8* @reader() {
    entry:
      %value = load i8*, i8** @slot
      ret i8* %value
    }
  )");
  ASSERT_NE(module, nullptr);

  auto built = buildThreadGraph(*module);
  ASSERT_NE(built->graph, nullptr);

  mhp::LockSetAnalysis locks(*module);
  locks.analyze();

  Function &writer = *module->getFunction("writer");
  const StoreInst *overwritten = nthStore(writer, 0);
  const StoreInst *spanTail = nthStore(writer, 1);
  const LoadInst *load = firstLoad(*module->getFunction("reader"));
  ASSERT_NE(overwritten, nullptr);
  ASSERT_NE(spanTail, nullptr);
  ASSERT_NE(load, nullptr);

  auto *overwrittenNode =
      findAccessNode<StoreSVFGNode>(*built->graph, overwritten);
  auto *spanTailNode = findAccessNode<StoreSVFGNode>(*built->graph, spanTail);
  auto *loadNode = findAccessNode<LoadSVFGNode>(*built->graph, load);
  ASSERT_NE(overwrittenNode, nullptr);
  ASSERT_NE(spanTailNode, nullptr);
  ASSERT_NE(loadNode, nullptr);

  CrossFunctionMHP parallel;
  ThreadAwareSVFGBuilder overlay(*built->graph, parallel, &locks);
  const auto &stats = overlay.build();

  // The reader does not hold the lock, so both stores race with it and their
  // values are observable.
  EXPECT_TRUE(hasInterferenceEdge(overwrittenNode, loadNode));
  EXPECT_TRUE(hasInterferenceEdge(spanTailNode, loadNode));
  EXPECT_EQ(stats.spanPrunedPairs, 0u);
}

TEST_F(ValueFlowTest, ThreadOverlayKeepsFlowPastConditionalOverwrite) {
  auto module = parseModule(R"(
    declare i32 @pthread_mutex_lock(i8*)
    declare i32 @pthread_mutex_unlock(i8*)

    @lock = global i8 0
    @slot = global i8* null
    @first = global i8 0
    @second = global i8 0
    @maybe = global i1 false

    define void @writer() {
    entry:
      call i32 @pthread_mutex_lock(i8* @lock)
      store i8* @first, i8** @slot
      %cond = load i1, i1* @maybe
      br i1 %cond, label %then, label %done

    then:
      store i8* @second, i8** @slot
      br label %done

    done:
      call i32 @pthread_mutex_unlock(i8* @lock)
      ret void
    }

    define i8* @reader() {
    entry:
      call i32 @pthread_mutex_lock(i8* @lock)
      %value = load i8*, i8** @slot
      call i32 @pthread_mutex_unlock(i8* @lock)
      ret i8* %value
    }
  )");
  ASSERT_NE(module, nullptr);

  auto built = buildThreadGraph(*module);
  ASSERT_NE(built->graph, nullptr);

  mhp::LockSetAnalysis locks(*module);
  locks.analyze();

  Function &writer = *module->getFunction("writer");
  const StoreInst *first = nthStore(writer, 0);
  const StoreInst *conditional = nthStore(writer, 1);
  const LoadInst *load = firstLoad(*module->getFunction("reader"));
  ASSERT_NE(first, nullptr);
  ASSERT_NE(conditional, nullptr);
  ASSERT_NE(load, nullptr);

  auto *firstNode = findAccessNode<StoreSVFGNode>(*built->graph, first);
  auto *conditionalNode =
      findAccessNode<StoreSVFGNode>(*built->graph, conditional);
  auto *loadNode = findAccessNode<LoadSVFGNode>(*built->graph, load);
  ASSERT_NE(firstNode, nullptr);
  ASSERT_NE(conditionalNode, nullptr);
  ASSERT_NE(loadNode, nullptr);

  CrossFunctionMHP parallel;
  ThreadAwareSVFGBuilder overlay(*built->graph, parallel, &locks);
  const auto &stats = overlay.build();

  // The overwrite only executes on one path, so the first store still reaches
  // the reading span.
  EXPECT_TRUE(hasInterferenceEdge(firstNode, loadNode));
  EXPECT_TRUE(hasInterferenceEdge(conditionalNode, loadNode));
  EXPECT_EQ(stats.spanPrunedPairs, 0u);
}

TEST_F(ValueFlowTest, ThreadOverlayPrunesFlowShadowedInsideTheSinkSpan) {
  auto module = parseModule(R"(
    declare i32 @pthread_mutex_lock(i8*)
    declare i32 @pthread_mutex_unlock(i8*)

    @lock = global i8 0
    @slot = global i8* null
    @first = global i8 0
    @second = global i8 0

    define void @writer() {
    entry:
      call i32 @pthread_mutex_lock(i8* @lock)
      store i8* @first, i8** @slot
      call i32 @pthread_mutex_unlock(i8* @lock)
      ret void
    }

    define i8* @reader() {
    entry:
      call i32 @pthread_mutex_lock(i8* @lock)
      store i8* @second, i8** @slot
      %value = load i8*, i8** @slot
      call i32 @pthread_mutex_unlock(i8* @lock)
      ret i8* %value
    }
  )");
  ASSERT_NE(module, nullptr);

  auto built = buildThreadGraph(*module);
  ASSERT_NE(built->graph, nullptr);

  mhp::LockSetAnalysis locks(*module);
  locks.analyze();

  const StoreInst *published = nthStore(*module->getFunction("writer"), 0);
  const LoadInst *load = firstLoad(*module->getFunction("reader"));
  ASSERT_NE(published, nullptr);
  ASSERT_NE(load, nullptr);

  auto *publishedNode = findAccessNode<StoreSVFGNode>(*built->graph, published);
  auto *loadNode = findAccessNode<LoadSVFGNode>(*built->graph, load);
  ASSERT_NE(publishedNode, nullptr);
  ASSERT_NE(loadNode, nullptr);

  CrossFunctionMHP parallel;
  ThreadAwareSVFGBuilder overlay(*built->graph, parallel, &locks);
  const auto &stats = overlay.build();

  // The reader overwrites the slot before reading it in its own critical
  // section, so the published value is never observed here.
  EXPECT_FALSE(hasInterferenceEdge(publishedNode, loadNode));
  EXPECT_GE(stats.spanPrunedObjects, 1u);
  EXPECT_GE(stats.spanPrunedPairs, 1u);
}

TEST_F(ValueFlowTest,
       ForkFlowKillsOverwrittenSingletonStoreKeepsConditionalAndJoinHandoff) {
  auto module = parseModule(R"(
    @slot = global i8* null
    @branch_slot = global i8* null
    @handoff = global i8* null
    @x = global i8 0
    @y = global i8 0
    @a = global i8 0
    @b = global i8 0
    @z = global i8 0

    declare i32 @pthread_create(i8*, i8*, i8* (i8*)*, i8*)
    declare i32 @pthread_join(i8*, i8**)

    define i8* @worker1(i8* %arg) {
    entry:
      %p = load i8*, i8** @slot
      store i8* @z, i8** @handoff
      ret i8* %p
    }

    define i8* @worker2(i8* %arg) {
    entry:
      %q = load i8*, i8** @branch_slot
      %h = load i8*, i8** @handoff
      ret i8* %q
    }

    define i32 @main(i1 %cond) {
    entry:
      %t1 = alloca i8
      %t2 = alloca i8
      store i8* @x, i8** @slot
      store i8* @y, i8** @slot
      store i8* @a, i8** @branch_slot
      br i1 %cond, label %then, label %after_branch

    then:
      store i8* @b, i8** @branch_slot
      br label %after_branch

    after_branch:
      call i32 @pthread_create(i8* %t1, i8* null, i8* (i8*)* @worker1, i8* null)
      call i32 @pthread_join(i8* %t1, i8** null)
      call i32 @pthread_create(i8* %t2, i8* null, i8* (i8*)* @worker2, i8* null)
      call i32 @pthread_join(i8* %t2, i8** null)
      ret i32 0
    }
  )");
  ASSERT_NE(module, nullptr);

  auto built = buildThreadGraph(*module);
  ASSERT_NE(built->graph, nullptr);

  ThreadCreationTree tree(*module, *ThreadAPI::getThreadAPI(), 2);
  FixedMHP sequential(false);
  ThreadAwareSVFGBuilder overlay(*built->graph, sequential, nullptr, nullptr,
                                 &tree);
  const auto &stats = overlay.build();
  EXPECT_GT(stats.forkMemoryEdges, 0u);
  EXPECT_GT(stats.joinMemoryEdges, 0u);

  Function &mainFn = *module->getFunction("main");
  const StoreInst *storeX = nthStore(mainFn, 0);
  const StoreInst *storeY = nthStore(mainFn, 1);
  const StoreInst *storeA = nthStore(mainFn, 2);
  const StoreInst *storeB = nthStore(mainFn, 3);
  ASSERT_NE(storeX, nullptr);
  ASSERT_NE(storeY, nullptr);
  ASSERT_NE(storeA, nullptr);
  ASSERT_NE(storeB, nullptr);

  auto *storeXNode = findAccessNode<StoreSVFGNode>(*built->graph, storeX);
  auto *storeYNode = findAccessNode<StoreSVFGNode>(*built->graph, storeY);
  auto *storeANode = findAccessNode<StoreSVFGNode>(*built->graph, storeA);
  auto *storeBNode = findAccessNode<StoreSVFGNode>(*built->graph, storeB);
  ASSERT_NE(storeXNode, nullptr);
  ASSERT_NE(storeYNode, nullptr);
  ASSERT_NE(storeANode, nullptr);
  ASSERT_NE(storeBNode, nullptr);

  auto hasCallAInToFunction = [&](SVFGNode *src, const Function *callee) {
    for (SVFGEdge *edge : src->getOutEdges()) {
      if (edge->getEdgeKind() != SVFGEdgeK::CallAIn)
        continue;
      auto *fin = dyn_cast<FormalInSVFGNode>(edge->getDstNode());
      if (fin && fin->getFunction() == callee)
        return true;
    }
    return false;
  };

  const Function *worker1 = module->getFunction("worker1");
  const Function *worker2 = module->getFunction("worker2");
  // Overwritten singleton store @x must NOT leak into worker1's FormalIn,
  // while the killing store @y MUST flow into worker1.
  EXPECT_FALSE(hasCallAInToFunction(storeXNode, worker1));
  EXPECT_TRUE(hasCallAInToFunction(storeYNode, worker1));
  // Both dominating store @a and non-dominating conditional branch store @b
  // MUST reach worker2's FormalIn.
  EXPECT_TRUE(hasCallAInToFunction(storeANode, worker2));
  EXPECT_TRUE(hasCallAInToFunction(storeBNode, worker2));

  // Join of worker1 must feed ActualOut -> worker2's FormalIn (join -> fork).
  const CallBase *firstJoin = nullptr;
  for (Instruction &inst : instructions(mainFn)) {
    if (auto *call = dyn_cast<CallBase>(&inst)) {
      if (call->getCalledFunction() &&
          call->getCalledFunction()->getName() == "pthread_join") {
        firstJoin = call;
        break;
      }
    }
  }
  ASSERT_NE(firstJoin, nullptr);
  bool sawJoinToFork = false;
  for (SVFGNode *aout : built->graph->getActualOuts(firstJoin)) {
    if (hasCallAInToFunction(aout, worker2))
      sawJoinToFork = true;
  }
  EXPECT_TRUE(sawJoinToFork);
}

TEST_F(ValueFlowTest, ThreadOverlayRequiresExcludingLockToMatchSpanLock) {
  auto module = parseModule(R"(
    declare i32 @pthread_mutex_lock(i8*)
    declare i32 @pthread_mutex_unlock(i8*)

    @lock_a = global i8 0
    @lock_b = global i8 0
    @slot = global i8* null
    @first = global i8 0
    @second = global i8 0

    define void @writer() {
    entry:
      call i32 @pthread_mutex_lock(i8* @lock_b)
      call i32 @pthread_mutex_lock(i8* @lock_a)
      store i8* @first, i8** @slot
      call i32 @pthread_mutex_unlock(i8* @lock_a)
      call i32 @pthread_mutex_lock(i8* @lock_a)
      store i8* @second, i8** @slot
      call i32 @pthread_mutex_unlock(i8* @lock_a)
      call i32 @pthread_mutex_unlock(i8* @lock_b)
      ret void
    }

    define i8* @reader() {
    entry:
      call i32 @pthread_mutex_lock(i8* @lock_a)
      %value = load i8*, i8** @slot
      call i32 @pthread_mutex_unlock(i8* @lock_a)
      ret i8* %value
    }
  )");
  ASSERT_NE(module, nullptr);

  auto built = buildThreadGraph(*module);
  ASSERT_NE(built->graph, nullptr);

  mhp::LockSetAnalysis locks(*module);
  locks.analyze();

  Function &writer = *module->getFunction("writer");
  const StoreInst *firstStore = nthStore(writer, 0);
  const LoadInst *load = firstLoad(*module->getFunction("reader"));
  ASSERT_NE(firstStore, nullptr);
  ASSERT_NE(load, nullptr);

  auto *firstNode = findAccessNode<StoreSVFGNode>(*built->graph, firstStore);
  auto *loadNode = findAccessNode<LoadSVFGNode>(*built->graph, load);
  ASSERT_NE(firstNode, nullptr);
  ASSERT_NE(loadNode, nullptr);

  CrossFunctionMHP parallel;
  ThreadAwareSVFGBuilder overlay(*built->graph, parallel, &locks);
  overlay.build();

  // Reader only holds @lock_a, which writer releases between the two stores.
  // @lock_b spans both stores in writer, but does NOT exclude reader, so the
  // first store's value can be observed by reader and must NOT be pruned.
  EXPECT_TRUE(hasInterferenceEdge(firstNode, loadNode));
}

} // namespace
