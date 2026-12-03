// Plasma: Path-expression LLVM Abstract Static Machine.
#include "Verification/Plasma/Plasma.h"

#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Module.h"

#include "Verification/Plasma/Domain/Numeric/IntervalDomain.h"
#include "Verification/Plasma/Domain/Numeric/OctagonDomain.h"
#include "Verification/Plasma/Domain/Numeric/PackedZoneDomain.h"
#include "Verification/Plasma/Domain/Numeric/ZoneDomain.h"
#include "Verification/Plasma/Domain/Symbolic/EqDomain.h"
#include "Verification/Plasma/Domain/Symbolic/ExplicitValueDomain.h"
#include "Verification/Plasma/Fluid/NeverFluid.h"
#include "Verification/Plasma/Interpreter/DagInterpreter.h"
#include "Verification/Plasma/Interpreter/IcfgInterpreter.h"
#include "Verification/Plasma/Log/PlasmaLogger.h"
#include "Verification/Plasma/Procedure/ProcedureResources.h"
#include "Verification/Plasma/Statistics/PlasmaStats.h"
#include "Verification/Plasma/Storage/MapBasedStorage.h"
#include "Verification/Plasma/Summarizers/FixpointLoopSummarizer.h"

using namespace lotus::plasma;

bool lotus::plasma::isReachable(const llvm::Function &F,
                              const llvm::BasicBlock &target,
                              PlasmaOptions options) {
  ReachabilityDomain<Transition> domain;
  return analyzeTo<bool>(F, target, /*initial=*/true, domain, options);
}

bool lotus::plasma::isReachableInterprocedural(
    const llvm::Module &M, llvm::ArrayRef<const llvm::Function *> entries,
    const llvm::Function &targetFunc, const llvm::BasicBlock &targetBlock,
    const IFluid<bool> &fluid, const PlasmaOptions &options) {
  PlasmaLogger::setLevel(options.logLevel);

  PlasmaStats stats;
  ReachabilityDomain<Transition> domain;

  std::vector<std::pair<const llvm::Function *, const llvm::BasicBlock *>>
      lois = {{&targetFunc, &targetBlock}};
  CallSummarizerOptions callOpts;
  callOpts.maxCacheEntriesPerCallee = options.maxCallCacheEntries;
  callOpts.widenDelay = options.loopWidenDelay;
  callOpts.analyzeRecursiveFunctions = options.analyzeRecursiveFunctions;

  MapBasedStorage<const llvm::BasicBlock *, bool> storage;
  if (options.engine == PlasmaEngineKind::Wto) {
    WtoIcfgInterpreter<bool> icfg(M, entries, lois, stats, domain, fluid,
                                  /*initialState=*/true, options.regionOracle,
                                  LoopFixpointOptions{}, callOpts);
    icfg.interpret(storage);
  } else {
    IcfgInterpreter<bool> icfg(M, entries, lois, stats, domain, fluid,
                               /*initialState=*/true, options.regionOracle);
    icfg.setCallSummarizerOptions(callOpts);
    icfg.interpret(storage);
  }
  auto *bb = const_cast<llvm::BasicBlock *>(&targetBlock);
  auto it = storage.getMap().find(bb);
  return it != storage.getMap().end() && it->second;
}

bool lotus::plasma::isReachableInterprocedural(
    const llvm::Module &M, llvm::ArrayRef<const llvm::Function *> entries,
    const llvm::Function &targetFunc, const llvm::BasicBlock &targetBlock,
    const PlasmaOptions &options) {
  NeverFluid<bool> fluid;
  return isReachableInterprocedural(M, entries, targetFunc, targetBlock, fluid,
                                    options);
}

bool lotus::plasma::isReachableInterprocedural(
    const llvm::Module &M, const llvm::Function *entry,
    const llvm::Function &targetFunc, const llvm::BasicBlock &targetBlock,
    const IFluid<bool> &fluid, const PlasmaOptions &options) {
  if (!entry) {
    return isReachableInterprocedural(
        M, llvm::ArrayRef<const llvm::Function *>{}, targetFunc, targetBlock,
        fluid, options);
  }
  const llvm::Function *entries[] = {entry};
  return isReachableInterprocedural(
      M, llvm::ArrayRef<const llvm::Function *>(entries), targetFunc,
      targetBlock, fluid, options);
}

