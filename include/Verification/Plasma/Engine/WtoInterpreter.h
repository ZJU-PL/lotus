//===-- Verification/Plasma/Engine/WtoInterpreter.h --------------------===//
//
// Weak Topological Ordering (Bourdoncle 1993) interpreter and interprocedural
// ICFG driver for Plasma.
//
// Evaluates procedures directly over LLVM CFGs decomposed into Bourdoncle
// WTO components without constructing PathExpressions or RegexDAGs, eliminating
// exponential path-expression blowup on irreducible / large switch CFGs.
//
// Preserves exact LoopFixpointOptions (delay, static thresholds, narrowing,
// immediate interpolation widening) and releases loop exit edges, LOI storage,
// return accumulators, and enter-call callbacks only after cycle stabilization
// so pre-narrowing states cannot pollute downstream blocks.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"

#include "Verification/Plasma/Domain/Core/AbstractDomain.h"
#include "Verification/Plasma/Engine/EnterCallRegistrar.h"
#include "Verification/Plasma/Engine/Fluid.h"
#include "Verification/Plasma/Engine/LoiStorage.h"
#include "Verification/Plasma/Engine/Summarizers/FixpointLoopSummarizer.h"
#include "Verification/Plasma/Engine/Summarizers/ICallSummarizer.h"
#include "Verification/Plasma/Engine/Summarizers/InterpretCallSummarizer.h"
#include "Verification/Plasma/Engine/Summarizers/LoopThresholds.h"
#include "Verification/Plasma/Engine/Worklist.h"
#include "Verification/Plasma/Graphs/CallGraph.h"
#include "Verification/Plasma/Support/PlasmaStats.h"
#include "Verification/Plasma/Support/Transition.h"

#include <algorithm>
#include <functional>
#include <limits>
#include <memory>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace symabs_ai {
class HeapRegionOracle;
} // namespace symabs_ai

namespace lotus {
namespace plasma {

/// Single element in a Bourdoncle Weak Topological Ordering (either a singleton
/// block vertex or a cycle `(head, body...)` with closed member set).
struct WtoElement {
  bool isCycle = false;
  const llvm::BasicBlock *head = nullptr;
  std::vector<WtoElement> body;
  std::unordered_set<const llvm::BasicBlock *> members;
};

struct BourdoncleWto {
  std::vector<WtoElement> elements;
  std::unordered_set<const llvm::BasicBlock *> reachable;

  static BourdoncleWto build(const llvm::Function &F);
};

/// Precomputed exact SSA dead-variable sets along reachable CFG edges `(B, S)`
/// (non-alloca integer/pointer Instructions of `F` that die exiting `B -> S`).
struct FunctionSsaLiveness {
  struct EdgeKey {
    const llvm::BasicBlock *src = nullptr;
    const llvm::BasicBlock *dst = nullptr;
    bool operator==(const EdgeKey &o) const {
      return src == o.src && dst == o.dst;
    }
  };
  struct EdgeKeyHash {
    std::size_t operator()(const EdgeKey &k) const noexcept {
      std::size_t h1 = std::hash<const void *>{}(k.src);
      std::size_t h2 = std::hash<const void *>{}(k.dst);
      return h1 ^ (h2 * 0x9e3779b97f4a7c15ULL + (h1 << 6) + (h1 >> 2));
    }
  };

  std::unordered_map<EdgeKey, std::vector<const llvm::Value *>, EdgeKeyHash>
      deadOnEdge;

