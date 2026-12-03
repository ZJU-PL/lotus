//===-- Verification/Plasma/Plasma.h ------------------------------------------===//
//
// Plasma: Path-expression LLVM Abstract Static Machine.
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/ADT/ArrayRef.h"

#include "Verification/Plasma/BlockTransferPolicy.h"
#include "Verification/Plasma/Cfg/Transition.h"
#include "Verification/Plasma/Domain/Core/AbstractDomain.h"
#include "Verification/Plasma/Domain/Core/MemoryValueDomain.h"
#include "Verification/Plasma/Domain/Core/PartitioningDomain.h"
#include "Verification/Plasma/Domain/Core/ReachabilityDomain.h"
#include "Verification/Plasma/Domain/Core/ReducedProductDomain.h"
#include "Verification/Plasma/Domain/Numeric/IntervalDomain.h"
#include "Verification/Plasma/Domain/Numeric/KnownBitsDomain.h"
#include "Verification/Plasma/Domain/Numeric/OctagonDomain.h"
#include "Verification/Plasma/Domain/Numeric/PackedOctagonDomain.h"
#include "Verification/Plasma/Domain/Numeric/PackedZoneDomain.h"
#include "Verification/Plasma/Domain/Numeric/SplitWrappedIntervalDomain.h"
#include "Verification/Plasma/Domain/Numeric/ZoneDomain.h"
#include "Verification/Plasma/Domain/Symbolic/EqDomain.h"
#include "Verification/Plasma/Domain/Symbolic/ExplicitValueDomain.h"
#include "Verification/Plasma/Domain/Symbolic/LifetimeDomain.h"
#include "Verification/Plasma/Domain/Symbolic/SignDomain.h"
#include "Verification/Plasma/Domain/Symbolic/TermNumericDomain.h"
#include "Verification/Plasma/Domain/Symbolic/UninitializedDomain.h"
#include "Verification/Plasma/EngineKind.h"
#include "Verification/Plasma/Fluid/IFluid.h"
#include "Verification/Plasma/Fluid/NeverFluid.h"
#include "Verification/Plasma/Interpreter/DagInterpreter.h"
#include "Verification/Plasma/Interpreter/IcfgInterpreter.h"
#include "Verification/Plasma/Interpreter/RegexInterpreter.h"
#include "Verification/Plasma/Interpreter/WtoInterpreter.h"
#include "Verification/Plasma/Log/PlasmaLogger.h"
#include "Verification/Plasma/Procedure/ProcedureResources.h"
#include "Verification/Plasma/Statistics/PlasmaStats.h"
#include "Verification/Plasma/Storage/MapBasedStorage.h"
#include "Verification/Plasma/Summarizers/FixpointLoopSummarizer.h"
#include "Verification/Plasma/Summarizers/InterpretCallSummarizer.h"
#include "Verification/Plasma/Summarizers/LoopThresholds.h"

#include <cstddef>
#include <limits>
#include <optional>

// Needed for getEntryBlock() in the header-only analyzeTo().
#include "llvm/IR/Function.h"

namespace llvm {
class BasicBlock;
class Function;
class Module;
} // namespace llvm