bool lotus::plasma::isReachableInterprocedural(
    const llvm::Module &M, const llvm::Function *entry,
    const llvm::Function &targetFunc, const llvm::BasicBlock &targetBlock,
    const PlasmaOptions &options) {
  NeverFluid<bool> fluid;
  return isReachableInterprocedural(M, entry, targetFunc, targetBlock, fluid,
                                    options);
}

IntervalState lotus::plasma::analyzeToWithIntervalDomain(
    const llvm::Function &F, const llvm::BasicBlock &target,
    const IntervalState &initial, const IFluid<IntervalState> &fluid,
    PlasmaOptions options) {
  IntervalDomain domain(options.blockTransferPolicy.has_value()
                            ? &*options.blockTransferPolicy
                            : nullptr,
                        options.aliasAnalysis, options.regionOracle);
  return analyzeTo<IntervalState>(F, target, initial, domain, fluid, options);
}

IntervalState lotus::plasma::analyzeToWithIntervalDomain(
    const llvm::Function &F, const llvm::BasicBlock &target,
    const IntervalState &initial, PlasmaOptions options) {
  NeverFluid<IntervalState> fluid;
  return analyzeToWithIntervalDomain(F, target, initial, fluid, options);
}

OctagonState lotus::plasma::analyzeToWithOctagonDomain(
    const llvm::Function &F, const llvm::BasicBlock &target,
    const OctagonState &initial, const IFluid<OctagonState> &fluid,
    PlasmaOptions options) {
  OctagonDomain domain(options.blockTransferPolicy.has_value()
                           ? &*options.blockTransferPolicy
                           : nullptr,
                       options.aliasAnalysis, options.regionOracle);
  domain.setMaxRelationalVars(options.maxRelationalVars);
  return analyzeTo<OctagonState>(F, target, initial, domain, fluid, options);
}

OctagonState lotus::plasma::analyzeToWithOctagonDomain(
    const llvm::Function &F, const llvm::BasicBlock &target,
    const OctagonState &initial, PlasmaOptions options) {
  NeverFluid<OctagonState> fluid;
  return analyzeToWithOctagonDomain(F, target, initial, fluid, options);
}

EqState lotus::plasma::analyzeToWithEqDomain(const llvm::Function &F,
                                           const llvm::BasicBlock &target,
                                           const EqState &initial,
                                           const IFluid<EqState> &fluid,
                                           PlasmaOptions options) {
  EqDomain domain(options.blockTransferPolicy.has_value()
                      ? &*options.blockTransferPolicy
                      : nullptr,
                  options.aliasAnalysis, options.regionOracle);
  return analyzeTo<EqState>(F, target, initial, domain, fluid, options);
}

EqState lotus::plasma::analyzeToWithEqDomain(const llvm::Function &F,
                                           const llvm::BasicBlock &target,
                                           const EqState &initial,
                                           PlasmaOptions options) {
  NeverFluid<EqState> fluid;
  return analyzeToWithEqDomain(F, target, initial, fluid, options);
}

ExplicitValueState lotus::plasma::analyzeToWithExplicitValueDomain(
    const llvm::Function &F, const llvm::BasicBlock &target,
    const ExplicitValueState &initial, const IFluid<ExplicitValueState> &fluid,
    PlasmaOptions options) {
  ExplicitValueDomain domain(options.blockTransferPolicy.has_value()
                                 ? &*options.blockTransferPolicy
                                 : nullptr,
                             options.aliasAnalysis, options.regionOracle);
  return analyzeTo<ExplicitValueState>(F, target, initial, domain, fluid,
                                       options);
}

ExplicitValueState lotus::plasma::analyzeToWithExplicitValueDomain(
    const llvm::Function &F, const llvm::BasicBlock &target,
    const ExplicitValueState &initial, PlasmaOptions options) {
  NeverFluid<ExplicitValueState> fluid;
  return analyzeToWithExplicitValueDomain(F, target, initial, fluid, options);
}

SplitWrappedIntervalState lotus::plasma::analyzeToWithSplitWrappedIntervalDomain(
    const llvm::Function &F, const llvm::BasicBlock &target,
    const SplitWrappedIntervalState &initial,
    const IFluid<SplitWrappedIntervalState> &fluid, PlasmaOptions options) {
  SplitWrappedIntervalDomain domain(options.blockTransferPolicy.has_value()
                                        ? &*options.blockTransferPolicy
                                        : nullptr,
                                    options.aliasAnalysis,
                                    options.regionOracle);
  return analyzeTo<SplitWrappedIntervalState>(F, target, initial, domain, fluid,
                                              options);
}

