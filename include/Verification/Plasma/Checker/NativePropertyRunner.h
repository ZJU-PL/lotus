//===-- Verification/Plasma/Checker/NativePropertyRunner.h ------------------===//
//
// Internal interfaces and template glue for Plasma's native property checker.
// Type-erases block checking so checkBlockNativeErased and
// resolveStaticTargetInterval are compiled once in PropertyChecker.cpp while
// domain-specific fixpoint instantiations are split across parallel TUs.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Verification/Plasma/Graphs/CallGraph.h"
#include "Verification/Plasma/Domain/Core/CompoundDomain.h"
#include "Verification/Plasma/Domain/Primitives/IntervalValue.h"
#include "Verification/Plasma/Domain/Primitives/PointerAbstractValue.h"
#include "Verification/Plasma/Domain/Symbolic/NonZeroDomain.h"
#include "Verification/Plasma/Engine/DagInterpreter.h"
#include "Verification/Plasma/Engine/EnterCallRegistrar.h"
#include "Verification/Plasma/Engine/Fluid.h"
#include "Verification/Plasma/Engine/IcfgInterpreter.h"
#include "Verification/Plasma/Engine/LoiStorage.h"
#include "Verification/Plasma/Engine/Summarizers/FixpointLoopSummarizer.h"
#include "Verification/Plasma/Engine/Summarizers/ICallSummarizer.h"
#include "Verification/Plasma/Engine/WtoInterpreter.h"
#include "Verification/Plasma/Graphs/ProcedureResources.h"
#include "Verification/Plasma/Memory/HeapRegionOracle.h"
#include "Verification/Plasma/PropertyChecker.h"
#include "Verification/Plasma/Support/PlasmaStats.h"
#include "Verification/Plasma/Support/Transition.h"

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/Instruction.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Value.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace lotus {
class AliasAnalysisWrapper;

namespace plasma {

// Forward declarations of leaf domains/states (matching exact class/struct tags)
class IntervalState;
class IntervalDomain;
class OctagonState;
class OctagonDomain;
class PackedOctagonState;
class PackedOctagonDomain;
class ZoneState;
class ZoneDomain;
class PackedZoneState;
class PackedZoneDomain;
class WrappedIntervalState;
class WrappedIntervalDomain;
class SplitWrappedIntervalState;
class SplitWrappedIntervalDomain;
class KnownBitsState;
class KnownBitsDomain;
struct ReducedSplitWrappedKnownBitsState;
class ReducedSplitWrappedKnownBitsDomain;
class CongruenceState;
class CongruenceDomain;
class GaugeState;
class GaugeDomain;
class EqState;
class EqDomain;
struct ExplicitValueState;
class ExplicitValueDomain;
class SignState;
class SignDomain;
class UninitializedState;
class UninitializedDomain;
class LifetimeState;
class LifetimeDomain;

namespace detail {

inline bool wantsProp(llvm::ArrayRef<PropertyKind> props, PropertyKind k) {
  return std::find(props.begin(), props.end(), k) != props.end();
}

bool isPredicateAssertName(llvm::StringRef name);
bool isErrorTrapCall(const llvm::CallBase &CB);
bool isAliasAnalysisEnabled(llvm::StringRef spec);

struct ReachableFunctions {
  std::vector<const llvm::Function *> all;
  std::vector<const llvm::Function *> indirectEntries;
};

ReachableFunctions gatherReachableDefinedFunctions(
    const llvm::Module &M, llvm::ArrayRef<const llvm::Function *> entries,
    const symabs_ai::HeapRegionOracle *oracle = nullptr);

std::vector<CallGraph::LOI>
gatherCheckLoisForFunctions(llvm::ArrayRef<const llvm::Function *> funcs,
                            llvm::ArrayRef<PropertyKind> properties);

void seedNonZeroEntryGlobals(
    NonZeroState &st,
    const std::vector<symabs_ai::HeapRegionOracle::EntryGlobalSlotInit> &inits);

//===----------------------------------------------------------------------===//
// Type-Erased Block State Stepper Interface
//===----------------------------------------------------------------------===//

class INativeBlockStateStepper {
public:
  virtual ~INativeBlockStateStepper() = default;

  virtual bool isBottom() const = 0;
  virtual Interval queryInterval(const llvm::Value *v) const = 0;
  virtual PointerAbstractValue
  queryPointer(const llvm::Value *v,
               const symabs_ai::HeapRegionOracle *oracle) const = 0;
  virtual Interval
  queryPtrRemainingBytes(const llvm::Value *v,
                         const symabs_ai::HeapRegionOracle *oracle) const = 0;
  virtual NonZeroFact queryZeroFact(const llvm::Value *v) const = 0;
  virtual NonZeroFact queryNonZeroDomainFact(const llvm::Value *v) const = 0;
  virtual bool isDefinitelyNonZeroInt(const llvm::Value *v,
                                      unsigned bw) const = 0;
  virtual bool isDefinitelyZeroInt(const llvm::Value *v) const = 0;
  virtual void assumeCondition(const llvm::Value *cond, bool truthy) = 0;
  virtual void stepInstruction(const Transition &stepT) = 0;
  virtual void stepDirectCall(llvm::BasicBlock *bb, const llvm::CallBase &CB,
                              llvm::Function *definedCallee,
                              const Transition &stepT,
                              bool markReturnNonNull) = 0;
  virtual bool tryRefuteBackward(const llvm::Function &F,
                                 llvm::BasicBlock *bb,
                                 const llvm::Instruction &I,
                                 PropertyKind kind) const = 0;
};

//===----------------------------------------------------------------------===//
// Non-Template Native Check Context (Compiled Once in PropertyChecker.cpp)
//===----------------------------------------------------------------------===//

struct NativeCheckContextImpl;
class ReferenceBounds;

struct NativeCheckContext {
  bool empty = true;
  std::vector<CallGraph::LOI> lois;
  std::vector<CallGraph::LOI> interpretLois;
  std::unordered_set<const llvm::BasicBlock *> analyzedBlockSet;
  std::vector<const llvm::Function *> icfgEntries;
  std::vector<const llvm::Function *> targetFunctions;
  bool enableBackwardRefinement = false;
  unsigned backwardRefinementDepth = 4;
  bool enableContextDiagnosis = false;
  unsigned contextDiagnosisDepth = 2;
  unsigned contextDiagnosisMaxContexts = 8;
  unsigned contextDiagnosisMaxBlocks = 64;
  PlasmaEngineKind engine = PlasmaEngineKind::Regex;
  LoopFixpointOptions loopOpts;
  CallSummarizerOptions callOpts;
  std::unique_ptr<NativeCheckContextImpl> impl;

  NativeCheckContext();
  ~NativeCheckContext();
  NativeCheckContext(NativeCheckContext &&) noexcept;
  NativeCheckContext &operator=(NativeCheckContext &&) noexcept;

  bool isMustReachable(const llvm::BasicBlock *bb) const;
  ReferenceBounds &referenceBounds() const;
  const symabs_ai::MemorySafetyState *
  memoryStateFor(const llvm::Function *F, const llvm::BasicBlock *bb) const;
  const LifetimeDomain *lifetimeDomain() const;
  ICallSummarizer<LifetimeState> *lifetimeCallSummarizer() const;
  LifetimeState lifetimeEntryStateFor(const llvm::BasicBlock *bb) const;
  const UninitializedDomain *uninitDomain() const;
  ICallSummarizer<UninitializedState> *uninitCallSummarizer() const;
  UninitializedState uninitEntryStateFor(const llvm::BasicBlock *bb) const;
};

NativeCheckContext prepareNativeCheckContext(
    const llvm::Module &M,
    llvm::ArrayRef<const llvm::Function *> entryFunctions,
    const llvm::Function *filterFunction,
    llvm::ArrayRef<PropertyKind> properties, bool interprocedural,
    const symabs_ai::HeapRegionOracle *oracle,
    const PlasmaPropertyOptions *propOpts);

void checkBlockNativeErased(const llvm::Module &M, const llvm::Function &F,
                            llvm::BasicBlock *bb,
                            INativeBlockStateStepper &stepper,
                            llvm::ArrayRef<PropertyKind> properties,
                            bool interprocedural, PropertyCheckReport &report,
                            const NativeCheckContext &ctx,
                            const symabs_ai::HeapRegionOracle *oracle);

//===----------------------------------------------------------------------===//
// Native Query Traits & CombinedQuery
//===----------------------------------------------------------------------===//

template <typename BaseDomainT> struct NativeQueryTraits;

template <> struct NativeQueryTraits<IntervalDomain> {
  using State = IntervalState;
  static Interval queryInterval(const State &s, const llvm::Value *v);
  static PointerAbstractValue
  queryPointer(const State &s, const llvm::Value *v,
               const symabs_ai::HeapRegionOracle *oracle);
  static Interval
  queryPtrRemainingBytes(const State &s, const llvm::Value *v,
                         const symabs_ai::HeapRegionOracle *oracle);
};

template <> struct NativeQueryTraits<OctagonDomain> {
  using State = OctagonState;
  static Interval queryInterval(const State &s, const llvm::Value *v);
  static PointerAbstractValue
  queryPointer(const State &s, const llvm::Value *v,
               const symabs_ai::HeapRegionOracle *oracle);
  static Interval
  queryPtrRemainingBytes(const State &s, const llvm::Value *v,
                         const symabs_ai::HeapRegionOracle *oracle);
};

template <> struct NativeQueryTraits<PackedOctagonDomain> {
  using State = PackedOctagonState;
  static Interval queryInterval(const State &s, const llvm::Value *v);
  static PointerAbstractValue
  queryPointer(const State &s, const llvm::Value *v,
               const symabs_ai::HeapRegionOracle *oracle);
  static Interval
  queryPtrRemainingBytes(const State &s, const llvm::Value *v,
                         const symabs_ai::HeapRegionOracle *oracle);
  static NonZeroFact queryZeroFact(const State &s, const llvm::Value *v);
};

template <> struct NativeQueryTraits<ZoneDomain> {
  using State = ZoneState;
  static Interval queryInterval(const State &s, const llvm::Value *v);
  static PointerAbstractValue
  queryPointer(const State &s, const llvm::Value *v,
               const symabs_ai::HeapRegionOracle *oracle);
  static Interval
  queryPtrRemainingBytes(const State &s, const llvm::Value *v,
                         const symabs_ai::HeapRegionOracle *oracle);
};

template <> struct NativeQueryTraits<PackedZoneDomain> {
  using State = PackedZoneState;
  static Interval queryInterval(const State &s, const llvm::Value *v);
  static PointerAbstractValue
  queryPointer(const State &s, const llvm::Value *v,
               const symabs_ai::HeapRegionOracle *oracle);
  static Interval
  queryPtrRemainingBytes(const State &s, const llvm::Value *v,
                         const symabs_ai::HeapRegionOracle *oracle);
  static NonZeroFact queryZeroFact(const State &s, const llvm::Value *v);
};

template <> struct NativeQueryTraits<WrappedIntervalDomain> {
  using State = WrappedIntervalState;
  static Interval queryInterval(const State &s, const llvm::Value *v);
  static PointerAbstractValue
  queryPointer(const State &s, const llvm::Value *v,
               const symabs_ai::HeapRegionOracle *oracle);
  static Interval
  queryPtrRemainingBytes(const State &s, const llvm::Value *v,
                         const symabs_ai::HeapRegionOracle *oracle);
};

template <> struct NativeQueryTraits<CongruenceDomain> {
  using State = CongruenceState;
  static Interval queryInterval(const State &s, const llvm::Value *v);
  static PointerAbstractValue
  queryPointer(const State &s, const llvm::Value *v,
               const symabs_ai::HeapRegionOracle *oracle);
  static Interval
  queryPtrRemainingBytes(const State &s, const llvm::Value *v,
                         const symabs_ai::HeapRegionOracle *oracle);
};

template <> struct NativeQueryTraits<GaugeDomain> {
  using State = GaugeState;
  static Interval queryInterval(const State &s, const llvm::Value *v);
  static PointerAbstractValue
  queryPointer(const State &s, const llvm::Value *v,
               const symabs_ai::HeapRegionOracle *oracle);
  static Interval
  queryPtrRemainingBytes(const State &s, const llvm::Value *v,
                         const symabs_ai::HeapRegionOracle *oracle);
};

template <> struct NativeQueryTraits<EqDomain> {
  using State = EqState;
  static Interval queryInterval(const State &s, const llvm::Value *v);
  static PointerAbstractValue
  queryPointer(const State &s, const llvm::Value *v,
               const symabs_ai::HeapRegionOracle *oracle);
  static Interval
  queryPtrRemainingBytes(const State &s, const llvm::Value *v,
                         const symabs_ai::HeapRegionOracle *oracle);
};

template <> struct NativeQueryTraits<ExplicitValueDomain> {
  using State = ExplicitValueState;
  static Interval queryInterval(const State &s, const llvm::Value *v);
  static PointerAbstractValue
  queryPointer(const State &s, const llvm::Value *v,
               const symabs_ai::HeapRegionOracle *oracle);
  static Interval
  queryPtrRemainingBytes(const State &s, const llvm::Value *v,
                         const symabs_ai::HeapRegionOracle *oracle);
};

template <> struct NativeQueryTraits<SplitWrappedIntervalDomain> {
  using State = SplitWrappedIntervalState;
  static Interval queryInterval(const State &s, const llvm::Value *v);
  static PointerAbstractValue
  queryPointer(const State &s, const llvm::Value *v,
               const symabs_ai::HeapRegionOracle *oracle);
  static Interval
  queryPtrRemainingBytes(const State &s, const llvm::Value *v,
                         const symabs_ai::HeapRegionOracle *oracle);
  static NonZeroFact queryZeroFact(const State &s, const llvm::Value *v);
};

template <> struct NativeQueryTraits<KnownBitsDomain> {
  using State = KnownBitsState;
  static Interval queryInterval(const State &s, const llvm::Value *v);
  static PointerAbstractValue
  queryPointer(const State &s, const llvm::Value *v,
               const symabs_ai::HeapRegionOracle *oracle);
  static Interval
  queryPtrRemainingBytes(const State &s, const llvm::Value *v,
                         const symabs_ai::HeapRegionOracle *oracle);
  static NonZeroFact queryZeroFact(const State &s, const llvm::Value *v);
};

template <> struct NativeQueryTraits<ReducedSplitWrappedKnownBitsDomain> {
  using State = ReducedSplitWrappedKnownBitsState;
  static Interval queryInterval(const State &s, const llvm::Value *v);
  static PointerAbstractValue
  queryPointer(const State &s, const llvm::Value *v,
               const symabs_ai::HeapRegionOracle *oracle);
  static Interval
  queryPtrRemainingBytes(const State &s, const llvm::Value *v,
                         const symabs_ai::HeapRegionOracle *oracle);
  static NonZeroFact queryZeroFact(const State &s, const llvm::Value *v);
};

template <> struct NativeQueryTraits<SignDomain> {
  using State = SignState;
  static Interval queryInterval(const State &s, const llvm::Value *v);
  static PointerAbstractValue
  queryPointer(const State &s, const llvm::Value *v,
               const symabs_ai::HeapRegionOracle *oracle);
  static Interval
  queryPtrRemainingBytes(const State &s, const llvm::Value *v,
                         const symabs_ai::HeapRegionOracle *oracle);
  static NonZeroFact queryZeroFact(const State &s, const llvm::Value *v);
};

template <> struct NativeQueryTraits<UninitializedDomain> {
  using State = UninitializedState;
  static Interval queryInterval(const State &s, const llvm::Value *v);
  static PointerAbstractValue
  queryPointer(const State &s, const llvm::Value *v,
               const symabs_ai::HeapRegionOracle *oracle);
  static Interval
  queryPtrRemainingBytes(const State &s, const llvm::Value *v,
                         const symabs_ai::HeapRegionOracle *oracle);
};

template <> struct NativeQueryTraits<LifetimeDomain> {
  using State = LifetimeState;
  static Interval queryInterval(const State &s, const llvm::Value *v);
  static PointerAbstractValue
  queryPointer(const State &s, const llvm::Value *v,
               const symabs_ai::HeapRegionOracle *oracle);
  static Interval
  queryPtrRemainingBytes(const State &s, const llvm::Value *v,
                         const symabs_ai::HeapRegionOracle *oracle);
};

template <typename TraitsT, typename = void>
struct HasNativeQueryZeroFact : std::false_type {};

template <typename TraitsT>
struct HasNativeQueryZeroFact<
    TraitsT, std::void_t<decltype(TraitsT::queryZeroFact(
                 std::declval<const typename TraitsT::State &>(),
                 std::declval<const llvm::Value *>()))>> : std::true_type {};

template <typename BaseDomainT>
NonZeroFact queryNativeZeroFact(const typename BaseDomainT::State &state,
                                const llvm::Value *v) {
  using Traits = NativeQueryTraits<BaseDomainT>;
  if constexpr (HasNativeQueryZeroFact<Traits>::value) {
    return Traits::queryZeroFact(state, v);
  } else {
    (void)state;
    (void)v;
    return NonZeroFact::Top;
  }
}

template <typename BaseDomainT> struct CombinedQuery {
  using BaseState = typename BaseDomainT::State;
  using ProductState = std::pair<BaseState, NonZeroState>;

  static Interval queryInterval(const ProductState &state,
                                const llvm::Value *v) {
    Interval iv = NativeQueryTraits<BaseDomainT>::queryInterval(state.first, v);
    if (iv.isBottom() || state.second.isBottom())
      return Interval::bottom();
    const NonZeroFact nzf = NonZeroDomain::queryFact(state.second, v);
    if (nzf == NonZeroFact::Zero)
      iv = iv.intersect(Interval::point(0));
    return iv;
  }

  static PointerAbstractValue
  queryPointer(const ProductState &state, const llvm::Value *v,
               const symabs_ai::HeapRegionOracle *oracle) {
    if (state.second.isBottom())
      return PointerAbstractValue::bottom();
    PointerAbstractValue pv =
        NativeQueryTraits<BaseDomainT>::queryPointer(state.first, v, oracle);
    if (pv.isBottom())
      return PointerAbstractValue::bottom();
    const NonZeroFact nzf = NonZeroDomain::queryFact(state.second, v);
    if (nzf == NonZeroFact::Zero) {
      if (pv.isDefinitelyNonNull())
        return PointerAbstractValue::bottom();
      return PointerAbstractValue::nullPtr();
    }
    if (nzf == NonZeroFact::NonZero) {
      if (pv.isDefinitelyNull())
        return PointerAbstractValue::bottom();
      pv.mayBeNull = false;
    }
    return pv;
  }

  static Interval
  queryPtrRemainingBytes(const ProductState &state, const llvm::Value *v,
                         const symabs_ai::HeapRegionOracle *oracle) {
    if (state.second.isBottom())
      return Interval::bottom();
    return NativeQueryTraits<BaseDomainT>::queryPtrRemainingBytes(state.first,
                                                                  v, oracle);
  }

  static NonZeroFact queryZeroFact(const ProductState &state,
                                   const llvm::Value *v) {
    const NonZeroFact nzf = NonZeroDomain::queryFact(state.second, v);
    if (nzf != NonZeroFact::Top)
      return nzf;
    const NonZeroFact baseNzf =
        queryNativeZeroFact<BaseDomainT>(state.first, v);
    if (baseNzf != NonZeroFact::Top)
      return baseNzf;
    const Interval iv =
        NativeQueryTraits<BaseDomainT>::queryInterval(state.first, v);
    if (iv.isBottom())
      return NonZeroFact::Top;
    if (iv.isPoint() && iv.lo && *iv.lo == 0)
      return NonZeroFact::Zero;
    if (!iv.containsZero() && (iv.lo || iv.hi))
      return NonZeroFact::NonZero;
    if (v && v->getType()->isPointerTy()) {
      const PointerAbstractValue pv =
          NativeQueryTraits<BaseDomainT>::queryPointer(state.first, v, nullptr);
      if (pv.isDefinitelyNull())
        return NonZeroFact::Zero;
      if (pv.isDefinitelyNonNull())
        return NonZeroFact::NonZero;
    }
    return NonZeroFact::Top;
  }

  static bool isDefinitelyNonZeroInt(const ProductState &state,
                                     const llvm::Value *v, unsigned bw) {
    if (NonZeroDomain::queryFact(state.second, v) == NonZeroFact::NonZero)
      return true;
    if (queryNativeZeroFact<BaseDomainT>(state.first, v) ==
        NonZeroFact::NonZero)
      return true;
    const Interval iv = queryInterval(state, v);
    if (iv.isBottom() || iv.containsZero())
      return false;
    if (!iv.lo && !iv.hi)
      return false;
    if (bw == 0 || bw >= 64)
      return true;
    const __int128 minS = -(static_cast<__int128>(1) << (bw - 1));
    const __int128 maxU = (static_cast<__int128>(1) << bw) - 1;
    if (iv.lo && *iv.lo >= 1 && (!iv.hi || *iv.hi <= maxU))
      return true;
    if (iv.hi && *iv.hi <= -1 && (!iv.lo || *iv.lo >= minS))
      return true;
    return false;
  }

  static bool isDefinitelyZeroInt(const ProductState &state,
                                  const llvm::Value *v) {
    if (NonZeroDomain::queryFact(state.second, v) == NonZeroFact::Zero)
      return true;
    if (queryNativeZeroFact<BaseDomainT>(state.first, v) == NonZeroFact::Zero)
      return true;
    const Interval iv = queryInterval(state, v);
    return !iv.isBottom() && iv.isPoint() && iv.lo && *iv.lo == 0;
  }
};

//===----------------------------------------------------------------------===//
// Entry Global Seeding & Domain Init Hooks
//===----------------------------------------------------------------------===//

template <typename BaseDomainT> struct DomainInitGlobals {
  static void seed(typename BaseDomainT::State &, const llvm::Module &,
                   const symabs_ai::HeapRegionOracle *) {}
};

template <typename BaseStateT> struct NativeEntryGlobalSeeder;

template <typename S1, typename S2>
struct NativeEntryGlobalSeeder<std::pair<S1, S2>> {
  static void
  seed(std::pair<S1, S2> &st,
       const std::vector<symabs_ai::HeapRegionOracle::EntryGlobalSlotInit>
           &inits,
       const symabs_ai::HeapRegionOracle *oracle) {
    NativeEntryGlobalSeeder<S1>::seed(st.first, inits, oracle);
    NativeEntryGlobalSeeder<S2>::seed(st.second, inits, oracle);
  }
};

#define LOTUS_PLASMA_DECLARE_ENTRY_GLOBAL_SEEDER(StateType)                      \
  template <> struct NativeEntryGlobalSeeder<StateType> {                      \
    static void seed(                                                          \
        StateType &st,                                                         \
        const std::vector<symabs_ai::HeapRegionOracle::EntryGlobalSlotInit>    \
            &inits,                                                            \
        const symabs_ai::HeapRegionOracle *oracle);                            \
  };

LOTUS_PLASMA_DECLARE_ENTRY_GLOBAL_SEEDER(IntervalState)
LOTUS_PLASMA_DECLARE_ENTRY_GLOBAL_SEEDER(OctagonState)
LOTUS_PLASMA_DECLARE_ENTRY_GLOBAL_SEEDER(PackedOctagonState)
LOTUS_PLASMA_DECLARE_ENTRY_GLOBAL_SEEDER(ZoneState)
LOTUS_PLASMA_DECLARE_ENTRY_GLOBAL_SEEDER(PackedZoneState)
LOTUS_PLASMA_DECLARE_ENTRY_GLOBAL_SEEDER(WrappedIntervalState)
LOTUS_PLASMA_DECLARE_ENTRY_GLOBAL_SEEDER(SplitWrappedIntervalState)
LOTUS_PLASMA_DECLARE_ENTRY_GLOBAL_SEEDER(KnownBitsState)
LOTUS_PLASMA_DECLARE_ENTRY_GLOBAL_SEEDER(ReducedSplitWrappedKnownBitsState)
LOTUS_PLASMA_DECLARE_ENTRY_GLOBAL_SEEDER(CongruenceState)
LOTUS_PLASMA_DECLARE_ENTRY_GLOBAL_SEEDER(GaugeState)
LOTUS_PLASMA_DECLARE_ENTRY_GLOBAL_SEEDER(EqState)
LOTUS_PLASMA_DECLARE_ENTRY_GLOBAL_SEEDER(ExplicitValueState)
LOTUS_PLASMA_DECLARE_ENTRY_GLOBAL_SEEDER(SignState)
LOTUS_PLASMA_DECLARE_ENTRY_GLOBAL_SEEDER(UninitializedState)
LOTUS_PLASMA_DECLARE_ENTRY_GLOBAL_SEEDER(LifetimeState)

#undef LOTUS_PLASMA_DECLARE_ENTRY_GLOBAL_SEEDER

//===----------------------------------------------------------------------===//
// assumeCondition SFINAE Helper
//===----------------------------------------------------------------------===//

template <typename D, typename = void>
struct HasAssumeConditionMethod : std::false_type {};
template <typename D>
struct HasAssumeConditionMethod<
    D, std::void_t<decltype(std::declval<const D &>().assumeCondition(
           std::declval<const typename D::State &>(),
           std::declval<const llvm::Value *>(), std::declval<bool>()))>>
    : std::true_type {};

template <typename DomainT>
typename DomainT::State
assumeConditionIfSupported(const DomainT &dom, const typename DomainT::State &s,
                           const llvm::Value *cond, bool truthy) {
  if constexpr (HasAssumeConditionMethod<DomainT>::value) {
    return dom.assumeCondition(s, cond, truthy);
  } else {
    (void)dom;
    (void)cond;
    (void)truthy;
    return s;
  }
}

//===----------------------------------------------------------------------===//
// Backward Warning Refutation Interface
//===----------------------------------------------------------------------===//

template <typename DomainT> struct BackwardWarningRefuter {
  static bool
  tryRefute(const llvm::Function &, llvm::BasicBlock *,
            const llvm::Instruction &, PropertyKind, const DomainT &,
            const typename DomainT::State &, const typename DomainT::State &,
            llvm::function_ref<bool(const llvm::BasicBlock *,
                                    typename DomainT::State &)>,
            unsigned) {
    return false;
  }
};

#define LOTUS_PLASMA_DECLARE_BACKWARD_REFUTER(DomainType, StateType)             \
  template <> struct BackwardWarningRefuter<DomainType> {                      \
    static bool tryRefute(                                                     \
        const llvm::Function &F, llvm::BasicBlock *checkBB,                    \
        const llvm::Instruction &checkInst, PropertyKind kind,                 \
        const DomainType &dom, const StateType &blockEntry,                    \
        const StateType &preCheckState,                                        \
        llvm::function_ref<bool(const llvm::BasicBlock *, StateType &)>        \
            lookupPredEntry,                                                   \
        unsigned maxDepth);                                                    \
  };

LOTUS_PLASMA_DECLARE_BACKWARD_REFUTER(IntervalDomain, IntervalState)
LOTUS_PLASMA_DECLARE_BACKWARD_REFUTER(WrappedIntervalDomain, WrappedIntervalState)
LOTUS_PLASMA_DECLARE_BACKWARD_REFUTER(SplitWrappedIntervalDomain,
                                    SplitWrappedIntervalState)
LOTUS_PLASMA_DECLARE_BACKWARD_REFUTER(KnownBitsDomain, KnownBitsState)
LOTUS_PLASMA_DECLARE_BACKWARD_REFUTER(CongruenceDomain, CongruenceState)
LOTUS_PLASMA_DECLARE_BACKWARD_REFUTER(ReducedSplitWrappedKnownBitsDomain,
                                    ReducedSplitWrappedKnownBitsState)
LOTUS_PLASMA_DECLARE_BACKWARD_REFUTER(OctagonDomain, OctagonState)
LOTUS_PLASMA_DECLARE_BACKWARD_REFUTER(ZoneDomain, ZoneState)

#undef LOTUS_PLASMA_DECLARE_BACKWARD_REFUTER

//===----------------------------------------------------------------------===//
// Template Stepper Adapter & Native Runner
//===----------------------------------------------------------------------===//

template <typename BaseDomainT>
class NativeBlockStateStepper final : public INativeBlockStateStepper {
public:
  using BaseState = typename BaseDomainT::State;
  using ProductState = std::pair<BaseState, NonZeroState>;

  NativeBlockStateStepper(
      const BaseDomainT &baseDom, const NonZeroDomain &nzDom,
      const ProductState &entryState, ICallSummarizer<ProductState> *callSum,
      const std::unordered_map<const llvm::BasicBlock *, ProductState>
          *allEntryStates,
      const std::unordered_set<const llvm::BasicBlock *> *analyzedBlocks,
      bool enableBackwardRefinement, unsigned backwardRefinementDepth)
      : baseDom_(baseDom), nzDom_(nzDom), compoundDomain_(baseDom, nzDom),
        entryState_(entryState), cur_(entryState), callSum_(callSum),
        allEntryStates_(allEntryStates), analyzedBlocks_(analyzedBlocks),
        enableBackwardRefinement_(enableBackwardRefinement),
        backwardRefinementDepth_(backwardRefinementDepth) {}

  bool isBottom() const override { return compoundDomain_.isBottom(cur_); }

  Interval queryInterval(const llvm::Value *v) const override {
    return CombinedQuery<BaseDomainT>::queryInterval(cur_, v);
  }

  PointerAbstractValue
  queryPointer(const llvm::Value *v,
               const symabs_ai::HeapRegionOracle *oracle) const override {
    return CombinedQuery<BaseDomainT>::queryPointer(cur_, v, oracle);
  }

  Interval
  queryPtrRemainingBytes(const llvm::Value *v,
                         const symabs_ai::HeapRegionOracle *oracle) const
      override {
    return CombinedQuery<BaseDomainT>::queryPtrRemainingBytes(cur_, v, oracle);
  }

  NonZeroFact queryZeroFact(const llvm::Value *v) const override {
    return CombinedQuery<BaseDomainT>::queryZeroFact(cur_, v);
  }

  NonZeroFact queryNonZeroDomainFact(const llvm::Value *v) const override {
    return NonZeroDomain::queryFact(cur_.second, v);
  }

  bool isDefinitelyNonZeroInt(const llvm::Value *v,
                              unsigned bw) const override {
    return CombinedQuery<BaseDomainT>::isDefinitelyNonZeroInt(cur_, v, bw);
  }

  bool isDefinitelyZeroInt(const llvm::Value *v) const override {
    return CombinedQuery<BaseDomainT>::isDefinitelyZeroInt(cur_, v);
  }

  void assumeCondition(const llvm::Value *cond, bool truthy) override {
    cur_.first = assumeConditionIfSupported(baseDom_, cur_.first, cond, truthy);
    cur_.second = nzDom_.assumeCondition(cur_.second, cond, truthy);
  }

  void stepInstruction(const Transition &stepT) override {
    cur_ = compoundDomain_.post(stepT, cur_);
  }

  void stepDirectCall(llvm::BasicBlock *bb, const llvm::CallBase &CB,
                      llvm::Function *definedCallee, const Transition &stepT,
                      bool markReturnNonNull) override {
    if (definedCallee && callSum_) {
      const Transition callT = Transition::makeReturnSummary(
          0, bb, bb, 0, 1, definedCallee, &CB);
      const ProductState stateAfterCall =
          compoundDomain_.postCall(callT, cur_);
      const ProductState summary = callSum_->summarizeCall(
          callT, definedCallee->getName().str(), stateAfterCall);
      cur_ = compoundDomain_.postReturn(callT, cur_, summary);
    } else {
      cur_ = compoundDomain_.post(stepT, cur_);
    }
    if (!compoundDomain_.isBottom(cur_) && markReturnNonNull) {
      cur_.second.set(&CB, NonZeroFact::NonZero);
    }
  }

  bool tryRefuteBackward(const llvm::Function &F, llvm::BasicBlock *bb,
                         const llvm::Instruction &I,
                         PropertyKind kind) const override {
    if (!enableBackwardRefinement_)
      return false;
    auto lookupBaseEntry = [this](const llvm::BasicBlock *predBB,
                                  BaseState &out) -> bool {
      if (!predBB || !allEntryStates_)
        return false;
      auto it = allEntryStates_->find(predBB);
      if (it != allEntryStates_->end()) {
        out = it->second.first;
        return true;
      }
      if (analyzedBlocks_ && analyzedBlocks_->count(predBB) != 0) {
        out = baseDom_.bottom();
        return true;
      }
      return false;
    };
    return BackwardWarningRefuter<BaseDomainT>::tryRefute(
        F, bb, I, kind, baseDom_, entryState_.first, cur_.first,
        lookupBaseEntry, backwardRefinementDepth_);
  }

private:
  const BaseDomainT &baseDom_;
  const NonZeroDomain &nzDom_;
  CompoundDomain<Transition, BaseState, NonZeroState> compoundDomain_;
  const ProductState &entryState_;
  ProductState cur_;
  ICallSummarizer<ProductState> *callSum_;
  const std::unordered_map<const llvm::BasicBlock *, ProductState>
      *allEntryStates_;
  const std::unordered_set<const llvm::BasicBlock *> *analyzedBlocks_;
  bool enableBackwardRefinement_;
  unsigned backwardRefinementDepth_;
};

} // namespace detail
} // namespace plasma
} // namespace lotus

