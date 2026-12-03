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

#include "Verification/Plasma/Cfg/Transition.h"
#include "Verification/Plasma/Fluid/NeverFluid.h"
#include "Verification/Plasma/Interpreter/NoOpEnterCallRegistrar.h"
#include "Verification/Plasma/Interpreter/WtoInterpreter.h"
#include "Verification/Plasma/Statistics/PlasmaStats.h"
#include "Verification/Plasma/Storage/MapBasedStorage.h"

#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/DebugInfoMetadata.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/Instructions.h"

#include <algorithm>
#include <cstddef>
#include <map>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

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

inline std::string formatDiagCallFrame(const DiagCallSite &cs) {
  std::string out = cs.caller ? cs.caller->getName().str() : "<unknown>";
  if (cs.callInst && cs.callInst->getDebugLoc()) {
    const unsigned line = cs.callInst->getDebugLoc()->getLine();
    if (line > 0) {
      out += ":" + std::to_string(line);
      return out;
    }
  }
  std::string bbName = (cs.callBB && cs.callBB->hasName())
                           ? cs.callBB->getName().str()
                           : "(unnamed)";
  out += "::" + bbName;
  if (cs.multiCallInBlock) {
    out += "#" + std::to_string(cs.ordinalInBlock);
  }
  return out;
}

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

  // Group Warning/Error finding indices by suspect function.
  std::unordered_map<const llvm::Function *, std::vector<std::size_t>>
      suspectFindingIndices;
  std::vector<const llvm::Function *> suspectFuncs;
  for (std::size_t idx = 0; idx < report.findings.size(); ++idx) {
    const PropertyCheckFinding &f = report.findings[idx];
    if (f.verdict != PropertyVerdict::Warning &&
        f.verdict != PropertyVerdict::Error) {
      continue;
    }
    const llvm::Function *F = f.function;
    if (!F || F->isDeclaration() || F->empty() ||
        F->size() > ctx.contextDiagnosisMaxBlocks) {
      continue;
    }
    auto &vec = suspectFindingIndices[F];
    if (vec.empty()) {
      suspectFuncs.push_back(F);
    }
    vec.push_back(idx);
  }
  if (suspectFuncs.empty()) {
    return;
  }

  // Build reverse direct call map over reachable module functions.
  std::unordered_map<const llvm::Function *, std::vector<DiagCallSite>>
      callersOf;
  for (const llvm::Function *caller : ctx.targetFunctions) {
    if (!caller || caller->isDeclaration() || caller->empty()) {
      continue;
    }
    for (const llvm::BasicBlock &BB : *caller) {
      std::unordered_map<const llvm::Function *, unsigned> countInBB;
      std::vector<DiagCallSite> bbSites;
      for (const llvm::Instruction &I : BB) {
        const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I);
        if (!CB || llvm::isa<llvm::InvokeInst>(CB)) {
          continue;
        }
        const llvm::Function *callee = CB->getCalledFunction();
        if (!callee || callee->isDeclaration() || callee->empty()) {
          continue;
        }
        const unsigned ord = ++countInBB[callee];
        bbSites.push_back(DiagCallSite{caller, &BB, CB, callee, ord, false});
      }
      for (DiagCallSite &s : bbSites) {
        if (countInBB[s.callee] > 1) {
          s.multiCallInBlock = true;
        }
        callersOf[s.callee].push_back(s);
      }
    }
  }

  auto hasReachableCallerState = [&](const llvm::BasicBlock *bb) -> bool {
    auto it = stMap.getMap().find(bb);
    return it != stMap.getMap().end() && !compoundDomain.isBottom(it->second);
  };

  using Chain = std::vector<DiagCallSite>;
  std::function<void(const llvm::Function *, unsigned,
                     std::unordered_set<const llvm::Function *> &,
                     const Chain &, std::vector<Chain> &, bool &)>
      collectChains = [&](const llvm::Function *curFn, unsigned depthLeft,
                          std::unordered_set<const llvm::Function *> &visited,
                          const Chain &suffix, std::vector<Chain> &out,
                          bool &truncated) {
        if (out.size() >= ctx.contextDiagnosisMaxContexts) {
          truncated = true;
          return;
        }
        auto it = callersOf.find(curFn);
        if (it == callersOf.end() || it->second.empty()) {
          return;
        }
        for (const DiagCallSite &site : it->second) {
          if (out.size() >= ctx.contextDiagnosisMaxContexts) {
            truncated = true;
            break;
          }
          if (!hasReachableCallerState(site.callBB)) {
            continue;
          }
          Chain curChain;
          curChain.reserve(1 + suffix.size());
          curChain.push_back(site);
          curChain.insert(curChain.end(), suffix.begin(), suffix.end());

          const bool canExpand =
              depthLeft > 1 && site.caller &&
              site.caller->size() <= ctx.contextDiagnosisMaxBlocks &&
              !visited.count(site.caller) &&
              callersOf.find(site.caller) != callersOf.end() &&
              !callersOf.at(site.caller).empty();
          if (canExpand) {
            const std::size_t before = out.size();
            visited.insert(site.caller);
            collectChains(site.caller, depthLeft - 1, visited, curChain, out,
                          truncated);
            visited.erase(site.caller);
            if (out.size() > before) {
              continue;
            }
          }
          out.push_back(std::move(curChain));
        }
      };

  NeverFluid<ProductState> fluid;
  PlasmaStats diagStats;
  WtoInterpreter<ProductState> wtoIpr(diagStats, compoundDomain, fluid,
                                      ctx.loopOpts);
  NoOpEnterCallRegistrar<ProductState> noop;
  std::unordered_set<const llvm::Function *> emptyEnters;

  struct FindingKey {
    const llvm::BasicBlock *bb = nullptr;
    const llvm::Instruction *inst = nullptr;
    PropertyKind kind = PropertyKind::Assertion;
    std::size_t ordinal = 0;
    bool operator<(const FindingKey &o) const {
      if (bb != o.bb)
        return bb < o.bb;
      if (inst != o.inst)
        return inst < o.inst;
      if (kind != o.kind)
        return kind < o.kind;
      return ordinal < o.ordinal;
    }
  };

  // Record the deterministic emission ordinal of each finding within
  // (function, bb, inst, kind) so multi-check instructions (e.g. memcpy/strstr
  // checking two pointer operands) match 1-to-1 with context re-checks.
  std::vector<std::size_t> findingOrdinals(report.findings.size(), 0);
  {
    std::map<std::tuple<const llvm::BasicBlock *, const llvm::Instruction *,
                        PropertyKind>,
             std::size_t>
        occCount;
    for (std::size_t i = 0; i < report.findings.size(); ++i) {
      const PropertyCheckFinding &f = report.findings[i];
      findingOrdinals[i] =
          occCount[{f.block, f.instruction, f.kind}]++;
    }
  }

  for (const llvm::Function *callee : suspectFuncs) {
    std::vector<Chain> chains;
    std::unordered_set<const llvm::Function *> visited;
    visited.insert(callee);
    bool truncated = false;
    collectChains(callee, ctx.contextDiagnosisDepth, visited, Chain{}, chains,
                  truncated);
    if (chains.empty()) {
      continue;
    }

    const auto &indices = suspectFindingIndices.at(callee);
    if (truncated) {
      for (std::size_t idx : indices) {
        report.findings[idx].contextDiagnosisTruncated = true;
      }
    }
    std::unordered_set<const llvm::BasicBlock *> warnBlocks;
    std::vector<const llvm::BasicBlock *> orderedWarnBlocks;
    std::map<FindingKey, std::vector<std::size_t>> findingLookup;
    for (std::size_t idx : indices) {
      const PropertyCheckFinding &f = report.findings[idx];
      if (f.block && warnBlocks.insert(f.block).second) {
        orderedWarnBlocks.push_back(f.block);
      }
      findingLookup[FindingKey{f.block, f.instruction, f.kind,
                               findingOrdinals[idx]}]
          .push_back(idx);
    }

    for (const Chain &chain : chains) {
      auto entryIt = stMap.getMap().find(chain.front().callBB);
      if (entryIt == stMap.getMap().end()) {
        continue;
      }
      ProductState cur = entryIt->second;
      bool reachable = !compoundDomain.isBottom(cur);
      for (std::size_t i = 0; i < chain.size() && reachable; ++i) {
        const DiagCallSite &cs = chain[i];
        cur = advanceBlockStateToCall(cs.callBB, cs.callInst, cur,
                                      compoundDomain, callSum);
        if (compoundDomain.isBottom(cur)) {
          reachable = false;
          break;
        }
        auto *mutCallBB = const_cast<llvm::BasicBlock *>(cs.callBB);
        const Transition callT = Transition::makeReturnSummary(
            0, mutCallBB, mutCallBB, 0, 1, cs.callee, cs.callInst);
        cur = compoundDomain.postCall(callT, cur);
        if (compoundDomain.isBottom(cur)) {
          reachable = false;
          break;
        }
        if (i + 1 < chain.size()) {
          cur = wtoIpr.interpretToBlock(*cs.callee, *chain[i + 1].callBB, cur,
                                        callSum);
          if (compoundDomain.isBottom(cur)) {
            reachable = false;
            break;
          }
        }
      }

      std::vector<std::string> stackLabels;
      stackLabels.reserve(chain.size());
      for (const DiagCallSite &cs : chain) {
        stackLabels.push_back(formatDiagCallFrame(cs));
      }

      if (!reachable) {
        for (std::size_t idx : indices) {
          report.findings[idx].contextVerdicts.push_back(
              symabs_ai::PropertyContextVerdict{PropertyVerdict::Unreachable,
                                                stackLabels});
        }
        continue;
      }

      MapBasedStorage<const llvm::BasicBlock *, ProductState> ctxStorage;
      wtoIpr.interpretProcedure(*callee, cur, warnBlocks, emptyEnters,
                                ctxStorage, noop, callSum);

      PropertyCheckReport ctxReport;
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

      std::map<std::tuple<const llvm::BasicBlock *, const llvm::Instruction *,
                          PropertyKind>,
               std::size_t>
          ctxOccCount;
      for (const PropertyCheckFinding &cf : ctxReport.findings) {
        const std::size_t occ =
            ctxOccCount[{cf.block, cf.instruction, cf.kind}]++;
        auto lkIt = findingLookup.find(
            FindingKey{cf.block, cf.instruction, cf.kind, occ});
        if (lkIt == findingLookup.end() && occ > 0 &&
            cf.verdict == PropertyVerdict::Unreachable) {
          // If an instruction became unreachable after an earlier trap,
          // checkBlockNativeErased emits a single Unreachable finding (occ=0).
          lkIt = findingLookup.find(
              FindingKey{cf.block, cf.instruction, cf.kind, 0});
        }
        if (lkIt == findingLookup.end()) {
          continue;
        }
        for (std::size_t origIdx : lkIt->second) {
          report.findings[origIdx].contextVerdicts.push_back(
              symabs_ai::PropertyContextVerdict{cf.verdict, stackLabels});
        }
      }
    }
  }
}

} // namespace detail
} // namespace plasma
} // namespace lotus