SplitWrappedIntervalState lotus::plasma::analyzeToWithSplitWrappedIntervalDomain(
    const llvm::Function &F, const llvm::BasicBlock &target,
    const SplitWrappedIntervalState &initial, PlasmaOptions options) {
  NeverFluid<SplitWrappedIntervalState> fluid;
  return analyzeToWithSplitWrappedIntervalDomain(F, target, initial, fluid,
                                                 options);
}

KnownBitsState lotus::plasma::analyzeToWithKnownBitsDomain(
    const llvm::Function &F, const llvm::BasicBlock &target,
    const KnownBitsState &initial, const IFluid<KnownBitsState> &fluid,
    PlasmaOptions options) {
  KnownBitsDomain domain(options.blockTransferPolicy.has_value()
                             ? &*options.blockTransferPolicy
                             : nullptr,
                         options.aliasAnalysis, options.regionOracle);
  return analyzeTo<KnownBitsState>(F, target, initial, domain, fluid, options);
}

KnownBitsState lotus::plasma::analyzeToWithKnownBitsDomain(
    const llvm::Function &F, const llvm::BasicBlock &target,
    const KnownBitsState &initial, PlasmaOptions options) {
  NeverFluid<KnownBitsState> fluid;
  return analyzeToWithKnownBitsDomain(F, target, initial, fluid, options);
}

ReducedSplitWrappedKnownBitsState
lotus::plasma::analyzeToWithReducedSplitWrappedKnownBitsDomain(
    const llvm::Function &F, const llvm::BasicBlock &target,
    const ReducedSplitWrappedKnownBitsState &initial,
    const IFluid<ReducedSplitWrappedKnownBitsState> &fluid,
    PlasmaOptions options) {
  ReducedSplitWrappedKnownBitsDomain domain(
      options.blockTransferPolicy.has_value() ? &*options.blockTransferPolicy
                                              : nullptr,
      options.aliasAnalysis, options.regionOracle);
  return analyzeTo<ReducedSplitWrappedKnownBitsState>(F, target, initial,
                                                      domain, fluid, options);
}

ReducedSplitWrappedKnownBitsState
lotus::plasma::analyzeToWithReducedSplitWrappedKnownBitsDomain(
    const llvm::Function &F, const llvm::BasicBlock &target,
    const ReducedSplitWrappedKnownBitsState &initial, PlasmaOptions options) {
  NeverFluid<ReducedSplitWrappedKnownBitsState> fluid;
  return analyzeToWithReducedSplitWrappedKnownBitsDomain(F, target, initial,
                                                         fluid, options);
}

PackedOctagonState lotus::plasma::analyzeToWithPackedOctagonDomain(
    const llvm::Function &F, const llvm::BasicBlock &target,
    const PackedOctagonState &initial, const IFluid<PackedOctagonState> &fluid,
    PlasmaOptions options) {
  PackedOctagonDomain domain(options.blockTransferPolicy.has_value()
                                 ? &*options.blockTransferPolicy
                                 : nullptr,
                             options.aliasAnalysis, options.regionOracle);
  domain.setMaxPackSize(options.maxPackSize);
  return analyzeTo<PackedOctagonState>(F, target, initial, domain, fluid,
                                       options);
}

PackedOctagonState lotus::plasma::analyzeToWithPackedOctagonDomain(
    const llvm::Function &F, const llvm::BasicBlock &target,
    const PackedOctagonState &initial, PlasmaOptions options) {
  NeverFluid<PackedOctagonState> fluid;
  return analyzeToWithPackedOctagonDomain(F, target, initial, fluid, options);
}

ZoneState lotus::plasma::analyzeToWithZoneDomain(
    const llvm::Function &F, const llvm::BasicBlock &target,
    const ZoneState &initial, const IFluid<ZoneState> &fluid,
    PlasmaOptions options) {
  ZoneDomain domain(options.blockTransferPolicy.has_value()
                        ? &*options.blockTransferPolicy
                        : nullptr,
                    options.aliasAnalysis, options.regionOracle);
  domain.setMaxRelationalVars(options.maxRelationalVars);
  return analyzeTo<ZoneState>(F, target, initial, domain, fluid, options);
}

ZoneState lotus::plasma::analyzeToWithZoneDomain(const llvm::Function &F,
                                               const llvm::BasicBlock &target,
                                               const ZoneState &initial,
                                               PlasmaOptions options) {
  NeverFluid<ZoneState> fluid;
  return analyzeToWithZoneDomain(F, target, initial, fluid, options);
}

