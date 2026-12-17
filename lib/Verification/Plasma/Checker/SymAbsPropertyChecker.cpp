//===-- Verification/Plasma/Checker/SymAbsPropertyChecker.cpp ---------------===//
//
// SymAbsAI-backed hybrid property checker (runSymAbsPropertyChecks) for Plasma.
// Runs native Octagon pre-filtering and refines remaining Warning blocks via
// Z3-backed SymAbsAI fixpoint interpretation and per-block SMT checking.
//
//===----------------------------------------------------------------------===//

#include "Verification/Plasma/Checker/NativePropertyRunner.h"

#include "Alias/Infrastructure/AliasAnalysisWrapper/AliasAnalysisWrapper.h"
#include "Verification/Plasma/SymAbs/PlasmaSymAbsDomain.h"
#include "Verification/Plasma/SymAbs/SymAbsCallSummarizer.h"
#include "Verification/SymAbsAI/Core/Engine/Analyzer.h"
#include "Verification/SymAbsAI/Core/Foundation/ConcreteState.h"
#include "Verification/SymAbsAI/Core/Foundation/DomainConstructor.h"
#include "Verification/SymAbsAI/Core/Foundation/Fragment.h"
#include "Verification/SymAbsAI/Core/Foundation/FragmentDecomposition.h"
#include "Verification/SymAbsAI/Core/Foundation/InstructionSemantics.h"
#include "Verification/SymAbsAI/Core/Foundation/MemoryModel.h"
#include "Verification/SymAbsAI/Core/Foundation/ValueMapping.h"
#include "Verification/SymAbsAI/Core/Integration/Checks.h"
#include "Verification/SymAbsAI/Core/Integration/FunctionContext.h"
#include "Verification/SymAbsAI/Core/Integration/ModuleContext.h"
#include "Verification/SymAbsAI/Domains/RegionValues.h"
#include "Verification/SymAbsAI/Utils/Config.h"
#include "Verification/SymAbsAI/Utils/Z3APIExtension.h"

#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Type.h"

#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using namespace lotus::plasma;

namespace {

using symabs_ai::getDirectCalledFunction;

bool isSafeCallToStep(const llvm::CallBase &CB) {
  if (CB.isTerminator())
    return false;
  auto isIntOrPtr = [](llvm::Type *ty) -> bool {
    return ty && (ty->isPointerTy() ||
                  (ty->isIntegerTy() && ty->getIntegerBitWidth() >= 1 &&
                   ty->getIntegerBitWidth() <= 64));
  };
  auto typeOk = [&](llvm::Type *ty) -> bool {
    if (!ty || ty->isVoidTy())
      return true;
    if (ty->isLabelTy() || ty->isMetadataTy() || ty->isTokenTy())
      return true;
    return isIntOrPtr(ty);
  };
  if (!typeOk(CB.getType()))
    return false;
  for (const auto &op : CB.operands()) {
    llvm::Value *v = op.get();
    if (!v || !typeOk(v->getType()))
      return false;
    if (const auto *CI = llvm::dyn_cast<llvm::ConstantInt>(v)) {
      if (CI->getBitWidth() > 64)
        return false;
    }
  }
  return true;
}

bool domainNeedsBlockModel(llvm::StringRef spec) {
  llvm::SmallVector<llvm::StringRef, 8> parts;
  spec.split(parts, ',');
  for (llvm::StringRef part : parts) {
    llvm::StringRef trimmed = part.trim();
    if (trimmed == "ValidRegion" || trimmed == "ConstRegion" ||
        trimmed == "VarRegion" || trimmed == "MemRegion" ||
        trimmed == "NoAlias") {
      return true;
    }
  }
  return false;
}

bool domainNeedsRegionModel(llvm::StringRef spec) {
  llvm::SmallVector<llvm::StringRef, 8> parts;
  spec.split(parts, ',');
  for (llvm::StringRef part : parts) {
    if (part.trim() == "RegionValues") {
      return true;
    }
  }
  return false;
}

} // namespace