namespace lotus {
class AliasAnalysisWrapper;
namespace plasma {

enum class PlasmaDomainKind {
  Reachability,
  Interval,
  Octagon,
  Eq,
  ExplicitValue,
  SplitWrappedInterval,
  KnownBits,
  SplitWrappedKnownBits,
  SplitWrappedCongruence,
  PackedOctagon,
  Zone,
  PackedZone,
  OctagonSplitWrapped,
  PackedOctagonSplitWrapped,
  OctagonSplitWrappedKnownBits,
  PackedOctagonSplitWrappedKnownBits,
  ZoneSplitWrapped,
  PackedZoneSplitWrapped,
  ZoneSplitWrappedKnownBits,
  PackedZoneSplitWrappedKnownBits,
  GaugeSplitWrapped,
  Sign,
  SignExplicitValue,
  TermSplitWrapped,
  PartitionedInterval,
  PartitionedSplitWrapped,
  MemoryPackedOctagon,
  MemoryPackedZone,
  Uninitialized,
  Lifetime,
};

using PartitionedIntervalDomain =
    PartitioningDomain<Transition, IntervalDomain>;
using PartitionedIntervalState = PartitionedIntervalDomain::State;
using PartitionedSplitWrappedDomain =
    PartitioningDomain<Transition, SplitWrappedIntervalDomain>;
using PartitionedSplitWrappedState = PartitionedSplitWrappedDomain::State;
using MemoryPackedOctagonDomain = MemoryValueDomain<PackedOctagonDomain>;
using MemoryPackedOctagonState = MemoryPackedOctagonDomain::State;
using MemoryPackedZoneDomain = MemoryValueDomain<PackedZoneDomain>;
using MemoryPackedZoneState = MemoryPackedZoneDomain::State;

namespace detail {

/// Collect static integer thresholds for \p F, combining signed and small
/// unsigned constants (with overflow-guarded c - 1, c, c + 1 neighbors) from
/// ICmpInst and SwitchInst alongside collectLoopThresholds().
inline std::vector<int64_t>
collectSignedAndUnsignedThresholds(const llvm::Function &F,
                                   std::size_t maxCount = 64) {
  std::vector<int64_t> raw = collectLoopThresholds(F, maxCount);
  auto pushWithNeighbors = [&](int64_t c) {
    raw.push_back(c);
    if (c > std::numeric_limits<int64_t>::min())
      raw.push_back(c - 1);
    if (c < std::numeric_limits<int64_t>::max())
      raw.push_back(c + 1);
  };
  auto pushConst = [&](const llvm::Value *v) {
    const auto *CI = llvm::dyn_cast_or_null<llvm::ConstantInt>(v);
    if (!CI || CI->getBitWidth() <= 1 || CI->getBitWidth() > 64)
      return;
    const int64_t s = CI->getSExtValue();
    pushWithNeighbors(s);
    if (CI->getBitWidth() < 64) {
      const int64_t u = static_cast<int64_t>(CI->getZExtValue());
      if (u != s)
        pushWithNeighbors(u);
    }
  };

  for (const llvm::BasicBlock &BB : F) {
    for (const llvm::Instruction &I : BB) {
      if (const auto *Cmp = llvm::dyn_cast<llvm::ICmpInst>(&I)) {
        pushConst(Cmp->getOperand(0));
        pushConst(Cmp->getOperand(1));
      } else if (const auto *SW = llvm::dyn_cast<llvm::SwitchInst>(&I)) {
        unsigned added = 0;
        for (const auto &c : SW->cases()) {
          pushConst(c.getCaseValue());
          if (++added >= 16)
            break;
        }
      }
      if (raw.size() >= maxCount * 4)
        break;
    }
    if (raw.size() >= maxCount * 4)
      break;
  }

  std::sort(raw.begin(), raw.end());
  raw.erase(std::unique(raw.begin(), raw.end()), raw.end());
  if (raw.size() > maxCount && maxCount >= 2) {
    std::vector<int64_t> kept;
    kept.reserve(maxCount);
    const auto zeroIt = std::lower_bound(raw.begin(), raw.end(), int64_t{0});
    const std::size_t zeroPos = static_cast<std::size_t>(zeroIt - raw.begin());
    const std::size_t negBudget = std::min<std::size_t>(zeroPos, maxCount / 4);
    const std::size_t startIdx = zeroPos - negBudget;
    const std::size_t endIdx = std::min(raw.size(), startIdx + maxCount - 2);
    kept.push_back(raw.front());
    for (std::size_t i = startIdx; i < endIdx; ++i)
      kept.push_back(raw[i]);
    kept.push_back(raw.back());
    std::sort(kept.begin(), kept.end());
    kept.erase(std::unique(kept.begin(), kept.end()), kept.end());
    return kept;
  }
  return raw;
}

} // namespace detail

struct PlasmaOptions {
  InterpreterOptions interpreter;
  /// Domain to use when supported by the API. isReachable /
  /// isReachableInterprocedural use Reachability only. For value domains, use
  /// analyzeToWith*Domain or switch on domainKind in your code to call the
  /// right API.
  PlasmaDomainKind domainKind = PlasmaDomainKind::Reachability;
  /// Optional per-block transfer strategy. When set, blocks in the policy's
  /// "block-wise" set use a fast havoc transfer; others use
  /// instruction-by-instruction. Enables precision-performance trade-offs (e.g.
  /// block-wise for hot/large blocks).
  std::optional<BlockTransferPolicy> blockTransferPolicy;
  /// Optional alias analysis (lib/Alias). When set with a value domain
  /// (Interval, Octagon, etc.), enables region-based memory: Load/Store use AA
  /// to resolve pointers to regions (allocas, globals) for sound transfer.
  /// IKOS/CLAM style.
  lotus::AliasAnalysisWrapper *aliasAnalysis = nullptr;
  /// Optional shared HeapRegionOracle used alongside aliasAnalysis for native
  /// region memory and interprocedural indirect-call resolution.
  const HeapRegionOracle *regionOracle = nullptr;

  /// Log verbosity for Plasma analysis. Use PlasmaLogger::setLevel/setOutputStream.
  PlasmaLogLevel logLevel = PlasmaLogLevel::None;

  /// Fixpoint engine selection (explicit only; no implicit fallback/mixing).
  PlasmaEngineKind engine = PlasmaEngineKind::Regex;

  /// Loop fixpoint configuration (delay, threshold widening, narrowing).
  unsigned loopWidenDelay = 2;
  bool enableNarrowing = true;
  unsigned narrowingIterations = 2;
  bool useLoopThresholds = true;

  /// Maximum number of distinct functional summary entries cached per callee
  /// (unbounded by default).
  std::size_t maxCallCacheEntries = std::numeric_limits<std::size_t>::max();
  bool analyzeRecursiveFunctions = false;