PackedZoneState lotus::plasma::analyzeToWithPackedZoneDomain(
    const llvm::Function &F, const llvm::BasicBlock &target,
    const PackedZoneState &initial, const IFluid<PackedZoneState> &fluid,
    PlasmaOptions options) {
  PackedZoneDomain domain(options.blockTransferPolicy.has_value()
                              ? &*options.blockTransferPolicy
                              : nullptr,
                          options.aliasAnalysis, options.regionOracle);
  domain.setMaxPackSize(options.maxPackSize);
  return analyzeTo<PackedZoneState>(F, target, initial, domain, fluid, options);
}

PackedZoneState lotus::plasma::analyzeToWithPackedZoneDomain(
    const llvm::Function &F, const llvm::BasicBlock &target,
    const PackedZoneState &initial, PlasmaOptions options) {
  NeverFluid<PackedZoneState> fluid;
  return analyzeToWithPackedZoneDomain(F, target, initial, fluid, options);
}

SignState lotus::plasma::analyzeToWithSignDomain(const llvm::Function &F,
                                               const llvm::BasicBlock &target,
                                               const SignState &initial,
                                               const IFluid<SignState> &fluid,
                                               PlasmaOptions options) {
  SignDomain domain(options.blockTransferPolicy.has_value()
                        ? &*options.blockTransferPolicy
                        : nullptr,
                    options.aliasAnalysis, options.regionOracle);
  return analyzeTo<SignState>(F, target, initial, domain, fluid, options);
}

SignState lotus::plasma::analyzeToWithSignDomain(const llvm::Function &F,
                                               const llvm::BasicBlock &target,
                                               const SignState &initial,
                                               PlasmaOptions options) {
  NeverFluid<SignState> fluid;
  return analyzeToWithSignDomain(F, target, initial, fluid, options);
}

PartitionedIntervalState lotus::plasma::analyzeToWithPartitionedIntervalDomain(
    const llvm::Function &F, const llvm::BasicBlock &target,
    const PartitionedIntervalState &initial,
    const IFluid<PartitionedIntervalState> &fluid, PlasmaOptions options) {
  IntervalDomain base(options.blockTransferPolicy.has_value()
                          ? &*options.blockTransferPolicy
                          : nullptr,
                      options.aliasAnalysis, options.regionOracle);
  PartitionedIntervalDomain domain(base, options.maxPartitions, true,
                                   options.maxPartitionKeyVars);
  return analyzeTo<PartitionedIntervalState>(F, target, initial, domain, fluid,
                                             options);
}

PartitionedIntervalState lotus::plasma::analyzeToWithPartitionedIntervalDomain(
    const llvm::Function &F, const llvm::BasicBlock &target,
    const PartitionedIntervalState &initial, PlasmaOptions options) {
  NeverFluid<PartitionedIntervalState> fluid;
  return analyzeToWithPartitionedIntervalDomain(F, target, initial, fluid,
                                                options);
}

PartitionedSplitWrappedState
lotus::plasma::analyzeToWithPartitionedSplitWrappedDomain(
    const llvm::Function &F, const llvm::BasicBlock &target,
    const PartitionedSplitWrappedState &initial,
    const IFluid<PartitionedSplitWrappedState> &fluid, PlasmaOptions options) {
  SplitWrappedIntervalDomain base(options.blockTransferPolicy.has_value()
                                      ? &*options.blockTransferPolicy
                                      : nullptr,
                                  options.aliasAnalysis, options.regionOracle);
  PartitionedSplitWrappedDomain domain(base, options.maxPartitions, true,
                                       options.maxPartitionKeyVars);
  return analyzeTo<PartitionedSplitWrappedState>(F, target, initial, domain,
                                                 fluid, options);
}

PartitionedSplitWrappedState
lotus::plasma::analyzeToWithPartitionedSplitWrappedDomain(
    const llvm::Function &F, const llvm::BasicBlock &target,
    const PartitionedSplitWrappedState &initial, PlasmaOptions options) {
  NeverFluid<PartitionedSplitWrappedState> fluid;
  return analyzeToWithPartitionedSplitWrappedDomain(F, target, initial, fluid,
                                                    options);
}