namespace lotus {
namespace plasma {
namespace detail {

PropertyCheckReport runSymAbsPropertyChecks(
    const llvm::Module &M,
    llvm::ArrayRef<const llvm::Function *> entryFunctions,
    const llvm::Function *filterFunction,
    llvm::ArrayRef<PropertyKind> properties,
    const PlasmaPropertyOptions &options) {
  PropertyCheckReport report;
  report.properties.assign(properties.begin(), properties.end());
  if (properties.empty() || entryFunctions.empty())
    return report;

  std::shared_ptr<lotus::AliasAnalysisWrapper> aa;
  std::unique_ptr<symabs_ai::HeapRegionOracle> oracle;
  if (isAliasAnalysisEnabled(options.aliasAnalysis)) {
    aa = options.precomputedAliasAnalysis
             ? options.precomputedAliasAnalysis
             : (options.symAbsOptions.precomputedAliasAnalysis
                    ? options.symAbsOptions.precomputedAliasAnalysis
                    : symabs_ai::createVerificationAliasAnalysis(
                          const_cast<llvm::Module &>(M),
                          options.aliasAnalysis));
    oracle = std::make_unique<symabs_ai::HeapRegionOracle>(M, aa.get());
    if (options.interprocedural && entryFunctions.size() == 1 &&
        entryFunctions.front())
      oracle->prepareGlobalScalars(*entryFunctions.front());
  }

  ReachableFunctions reachableFns;
  std::vector<const llvm::Function *> targetFuncs;
  if (filterFunction) {
    targetFuncs.push_back(filterFunction);
  } else if (options.interprocedural) {
    reachableFns =
        gatherReachableDefinedFunctions(M, entryFunctions, oracle.get());
    targetFuncs = reachableFns.all;
  } else {
    targetFuncs.assign(entryFunctions.begin(), entryFunctions.end());
  }

  std::vector<CallGraph::LOI> lois =
      gatherCheckLoisForFunctions(targetFuncs, properties);
  if (lois.empty())
    return report;

  // Hybrid fast pre-filter: run Native Octagon first so sites already proven
  // Safe / Error / Unreachable avoid redundant Z3 calls while preserving exact
  // SymAbs precision/recall on all remaining Warning blocks.
  PropertyCheckReport nativeReport = runOctagonNativePropertyChecks(
      M, entryFunctions, filterFunction, properties, options.interprocedural,
      aa.get(), oracle.get(), options);
  std::unordered_set<const llvm::BasicBlock *> seenNativeBlocks;
  std::unordered_set<const llvm::BasicBlock *> unresolvedBlocks;
  for (const auto &f : nativeReport.findings) {
    seenNativeBlocks.insert(f.block);
    if (f.verdict == PropertyVerdict::Warning)
      unresolvedBlocks.insert(f.block);
  }
  std::vector<CallGraph::LOI> unresolvedLois;
  for (const auto &loi : lois) {
    if (!seenNativeBlocks.count(loi.second) ||
        unresolvedBlocks.count(loi.second)) {
      unresolvedLois.push_back(loi);
    }
  }
  if (unresolvedLois.empty())
    return nativeReport;

  for (const auto &f : nativeReport.findings) {
    if (!unresolvedBlocks.count(f.block) && seenNativeBlocks.count(f.block))
      report.addFinding(f);
  }

  const std::unordered_set<const llvm::BasicBlock *> mustBlocks =
      options.interprocedural
          ? symabs_ai::computeMustReachableBlocks(entryFunctions)
          : symabs_ai::computeMustReachableBlocks(
                llvm::ArrayRef<const llvm::Function *>{entryFunctions.front()});

  bool hasModuleInvoke = false;
  if (options.interprocedural) {
    for (const llvm::Function *fn : targetFuncs) {
      if (!fn || fn->isDeclaration() || fn->empty())
        continue;
      for (const llvm::BasicBlock &BB : *fn) {
        if (llvm::isa<llvm::InvokeInst>(BB.getTerminator())) {
          hasModuleInvoke = true;
          break;
        }
      }
      if (hasModuleInvoke)
        break;
    }
  }

  const PlasmaSymAbsOptions &symOpt = options.symAbsOptions;
  std::string effectiveDomain = symOpt.abstractDomain;
  const bool useRegionModel =
      (oracle != nullptr) &&
      (symOpt.useRegionModel || domainNeedsRegionModel(effectiveDomain));
  if (useRegionModel && !domainNeedsRegionModel(effectiveDomain)) {
    if (llvm::StringRef(effectiveDomain).trim().empty())
      effectiveDomain = "Interval, RegionValues";
    else
      effectiveDomain += ", RegionValues";
  }

  symabs_ai::configparser::Config cfg;
  const bool enableModuleRecursive =
      options.interprocedural ? hasModuleInvoke : symOpt.recursive;
  cfg.set("ModuleContext", "Recursive", enableModuleRecursive);
  if (enableModuleRecursive) {
    cfg.set("ModuleContext", "MaxRecursionDepth", -1);
    cfg.set("ModuleContext", "MaxSummaryBlocks", 0);
  }
  cfg.set("Analyzer", "Variant", symOpt.analyzerVariant);
  cfg.set("AbstractDomain", "Variant", effectiveDomain);
  // SMT block checking correlates instructions by SSA Value*, so enable
  // full SSA value representation consistently across FunctionContext &
  // ValueMapping.
  cfg.set("FunctionContext", "RepresentAllInstructions",
          symOpt.representAllInstructions);
  if (useRegionModel) {
    cfg.set("MemoryModel", "Variant", llvm::StringRef("RegionModel"));
    cfg.set("AliasAnalysis", "Variant", options.aliasAnalysis);
    if (entryFunctions.size() == 1 && entryFunctions.front() &&
        entryFunctions.front()->getName() == "main") {
      cfg.set("RegionModel", "SeedEntryGlobals", true);
    }
  } else if (domainNeedsBlockModel(effectiveDomain)) {
    cfg.set("MemoryModel", "Variant", llvm::StringRef("BlockModel"));
  }
  const int wDelay = symOpt.wideningDelay >= 0 ? symOpt.wideningDelay : 20;
  cfg.set("Analyzer", "WideningDelay", wDelay);
  if (symOpt.wideningFrequency >= 1)
    cfg.set("Analyzer", "WideningFrequency", symOpt.wideningFrequency);
  cfg.set("Analyzer", "SolverTimeoutMs", symOpt.solverTimeoutMs);
  cfg.set("Analyzer", "TransfCacheSize", symOpt.transfCacheSize);

  auto *mod = const_cast<llvm::Module *>(&M);
  auto *rootFn = const_cast<llvm::Function *>(entryFunctions.front());
  symabs_ai::ModuleContext mctx(mod, cfg);
  if (oracle)
    mctx.setHeapRegionOracle(oracle.get());
  auto rootFctx = mctx.createFunctionContext(rootFn);
  auto fragDecomp = symabs_ai::FragmentDecomposition::For(*rootFctx);
  symabs_ai::DomainConstructor domCtor(rootFctx->getConfig());
  auto analyzer = symabs_ai::Analyzer::New(*rootFctx, fragDecomp, domCtor);

  PlasmaSymAbsDomain symDom(*rootFctx, domCtor, *analyzer);
  NeverFluid<SymAbsState> fluid;
  PlasmaStats stats;
  LoopFixpointOptions loopOpts;
  loopOpts.widenDelay = options.loopWidenDelay;
  loopOpts.enableNarrowing = options.enableNarrowing;
  loopOpts.narrowingIterations = options.narrowingIterations;
  CallSummarizerOptions callOpts;
  callOpts.maxCacheEntriesPerCallee = options.maxCallCacheEntries;
  callOpts.widenDelay = options.loopWidenDelay;
  callOpts.analyzeRecursiveFunctions = options.analyzeRecursiveFunctions;

  if (!options.interprocedural) {
    std::vector<llvm::BasicBlock *> loiBlocks;
    loiBlocks.reserve(unresolvedLois.size());
    for (const auto &loi : unresolvedLois)
      loiBlocks.push_back(const_cast<llvm::BasicBlock *>(loi.second));

    MapBasedStorage<const llvm::BasicBlock *, SymAbsState> storage;
    NoOpEnterCallRegistrar<SymAbsState> noop;
    SymAbsState initial =
        symDom.makeTopAt(&rootFn->getEntryBlock(), /*after=*/false);
    symabs_ai::domains::seedEntryGlobalsInAbstractState(initial.get(),
                                                        *rootFctx);
    if (options.engine == PlasmaEngineKind::Wto) {
      WtoInterpreter<SymAbsState> wtoIpr(stats, symDom, fluid, loopOpts);
      std::unordered_set<const llvm::BasicBlock *> loiSet(loiBlocks.begin(),
                                                          loiBlocks.end());
      std::unordered_set<const llvm::Function *> emptyEnters;
      wtoIpr.interpretProcedure(*rootFn, initial, loiSet, emptyEnters, storage,
                                noop, nullptr);
    } else {
      ProcedureResources res(stats, *rootFn, loiBlocks);
      DagInterpreter<Transition, SymAbsState> ipr(stats, symDom, fluid);
      FixpointLoopSummarizer<Transition, SymAbsState> loopSum(
          stats, symDom, fluid, ipr, nullptr, loopOpts);
      ipr.setLoopSummarizer(loopSum);

      ipr.interpretWithCalls(res.getRegexDag(), res.getDagOverlayPathToLois(),
                             initial, storage, noop);
    }
    storage.addDefaultsAndGetMap(loiBlocks, symDom.bottom());

    for (const auto &loi : unresolvedLois) {
      auto it = storage.getMap().find(loi.second);
      SymAbsState st =
          (it != storage.getMap().end()) ? it->second : symDom.bottom();
      symabs_ai::checkBlockWithSymAbsState(
          symDom.functionContextFor(loi.first),
          const_cast<llvm::BasicBlock *>(loi.second), st.get(), properties,
          report, {}, mustBlocks.count(loi.second) > 0, oracle.get());
    }
    return report;
  }

  auto sharedSummarizer = std::make_unique<SymAbsContextCallSummarizer>(
      M, symDom, fluid, callOpts, loopOpts, options.engine);
  symDom.setContextSensitiveCallSummaries(true);
  symDom.setReturnSummaryResolver(
      [&](const llvm::CallBase &call,
          const symabs_ai::FunctionContext &callerFctx,
          const symabs_ai::ValueMapping &vmOut, const llvm::Function *callee,
          const symabs_ai::AbstractValue *summaryToken) {
        return sharedSummarizer->resolveReturnConstraint(
            call, callerFctx, vmOut, callee, summaryToken);
      });

  SymAbsState icfgInitial = symDom.top();
  if (entryFunctions.size() == 1) {
    symabs_ai::domains::seedEntryGlobalsInAbstractState(icfgInitial.get(),
                                                        *rootFctx);
  }
  MapBasedStorage<const llvm::BasicBlock *, SymAbsState> storage;
  if (options.engine == PlasmaEngineKind::Wto) {
    WtoIcfgInterpreter<SymAbsState> icfg(
        M, entryFunctions, unresolvedLois, stats, symDom, fluid, icfgInitial,
        oracle.get(), loopOpts, callOpts);
    icfg.setCallSummarizerFactory([&](WtoInterpreter<SymAbsState> &) {
      return std::unique_ptr<ICallSummarizer<SymAbsState>>(
          new ForwardingSymAbsCallSummarizer(*sharedSummarizer));
    });
    icfg.interpret(storage);
  } else {
    IcfgInterpreter<SymAbsState> icfg(M, entryFunctions, unresolvedLois, stats,
                                      symDom, fluid, icfgInitial, oracle.get());
    icfg.setLoopFixpointOptions(loopOpts);
    icfg.setCallSummarizerOptions(callOpts);
    icfg.setCallSummarizerFactory(
        [&](DagInterpreter<Transition, SymAbsState> &) {
          return std::unique_ptr<ICallSummarizer<SymAbsState>>(
              new ForwardingSymAbsCallSummarizer(*sharedSummarizer));
        });
    icfg.interpret(storage);
  }

  std::unordered_map<const llvm::BasicBlock *, SymAbsState> mergedStates;
  for (const auto &kv : storage.getMap()) {
    mergedStates.emplace(kv.first, kv.second);
  }
  for (const llvm::Function *indFn : reachableFns.indirectEntries) {
    const std::vector<const llvm::Function *> indReach =
        gatherReachableDefinedFunctions(M, {indFn}, oracle.get()).all;
    std::unordered_set<const llvm::Function *> indReachSet(indReach.begin(),
                                                           indReach.end());
    std::vector<CallGraph::LOI> indLois;
    for (const auto &loi : unresolvedLois) {
      if (indReachSet.count(loi.first))
        indLois.push_back(loi);
    }
    if (indLois.empty())
      continue;
    auto *mutIndFn = const_cast<llvm::Function *>(indFn);
    SymAbsState indInit =
        symDom.makeTopAt(&mutIndFn->getEntryBlock(), /*after=*/false);
    MapBasedStorage<const llvm::BasicBlock *, SymAbsState> indStorage;
    if (options.engine == PlasmaEngineKind::Wto) {
      WtoIcfgInterpreter<SymAbsState> indIcfg(
          M, indFn, indLois, stats, symDom, fluid, indInit, oracle.get(),
          loopOpts, callOpts);
      indIcfg.setCallSummarizerFactory([&](WtoInterpreter<SymAbsState> &) {
        return std::unique_ptr<ICallSummarizer<SymAbsState>>(
            new ForwardingSymAbsCallSummarizer(*sharedSummarizer));
      });
      indIcfg.interpret(indStorage);
    } else {
      IcfgInterpreter<SymAbsState> indIcfg(M, indFn, indLois, stats, symDom,
                                           fluid, indInit, oracle.get());
      indIcfg.setLoopFixpointOptions(loopOpts);
      indIcfg.setCallSummarizerOptions(callOpts);
      indIcfg.setCallSummarizerFactory(
          [&](DagInterpreter<Transition, SymAbsState> &) {
            return std::unique_ptr<ICallSummarizer<SymAbsState>>(
                new ForwardingSymAbsCallSummarizer(*sharedSummarizer));
          });
      indIcfg.interpret(indStorage);
    }
    for (const auto &loi : indLois) {
      auto it = indStorage.getMap().find(loi.second);
      if (it == indStorage.getMap().end() || symDom.isBottom(it->second))
        continue;
      auto mIt = mergedStates.find(loi.second);
      if (mIt == mergedStates.end() || symDom.isBottom(mIt->second)) {
        mergedStates[loi.second] = it->second;
      } else {
        mIt->second = symDom.join(mIt->second, it->second);
      }
    }
  }

  symabs_ai::SymAbsCallAssumptionHook callHook =
      [&](const llvm::CallBase &CB, z3::solver &solver,
          symabs_ai::InstructionSemantics &instSem,
          const symabs_ai::Fragment &frag,
          const symabs_ai::ValueMapping &vmBefore) {
        const llvm::Function *callee = getDirectCalledFunction(CB);
        if (!callee || callee->isDeclaration() || callee->empty() ||
            llvm::isa<llvm::InvokeInst>(&CB)) {
          if (isSafeCallToStep(CB))
            solver.add(instSem.visit(const_cast<llvm::CallBase &>(CB)));
          return;
        }
        llvm::BasicBlock *cbBlock =
            const_cast<llvm::BasicBlock *>(CB.getParent());
        const llvm::Function *callerFn =
            cbBlock ? cbBlock->getParent() : nullptr;
        if (!callerFn)
          return;
        const symabs_ai::FunctionContext &callerFctx =
            symDom.functionContextFor(callerFn);
        z3::context &z3 = callerFctx.getZ3();
        const z3::expr_vector assertions = solver.assertions();
        z3::expr conj = z3.bool_val(true);
        for (unsigned ai = 0; ai < assertions.size(); ++ai)
          conj = conj && assertions[ai];

        SymAbsState beforeState = symDom.makeBottomAt(cbBlock, /*after=*/true);
        symDom.analyzerFor(callerFn).strongestConsequence(beforeState.get(),
                                                          conj, vmBefore);
        if (symDom.isBottom(beforeState)) {
          solver.add(z3.bool_val(false));
          return;
        }
        const Transition callT = Transition::makeReturnSummary(
            0, cbBlock, cbBlock, 0, 1, callee, &CB);
        const SymAbsState calleeIn = symDom.postCall(callT, beforeState);
        const SymAbsState summary = sharedSummarizer->summarizeCall(
            callT, callee->getName().str(), calleeIn);
        if (symDom.isBottom(summary)) {
          solver.add(z3.bool_val(false));
          return;
        }
        auto vmAfter = symabs_ai::ValueMapping::after(
            callerFctx, frag, const_cast<llvm::CallBase *>(&CB));
        if (auto retC = sharedSummarizer->resolveReturnConstraint(
                CB, callerFctx, vmAfter, callee, summary.get())) {
          solver.add(*retC);
        }
        if (callee->onlyReadsMemory() || callee->doesNotAccessMemory())
          solver.add(vmBefore.memory() == vmAfter.memory());
        else
          solver.add(callerFctx.getMemoryModel().callInst(
              vmBefore.memory(), vmAfter.memory(), CB));
      };

  for (const auto &loi : unresolvedLois) {
    auto it = mergedStates.find(loi.second);
    SymAbsState st =
        (it != mergedStates.end()) ? it->second : symDom.bottom();
    symabs_ai::checkBlockWithSymAbsState(
        symDom.functionContextFor(loi.first),
        const_cast<llvm::BasicBlock *>(loi.second), st.get(), properties,
        report, callHook, mustBlocks.count(loi.second) > 0, oracle.get());
  }
  symDom.setReturnSummaryResolver({});
  return report;
}

} // namespace detail
} // namespace plasma
} // namespace lotus