  static FunctionSsaLiveness compute(const llvm::Function &F);
};

template <typename StateT> class WtoInterpreter final {
public:
  using Domain = AbstractDomain<Transition, StateT>;

  WtoInterpreter(PlasmaStats &stats, const Domain &domain,
                 const IFluid<StateT> &fluid,
                 LoopFixpointOptions loopOptions = {})
      : stats_(stats), domain_(domain), fluid_(fluid),
        loopOptions_(std::move(loopOptions)) {}

  void setLoopFixpointOptions(LoopFixpointOptions opts) {
    loopOptions_ = std::move(opts);
  }
  const LoopFixpointOptions &loopFixpointOptions() const {
    return loopOptions_;
  }

  void setTimer(std::function<bool()> continueProcessing) {
    timer_ = std::move(continueProcessing);
  }

  /// Interpret from entry of \p F to \p target block (entry state after PHIs).
  StateT interpretToBlock(const llvm::Function &F,
                          const llvm::BasicBlock &target,
                          const StateT &initialInput,
                          ICallSummarizer<StateT> *callSum = nullptr) {
    MapBasedStorage<const llvm::BasicBlock *, StateT> storage;
    NoOpEnterCallRegistrar<StateT> noop;
    std::unordered_set<const llvm::BasicBlock *> lois = {&target};
    std::unordered_set<const llvm::Function *> emptyEnters;
    (void)interpretProcedureImpl(F, initialInput, lois, emptyEnters, storage,
                                 noop, callSum, /*collectReturn=*/false);
    auto it = storage.getMap().find(const_cast<llvm::BasicBlock *>(&target));
    return (it != storage.getMap().end()) ? it->second : domain_.bottom();
  }

  /// Interpret from entry of \p F to procedure return (join of all return paths).
  StateT interpretForReturn(const llvm::Function &F, const StateT &initialInput,
                            ICallSummarizer<StateT> *callSum = nullptr) {
    MapBasedStorage<const llvm::BasicBlock *, StateT> storage;
    NoOpEnterCallRegistrar<StateT> noop;
    std::unordered_set<const llvm::BasicBlock *> emptyLois;
    std::unordered_set<const llvm::Function *> emptyEnters;
    return interpretProcedureImpl(F, initialInput, emptyLois, emptyEnters,
                                  storage, noop, callSum, /*collectReturn=*/true);
  }

  /// Full procedure interpretation for ICFG worklist: records all LOI block
  /// entry states into \p storage and invokes \p enterCallRegistrar before
  /// direct calls to \p enterCallsOfInterest.
  void interpretProcedure(
      const llvm::Function &F, const StateT &initialInput,
      const std::unordered_set<const llvm::BasicBlock *> &locationsOfInterest,
      const std::unordered_set<const llvm::Function *> &enterCallsOfInterest,
      MapBasedStorage<const llvm::BasicBlock *, StateT> &storage,
      IEnterCallRegistrar<StateT> &enterCallRegistrar,
      ICallSummarizer<StateT> *callSum) {
    (void)interpretProcedureImpl(F, initialInput, locationsOfInterest,
                                 enterCallsOfInterest, storage,
                                 enterCallRegistrar, callSum,
                                 /*collectReturn=*/false);
  }

  const BourdoncleWto &wtoOf(const llvm::Function &F) {
    auto it = wtoCache_.find(&F);
    if (it != wtoCache_.end())
      return it->second;
    auto inserted = wtoCache_.emplace(&F, BourdoncleWto::build(F));
    return inserted.first->second;
  }

  const FunctionSsaLiveness &livenessOf(const llvm::Function &F) const {
    auto it = livenessCache_.find(&F);
    if (it != livenessCache_.end())
      return it->second;
    auto inserted =
        livenessCache_.emplace(&F, FunctionSsaLiveness::compute(F));
    return inserted.first->second;
  }

private:

  struct CycleSink {
    std::vector<std::pair<const llvm::BasicBlock *, StateT>> exitEdges;
    std::vector<std::pair<const llvm::BasicBlock *, StateT>> loiStates;
    std::vector<std::pair<std::string, StateT>> enterCalls;
    std::optional<StateT> returnAcc;

    void addExit(const llvm::BasicBlock *dst, const StateT &st) {
      exitEdges.emplace_back(dst, st);
    }
    void addLoi(const llvm::BasicBlock *bb, const StateT &st) {
      loiStates.emplace_back(bb, st);
    }
    void addEnterCall(std::string name, const StateT &st) {
      enterCalls.emplace_back(std::move(name), st);
    }
  };

  static const llvm::Instruction *firstNonPhi(const llvm::BasicBlock *bb) {
    if (!bb)
      return nullptr;
    for (const llvm::Instruction &I : *bb) {
      if (!llvm::isa<llvm::PHINode>(&I))
        return &I;
    }
    return nullptr;
  }

  static const llvm::Instruction *nextInstruction(const llvm::Instruction &I) {
    auto it = I.getIterator();
    ++it;
    if (it == I.getParent()->end())
      return nullptr;
    return &*it;
  }

  static const llvm::Function *implementedDirectCallee(const llvm::Instruction &I) {
    const auto *call = llvm::dyn_cast<llvm::CallBase>(&I);
    if (!call)
      return nullptr;
    const llvm::Function *callee = call->getCalledFunction();
    if (!callee || callee->isDeclaration() || callee->empty())
      return nullptr;
    return callee;
  }

  struct RunContext {
    const llvm::Function &F;
    const std::unordered_set<const llvm::BasicBlock *> &lois;
    const std::unordered_set<const llvm::Function *> &enterCalls;
    MapBasedStorage<const llvm::BasicBlock *, StateT> &storage;
    IEnterCallRegistrar<StateT> &enterCallRegistrar;
    ICallSummarizer<StateT> *callSum = nullptr;
    bool collectReturn = false;
    bool splitCalls = false;
    const FunctionSsaLiveness *liveness = nullptr;
    std::unordered_map<const llvm::BasicBlock *, StateT> inState;
    StateT returnState;
  };

  StateT pruneDeadOnEdge(const RunContext &ctx, const llvm::BasicBlock *src,
                         const llvm::BasicBlock *dst, StateT st) const {
    if (!ctx.liveness || !src || !dst || !loopOptions_.pruneDeadVariables ||
        !domain_.supportsForget() || domain_.isBottom(st))
      return st;
    if (ctx.lois.count(dst) != 0 && dst->size() == 1) {
      if (const auto *ret =
              llvm::dyn_cast<llvm::ReturnInst>(dst->getTerminator())) {
        if (ret->getNumOperands() == 0)
          return st;
      }
    }
    auto it =
        ctx.liveness->deadOnEdge.find(FunctionSsaLiveness::EdgeKey{src, dst});
    if (it == ctx.liveness->deadOnEdge.end() || it->second.empty())
      return st;
    return domain_.forgetVars(std::move(st), it->second);
  }

  void joinInto(std::unordered_map<const llvm::BasicBlock *, StateT> &map,
                const llvm::BasicBlock *bb, const StateT &st) const {
    if (!bb || domain_.isBottom(st))
      return;
    auto it = map.find(bb);
    if (it == map.end())
      map.emplace(bb, st);
    else
      it->second = domain_.join(it->second, st);
  }

  void emitEdgeToCycle(RunContext &ctx, const WtoElement *curCycle,
                       const llvm::BasicBlock *dst, const StateT &st,
                       StateT *headNextAcc, CycleSink *sink) const {
    if (!dst || domain_.isBottom(st))
      return;
    if (!curCycle) {
      joinInto(ctx.inState, dst, st);
      return;
    }
    if (dst == curCycle->head) {
      if (headNextAcc)
        *headNextAcc = domain_.isBottom(*headNextAcc)
                           ? st
                           : domain_.join(*headNextAcc, st);
      return;
    }
    if (curCycle->members.count(dst) > 0) {
      joinInto(ctx.inState, dst, st);
      return;
    }
    if (sink)
      sink->addExit(dst, st);
  }

  void emitLoi(RunContext &ctx, const llvm::BasicBlock *bb, const StateT &st,
               CycleSink *sink) const {
    if (!bb || ctx.lois.count(bb) == 0 || domain_.isBottom(st))
      return;
    if (sink)
      sink->addLoi(bb, st);
    else
      ctx.storage.store(const_cast<llvm::BasicBlock *>(bb), st);
  }

  void emitEnterCall(RunContext &ctx, const std::string &name, const StateT &st,
                     CycleSink *sink) const {
    if (domain_.isBottom(st))
      return;
    if (sink)
      sink->addEnterCall(name, st);
    else
      ctx.enterCallRegistrar.registerEnterCall(name, st);
  }

  void emitReturn(RunContext &ctx, const StateT &st, CycleSink *sink) const {
    if (!ctx.collectReturn || domain_.isBottom(st))
      return;
    if (sink) {
      sink->returnAcc =
          sink->returnAcc ? domain_.join(*sink->returnAcc, st) : st;
    } else {
      ctx.returnState = domain_.join(ctx.returnState, st);
    }
  }

  void flushSink(RunContext &ctx, const WtoElement *parentCycle,
                 StateT *parentHeadNextAcc, CycleSink *parentSink,
                 CycleSink &&childSink) const {
    for (const auto &e : childSink.exitEdges)
      emitEdgeToCycle(ctx, parentCycle, e.first, e.second, parentHeadNextAcc,
                      parentSink);
    for (const auto &l : childSink.loiStates)
      emitLoi(ctx, l.first, l.second, parentSink);
    for (const auto &c : childSink.enterCalls)
      emitEnterCall(ctx, c.first, c.second, parentSink);
    if (childSink.returnAcc)
      emitReturn(ctx, *childSink.returnAcc, parentSink);
  }

  void executeBlock(RunContext &ctx, const llvm::BasicBlock *bb,
                    const WtoElement *curCycle, StateT *headNextAcc,
                    CycleSink *sink) const {
    auto itState = ctx.inState.find(bb);
    if (itState == ctx.inState.end())
      return;
    StateT cur = itState->second;
    if (fluid_.shallBeAbstracted(cur))
      cur = domain_.alpha(cur);
    if (domain_.isBottomLiteral(cur) ||
        domain_.isEqBottomResult(cur).isTrueForAbstraction()) {
      return;
    }

    emitLoi(ctx, bb, cur, sink);

    const llvm::Instruction *segmentStart = firstNonPhi(bb);
    bool terminatedByInvoke = false;

    if (ctx.splitCalls) {
      for (const llvm::Instruction &I : *bb) {
        const llvm::Function *callee = implementedDirectCallee(I);
        if (!callee)
          continue;
        const auto *call = llvm::cast<llvm::CallBase>(&I);

        if (segmentStart && segmentStart != &I) {
          const Transition segT = Transition::makeEdge(
              0, bb, bb, 0, 1, segmentStart, &I);
          cur = domain_.post(segT, cur);
          if (domain_.isBottom(cur))
            return;
        }

        if (const auto *invoke = llvm::dyn_cast<llvm::InvokeInst>(call)) {
          const llvm::BasicBlock *normalDest = invoke->getNormalDest();
          const llvm::BasicBlock *unwindDest = invoke->getUnwindDest();
          const Transition retSumT = Transition::makeReturnSummary(
              0, bb, normalDest, 0, 0, callee, call);
          const StateT afterCall = domain_.postCall(retSumT, cur);
          if (ctx.enterCalls.count(callee) > 0)
            emitEnterCall(ctx, callee->getName().str(), afterCall, sink);
          const StateT sum =
              ctx.callSum ? ctx.callSum->summarizeCall(
                                retSumT, callee->getName().str(), afterCall)
                          : afterCall;
          const StateT afterRet = pruneDeadOnEdge(
              ctx, bb, normalDest, domain_.postReturn(retSumT, cur, sum));
          emitEdgeToCycle(ctx, curCycle, normalDest, afterRet, headNextAcc,
                          sink);
          const Transition unwindT =
              Transition::makeEdge(0, bb, unwindDest, 0, 0, &I, nullptr);
          emitEdgeToCycle(
              ctx, curCycle, unwindDest,
              pruneDeadOnEdge(ctx, bb, unwindDest, domain_.post(unwindT, cur)),
              headNextAcc, sink);
          terminatedByInvoke = true;
          segmentStart = nullptr;
          break;
        }

        const Transition callT = Transition::makeReturnSummary(
            0, bb, bb, 0, 1, callee, call);
        const StateT afterCall = domain_.postCall(callT, cur);
        if (ctx.enterCalls.count(callee) > 0)
          emitEnterCall(ctx, callee->getName().str(), afterCall, sink);
        if (ctx.callSum) {
          const StateT sum = ctx.callSum->summarizeCall(
              callT, callee->getName().str(), afterCall);
          cur = domain_.postReturn(callT, cur, sum);
        } else {
          cur = afterCall;
        }
        if (domain_.isBottom(cur))
          return;
        segmentStart = nextInstruction(I);
      }
    }

    if (terminatedByInvoke)
      return;

    const llvm::Instruction *term = bb->getTerminator();
    if (!term)
      return;

    if (llvm::isa<llvm::ReturnInst>(term)) {
      if (ctx.collectReturn) {
        const Transition retEdge =
            Transition::makeEdge(0, bb, nullptr, 0, 0, segmentStart, nullptr);
        emitReturn(ctx, domain_.post(retEdge, cur), sink);
      }
      return;
    }

    // Deduplicate outgoing CFG successors (critical for dense multi-case switches).
    llvm::SmallVector<const llvm::BasicBlock *, 8> uniqSuccs;
    llvm::SmallPtrSet<const llvm::BasicBlock *, 8> seenSuccs;
    for (const llvm::BasicBlock *succ : llvm::successors(bb)) {
      if (seenSuccs.insert(succ).second)
        uniqSuccs.push_back(succ);
    }
    if (uniqSuccs.empty())
      return;

    const bool canSplitBody = domain_.supportsSplitBlockTransfer() &&
                              uniqSuccs.size() > 1 && segmentStart &&
                              segmentStart != term;
    if (canSplitBody) {
      const Transition bodyT =
          Transition::makeEdge(0, bb, bb, 0, 1, segmentStart, term);
      cur = domain_.post(bodyT, cur);
      if (domain_.isBottom(cur))
        return;
      segmentStart = term;
    }

    for (const llvm::BasicBlock *succ : uniqSuccs) {
      const Transition edgeT =
          Transition::makeEdge(0, bb, succ, 0, 0, segmentStart, nullptr);
      emitEdgeToCycle(ctx, curCycle, succ,
                      pruneDeadOnEdge(ctx, bb, succ, domain_.post(edgeT, cur)),
                      headNextAcc, sink);
    }
  }

  void executeElement(RunContext &ctx, const WtoElement &elem,
                      const WtoElement *parentCycle, StateT *parentHeadNextAcc,
                      CycleSink *parentSink,
                      unsigned enclosingCycleDepth = 0) const {
    if (timer_ && !timer_())
      return;

    if (!elem.isCycle) {
      executeBlock(ctx, elem.head, parentCycle, parentHeadNextAcc, parentSink);
      return;
    }

    // Save external entry states targeting any member (handles irreducible loops).
    std::unordered_map<const llvm::BasicBlock *, StateT> extSeeds;
    bool anyReachable = false;
    for (const llvm::BasicBlock *m : elem.members) {
      auto it = ctx.inState.find(m);
      if (it != ctx.inState.end() && !domain_.isBottom(it->second)) {
        extSeeds.emplace(m, it->second);
        anyReachable = true;
      }
    }
    if (!anyReachable)
      return;

    StateT headExt = domain_.bottom();
    if (auto hIt = extSeeds.find(elem.head); hIt != extSeeds.end())
      headExt = hIt->second;

    auto computeNestedCycleDepth = [](const WtoElement &root) {
      std::function<unsigned(const WtoElement &)> depthOf =
          [&](const WtoElement &e) -> unsigned {
        unsigned maxChild = 0;
        for (const WtoElement &child : e.body) {
          if (child.isCycle) {
            const unsigned d = 1u + depthOf(child);
            if (d > maxChild)
              maxChild = d;
          }
        }
        return maxChild;
      };
      return depthOf(root);
    };
    const unsigned nestedDepth = computeNestedCycleDepth(elem);
    const bool hasNestedCycle = nestedDepth > 0;
    const bool deeplyNested = (nestedDepth >= 2 || enclosingCycleDepth >= 4);

    unsigned effectiveDelay =
        domain_.prefersImmediateInterpolationWidening()
            ? 0
            : loopOptions_.widenDelay;
    if (deeplyNested)
      effectiveDelay = 0;
    else if (hasNestedCycle && effectiveDelay > 1)
      effectiveDelay = 1;

    const std::vector<int64_t> *activeThresholds = nullptr;
    if (!deeplyNested) {
      if (loopOptions_.usePerLoopThresholds) {
        auto tIt = loopThresholdsCache_.find(elem.head);
        if (tIt == loopThresholdsCache_.end()) {
          const llvm::Module *M =
              (elem.head && elem.head->getParent())
                  ? elem.head->getParent()->getParent()
                  : nullptr;
          const llvm::DataLayout *DL = M ? &M->getDataLayout() : nullptr;
          tIt = loopThresholdsCache_
                    .emplace(elem.head,
                             collectLoopThresholdsForBlocks(
                                 elem.members, DL, hasNestedCycle ? 8 : 16))
                    .first;
        }
        if (!tIt->second.empty())
          activeThresholds = &tIt->second;
      } else if (!loopOptions_.thresholds.empty()) {
        activeThresholds = &loopOptions_.thresholds;
      }
    }
    const bool useThresholds = activeThresholds != nullptr;

    StateT pre = headExt;
    CycleSink stabilizedSink;
    unsigned widenIter = 0;

    auto runPass = [&](const StateT &headState, StateT &nextHeadOut,
                       CycleSink &passSink) {
      for (const llvm::BasicBlock *m : elem.members) {
        if (m == elem.head)
          continue;
        auto sIt = extSeeds.find(m);
        if (sIt == extSeeds.end())
          ctx.inState.erase(m);
        else
          ctx.inState[m] = sIt->second;
      }
      if (domain_.isBottom(headState))
        ctx.inState.erase(elem.head);
      else
        ctx.inState[elem.head] = headState;

      nextHeadOut = domain_.bottom();
      executeBlock(ctx, elem.head, &elem, &nextHeadOut, &passSink);
      for (const WtoElement &child : elem.body) {
        if (timer_ && !timer_())
          break;
        executeElement(ctx, child, &elem, &nextHeadOut, &passSink,
                       enclosingCycleDepth + 1);
      }
    };

    // Ascending phase (delayed join -> threshold/standard widening).
    while (true) {
      if (timer_ && !timer_()) {
        stats_.increment(PlasmaStats::Key::LOOP_WIDENING_TOP_FALLBACKS);
        pre = domain_.top();
        CycleSink topSink;
        StateT dummyNext = domain_.bottom();
        runPass(pre, dummyNext, topSink);
        stabilizedSink = std::move(topSink);
        break;
      }

      stats_.increment(PlasmaStats::Key::LOOP_SUMMARIZER_FIXPOINT_ITERATIONS);
      StateT nextHeadAcc = domain_.bottom();
      CycleSink curSink;
      runPass(pre, nextHeadAcc, curSink);

      StateT candidate = domain_.join(headExt, nextHeadAcc);
      auto subRes = domain_.subsetEq(candidate, pre);
      candidate = subRes.getLhs();
      pre = subRes.getRhs();
      if (subRes.isTrueForAbstraction()) {
        stabilizedSink = std::move(curSink);
        break;
      }

      if (widenIter >= loopOptions_.maxAscendingIterations) {
        stats_.increment(PlasmaStats::Key::LOOP_WIDENING_TOP_FALLBACKS);
        pre = domain_.top();
        StateT dummyNext = domain_.bottom();
        CycleSink topSink;
        runPass(pre, dummyNext, topSink);
        stabilizedSink = std::move(topSink);
        break;
      }

      if (widenIter < effectiveDelay) {
        pre = domain_.join(pre, candidate);
      } else if (useThresholds) {
        pre = domain_.widenWithThresholds(pre, candidate, *activeThresholds);
      } else {
        pre = domain_.widen(pre, candidate);
      }
      ++widenIter;
    }

    // Descending narrowing phase (strictly gated before flushing exit edges).
    const unsigned effectiveNarrowIters =
        deeplyNested
            ? 0u
            : (hasNestedCycle ? std::min(loopOptions_.narrowingIterations, 1u)
                              : loopOptions_.narrowingIterations);
    if (loopOptions_.enableNarrowing && domain_.supportsNarrowing() &&
        widenIter > 0 && !(timer_ && !timer_())) {
      bool needFinalPassForNarrowed = false;
      for (unsigned nIter = 0; nIter < effectiveNarrowIters; ++nIter) {
        if (timer_ && !timer_())
          break;
        StateT nextHeadAcc = domain_.bottom();
        CycleSink narrowSink;
        runPass(pre, nextHeadAcc, narrowSink);
        StateT withEntry = domain_.join(headExt, nextHeadAcc);
        StateT narrowed =
            useThresholds
                ? domain_.narrowWithThresholds(pre, withEntry, *activeThresholds)
                : domain_.narrow(pre, withEntry);
        if (domain_.equal(narrowed, pre)) {
          stabilizedSink = std::move(narrowSink);
          needFinalPassForNarrowed = false;
          break;
        }
        pre = std::move(narrowed);
        needFinalPassForNarrowed = true;
      }
      if (needFinalPassForNarrowed) {
        StateT finalNext = domain_.bottom();
        CycleSink finalSink;
        runPass(pre, finalNext, finalSink);
        stabilizedSink = std::move(finalSink);
      }
    }

    // Release stabilized cycle exits / LOIs / returns / enter-calls ONLY NOW.
    flushSink(ctx, parentCycle, parentHeadNextAcc, parentSink,
              std::move(stabilizedSink));
  }

  StateT interpretProcedureImpl(
      const llvm::Function &F, const StateT &initialInput,
      const std::unordered_set<const llvm::BasicBlock *> &locationsOfInterest,
      const std::unordered_set<const llvm::Function *> &enterCallsOfInterest,
      MapBasedStorage<const llvm::BasicBlock *, StateT> &storage,
      IEnterCallRegistrar<StateT> &enterCallRegistrar,
      ICallSummarizer<StateT> *callSum, bool collectReturn) {
    if (F.isDeclaration() || F.empty() || domain_.isBottom(initialInput))
      return domain_.bottom();

    const BourdoncleWto &wto = wtoOf(F);
    const bool splitCalls = (callSum != nullptr) || !enterCallsOfInterest.empty();
    const FunctionSsaLiveness *liveness =
        (loopOptions_.pruneDeadVariables && domain_.supportsForget())
            ? &livenessOf(F)
            : nullptr;
    RunContext ctx{F,
                   locationsOfInterest,
                   enterCallsOfInterest,
                   storage,
                   enterCallRegistrar,
                   callSum,
                   collectReturn,
                   splitCalls,
                   liveness,
                   {},
                   domain_.bottom()};
    ctx.inState.emplace(&F.getEntryBlock(), initialInput);

    for (const WtoElement &elem : wto.elements) {
      if (timer_ && !timer_())
        break;
      executeElement(ctx, elem, nullptr, nullptr, nullptr);
    }

    return ctx.returnState;
  }

  PlasmaStats &stats_;
  const Domain &domain_;
  const IFluid<StateT> &fluid_;
  LoopFixpointOptions loopOptions_;
  std::function<bool()> timer_;
  mutable std::unordered_map<const llvm::Function *, BourdoncleWto> wtoCache_;
  mutable std::unordered_map<const llvm::Function *, FunctionSsaLiveness>
      livenessCache_;
  mutable std::unordered_map<const llvm::BasicBlock *, std::vector<int64_t>>
      loopThresholdsCache_;
};

/// Interprocedural driver powered strictly by Bourdoncle WTO (no RegexDAGs).
template <typename StateT> class WtoIcfgInterpreter final {
public:
  using LOI = CallGraph::LOI;
  using Domain = AbstractDomain<Transition, StateT>;
  using WtoIpr = WtoInterpreter<StateT>;
  using CallSummarizer = ICallSummarizer<StateT>;
  using CallSummarizerFactory =
      std::function<std::unique_ptr<CallSummarizer>(WtoIpr &)>;

  WtoIcfgInterpreter(const llvm::Module &M, const llvm::Function *entry,
                     const std::vector<LOI> &locationsOfInterest,
                     PlasmaStats &stats, const Domain &domain,
                     const IFluid<StateT> &fluid, const StateT &initialState,
                     const symabs_ai::HeapRegionOracle *oracle = nullptr,
                     LoopFixpointOptions loopOpts = {},
                     CallSummarizerOptions callOpts = {})
      : WtoIcfgInterpreter(
            M,
            entry ? llvm::ArrayRef<const llvm::Function *>{entry}
                  : llvm::ArrayRef<const llvm::Function *>{},
            locationsOfInterest, stats, domain, fluid, initialState, oracle,
            std::move(loopOpts), std::move(callOpts)) {}

  WtoIcfgInterpreter(const llvm::Module &M,
                     llvm::ArrayRef<const llvm::Function *> initialProcedures,
                     const std::vector<LOI> &locationsOfInterest,
                     PlasmaStats &stats, const Domain &domain,
                     const IFluid<StateT> &fluid, const StateT &initialState,
                     const symabs_ai::HeapRegionOracle *oracle = nullptr,
                     LoopFixpointOptions loopOpts = {},
                     CallSummarizerOptions callOpts = {})
      : M_(M), lois_(locationsOfInterest), stats_(stats), domain_(domain),
        fluid_(fluid), initialState_(initialState),
        loopFixpointOptions_(std::move(loopOpts)),
        callSummarizerOptions_(std::move(callOpts)),
        cg_(M, initialProcedures, locationsOfInterest, oracle) {}

  void setLoopFixpointOptions(LoopFixpointOptions opts) {
    loopFixpointOptions_ = std::move(opts);
  }
  void setCallSummarizerOptions(CallSummarizerOptions opts) {
    callSummarizerOptions_ = std::move(opts);
  }
  void setCallSummarizerFactory(CallSummarizerFactory factory) {
    callSummarizerFactory_ = std::move(factory);
  }

  const CallGraph &callGraph() const { return cg_; }

  void interpret(MapBasedStorage<const llvm::BasicBlock *, StateT> &storage) {
    interpret(storage, [](WtoIpr &, CallSummarizer *,
                          const MapBasedStorage<const llvm::BasicBlock *,
                                                StateT> &) {});
  }

  template <typename PostFn>
  void interpret(MapBasedStorage<const llvm::BasicBlock *, StateT> &storage,
                 PostFn &&onFinishedWithSummarizer) {
    stats_.start(PlasmaStats::Key::OVERALL_TIME);

    WtoIpr wtoIpr(stats_, domain_, fluid_, loopFixpointOptions_);

    const auto &procs = cg_.relevantProceduresTopsorted();
    std::unique_ptr<CallSummarizer> callSum;
    if (callSummarizerFactory_) {
      callSum = callSummarizerFactory_(wtoIpr);
    } else {
      callSum = std::make_unique<InterpretCallSummarizer<StateT>>(
          stats_, M_, domain_,
          [&wtoIpr, &callSum](const llvm::Function &callee,
                              const StateT &entryIn) -> StateT {
            return wtoIpr.interpretForReturn(callee, entryIn, callSum.get());
          },
          callSummarizerOptions_);
    }

    std::vector<const llvm::Function *> order(procs.begin(), procs.end());
    PriorityWorklist<const llvm::Function *, StateT> worklist(
        order,
        [&](const StateT &a, const StateT &b) { return domain_.join(a, b); });
    std::unordered_map<const llvm::Function *, StateT> committedInput;
    std::unordered_map<const llvm::Function *, unsigned> visitCount;
    std::unordered_map<const llvm::BasicBlock *, StateT> accumulatedStorage;
    EnterCallRegistrar enterCallRegistrar(&M_, &worklist, &domain_,
                                          &committedInput, &visitCount);

    for (const llvm::Function *proc : cg_.initialProceduresOfInterest())
      worklist.add(proc, initialState_);

    constexpr unsigned kMaxProcVisits = std::numeric_limits<unsigned>::max();
    while (worklist.advance()) {
      const llvm::Function *F = worklist.getWork();
      StateT input = worklist.getInput();
      if (domain_.isBottom(input))
        continue;

      auto cIt = committedInput.find(F);
      if (cIt != committedInput.end()) {
        if (domain_.leq(input, cIt->second))
          continue;
        unsigned &visits = visitCount[F];
        if (visits >= kMaxProcVisits)
          continue;
        ++visits;
        const StateT joined = domain_.join(cIt->second, input);
        input = (visits >= 2) ? domain_.widen(cIt->second, joined) : joined;
        if (domain_.leq(input, cIt->second))
          continue;
        cIt->second = input;
      } else {
        committedInput.emplace(F, input);
        visitCount.emplace(F, 1u);
      }

      stats_.increment(PlasmaStats::Key::ICFG_INTERPRETER_ENTERED_PROCEDURES);

      const auto procLoisVec = cg_.locationsOfInterest(*F);
      std::unordered_set<const llvm::BasicBlock *> procLois(
          procLoisVec.begin(), procLoisVec.end());
      const auto enterSuccsVec = cg_.successorsOfInterest(*F);
      std::unordered_set<const llvm::Function *> enterSuccs(
          enterSuccsVec.begin(), enterSuccsVec.end());

      MapBasedStorage<const llvm::BasicBlock *, StateT> procStorage;
      wtoIpr.interpretProcedure(*F, input, procLois, enterSuccs, procStorage,
                                enterCallRegistrar, callSum.get());
      for (const auto &kv : procStorage.getMap()) {
        auto accIt = accumulatedStorage.find(kv.first);
        if (accIt == accumulatedStorage.end())
          accumulatedStorage.emplace(kv.first, kv.second);
        else
          accIt->second = domain_.join(accIt->second, kv.second);
      }
    }

    for (const auto &kv : accumulatedStorage)
      storage.store(kv.first, kv.second);

    std::vector<const llvm::BasicBlock *> loiBlocks;
    loiBlocks.reserve(lois_.size());
    for (const LOI &loi : lois_) {
      if (loi.second)
        loiBlocks.push_back(loi.second);
    }
    storage.addDefaultsAndGetMap(loiBlocks, domain_.bottom());

    stats_.stop(PlasmaStats::Key::OVERALL_TIME);
    onFinishedWithSummarizer(wtoIpr, callSum.get(), storage);
  }

private:
  class EnterCallRegistrar final : public IEnterCallRegistrar<StateT> {
  public:
    static constexpr unsigned kMaxQueuedProcVisits =
        std::numeric_limits<unsigned>::max();

    EnterCallRegistrar(
        const llvm::Module *M,
        PriorityWorklist<const llvm::Function *, StateT> *wl,
        const Domain *domain,
        const std::unordered_map<const llvm::Function *, StateT>
            *committedInput,
        const std::unordered_map<const llvm::Function *, unsigned> *visitCount)
        : M_(M), worklist_(wl), domain_(domain),
          committedInput_(committedInput), visitCount_(visitCount) {}

    void registerEnterCall(const std::string &calleeName,
                           const StateT &calleeInput) override {
      if (!worklist_ || !M_)
        return;
      if (domain_ && domain_->isBottom(calleeInput))
        return;
      const llvm::Function *callee = M_->getFunction(calleeName);
      if (callee && !callee->isDeclaration()) {
        if (committedInput_ && domain_) {
          auto cIt = committedInput_->find(callee);
          if (cIt != committedInput_->end()) {
            if (domain_->leq(calleeInput, cIt->second))
              return;
            if (visitCount_) {
              auto vIt = visitCount_->find(callee);
              if (vIt != visitCount_->end() &&
                  vIt->second >= kMaxQueuedProcVisits)
                return;
            }
          }
        }
        worklist_->add(callee, calleeInput);
      }
    }

  private:
    const llvm::Module *M_ = nullptr;
    PriorityWorklist<const llvm::Function *, StateT> *worklist_ = nullptr;
    const Domain *domain_ = nullptr;
    const std::unordered_map<const llvm::Function *, StateT>
        *committedInput_ = nullptr;
    const std::unordered_map<const llvm::Function *, unsigned> *visitCount_ =
        nullptr;
  };

  const llvm::Module &M_;
  std::vector<LOI> lois_;
  PlasmaStats &stats_;
  const Domain &domain_;
  const IFluid<StateT> &fluid_;
  StateT initialState_;
  LoopFixpointOptions loopFixpointOptions_;
  CallSummarizerOptions callSummarizerOptions_;
  CallSummarizerFactory callSummarizerFactory_;
  CallGraph cg_;
};

} // namespace plasma
} // namespace lotus

#include "Verification/Plasma/PlasmaSymAbs.h"
extern template class lotus::plasma::WtoInterpreter<bool>;
extern template class lotus::plasma::WtoInterpreter<lotus::plasma::SymAbsState>;
extern template class lotus::plasma::WtoIcfgInterpreter<bool>;