MemoryPackedOctagonState lotus::plasma::analyzeToWithMemoryPackedOctagonDomain(
    const llvm::Function &F, const llvm::BasicBlock &target,
    const MemoryPackedOctagonState &initial,
    const IFluid<MemoryPackedOctagonState> &fluid, PlasmaOptions options) {
  const BlockTransferPolicy *policy = options.blockTransferPolicy.has_value()
                                          ? &*options.blockTransferPolicy
                                          : nullptr;
  PackedOctagonDomain base(policy, options.aliasAnalysis, options.regionOracle);
  base.setMaxPackSize(options.maxPackSize);
  MemoryPackedOctagonDomain domain(std::move(base), options.regionOracle,
                                   options.aliasAnalysis);
  domain.setBlockTransferPolicy(policy);
  return analyzeTo<MemoryPackedOctagonState>(F, target, initial, domain, fluid,
                                             options);
}

MemoryPackedOctagonState lotus::plasma::analyzeToWithMemoryPackedOctagonDomain(
    const llvm::Function &F, const llvm::BasicBlock &target,
    const MemoryPackedOctagonState &initial, PlasmaOptions options) {
  NeverFluid<MemoryPackedOctagonState> fluid;
  return analyzeToWithMemoryPackedOctagonDomain(F, target, initial, fluid,
                                                options);
}

MemoryPackedZoneState lotus::plasma::analyzeToWithMemoryPackedZoneDomain(
    const llvm::Function &F, const llvm::BasicBlock &target,
    const MemoryPackedZoneState &initial,
    const IFluid<MemoryPackedZoneState> &fluid, PlasmaOptions options) {
  const BlockTransferPolicy *policy = options.blockTransferPolicy.has_value()
                                          ? &*options.blockTransferPolicy
                                          : nullptr;
  PackedZoneDomain base(policy, options.aliasAnalysis, options.regionOracle);
  base.setMaxPackSize(options.maxPackSize);
  MemoryPackedZoneDomain domain(std::move(base), options.regionOracle,
                                options.aliasAnalysis);
  domain.setBlockTransferPolicy(policy);
  return analyzeTo<MemoryPackedZoneState>(F, target, initial, domain, fluid,
                                          options);
}

MemoryPackedZoneState lotus::plasma::analyzeToWithMemoryPackedZoneDomain(
    const llvm::Function &F, const llvm::BasicBlock &target,
    const MemoryPackedZoneState &initial, PlasmaOptions options) {
  NeverFluid<MemoryPackedZoneState> fluid;
  return analyzeToWithMemoryPackedZoneDomain(F, target, initial, fluid,
                                             options);
}

UninitializedState lotus::plasma::analyzeToWithUninitializedDomain(
    const llvm::Function &F, const llvm::BasicBlock &target,
    const UninitializedState &initial, const IFluid<UninitializedState> &fluid,
    PlasmaOptions options) {
  UninitializedDomain domain(options.blockTransferPolicy.has_value()
                                 ? &*options.blockTransferPolicy
                                 : nullptr,
                             options.aliasAnalysis, options.regionOracle);
  return analyzeTo<UninitializedState>(F, target, initial, domain, fluid,
                                       options);
}

UninitializedState lotus::plasma::analyzeToWithUninitializedDomain(
    const llvm::Function &F, const llvm::BasicBlock &target,
    const UninitializedState &initial, PlasmaOptions options) {
  NeverFluid<UninitializedState> fluid;
  return analyzeToWithUninitializedDomain(F, target, initial, fluid, options);
}

LifetimeState lotus::plasma::analyzeToWithLifetimeDomain(
    const llvm::Function &F, const llvm::BasicBlock &target,
    const LifetimeState &initial, const IFluid<LifetimeState> &fluid,
    PlasmaOptions options) {
  LifetimeDomain domain(options.blockTransferPolicy.has_value()
                            ? &*options.blockTransferPolicy
                            : nullptr,
                        options.aliasAnalysis, options.regionOracle);
  return analyzeTo<LifetimeState>(F, target, initial, domain, fluid, options);
}

LifetimeState lotus::plasma::analyzeToWithLifetimeDomain(
    const llvm::Function &F, const llvm::BasicBlock &target,
    const LifetimeState &initial, PlasmaOptions options) {
  NeverFluid<LifetimeState> fluid;
  return analyzeToWithLifetimeDomain(F, target, initial, fluid, options);
}

template <typename StateT>
static StateT runToReturnWithDomainInstance(
    const llvm::Function &F, const StateT &initial,
    const AbstractDomain<Transition, StateT> &domain,
    const IFluid<StateT> &fluid, PlasmaOptions options) {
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
    return wto.interpretForReturn(F, initial);
  }
  DagInterpreter<Transition, StateT> ipr(stats, domain, fluid);
  FixpointLoopSummarizer<Transition, StateT> loopSum(stats, domain, fluid, ipr,
                                                     nullptr, loopOpts);
  ipr.setLoopSummarizer(loopSum);
  ProcedureResources res(stats, F, std::vector<llvm::BasicBlock *>{});
  return ipr.interpretForSingleMarker(
      res.getRegexDag(), res.getDagOverlayPathToReturn(), initial);
}

