// PlasmaCliNativeRunner.h - Shared internal helpers and dispatch declarations
// for native abstract-domain execution in lotus-verify-plasma.

#pragma once

#include "Verification/Plasma/Graphs/CallGraph.h"
#include "Verification/Plasma/Memory/HeapRegionOracle.h"
#include "Verification/Plasma/Plasma.h"

#include <llvm/ADT/ArrayRef.h>
#include <llvm/ADT/StringRef.h>
#include <llvm/Support/raw_ostream.h>

#include <cstddef>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace llvm {
class BasicBlock;
class Function;
class Module;
} // namespace llvm

namespace lotus {
class AliasAnalysisWrapper;
namespace plasma {

struct PlasmaCliNativeContext {
  llvm::Module &module;
  llvm::Function &targetFunc;
  llvm::BasicBlock *targetBlock;
  const std::vector<const llvm::Function *> &entryFuncs;
  const std::vector<CallGraph::LOI> &errorLois;
  const PlasmaOptions &plasmaOpts;
  lotus::AliasAnalysisWrapper *aa;
  const symabs_ai::HeapRegionOracle *oracle;
  const std::string &label;
  bool interprocedural;
  bool errorLocations;
  bool reachabilityOnly;
  llvm::StringRef domSpec;
};

inline std::string formatLoiLabel(const CallGraph::LOI &loi) {
  std::string fName =
      loi.first ? loi.first->getName().str() : std::string("<unknown>");
  std::string bbName =
      (loi.second && loi.second->hasName()) ? loi.second->getName().str()
                                            : std::string("(block)");
  return fName + "::" + bbName;
}

template <typename DomainT, typename StateT>
inline StateT analyzeToReturnGeneric(const llvm::Function &F,
                                     const StateT &initial,
                                     const DomainT &domain,
                                     const PlasmaOptions &options = {}) {
  PlasmaStats stats;
  NeverFluid<StateT> fluid;
  LoopFixpointOptions loopOpts;
  loopOpts.widenDelay = options.loopWidenDelay;
  loopOpts.enableNarrowing = options.enableNarrowing;
  loopOpts.narrowingIterations = options.narrowingIterations;
  if (options.useLoopThresholds)
    loopOpts.thresholds =
        lotus::plasma::detail::collectSignedAndUnsignedThresholds(F);
  if (options.engine == PlasmaEngineKind::Wto) {
    WtoInterpreter<StateT> wto(stats, domain, fluid, std::move(loopOpts));
    return wto.interpretForReturn(F, initial);
  }
  DagInterpreter<Transition, StateT> ipr(stats, domain, fluid);
  FixpointLoopSummarizer<Transition, StateT> loopSum(stats, domain, fluid, ipr,
                                                     nullptr, loopOpts);
  ipr.setLoopSummarizer(loopSum);
  ProcedureResources res(stats, F, std::vector<llvm::BasicBlock *>{});
  return ipr.interpretForSingleMarker(res.getRegexDag(),
                                      res.getDagOverlayPathToReturn(), initial);
}

template <typename DomainT, typename StateT>
inline void runInterproceduralErrorLocations(
    const llvm::Module &M, llvm::ArrayRef<const llvm::Function *> entryFuncs,
    const std::vector<CallGraph::LOI> &lois, const DomainT &dom,
    const StateT &initial, const char *domName, bool reachabilityOnly,
    const PlasmaOptions &plasmaOpts,
    const std::function<void(const std::string &, const StateT &)> &printer,
    const symabs_ai::HeapRegionOracle *oracle = nullptr) {
  PlasmaLogger::setLevel(plasmaOpts.logLevel);
  if (lois.empty()) {
    llvm::outs() << "No error locations found.\n";
    return;
  }
  PlasmaStats stats;
  NeverFluid<StateT> fluid;
  CallSummarizerOptions callOpts;
  callOpts.maxCacheEntriesPerCallee = plasmaOpts.maxCallCacheEntries;
  callOpts.widenDelay = plasmaOpts.loopWidenDelay;
  callOpts.analyzeRecursiveFunctions = plasmaOpts.analyzeRecursiveFunctions;
  MapBasedStorage<const llvm::BasicBlock *, StateT> storage;
  if (plasmaOpts.engine == PlasmaEngineKind::Wto) {
    WtoIcfgInterpreter<StateT> icfg(M, entryFuncs, lois, stats, dom, fluid,
                                    initial, oracle, LoopFixpointOptions{},
                                    callOpts);
    icfg.interpret(storage);
  } else {
    IcfgInterpreter<StateT> icfg(M, entryFuncs, lois, stats, dom, fluid,
                                 initial, oracle);
    icfg.setCallSummarizerOptions(callOpts);
    icfg.interpret(storage);
  }

  std::size_t reachableCount = 0;
  for (const auto &loi : lois) {
    auto it = storage.getMap().find(loi.second);
    const StateT &st =
        (it != storage.getMap().end()) ? it->second : dom.bottom();
    const bool isBot = dom.isBottom(st);
    if (!isBot)
      ++reachableCount;
    const std::string lbl = "Error location " + formatLoiLabel(loi);
    if (reachabilityOnly) {
      llvm::outs() << lbl
                   << (isBot ? " is not reachable\n" : " is reachable\n");
    } else if (isBot) {
      llvm::outs() << lbl << ": unreachable (bottom)\n";
    } else {
      printer(lbl, st);
    }
  }
  llvm::outs() << "Reachable error locations (" << domName
               << "): " << reachableCount << " / " << lois.size() << "\n";
}

template <typename StateT>
inline void reportNative(const std::string &lbl, bool bottom,
                         const StateT &state, const char *dom,
                         bool reachabilityOnly) {
  if (reachabilityOnly) {
    llvm::outs() << lbl << (bottom ? " is not reachable\n" : " is reachable\n");
    return;
  }
  if (bottom) {
    llvm::outs() << lbl << ": unreachable (bottom)\n";
    return;
  }
  llvm::outs() << lbl << ": state (" << dom << " domain)\n";
  state.print(llvm::outs());
}

template <typename DomainT, typename StateT, typename PrinterT>
inline void runCliNativeDomain(const PlasmaCliNativeContext &ctx,
                               const DomainT &dom, const StateT &initial,
                               const char *domName, PrinterT &&printer) {
  if (ctx.interprocedural && ctx.errorLocations) {
    runInterproceduralErrorLocations<DomainT, StateT>(
        ctx.module, ctx.entryFuncs, ctx.errorLois, dom, initial, domName,
        ctx.reachabilityOnly, ctx.plasmaOpts, std::forward<PrinterT>(printer),
        ctx.oracle);
  } else if (ctx.interprocedural) {
    StateT state =
        ctx.targetBlock
            ? analyzeInterproceduralTo<StateT>(ctx.module, ctx.entryFuncs,
                                               ctx.targetFunc, *ctx.targetBlock,
                                               initial, dom, ctx.plasmaOpts)
            : analyzeInterproceduralToReturn<StateT>(
                  ctx.module, ctx.entryFuncs, ctx.targetFunc, initial, dom,
                  ctx.plasmaOpts);
    printer(ctx.label, state);
  } else {
    StateT state =
        ctx.targetBlock
            ? analyzeTo<StateT>(ctx.targetFunc, *ctx.targetBlock, initial, dom,
                                ctx.plasmaOpts)
            : analyzeToReturnGeneric(ctx.targetFunc, initial, dom,
                                     ctx.plasmaOpts);
    printer(ctx.label, state);
  }
}

bool runPlasmaCliBasicDomains(const PlasmaCliNativeContext &ctx);
bool runPlasmaCliRelationalDomains(const PlasmaCliNativeContext &ctx);
bool runPlasmaCliProductDomains(const PlasmaCliNativeContext &ctx);

} // namespace plasma
} // namespace lotus
