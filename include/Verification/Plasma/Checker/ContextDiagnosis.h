//===-- Verification/Plasma/Checker/ContextDiagnosis.h ----------------------===//
//
// Demand-driven calling-context diagnosis post-pass for native property checks.
//
// When enabled via PlasmaPropertyOptions::enableContextDiagnosis, runs only after
// the main analysis finishes and only on small/medium callees that produced
// Warning or Error findings. Re-evaluates those callees under individual
// bounded caller contexts (using stabilized caller block states and the warm
// call summarizer) so findings carry per-context verdicts and call traces.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Verification/Plasma/Support/Transition.h"
#include "Verification/Plasma/Engine/Fluid.h"
#include "Verification/Plasma/Engine/EnterCallRegistrar.h"
#include "Verification/Plasma/Engine/WtoInterpreter.h"
#include "Verification/Plasma/Support/PlasmaStats.h"
#include "Verification/Plasma/Engine/LoiStorage.h"

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/Instructions.h"

#include <cstddef>
#include <iterator>
#include <unordered_set>

namespace lotus {
namespace plasma {
namespace detail {

struct DiagCallSite {
  const llvm::Function *caller = nullptr;
  const llvm::BasicBlock *callBB = nullptr;
  const llvm::CallBase *callInst = nullptr;
  const llvm::Function *callee = nullptr;
  unsigned ordinalInBlock = 1;
  bool multiCallInBlock = false;
};

struct DiagnosticContext {
  const llvm::Function *callee;
  llvm::ArrayRef<DiagCallSite> chain;
  const std::unordered_set<const llvm::BasicBlock *> &warnBlocks;
  llvm::ArrayRef<const llvm::BasicBlock *> orderedWarnBlocks;
};

void diagnoseWarningContextsImpl(
    const NativeCheckContext &ctx, PropertyCheckReport &report,
    llvm::function_ref<bool(const llvm::BasicBlock *)> hasReachableCallerState,
    llvm::function_ref<bool(const DiagnosticContext &, PropertyCheckReport &)>
        checkContext);

template <typename ProductState, typename DomainT>
inline ProductState advanceBlockStateToCall(
    const llvm::BasicBlock *bb, const llvm::Instruction *targetCall,
    const ProductState &entryState, const DomainT &domain,
    ICallSummarizer<ProductState> *callSum) {
  if (!bb || !targetCall || domain.isBottom(entryState)) {
    return entryState;
  }

  const llvm::Instruction *segStart = nullptr;
  for (const llvm::Instruction &I : *bb) {
    if (!llvm::isa<llvm::PHINode>(&I)) {
      segStart = &I;
      break;
    }
  }
  if (!segStart || segStart == targetCall) {
    return entryState;
  }

  ProductState cur = entryState;
  auto *mutBB = const_cast<llvm::BasicBlock *>(bb);
  for (const llvm::Instruction &I : *bb) {
    if (llvm::isa<llvm::PHINode>(&I)) {
      continue;
    }
    if (&I == targetCall) {
      if (segStart && segStart != targetCall) {
        const Transition segT =
            Transition::makeEdge(0, mutBB, mutBB, 0, 1, segStart, targetCall);
        cur = domain.post(segT, cur);
      }
      return cur;
    }
    if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
      const llvm::Function *callee = CB->getCalledFunction();
      if (callee && !callee->isDeclaration() && !callee->empty() &&
          !llvm::isa<llvm::InvokeInst>(CB) && callSum) {
        if (segStart && segStart != &I) {
          const Transition segT =
              Transition::makeEdge(0, mutBB, mutBB, 0, 1, segStart, &I);
          cur = domain.post(segT, cur);
          if (domain.isBottom(cur)) {
            return cur;
          }
        }
        const Transition callT = Transition::makeReturnSummary(
            0, mutBB, mutBB, 0, 1, callee, CB);
        const ProductState afterCall = domain.postCall(callT, cur);
        const ProductState sum =
            callSum->summarizeCall(callT, callee->getName().str(), afterCall);
        cur = domain.postReturn(callT, cur, sum);
        if (domain.isBottom(cur)) {
          return cur;
        }
        auto nextIt = std::next(I.getIterator());
        segStart = (nextIt == bb->end()) ? nullptr : &*nextIt;
      }
    }
  }
  return cur;
}

template <typename BaseDomainT, typename ProductState, typename CompoundDomainT>
inline void diagnoseWarningContexts(
    const llvm::Module &M, const BaseDomainT &baseDom,
    const NonZeroDomain &nzDom, const CompoundDomainT &compoundDomain,
    const NativeCheckContext &ctx, llvm::ArrayRef<PropertyKind> properties,
    const symabs_ai::HeapRegionOracle *oracle,
    ICallSummarizer<ProductState> *callSum,
    const MapBasedStorage<const llvm::BasicBlock *, ProductState> &stMap,
    PropertyCheckReport &report) {
  if (!ctx.enableContextDiagnosis || ctx.contextDiagnosisMaxContexts == 0 ||
      ctx.contextDiagnosisDepth == 0 ||
      report.totals.potentialViolations() == 0) {
    return;
  }

  auto hasReachableCallerState = [&](const llvm::BasicBlock *bb) -> bool {
    auto it = stMap.getMap().find(bb);
    return it != stMap.getMap().end() && !compoundDomain.isBottom(it->second);
  };

  NeverFluid<ProductState> fluid;
  PlasmaStats diagStats;
  WtoInterpreter<ProductState> wtoIpr(diagStats, compoundDomain, fluid,
                                      ctx.loopOpts);
  NoOpEnterCallRegistrar<ProductState> noop;
  std::unordered_set<const llvm::Function *> emptyEnters;

  auto checkContext = [&](const DiagnosticContext &context,
                          PropertyCheckReport &ctxReport) {
    const auto &[callee, chain, warnBlocks, orderedWarnBlocks] = context;
    auto entryIt = stMap.getMap().find(chain.front().callBB);
    if (entryIt == stMap.getMap().end()) {
      return false;
    }
    ProductState cur = entryIt->second;
    if (compoundDomain.isBottom(cur))
      return false;
    for (std::size_t i = 0; i < chain.size(); ++i) {
      const DiagCallSite &cs = chain[i];
      cur = advanceBlockStateToCall(cs.callBB, cs.callInst, cur,
                                    compoundDomain, callSum);
      if (compoundDomain.isBottom(cur))
        return false;
      auto *mutCallBB = const_cast<llvm::BasicBlock *>(cs.callBB);
      const Transition callT = Transition::makeReturnSummary(
          0, mutCallBB, mutCallBB, 0, 1, cs.callee, cs.callInst);
      cur = compoundDomain.postCall(callT, cur);
      if (compoundDomain.isBottom(cur))
        return false;
      if (i + 1 < chain.size()) {
        cur = wtoIpr.interpretToBlock(*cs.callee, *chain[i + 1].callBB, cur,
                                      callSum);
        if (compoundDomain.isBottom(cur))
          return false;
      }
    }

    MapBasedStorage<const llvm::BasicBlock *, ProductState> ctxStorage;
    wtoIpr.interpretProcedure(*callee, cur, warnBlocks, emptyEnters,
                              ctxStorage, noop, callSum);

    ctxReport.properties.assign(properties.begin(), properties.end());
    for (const llvm::BasicBlock *wBB : orderedWarnBlocks) {
      auto it = ctxStorage.getMap().find(wBB);
      const ProductState blockSt = (it != ctxStorage.getMap().end())
                                       ? it->second
                                       : compoundDomain.bottom();
      NativeBlockStateStepper<BaseDomainT> stepper(
          baseDom, nzDom, blockSt, callSum, &ctxStorage.getMap(), &warnBlocks,
          ctx.enableBackwardRefinement, ctx.backwardRefinementDepth);
      checkBlockNativeErased(M, *callee, const_cast<llvm::BasicBlock *>(wBB),
                             stepper, properties, /*interprocedural=*/true,
                             ctxReport, ctx, oracle);
    }

    return true;
  };
  diagnoseWarningContextsImpl(ctx, report, hasReachableCallerState, checkContext);
}

} // namespace detail
} // namespace plasma
} // namespace lotus