template <typename DomainT>
static typename DomainT::State runToReturnWithDomain(
    const llvm::Function &F, const typename DomainT::State &initial,
    const IFluid<typename DomainT::State> &fluid, PlasmaOptions options) {
  DomainT domain(options.blockTransferPolicy.has_value()
                     ? &*options.blockTransferPolicy
                     : nullptr,
                 options.aliasAnalysis, options.regionOracle);
  if constexpr (std::is_same_v<DomainT, OctagonDomain> ||
                std::is_same_v<DomainT, ZoneDomain>) {
    domain.setMaxRelationalVars(options.maxRelationalVars);
  } else if constexpr (std::is_same_v<DomainT, PackedOctagonDomain> ||
                       std::is_same_v<DomainT, PackedZoneDomain>) {
    domain.setMaxPackSize(options.maxPackSize);
  }
  return runToReturnWithDomainInstance<typename DomainT::State>(
      F, initial, domain, fluid, options);
}

IntervalState lotus::plasma::analyzeToReturnWithIntervalDomain(
    const llvm::Function &F, const IntervalState &initial,
    const IFluid<IntervalState> &fluid, PlasmaOptions options) {
  return runToReturnWithDomain<IntervalDomain>(F, initial, fluid, options);
}

IntervalState
lotus::plasma::analyzeToReturnWithIntervalDomain(const llvm::Function &F,
                                               const IntervalState &initial,
                                               PlasmaOptions options) {
  NeverFluid<IntervalState> fluid;
  return runToReturnWithDomain<IntervalDomain>(F, initial, fluid, options);
}

OctagonState lotus::plasma::analyzeToReturnWithOctagonDomain(
    const llvm::Function &F, const OctagonState &initial,
    const IFluid<OctagonState> &fluid, PlasmaOptions options) {
  return runToReturnWithDomain<OctagonDomain>(F, initial, fluid, options);
}

OctagonState lotus::plasma::analyzeToReturnWithOctagonDomain(
    const llvm::Function &F, const OctagonState &initial, PlasmaOptions options) {
  NeverFluid<OctagonState> fluid;
  return runToReturnWithDomain<OctagonDomain>(F, initial, fluid, options);
}

SplitWrappedIntervalState
lotus::plasma::analyzeToReturnWithSplitWrappedIntervalDomain(
    const llvm::Function &F, const SplitWrappedIntervalState &initial,
    const IFluid<SplitWrappedIntervalState> &fluid, PlasmaOptions options) {
  return runToReturnWithDomain<SplitWrappedIntervalDomain>(F, initial, fluid,
                                                           options);
}

SplitWrappedIntervalState
lotus::plasma::analyzeToReturnWithSplitWrappedIntervalDomain(
    const llvm::Function &F, const SplitWrappedIntervalState &initial,
    PlasmaOptions options) {
  NeverFluid<SplitWrappedIntervalState> fluid;
  return runToReturnWithDomain<SplitWrappedIntervalDomain>(F, initial, fluid,
                                                           options);
}

KnownBitsState lotus::plasma::analyzeToReturnWithKnownBitsDomain(
    const llvm::Function &F, const KnownBitsState &initial,
    const IFluid<KnownBitsState> &fluid, PlasmaOptions options) {
  return runToReturnWithDomain<KnownBitsDomain>(F, initial, fluid, options);
}

KnownBitsState lotus::plasma::analyzeToReturnWithKnownBitsDomain(
    const llvm::Function &F, const KnownBitsState &initial,
    PlasmaOptions options) {
  NeverFluid<KnownBitsState> fluid;
  return runToReturnWithDomain<KnownBitsDomain>(F, initial, fluid, options);
}

ReducedSplitWrappedKnownBitsState
lotus::plasma::analyzeToReturnWithReducedSplitWrappedKnownBitsDomain(
    const llvm::Function &F, const ReducedSplitWrappedKnownBitsState &initial,
    const IFluid<ReducedSplitWrappedKnownBitsState> &fluid,
    PlasmaOptions options) {
  return runToReturnWithDomain<ReducedSplitWrappedKnownBitsDomain>(
      F, initial, fluid, options);
}