#include "Verification/Plasma/Checker/ContextDiagnosis.h"

namespace lotus {
namespace plasma {
namespace detail {

template <typename BaseDomainT>
PropertyCheckReport runNativePropertyChecks(
    const llvm::Module &M,
    llvm::ArrayRef<const llvm::Function *> entryFunctions,
    const llvm::Function *filterFunction, const BaseDomainT &baseDom,
    llvm::ArrayRef<PropertyKind> properties, bool interprocedural,
    const symabs_ai::HeapRegionOracle *oracle = nullptr,
    const PlasmaPropertyOptions *propOpts = nullptr) {
  using BaseState = typename BaseDomainT::State;
  using ProductState = std::pair<BaseState, NonZeroState>;

  PropertyCheckReport report;
  report.properties.assign(properties.begin(), properties.end());
  if (properties.empty() || entryFunctions.empty())
    return report;

  NativeCheckContext ctx = prepareNativeCheckContext(
      M, entryFunctions, filterFunction, properties, interprocedural, oracle,
      propOpts);
  if (ctx.empty)
    return report;

  NonZeroDomain nzDom(nullptr, oracle ? oracle->getAliasAnalysis() : nullptr,
                      oracle);
  CompoundDomain<Transition, BaseState, NonZeroState> compoundDomain(baseDom,
                                                                      nzDom);
  NeverFluid<ProductState> fluid;
  PlasmaStats stats;

  ProductState entryInit = compoundDomain.top();
  DomainInitGlobals<BaseDomainT>::seed(entryInit.first, M, oracle);
  if (oracle && entryFunctions.size() == 1 &&
      entryFunctions.front() != nullptr) {
    auto inits =
        oracle->collectEntryGlobalInitializers(*entryFunctions.front());
    if (!inits.empty()) {
      NativeEntryGlobalSeeder<BaseState>::seed(entryInit.first, inits, oracle);
      seedNonZeroEntryGlobals(entryInit.second, inits);
    }
  }

  auto emitChecked =
      [&](ICallSummarizer<ProductState> *callSum,
          const MapBasedStorage<const llvm::BasicBlock *, ProductState>
              &stMap) {
        for (const auto &loi : ctx.lois) {
          auto it = stMap.getMap().find(loi.second);
          const ProductState st = (it != stMap.getMap().end())
                                      ? it->second
                                      : compoundDomain.bottom();
          NativeBlockStateStepper<BaseDomainT> stepper(
              baseDom, nzDom, st, callSum, &stMap.getMap(),
              &ctx.analyzedBlockSet, ctx.enableBackwardRefinement,
              ctx.backwardRefinementDepth);
          checkBlockNativeErased(M, *loi.first,
                                 const_cast<llvm::BasicBlock *>(loi.second),
                                 stepper, properties, interprocedural, report,
                                 ctx, oracle);
        }
        if (interprocedural && ctx.enableContextDiagnosis) {
          diagnoseWarningContexts(M, baseDom, nzDom, compoundDomain, ctx,
                                  properties, oracle, callSum, stMap, report);
        }
      };

  if (!interprocedural) {
    const llvm::Function &F = *entryFunctions.front();
    std::vector<llvm::BasicBlock *> loiBlocks;
    loiBlocks.reserve(ctx.interpretLois.size());
    for (const auto &loi : ctx.interpretLois)
      loiBlocks.push_back(const_cast<llvm::BasicBlock *>(loi.second));

    MapBasedStorage<const llvm::BasicBlock *, ProductState> storage;
    NoOpEnterCallRegistrar<ProductState> noop;
    if (ctx.engine == PlasmaEngineKind::Wto) {
      WtoInterpreter<ProductState> wtoIpr(stats, compoundDomain, fluid,
                                          ctx.loopOpts);
      std::unordered_set<const llvm::BasicBlock *> loiSet(loiBlocks.begin(),
                                                          loiBlocks.end());
      std::unordered_set<const llvm::Function *> emptyEnters;
      wtoIpr.interpretProcedure(F, entryInit, loiSet, emptyEnters, storage, noop,
                                nullptr);
    } else {
      ProcedureResources res(stats, F, loiBlocks);
      DagInterpreter<Transition, ProductState> ipr(stats, compoundDomain,
                                                   fluid);
      FixpointLoopSummarizer<Transition, ProductState> loopSum(
          stats, compoundDomain, fluid, ipr, nullptr, ctx.loopOpts);
      ipr.setLoopSummarizer(loopSum);

      ipr.interpretWithCalls(res.getRegexDag(), res.getDagOverlayPathToLois(),
                             entryInit, storage, noop);
    }
    storage.addDefaultsAndGetMap(loiBlocks, compoundDomain.bottom());
    emitChecked(/*callSum=*/nullptr, storage);
    return report;
  }

  MapBasedStorage<const llvm::BasicBlock *, ProductState> storage;
  if (ctx.engine == PlasmaEngineKind::Wto) {
    WtoIcfgInterpreter<ProductState> icfg(
        M, ctx.icfgEntries, ctx.interpretLois, stats, compoundDomain, fluid,
        entryInit, oracle, ctx.loopOpts, ctx.callOpts);
    if (entryFunctions.size() == 1)
      icfg.setProgramEntry(entryFunctions.front());
    icfg.interpret(
        storage,
        [&](WtoInterpreter<ProductState> &,
            ICallSummarizer<ProductState> *callSum,
            const MapBasedStorage<const llvm::BasicBlock *, ProductState>
                &stMap) { emitChecked(callSum, stMap); });
  } else {
    IcfgInterpreter<ProductState> icfg(M, ctx.icfgEntries, ctx.interpretLois,
                                       stats, compoundDomain, fluid, entryInit,
                                       oracle);
    if (entryFunctions.size() == 1)
      icfg.setProgramEntry(entryFunctions.front());
    icfg.setLoopFixpointOptions(ctx.loopOpts);
    icfg.setCallSummarizerOptions(ctx.callOpts);
    icfg.interpret(
        storage,
        [&](const ProcedureResourceCache &,
            DagInterpreter<Transition, ProductState> &,
            ICallSummarizer<ProductState> *callSum,
            const MapBasedStorage<const llvm::BasicBlock *, ProductState>
                &stMap) { emitChecked(callSum, stMap); });
  }
  return report;
}

//===----------------------------------------------------------------------===//
// Per-TU Domain Dispatch Entrypoints
//===----------------------------------------------------------------------===//

std::optional<PropertyCheckReport> dispatchBasicNativePropertyChecks(
    const llvm::Module &M,
    llvm::ArrayRef<const llvm::Function *> entryFunctions,
    const llvm::Function *filterFunction,
    llvm::ArrayRef<PropertyKind> properties, bool interprocedural,
    lotus::AliasAnalysisWrapper *aa, const symabs_ai::HeapRegionOracle *oracle,
    const PlasmaPropertyOptions &options, llvm::StringRef domSpec);

std::optional<PropertyCheckReport> dispatchRelationalNativePropertyChecks(
    const llvm::Module &M,
    llvm::ArrayRef<const llvm::Function *> entryFunctions,
    const llvm::Function *filterFunction,
    llvm::ArrayRef<PropertyKind> properties, bool interprocedural,
    lotus::AliasAnalysisWrapper *aa, const symabs_ai::HeapRegionOracle *oracle,
    const PlasmaPropertyOptions &options, llvm::StringRef domSpec);

PropertyCheckReport runOctagonNativePropertyChecks(
    const llvm::Module &M,
    llvm::ArrayRef<const llvm::Function *> entryFunctions,
    const llvm::Function *filterFunction,
    llvm::ArrayRef<PropertyKind> properties, bool interprocedural,
    lotus::AliasAnalysisWrapper *aa, const symabs_ai::HeapRegionOracle *oracle,
    const PlasmaPropertyOptions &options);

std::optional<PropertyCheckReport> dispatchProductNativePropertyChecks(
    const llvm::Module &M,
    llvm::ArrayRef<const llvm::Function *> entryFunctions,
    const llvm::Function *filterFunction,
    llvm::ArrayRef<PropertyKind> properties, bool interprocedural,
    lotus::AliasAnalysisWrapper *aa, const symabs_ai::HeapRegionOracle *oracle,
    const PlasmaPropertyOptions &options, llvm::StringRef domSpec);

PropertyCheckReport runSymAbsPropertyChecks(
    const llvm::Module &M,
    llvm::ArrayRef<const llvm::Function *> entryFunctions,
    const llvm::Function *filterFunction,
    llvm::ArrayRef<PropertyKind> properties,
    const PlasmaPropertyOptions &options);

} // namespace detail
} // namespace plasma
} // namespace lotus