  /// Capacity limits for relational and trace-partitioning domains.
  std::size_t maxRelationalVars = ZoneDomain::kDefaultMaxRelationalVars;
  std::size_t maxPackSize = PackedZoneDomain::kDefaultMaxPackSize;
  std::size_t maxPartitions = PartitionedIntervalDomain::kMaxPartitions;
  std::size_t maxPartitionKeyVars = PartitionKey::kDefaultMaxVars;
};

/// Analyze all paths from entry to \p target and return the resulting abstract
/// state.
template <typename StateT>
StateT analyzeTo(const llvm::Function &F, const llvm::BasicBlock &target,
                 const StateT &initial,
                 const AbstractDomain<Transition, StateT> &domain,
                 const IFluid<StateT> &fluid, PlasmaOptions options = {}) {
  PlasmaLogger::setLevel(options.logLevel);

  PlasmaStats stats;
  LoopFixpointOptions loopOpts;
  loopOpts.widenDelay = options.loopWidenDelay;
  loopOpts.enableNarrowing = options.enableNarrowing;
  loopOpts.narrowingIterations = options.narrowingIterations;
  if (options.useLoopThresholds)
    loopOpts.thresholds =
        lotus::plasma::detail::collectSignedAndUnsignedThresholds(F);

  if (options.engine == PlasmaEngineKind::Wto) {
    WtoInterpreter<StateT> wto(stats, domain, fluid, std::move(loopOpts));
    return wto.interpretToBlock(F, target, initial);
  }

  DagInterpreter<Transition, StateT> ipr(stats, domain, fluid);
  FixpointLoopSummarizer<Transition, StateT> loopSum(stats, domain, fluid, ipr,
                                                     nullptr, loopOpts);
  ipr.setLoopSummarizer(loopSum);

  const ProcedureResources res(stats, F,
                               {const_cast<llvm::BasicBlock *>(&target)});
  return ipr.interpretForSingleMarker(res.getRegexDag(),
                                      res.getDagOverlayPathToLois(), initial);
}

template <typename StateT>
StateT analyzeTo(const llvm::Function &F, const llvm::BasicBlock &target,
                 const StateT &initial,
                 const AbstractDomain<Transition, StateT> &domain,
                 PlasmaOptions options = {}) {
  NeverFluid<StateT> fluid;
  return analyzeTo(F, target, initial, domain, fluid, options);
}

/// Convenience API: procedure-level reachability via Plasma's path-expression
/// interpreter.
bool isReachable(const llvm::Function &F, const llvm::BasicBlock &target,
                 PlasmaOptions options = {});

/// Analyze an interprocedural query and return the abstract state at
/// `targetBlock` in `targetFunc`.
template <typename StateT>
StateT analyzeInterproceduralTo(
    const llvm::Module &M, llvm::ArrayRef<const llvm::Function *> entries,
    const llvm::Function &targetFunc, const llvm::BasicBlock &targetBlock,
    const StateT &initial, const AbstractDomain<Transition, StateT> &domain,
    const IFluid<StateT> &fluid, const PlasmaOptions &options = {}) {
  PlasmaLogger::setLevel(options.logLevel);

  PlasmaStats stats;
  std::vector<CallGraph::LOI> lois = {{&targetFunc, &targetBlock}};
  LoopFixpointOptions loopOpts;
  loopOpts.widenDelay = options.loopWidenDelay;
  loopOpts.enableNarrowing = options.enableNarrowing;
  loopOpts.narrowingIterations = options.narrowingIterations;
  if (options.useLoopThresholds)
    loopOpts.thresholds =
        lotus::plasma::detail::collectSignedAndUnsignedThresholds(targetFunc, 64);
  CallSummarizerOptions callOpts;
  callOpts.maxCacheEntriesPerCallee = options.maxCallCacheEntries;
  callOpts.widenDelay = options.loopWidenDelay;
  callOpts.analyzeRecursiveFunctions = options.analyzeRecursiveFunctions;

  MapBasedStorage<const llvm::BasicBlock *, StateT> storage;
  if (options.engine == PlasmaEngineKind::Wto) {
    WtoIcfgInterpreter<StateT> icfg(
        M, entries, lois, stats, domain, fluid, initial, options.regionOracle,
        std::move(loopOpts), callOpts);
    icfg.interpret(storage);
  } else {
    IcfgInterpreter<StateT> icfg(M, entries, lois, stats, domain, fluid, initial,
                                 options.regionOracle);
    icfg.setLoopFixpointOptions(std::move(loopOpts));
    icfg.setCallSummarizerOptions(callOpts);
    icfg.interpret(storage);
  }

  auto *bb = const_cast<llvm::BasicBlock *>(&targetBlock);
  auto it = storage.getMap().find(bb);
  return it != storage.getMap().end() ? it->second : domain.bottom();
}

template <typename StateT>
StateT analyzeInterproceduralTo(
    const llvm::Module &M, llvm::ArrayRef<const llvm::Function *> entries,
    const llvm::Function &targetFunc, const llvm::BasicBlock &targetBlock,
    const StateT &initial, const AbstractDomain<Transition, StateT> &domain,
    const PlasmaOptions &options = {}) {
  NeverFluid<StateT> fluid;
  return analyzeInterproceduralTo(M, entries, targetFunc, targetBlock, initial,
                                  domain, fluid, options);
}

template <typename StateT>
StateT analyzeInterproceduralTo(
    const llvm::Module &M, const llvm::Function *entry,
    const llvm::Function &targetFunc, const llvm::BasicBlock &targetBlock,
    const StateT &initial, const AbstractDomain<Transition, StateT> &domain,
    const IFluid<StateT> &fluid, const PlasmaOptions &options = {}) {
  if (!entry) {
    return analyzeInterproceduralTo(
        M, llvm::ArrayRef<const llvm::Function *>{}, targetFunc, targetBlock,
        initial, domain, fluid, options);
  }
  const llvm::Function *entries[] = {entry};
  return analyzeInterproceduralTo(M, llvm::ArrayRef<const llvm::Function *>(entries),
                                  targetFunc, targetBlock, initial, domain,
                                  fluid, options);
}

template <typename StateT>
StateT analyzeInterproceduralTo(
    const llvm::Module &M, const llvm::Function *entry,
    const llvm::Function &targetFunc, const llvm::BasicBlock &targetBlock,
    const StateT &initial, const AbstractDomain<Transition, StateT> &domain,
    const PlasmaOptions &options = {}) {
  NeverFluid<StateT> fluid;
  return analyzeInterproceduralTo(M, entry, targetFunc, targetBlock, initial,
                                  domain, fluid, options);
}

/// Analyze an interprocedural query from \p entries to the return of
/// \p targetFunc (joining all return paths of \p targetFunc and summarizing
/// callees).
template <typename StateT>
StateT analyzeInterproceduralToReturn(
    const llvm::Module &M, llvm::ArrayRef<const llvm::Function *> entries,
    const llvm::Function &targetFunc, const StateT &initial,
    const AbstractDomain<Transition, StateT> &domain,
    const IFluid<StateT> &fluid, const PlasmaOptions &options = {}) {
  PlasmaLogger::setLevel(options.logLevel);

  if (targetFunc.isDeclaration() || targetFunc.empty()) {
    return domain.bottom();
  }
  auto *targetEntry =
      const_cast<llvm::BasicBlock *>(&targetFunc.getEntryBlock());
  PlasmaStats stats;
  std::vector<CallGraph::LOI> lois = {{&targetFunc, targetEntry}};
  LoopFixpointOptions loopOpts;
  loopOpts.widenDelay = options.loopWidenDelay;
  loopOpts.enableNarrowing = options.enableNarrowing;
  loopOpts.narrowingIterations = options.narrowingIterations;
  if (options.useLoopThresholds)
    loopOpts.thresholds =
        lotus::plasma::detail::collectSignedAndUnsignedThresholds(targetFunc, 64);
  CallSummarizerOptions callOpts;
  callOpts.maxCacheEntriesPerCallee = options.maxCallCacheEntries;
  callOpts.widenDelay = options.loopWidenDelay;
  callOpts.analyzeRecursiveFunctions = options.analyzeRecursiveFunctions;

  if (options.engine == PlasmaEngineKind::Wto) {
    MapBasedStorage<const llvm::BasicBlock *, StateT> storage;
    WtoIcfgInterpreter<StateT> icfg(
        M, entries, lois, stats, domain, fluid, initial, options.regionOracle,
        loopOpts, callOpts);
    icfg.interpret(storage);
    auto it = storage.getMap().find(targetEntry);
    if (it == storage.getMap().end() || domain.isBottom(it->second))
      return domain.bottom();

    WtoInterpreter<StateT> wto(stats, domain, fluid, std::move(loopOpts));
    InterpretCallSummarizer<StateT> callSum(
        stats, M, domain,
        [&wto, &callSum](const llvm::Function &callee,
                         const StateT &entryIn) -> StateT {
          return wto.interpretForReturn(callee, entryIn, &callSum);
        },
        callOpts);
    return wto.interpretForReturn(targetFunc, it->second, &callSum);
  }

  IcfgInterpreter<StateT> icfg(M, entries, lois, stats, domain, fluid, initial,
                               options.regionOracle);
  icfg.setLoopFixpointOptions(loopOpts);
  icfg.setCallSummarizerOptions(callOpts);
  MapBasedStorage<const llvm::BasicBlock *, StateT> storage;
  icfg.interpret(storage);

  auto it = storage.getMap().find(targetEntry);
  if (it == storage.getMap().end() || domain.isBottom(it->second)) {
    return domain.bottom();
  }

  DagInterpreter<Transition, StateT> ipr(stats, domain, fluid);
  FixpointLoopSummarizer<Transition, StateT> loopSum(stats, domain, fluid, ipr,
                                                     nullptr, loopOpts);
  ipr.setLoopSummarizer(loopSum);
  InterpretCallSummarizer<StateT> callSum(
      stats, M, icfg.procedureResourceCache(), ipr, domain, callOpts);
  ipr.setCallSummarizer(&callSum);

  const ProcedureResources res(stats, targetFunc,
                               std::vector<llvm::BasicBlock *>{},
                               std::vector<const llvm::Function *>{});
  return ipr.interpretForSingleMarker(
      res.getRegexDag(), res.getDagOverlayPathToReturn(), it->second);
}

template <typename StateT>
StateT analyzeInterproceduralToReturn(
    const llvm::Module &M, llvm::ArrayRef<const llvm::Function *> entries,
    const llvm::Function &targetFunc, const StateT &initial,
    const AbstractDomain<Transition, StateT> &domain,
    const PlasmaOptions &options = {}) {
  NeverFluid<StateT> fluid;
  return analyzeInterproceduralToReturn(M, entries, targetFunc, initial, domain,
                                        fluid, options);
}

template <typename StateT>
StateT analyzeInterproceduralToReturn(
    const llvm::Module &M, const llvm::Function *entry,
    const llvm::Function &targetFunc, const StateT &initial,
    const AbstractDomain<Transition, StateT> &domain,
    const IFluid<StateT> &fluid, const PlasmaOptions &options = {}) {
  if (!entry) {
    return analyzeInterproceduralToReturn(
        M, llvm::ArrayRef<const llvm::Function *>{}, targetFunc, initial,
        domain, fluid, options);
  }
  const llvm::Function *entries[] = {entry};
  return analyzeInterproceduralToReturn(
      M, llvm::ArrayRef<const llvm::Function *>(entries), targetFunc, initial,
      domain, fluid, options);
}

template <typename StateT>
StateT analyzeInterproceduralToReturn(
    const llvm::Module &M, const llvm::Function *entry,
    const llvm::Function &targetFunc, const StateT &initial,
    const AbstractDomain<Transition, StateT> &domain,
    const PlasmaOptions &options = {}) {
  NeverFluid<StateT> fluid;
  return analyzeInterproceduralToReturn(M, entry, targetFunc, initial, domain,
                                        fluid, options);
}

/// Interprocedural reachability: \p targetBlock in \p targetFunc reachable from
/// \p entry.
bool isReachableInterprocedural(const llvm::Module &M,
                                llvm::ArrayRef<const llvm::Function *> entries,
                                const llvm::Function &targetFunc,
                                const llvm::BasicBlock &targetBlock,
                                const IFluid<bool> &fluid,
                                const PlasmaOptions &options = {});
bool isReachableInterprocedural(const llvm::Module &M,
                                llvm::ArrayRef<const llvm::Function *> entries,
                                const llvm::Function &targetFunc,
                                const llvm::BasicBlock &targetBlock,
                                const PlasmaOptions &options = {});
/// Interprocedural reachability: \p targetBlock in \p targetFunc reachable from
/// \p entry.
bool isReachableInterprocedural(const llvm::Module &M,
                                const llvm::Function *entry,
                                const llvm::Function &targetFunc,
                                const llvm::BasicBlock &targetBlock,
                                const IFluid<bool> &fluid,
                                const PlasmaOptions &options = {});
bool isReachableInterprocedural(const llvm::Module &M,
                                const llvm::Function *entry,
                                const llvm::Function &targetFunc,
                                const llvm::BasicBlock &targetBlock,
                                const PlasmaOptions &options = {});

/// Convenience APIs: analyze paths from entry to \p target using the chosen
/// domain. Returns the abstract state at \p target. Use the API that matches
/// the domain you want (or switch on PlasmaOptions::domainKind to choose at run
/// time).
IntervalState analyzeToWithIntervalDomain(const llvm::Function &F,
                                          const llvm::BasicBlock &target,
                                          const IntervalState &initial,
                                          const IFluid<IntervalState> &fluid,
                                          PlasmaOptions options = {});
IntervalState analyzeToWithIntervalDomain(const llvm::Function &F,
                                          const llvm::BasicBlock &target,
                                          const IntervalState &initial,
                                          PlasmaOptions options = {});
OctagonState analyzeToWithOctagonDomain(const llvm::Function &F,
                                        const llvm::BasicBlock &target,
                                        const OctagonState &initial,
                                        const IFluid<OctagonState> &fluid,
                                        PlasmaOptions options = {});
OctagonState analyzeToWithOctagonDomain(const llvm::Function &F,
                                        const llvm::BasicBlock &target,
                                        const OctagonState &initial,
                                        PlasmaOptions options = {});
EqState analyzeToWithEqDomain(const llvm::Function &F,
                              const llvm::BasicBlock &target,
                              const EqState &initial,
                              const IFluid<EqState> &fluid,
                              PlasmaOptions options = {});
EqState analyzeToWithEqDomain(const llvm::Function &F,
                              const llvm::BasicBlock &target,
                              const EqState &initial, PlasmaOptions options = {});
ExplicitValueState analyzeToWithExplicitValueDomain(
    const llvm::Function &F, const llvm::BasicBlock &target,
    const ExplicitValueState &initial, const IFluid<ExplicitValueState> &fluid,
    PlasmaOptions options = {});
ExplicitValueState analyzeToWithExplicitValueDomain(
    const llvm::Function &F, const llvm::BasicBlock &target,
    const ExplicitValueState &initial, PlasmaOptions options = {});
SplitWrappedIntervalState analyzeToWithSplitWrappedIntervalDomain(
    const llvm::Function &F, const llvm::BasicBlock &target,
    const SplitWrappedIntervalState &initial,
    const IFluid<SplitWrappedIntervalState> &fluid, PlasmaOptions options = {});
SplitWrappedIntervalState analyzeToWithSplitWrappedIntervalDomain(
    const llvm::Function &F, const llvm::BasicBlock &target,
    const SplitWrappedIntervalState &initial, PlasmaOptions options = {});
KnownBitsState analyzeToWithKnownBitsDomain(
    const llvm::Function &F, const llvm::BasicBlock &target,
    const KnownBitsState &initial, const IFluid<KnownBitsState> &fluid,
    PlasmaOptions options = {});
KnownBitsState analyzeToWithKnownBitsDomain(const llvm::Function &F,
                                            const llvm::BasicBlock &target,
                                            const KnownBitsState &initial,
                                            PlasmaOptions options = {});
ReducedSplitWrappedKnownBitsState
analyzeToWithReducedSplitWrappedKnownBitsDomain(
    const llvm::Function &F, const llvm::BasicBlock &target,
    const ReducedSplitWrappedKnownBitsState &initial,
    const IFluid<ReducedSplitWrappedKnownBitsState> &fluid,
    PlasmaOptions options = {});
ReducedSplitWrappedKnownBitsState
analyzeToWithReducedSplitWrappedKnownBitsDomain(
    const llvm::Function &F, const llvm::BasicBlock &target,
    const ReducedSplitWrappedKnownBitsState &initial, PlasmaOptions options = {});
inline ReducedSplitWrappedKnownBitsState
analyzeToWithSplitWrappedKnownBitsDomain(
    const llvm::Function &F, const llvm::BasicBlock &target,
    const ReducedSplitWrappedKnownBitsState &initial,
    const IFluid<ReducedSplitWrappedKnownBitsState> &fluid,
    PlasmaOptions options = {}) {
  return analyzeToWithReducedSplitWrappedKnownBitsDomain(F, target, initial,
                                                         fluid, options);
}
inline ReducedSplitWrappedKnownBitsState
analyzeToWithSplitWrappedKnownBitsDomain(
    const llvm::Function &F, const llvm::BasicBlock &target,
    const ReducedSplitWrappedKnownBitsState &initial, PlasmaOptions options = {}) {
  return analyzeToWithReducedSplitWrappedKnownBitsDomain(F, target, initial,
                                                         options);
}
PackedOctagonState analyzeToWithPackedOctagonDomain(
    const llvm::Function &F, const llvm::BasicBlock &target,
    const PackedOctagonState &initial, const IFluid<PackedOctagonState> &fluid,
    PlasmaOptions options = {});
PackedOctagonState analyzeToWithPackedOctagonDomain(
    const llvm::Function &F, const llvm::BasicBlock &target,
    const PackedOctagonState &initial, PlasmaOptions options = {});
ZoneState analyzeToWithZoneDomain(const llvm::Function &F,
                                  const llvm::BasicBlock &target,
                                  const ZoneState &initial,
                                  const IFluid<ZoneState> &fluid,
                                  PlasmaOptions options = {});
ZoneState analyzeToWithZoneDomain(const llvm::Function &F,
                                  const llvm::BasicBlock &target,
                                  const ZoneState &initial,
                                  PlasmaOptions options = {});
PackedZoneState analyzeToWithPackedZoneDomain(
    const llvm::Function &F, const llvm::BasicBlock &target,
    const PackedZoneState &initial, const IFluid<PackedZoneState> &fluid,
    PlasmaOptions options = {});
PackedZoneState analyzeToWithPackedZoneDomain(
    const llvm::Function &F, const llvm::BasicBlock &target,
    const PackedZoneState &initial, PlasmaOptions options = {});
SignState analyzeToWithSignDomain(const llvm::Function &F,
                                  const llvm::BasicBlock &target,
                                  const SignState &initial,
                                  const IFluid<SignState> &fluid,
                                  PlasmaOptions options = {});
SignState analyzeToWithSignDomain(const llvm::Function &F,
                                  const llvm::BasicBlock &target,
                                  const SignState &initial,
                                  PlasmaOptions options = {});
PartitionedIntervalState analyzeToWithPartitionedIntervalDomain(
    const llvm::Function &F, const llvm::BasicBlock &target,
    const PartitionedIntervalState &initial,
    const IFluid<PartitionedIntervalState> &fluid, PlasmaOptions options = {});
PartitionedIntervalState analyzeToWithPartitionedIntervalDomain(
    const llvm::Function &F, const llvm::BasicBlock &target,
    const PartitionedIntervalState &initial, PlasmaOptions options = {});
PartitionedSplitWrappedState analyzeToWithPartitionedSplitWrappedDomain(
    const llvm::Function &F, const llvm::BasicBlock &target,
    const PartitionedSplitWrappedState &initial,
    const IFluid<PartitionedSplitWrappedState> &fluid,
    PlasmaOptions options = {});
PartitionedSplitWrappedState analyzeToWithPartitionedSplitWrappedDomain(
    const llvm::Function &F, const llvm::BasicBlock &target,
    const PartitionedSplitWrappedState &initial, PlasmaOptions options = {});
MemoryPackedOctagonState analyzeToWithMemoryPackedOctagonDomain(
    const llvm::Function &F, const llvm::BasicBlock &target,
    const MemoryPackedOctagonState &initial,
    const IFluid<MemoryPackedOctagonState> &fluid, PlasmaOptions options = {});
MemoryPackedOctagonState analyzeToWithMemoryPackedOctagonDomain(
    const llvm::Function &F, const llvm::BasicBlock &target,
    const MemoryPackedOctagonState &initial, PlasmaOptions options = {});
MemoryPackedZoneState analyzeToWithMemoryPackedZoneDomain(
    const llvm::Function &F, const llvm::BasicBlock &target,
    const MemoryPackedZoneState &initial,
    const IFluid<MemoryPackedZoneState> &fluid, PlasmaOptions options = {});
MemoryPackedZoneState analyzeToWithMemoryPackedZoneDomain(
    const llvm::Function &F, const llvm::BasicBlock &target,
    const MemoryPackedZoneState &initial, PlasmaOptions options = {});
UninitializedState analyzeToWithUninitializedDomain(
    const llvm::Function &F, const llvm::BasicBlock &target,
    const UninitializedState &initial, const IFluid<UninitializedState> &fluid,
    PlasmaOptions options = {});
UninitializedState analyzeToWithUninitializedDomain(
    const llvm::Function &F, const llvm::BasicBlock &target,
    const UninitializedState &initial, PlasmaOptions options = {});
LifetimeState analyzeToWithLifetimeDomain(const llvm::Function &F,
                                          const llvm::BasicBlock &target,
                                          const LifetimeState &initial,
                                          const IFluid<LifetimeState> &fluid,
                                          PlasmaOptions options = {});
LifetimeState analyzeToWithLifetimeDomain(const llvm::Function &F,
                                          const llvm::BasicBlock &target,
                                          const LifetimeState &initial,
                                          PlasmaOptions options = {});

/// Analyze to procedure exit (join of all return paths).
/// Instruction-by-instruction transfer, no SMT. Use these for fast default
/// analysis.
IntervalState analyzeToReturnWithIntervalDomain(
    const llvm::Function &F, const IntervalState &initial,
    const IFluid<IntervalState> &fluid, PlasmaOptions options = {});
IntervalState analyzeToReturnWithIntervalDomain(const llvm::Function &F,
                                                const IntervalState &initial,
                                                PlasmaOptions options = {});
OctagonState analyzeToReturnWithOctagonDomain(const llvm::Function &F,
                                              const OctagonState &initial,
                                              const IFluid<OctagonState> &fluid,
                                              PlasmaOptions options = {});
OctagonState analyzeToReturnWithOctagonDomain(const llvm::Function &F,
                                              const OctagonState &initial,
                                              PlasmaOptions options = {});
SplitWrappedIntervalState analyzeToReturnWithSplitWrappedIntervalDomain(
    const llvm::Function &F, const SplitWrappedIntervalState &initial,
    const IFluid<SplitWrappedIntervalState> &fluid, PlasmaOptions options = {});
SplitWrappedIntervalState analyzeToReturnWithSplitWrappedIntervalDomain(
    const llvm::Function &F, const SplitWrappedIntervalState &initial,
    PlasmaOptions options = {});
KnownBitsState analyzeToReturnWithKnownBitsDomain(
    const llvm::Function &F, const KnownBitsState &initial,
    const IFluid<KnownBitsState> &fluid, PlasmaOptions options = {});
KnownBitsState analyzeToReturnWithKnownBitsDomain(const llvm::Function &F,
                                                  const KnownBitsState &initial,
                                                  PlasmaOptions options = {});
ReducedSplitWrappedKnownBitsState
analyzeToReturnWithReducedSplitWrappedKnownBitsDomain(
    const llvm::Function &F, const ReducedSplitWrappedKnownBitsState &initial,
    const IFluid<ReducedSplitWrappedKnownBitsState> &fluid,
    PlasmaOptions options = {});
ReducedSplitWrappedKnownBitsState
analyzeToReturnWithReducedSplitWrappedKnownBitsDomain(
    const llvm::Function &F, const ReducedSplitWrappedKnownBitsState &initial,
    PlasmaOptions options = {});
inline ReducedSplitWrappedKnownBitsState
analyzeToReturnWithSplitWrappedKnownBitsDomain(
    const llvm::Function &F, const ReducedSplitWrappedKnownBitsState &initial,
    const IFluid<ReducedSplitWrappedKnownBitsState> &fluid,
    PlasmaOptions options = {}) {
  return analyzeToReturnWithReducedSplitWrappedKnownBitsDomain(
      F, initial, fluid, options);
}
inline ReducedSplitWrappedKnownBitsState
analyzeToReturnWithSplitWrappedKnownBitsDomain(
    const llvm::Function &F, const ReducedSplitWrappedKnownBitsState &initial,
    PlasmaOptions options = {}) {
  return analyzeToReturnWithReducedSplitWrappedKnownBitsDomain(F, initial,
                                                               options);
}
PackedOctagonState analyzeToReturnWithPackedOctagonDomain(
    const llvm::Function &F, const PackedOctagonState &initial,
    const IFluid<PackedOctagonState> &fluid, PlasmaOptions options = {});
PackedOctagonState analyzeToReturnWithPackedOctagonDomain(
    const llvm::Function &F, const PackedOctagonState &initial,
    PlasmaOptions options = {});
ZoneState analyzeToReturnWithZoneDomain(const llvm::Function &F,
                                        const ZoneState &initial,
                                        const IFluid<ZoneState> &fluid,
                                        PlasmaOptions options = {});
ZoneState analyzeToReturnWithZoneDomain(const llvm::Function &F,
                                        const ZoneState &initial,
                                        PlasmaOptions options = {});
PackedZoneState analyzeToReturnWithPackedZoneDomain(
    const llvm::Function &F, const PackedZoneState &initial,
    const IFluid<PackedZoneState> &fluid, PlasmaOptions options = {});
PackedZoneState analyzeToReturnWithPackedZoneDomain(
    const llvm::Function &F, const PackedZoneState &initial,
    PlasmaOptions options = {});
SignState analyzeToReturnWithSignDomain(const llvm::Function &F,
                                        const SignState &initial,
                                        const IFluid<SignState> &fluid,
                                        PlasmaOptions options = {});
SignState analyzeToReturnWithSignDomain(const llvm::Function &F,
                                        const SignState &initial,
                                        PlasmaOptions options = {});
PartitionedIntervalState analyzeToReturnWithPartitionedIntervalDomain(
    const llvm::Function &F, const PartitionedIntervalState &initial,
    const IFluid<PartitionedIntervalState> &fluid, PlasmaOptions options = {});
PartitionedIntervalState analyzeToReturnWithPartitionedIntervalDomain(
    const llvm::Function &F, const PartitionedIntervalState &initial,
    PlasmaOptions options = {});
PartitionedSplitWrappedState analyzeToReturnWithPartitionedSplitWrappedDomain(
    const llvm::Function &F, const PartitionedSplitWrappedState &initial,
    const IFluid<PartitionedSplitWrappedState> &fluid,
    PlasmaOptions options = {});
PartitionedSplitWrappedState analyzeToReturnWithPartitionedSplitWrappedDomain(
    const llvm::Function &F, const PartitionedSplitWrappedState &initial,
    PlasmaOptions options = {});
MemoryPackedOctagonState analyzeToReturnWithMemoryPackedOctagonDomain(
    const llvm::Function &F, const MemoryPackedOctagonState &initial,
    const IFluid<MemoryPackedOctagonState> &fluid, PlasmaOptions options = {});
MemoryPackedOctagonState analyzeToReturnWithMemoryPackedOctagonDomain(
    const llvm::Function &F, const MemoryPackedOctagonState &initial,
    PlasmaOptions options = {});
MemoryPackedZoneState analyzeToReturnWithMemoryPackedZoneDomain(
    const llvm::Function &F, const MemoryPackedZoneState &initial,
    const IFluid<MemoryPackedZoneState> &fluid, PlasmaOptions options = {});
MemoryPackedZoneState analyzeToReturnWithMemoryPackedZoneDomain(
    const llvm::Function &F, const MemoryPackedZoneState &initial,
    PlasmaOptions options = {});
UninitializedState analyzeToReturnWithUninitializedDomain(
    const llvm::Function &F, const UninitializedState &initial,
    const IFluid<UninitializedState> &fluid, PlasmaOptions options = {});
UninitializedState analyzeToReturnWithUninitializedDomain(
    const llvm::Function &F, const UninitializedState &initial,
    PlasmaOptions options = {});
LifetimeState analyzeToReturnWithLifetimeDomain(
    const llvm::Function &F, const LifetimeState &initial,
    const IFluid<LifetimeState> &fluid, PlasmaOptions options = {});
LifetimeState analyzeToReturnWithLifetimeDomain(const llvm::Function &F,
                                                const LifetimeState &initial,
                                                PlasmaOptions options = {});

} // namespace plasma
} // namespace lotus