ReducedSplitWrappedKnownBitsState
lotus::plasma::analyzeToReturnWithReducedSplitWrappedKnownBitsDomain(
    const llvm::Function &F, const ReducedSplitWrappedKnownBitsState &initial,
    PlasmaOptions options) {
  NeverFluid<ReducedSplitWrappedKnownBitsState> fluid;
  return runToReturnWithDomain<ReducedSplitWrappedKnownBitsDomain>(
      F, initial, fluid, options);
}

PackedOctagonState lotus::plasma::analyzeToReturnWithPackedOctagonDomain(
    const llvm::Function &F, const PackedOctagonState &initial,
    const IFluid<PackedOctagonState> &fluid, PlasmaOptions options) {
  return runToReturnWithDomain<PackedOctagonDomain>(F, initial, fluid, options);
}

PackedOctagonState lotus::plasma::analyzeToReturnWithPackedOctagonDomain(
    const llvm::Function &F, const PackedOctagonState &initial,
    PlasmaOptions options) {
  NeverFluid<PackedOctagonState> fluid;
  return runToReturnWithDomain<PackedOctagonDomain>(F, initial, fluid, options);
}

ZoneState lotus::plasma::analyzeToReturnWithZoneDomain(
    const llvm::Function &F, const ZoneState &initial,
    const IFluid<ZoneState> &fluid, PlasmaOptions options) {
  return runToReturnWithDomain<ZoneDomain>(F, initial, fluid, options);
}

ZoneState lotus::plasma::analyzeToReturnWithZoneDomain(const llvm::Function &F,
                                                     const ZoneState &initial,
                                                     PlasmaOptions options) {
  NeverFluid<ZoneState> fluid;
  return runToReturnWithDomain<ZoneDomain>(F, initial, fluid, options);
}

PackedZoneState lotus::plasma::analyzeToReturnWithPackedZoneDomain(
    const llvm::Function &F, const PackedZoneState &initial,
    const IFluid<PackedZoneState> &fluid, PlasmaOptions options) {
  return runToReturnWithDomain<PackedZoneDomain>(F, initial, fluid, options);
}

PackedZoneState lotus::plasma::analyzeToReturnWithPackedZoneDomain(
    const llvm::Function &F, const PackedZoneState &initial,
    PlasmaOptions options) {
  NeverFluid<PackedZoneState> fluid;
  return runToReturnWithDomain<PackedZoneDomain>(F, initial, fluid, options);
}

SignState lotus::plasma::analyzeToReturnWithSignDomain(
    const llvm::Function &F, const SignState &initial,
    const IFluid<SignState> &fluid, PlasmaOptions options) {
  return runToReturnWithDomain<SignDomain>(F, initial, fluid, options);
}

SignState lotus::plasma::analyzeToReturnWithSignDomain(const llvm::Function &F,
                                                     const SignState &initial,
                                                     PlasmaOptions options) {
  NeverFluid<SignState> fluid;
  return runToReturnWithDomain<SignDomain>(F, initial, fluid, options);
}

PartitionedIntervalState
lotus::plasma::analyzeToReturnWithPartitionedIntervalDomain(
    const llvm::Function &F, const PartitionedIntervalState &initial,
    const IFluid<PartitionedIntervalState> &fluid, PlasmaOptions options) {
  IntervalDomain base(options.blockTransferPolicy.has_value()
                          ? &*options.blockTransferPolicy
                          : nullptr,
                      options.aliasAnalysis, options.regionOracle);
  PartitionedIntervalDomain domain(base, options.maxPartitions, true,
                                   options.maxPartitionKeyVars);
  return runToReturnWithDomainInstance<PartitionedIntervalState>(
      F, initial, domain, fluid, options);
}

PartitionedIntervalState
lotus::plasma::analyzeToReturnWithPartitionedIntervalDomain(
    const llvm::Function &F, const PartitionedIntervalState &initial,
    PlasmaOptions options) {
  NeverFluid<PartitionedIntervalState> fluid;
  return analyzeToReturnWithPartitionedIntervalDomain(F, initial, fluid,
                                                      options);
}

PartitionedSplitWrappedState
lotus::plasma::analyzeToReturnWithPartitionedSplitWrappedDomain(
    const llvm::Function &F, const PartitionedSplitWrappedState &initial,
    const IFluid<PartitionedSplitWrappedState> &fluid, PlasmaOptions options) {
  SplitWrappedIntervalDomain base(options.blockTransferPolicy.has_value()
                                      ? &*options.blockTransferPolicy
                                      : nullptr,
                                  options.aliasAnalysis, options.regionOracle);
  PartitionedSplitWrappedDomain domain(base, options.maxPartitions, true,
                                       options.maxPartitionKeyVars);
  return runToReturnWithDomainInstance<PartitionedSplitWrappedState>(
      F, initial, domain, fluid, options);
}

PartitionedSplitWrappedState
lotus::plasma::analyzeToReturnWithPartitionedSplitWrappedDomain(
    const llvm::Function &F, const PartitionedSplitWrappedState &initial,
    PlasmaOptions options) {
  NeverFluid<PartitionedSplitWrappedState> fluid;
  return analyzeToReturnWithPartitionedSplitWrappedDomain(F, initial, fluid,
                                                          options);
}

MemoryPackedOctagonState
lotus::plasma::analyzeToReturnWithMemoryPackedOctagonDomain(
    const llvm::Function &F, const MemoryPackedOctagonState &initial,
    const IFluid<MemoryPackedOctagonState> &fluid, PlasmaOptions options) {
  const BlockTransferPolicy *policy = options.blockTransferPolicy.has_value()
                                          ? &*options.blockTransferPolicy
                                          : nullptr;
  PackedOctagonDomain base(policy, options.aliasAnalysis, options.regionOracle);
  base.setMaxPackSize(options.maxPackSize);
  MemoryPackedOctagonDomain domain(std::move(base), options.regionOracle,
                                   options.aliasAnalysis);
  domain.setBlockTransferPolicy(policy);
  return runToReturnWithDomainInstance<MemoryPackedOctagonState>(
      F, initial, domain, fluid, options);
}

MemoryPackedOctagonState
lotus::plasma::analyzeToReturnWithMemoryPackedOctagonDomain(
    const llvm::Function &F, const MemoryPackedOctagonState &initial,
    PlasmaOptions options) {
  NeverFluid<MemoryPackedOctagonState> fluid;
  return analyzeToReturnWithMemoryPackedOctagonDomain(F, initial, fluid,
                                                      options);
}

MemoryPackedZoneState
lotus::plasma::analyzeToReturnWithMemoryPackedZoneDomain(
    const llvm::Function &F, const MemoryPackedZoneState &initial,
    const IFluid<MemoryPackedZoneState> &fluid, PlasmaOptions options) {
  const BlockTransferPolicy *policy = options.blockTransferPolicy.has_value()
                                          ? &*options.blockTransferPolicy
                                          : nullptr;
  PackedZoneDomain base(policy, options.aliasAnalysis, options.regionOracle);
  base.setMaxPackSize(options.maxPackSize);
  MemoryPackedZoneDomain domain(std::move(base), options.regionOracle,
                                options.aliasAnalysis);
  domain.setBlockTransferPolicy(policy);
  return runToReturnWithDomainInstance<MemoryPackedZoneState>(
      F, initial, domain, fluid, options);
}

MemoryPackedZoneState
lotus::plasma::analyzeToReturnWithMemoryPackedZoneDomain(
    const llvm::Function &F, const MemoryPackedZoneState &initial,
    PlasmaOptions options) {
  NeverFluid<MemoryPackedZoneState> fluid;
  return analyzeToReturnWithMemoryPackedZoneDomain(F, initial, fluid, options);
}

UninitializedState lotus::plasma::analyzeToReturnWithUninitializedDomain(
    const llvm::Function &F, const UninitializedState &initial,
    const IFluid<UninitializedState> &fluid, PlasmaOptions options) {
  return runToReturnWithDomain<UninitializedDomain>(F, initial, fluid, options);
}

UninitializedState lotus::plasma::analyzeToReturnWithUninitializedDomain(
    const llvm::Function &F, const UninitializedState &initial,
    PlasmaOptions options) {
  NeverFluid<UninitializedState> fluid;
  return runToReturnWithDomain<UninitializedDomain>(F, initial, fluid, options);
}

LifetimeState lotus::plasma::analyzeToReturnWithLifetimeDomain(
    const llvm::Function &F, const LifetimeState &initial,
    const IFluid<LifetimeState> &fluid, PlasmaOptions options) {
  return runToReturnWithDomain<LifetimeDomain>(F, initial, fluid, options);
}

LifetimeState lotus::plasma::analyzeToReturnWithLifetimeDomain(
    const llvm::Function &F, const LifetimeState &initial,
    PlasmaOptions options) {
  NeverFluid<LifetimeState> fluid;
  return runToReturnWithDomain<LifetimeDomain>(F, initial, fluid, options);
}
