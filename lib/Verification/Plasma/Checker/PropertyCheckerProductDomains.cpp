//===-- Verification/Plasma/Checker/PropertyCheckerProductDomains.cpp -------===//
//
// Native property-checker instantiations for reduced products, term-numeric,
// and trace-partitioning domains.
//
//===----------------------------------------------------------------------===//

#include "Verification/Plasma/Checker/NativePropertyRunner.h"

#include "Verification/Plasma/Domain/Core/PartitioningDomain.h"
#include "Verification/Plasma/Domain/Core/ProductDomain.h"
#include "Verification/Plasma/Domain/Core/ReducedProductDomain.h"
#include "Verification/Plasma/Domain/Numeric/CongruenceDomain.h"
#include "Verification/Plasma/Domain/Numeric/GaugeDomain.h"
#include "Verification/Plasma/Domain/Numeric/IntervalDomain.h"
#include "Verification/Plasma/Domain/Numeric/KnownBitsDomain.h"
#include "Verification/Plasma/Domain/Numeric/OctagonDomain.h"
#include "Verification/Plasma/Domain/Numeric/PackedOctagonDomain.h"
#include "Verification/Plasma/Domain/Numeric/PackedZoneDomain.h"
#include "Verification/Plasma/Domain/Numeric/SplitWrappedIntervalDomain.h"
#include "Verification/Plasma/Domain/Numeric/WrappedIntervalDomain.h"
#include "Verification/Plasma/Domain/Numeric/ZoneDomain.h"
#include "Verification/Plasma/Domain/Symbolic/EqDomain.h"
#include "Verification/Plasma/Domain/Symbolic/ExplicitValueDomain.h"
#include "Verification/Plasma/Domain/Symbolic/SignDomain.h"
#include "Verification/Plasma/Domain/Symbolic/TermNumericDomain.h"

#include "llvm/IR/Constants.h"
#include "llvm/IR/Type.h"

#include <type_traits>
#include <utility>

namespace lotus {
namespace plasma {
namespace detail {

//===----------------------------------------------------------------------===//
// NativeQueryTraits definitions (Product, Term, Partitioning Domains)
//===----------------------------------------------------------------------===//

template <typename NumDomainT>
struct NativeQueryTraits<ReducedNumericCongruenceDomain<NumDomainT>> {
  using Dom = ReducedNumericCongruenceDomain<NumDomainT>;
  using State = typename Dom::State;
  static Interval queryInterval(const State &s, const llvm::Value *v) {
    if (s.first.isBottom() || s.second.isBottom())
      return Interval::bottom();
    Interval nIv = NativeQueryTraits<NumDomainT>::queryInterval(s.first, v);
    Congruence c = CongruenceDomain::queryCongruence(s.second, v);
    return c.refineInterval(nIv);
  }
  static PointerAbstractValue
  queryPointer(const State &s, const llvm::Value *v,
               const symabs_ai::HeapRegionOracle *oracle) {
    if (s.first.isBottom() || s.second.isBottom())
      return PointerAbstractValue::bottom();
    return NativeQueryTraits<NumDomainT>::queryPointer(s.first, v, oracle);
  }
  static Interval
  queryPtrRemainingBytes(const State &s, const llvm::Value *v,
                         const symabs_ai::HeapRegionOracle *oracle) {
    if (s.first.isBottom() || s.second.isBottom())
      return Interval::bottom();
    return NativeQueryTraits<NumDomainT>::queryPtrRemainingBytes(s.first, v,
                                                                 oracle);
  }
};

template <> struct NativeQueryTraits<ReducedSignExplicitValueDomain> {
  using State = ReducedSignExplicitValueState;
  static Interval queryInterval(const State &s, const llvm::Value *v) {
    if (s.isBottom())
      return Interval::bottom();
    if (const auto c = ExplicitValueDomain::queryConstant(s.explicitVal, v))
      return Interval::point(*c);
    return ReducedSignExplicitValueDomain::queryInterval(s, v);
  }
  static PointerAbstractValue
  queryPointer(const State &s, const llvm::Value *v,
               const symabs_ai::HeapRegionOracle *) {
    if (s.isBottom())
      return PointerAbstractValue::bottom();
    if (v && v->getType()->isPointerTy() &&
        v->getType()->getPointerAddressSpace() == 0) {
      const SignValue sv = ReducedSignExplicitValueDomain::querySign(s, v);
      if (sv.isBottom())
        return PointerAbstractValue::bottom();
      if (sv.isDefinitelyZero())
        return PointerAbstractValue::nullPtr();
      if (sv.isDefinitelyNonZero()) {
        PointerAbstractValue pv = PointerAbstractValue::top();
        pv.mayBeNull = false;
        return pv;
      }
      const Interval iv = queryInterval(s, v);
      if (iv.isPoint() && iv.lo && *iv.lo == 0)
        return PointerAbstractValue::nullPtr();
    }
    return PointerAbstractValue::top();
  }
  static Interval
  queryPtrRemainingBytes(const State &s, const llvm::Value *,
                         const symabs_ai::HeapRegionOracle *) {
    if (s.isBottom())
      return Interval::bottom();
    return Interval::top();
  }
  static NonZeroFact queryZeroFact(const State &s, const llvm::Value *v) {
    if (s.isBottom() || !v)
      return NonZeroFact::Top;
    const SignValue sv = ReducedSignExplicitValueDomain::querySign(s, v);
    if (sv.isBottom())
      return NonZeroFact::Top;
    if (sv.isDefinitelyZero())
      return NonZeroFact::Zero;
    if (sv.isDefinitelyNonZero())
      return NonZeroFact::NonZero;
    return NonZeroFact::Top;
  }
};

template <typename D1, typename D2, typename Policy>
struct NativeQueryTraits<ReducedDomainProduct<Transition, D1, D2, Policy>> {
  using Dom = ReducedDomainProduct<Transition, D1, D2, Policy>;
  using State = typename Dom::State;
  static Interval queryInterval(const State &s, const llvm::Value *v) {
    if (s.first.isBottom() || s.second.isBottom())
      return Interval::bottom();
    Interval iv1 = NativeQueryTraits<D1>::queryInterval(s.first, v);
    if (iv1.isBottom())
      return Interval::bottom();
    Interval iv2 = NativeQueryTraits<D2>::queryInterval(s.second, v);
    Interval iv = iv1.intersect(iv2);
    if constexpr (std::is_same_v<D2, CongruenceDomain>) {
      Congruence c = CongruenceDomain::queryCongruence(s.second, v);
      iv = c.refineInterval(iv);
    }
    return iv;
  }
  static PointerAbstractValue
  queryPointer(const State &s, const llvm::Value *v,
               const symabs_ai::HeapRegionOracle *oracle) {
    if (s.first.isBottom() || s.second.isBottom())
      return PointerAbstractValue::bottom();
    PointerAbstractValue p1 =
        NativeQueryTraits<D1>::queryPointer(s.first, v, oracle);
    if (p1.isBottom())
      return PointerAbstractValue::bottom();
    PointerAbstractValue p2 =
        NativeQueryTraits<D2>::queryPointer(s.second, v, oracle);
    return p1.narrow(p2);
  }
  static Interval
  queryPtrRemainingBytes(const State &s, const llvm::Value *v,
                         const symabs_ai::HeapRegionOracle *oracle) {
    if (s.first.isBottom() || s.second.isBottom())
      return Interval::bottom();
    Interval r1 =
        NativeQueryTraits<D1>::queryPtrRemainingBytes(s.first, v, oracle);
    if (r1.isBottom())
      return Interval::bottom();
    Interval r2 =
        NativeQueryTraits<D2>::queryPtrRemainingBytes(s.second, v, oracle);
    return r1.intersect(r2);
  }
  static NonZeroFact queryZeroFact(const State &s, const llvm::Value *v) {
    if (s.first.isBottom() || s.second.isBottom())
      return NonZeroFact::Top;
    const NonZeroFact n1 = queryNativeZeroFact<D1>(s.first, v);
    if (n1 != NonZeroFact::Top)
      return n1;
    return queryNativeZeroFact<D2>(s.second, v);
  }
};

template <typename NumDomainT>
struct NativeQueryTraits<TermNumericDomain<NumDomainT>> {
  using Dom = TermNumericDomain<NumDomainT>;
  using State = typename Dom::State;
  static Interval queryInterval(const State &s, const llvm::Value *v) {
    if (s.first.isBottom() || s.second.isBottom())
      return Interval::bottom();
    return Dom::queryInterval(s, v);
  }
  static PointerAbstractValue
  queryPointer(const State &s, const llvm::Value *v,
               const symabs_ai::HeapRegionOracle *oracle) {
    if (s.first.isBottom() || s.second.isBottom())
      return PointerAbstractValue::bottom();
    PointerAbstractValue p1 =
        NativeQueryTraits<EqDomain>::queryPointer(s.first, v, oracle);
    if (p1.isBottom())
      return PointerAbstractValue::bottom();
    PointerAbstractValue p2 =
        NativeQueryTraits<NumDomainT>::queryPointer(s.second, v, oracle);
    return p1.narrow(p2);
  }
  static Interval
  queryPtrRemainingBytes(const State &s, const llvm::Value *v,
                         const symabs_ai::HeapRegionOracle *oracle) {
    if (s.first.isBottom() || s.second.isBottom())
      return Interval::bottom();
    return NativeQueryTraits<NumDomainT>::queryPtrRemainingBytes(s.second, v,
                                                                 oracle);
  }
  static NonZeroFact queryZeroFact(const State &s, const llvm::Value *v) {
    if (s.first.isBottom() || s.second.isBottom() || !v)
      return NonZeroFact::Top;
    const NonZeroFact numNz = queryNativeZeroFact<NumDomainT>(s.second, v);
    if (numNz != NonZeroFact::Top)
      return numNz;
    const llvm::Value *rep = s.first.find(v);
    if (rep && rep != v && rep->getType() == v->getType()) {
      const NonZeroFact repNz = queryNativeZeroFact<NumDomainT>(s.second, rep);
      if (repNz != NonZeroFact::Top)
        return repNz;
    }
    if (auto *intTy = llvm::dyn_cast<llvm::IntegerType>(v->getType())) {
      if (intTy->getBitWidth() > 0 && intTy->getBitWidth() <= 64) {
        const llvm::ConstantInt *zero = llvm::ConstantInt::get(intTy, 0);
        if (s.first.areDefinitelyNotEqual(v, zero))
          return NonZeroFact::NonZero;
      }
    }
    return NonZeroFact::Top;
  }
};

template <typename BaseDomT>
struct NativeQueryTraits<PartitioningDomain<Transition, BaseDomT>> {
  using Dom = PartitioningDomain<Transition, BaseDomT>;
  using State = typename Dom::State;
  static Interval queryInterval(const State &s, const llvm::Value *v) {
    if (s.isBottom())
      return Interval::bottom();
    Interval acc = Interval::bottom();
    for (const auto &kv : s.partitions()) {
      acc = acc.join(NativeQueryTraits<BaseDomT>::queryInterval(kv.second, v));
      if (acc.isTop())
        return acc;
    }
    return acc;
  }
  static PointerAbstractValue
  queryPointer(const State &s, const llvm::Value *v,
               const symabs_ai::HeapRegionOracle *oracle) {
    if (s.isBottom())
      return PointerAbstractValue::bottom();
    PointerAbstractValue acc = PointerAbstractValue::bottom();
    for (const auto &kv : s.partitions()) {
      acc = acc.join(
          NativeQueryTraits<BaseDomT>::queryPointer(kv.second, v, oracle));
      if (acc.isTop())
        return acc;
    }
    return acc;
  }
  static Interval
  queryPtrRemainingBytes(const State &s, const llvm::Value *v,
                         const symabs_ai::HeapRegionOracle *oracle) {
    if (s.isBottom())
      return Interval::bottom();
    Interval acc = Interval::bottom();
    for (const auto &kv : s.partitions()) {
      acc = acc.join(NativeQueryTraits<BaseDomT>::queryPtrRemainingBytes(
          kv.second, v, oracle));
      if (acc.isTop())
        return acc;
    }
    return acc;
  }
  static NonZeroFact queryZeroFact(const State &s, const llvm::Value *v) {
    if (s.isBottom())
      return NonZeroFact::Top;
    bool first = true;
    NonZeroFact acc = NonZeroFact::Top;
    for (const auto &kv : s.partitions()) {
      const NonZeroFact partNz = queryNativeZeroFact<BaseDomT>(kv.second, v);
      if (partNz == NonZeroFact::Top)
        return NonZeroFact::Top;
      if (first) {
        acc = partNz;
        first = false;
      } else if (acc != partNz) {
        return NonZeroFact::Top;
      }
    }
    return first ? NonZeroFact::Top : acc;
  }
};

//===----------------------------------------------------------------------===//
// Entry Global Seeders (Product & Partitioning Domains)
//===----------------------------------------------------------------------===//

template <> struct NativeEntryGlobalSeeder<ReducedSignExplicitValueState> {
  static void
  seed(ReducedSignExplicitValueState &st,
       const std::vector<symabs_ai::HeapRegionOracle::EntryGlobalSlotInit>
           &inits,
       const symabs_ai::HeapRegionOracle *oracle) {
    NativeEntryGlobalSeeder<SignState>::seed(st.sign, inits, oracle);
    NativeEntryGlobalSeeder<ExplicitValueState>::seed(st.explicitVal, inits,
                                                      oracle);
  }
};

template <typename BaseState>
struct NativeEntryGlobalSeeder<PartitioningState<BaseState>> {
  static void
  seed(PartitioningState<BaseState> &st,
       const std::vector<symabs_ai::HeapRegionOracle::EntryGlobalSlotInit>
           &inits,
       const symabs_ai::HeapRegionOracle *oracle) {
    for (auto &kv : st.partitions())
      NativeEntryGlobalSeeder<BaseState>::seed(kv.second, inits, oracle);
  }
};

//===----------------------------------------------------------------------===//
// BackwardWarningRefuter Specializations (ReducedProduct & Partitioning)
//===----------------------------------------------------------------------===//

template <typename D1, typename D2, typename Policy>
struct BackwardWarningRefuter<ReducedDomainProduct<Transition, D1, D2, Policy>> {
  using Dom = ReducedDomainProduct<Transition, D1, D2, Policy>;
  using State = typename Dom::State;

  static bool tryRefute(
      const llvm::Function &F, llvm::BasicBlock *checkBB,
      const llvm::Instruction &checkInst, PropertyKind kind, const Dom &dom,
      const State &blockEntry, const State &preCheckState,
      llvm::function_ref<bool(const llvm::BasicBlock *, State &)>
          lookupPredEntry,
      unsigned maxDepth) {
    auto lookup1 = [&](const llvm::BasicBlock *b,
                       typename D1::State &out) -> bool {
      State st = dom.bottom();
      if (!lookupPredEntry(b, st))
        return false;
      out = std::move(st.first);
      return true;
    };
    if (BackwardWarningRefuter<D1>::tryRefute(
            F, checkBB, checkInst, kind, dom.firstDomain(), blockEntry.first,
            preCheckState.first, lookup1, maxDepth)) {
      return true;
    }
    auto lookup2 = [&](const llvm::BasicBlock *b,
                       typename D2::State &out) -> bool {
      State st = dom.bottom();
      if (!lookupPredEntry(b, st))
        return false;
      out = std::move(st.second);
      return true;
    };
    return BackwardWarningRefuter<D2>::tryRefute(
        F, checkBB, checkInst, kind, dom.secondDomain(), blockEntry.second,
        preCheckState.second, lookup2, maxDepth);
  }
};

template <typename BaseDomT>
struct BackwardWarningRefuter<PartitioningDomain<Transition, BaseDomT>> {
  using Dom = PartitioningDomain<Transition, BaseDomT>;
  using BaseState = typename BaseDomT::State;
  using State = PartitioningState<BaseState>;

  static bool tryRefute(
      const llvm::Function &F, llvm::BasicBlock *checkBB,
      const llvm::Instruction &checkInst, PropertyKind kind, const Dom &dom,
      const State &blockEntry, const State &preCheckState,
      llvm::function_ref<bool(const llvm::BasicBlock *, State &)>
          lookupPredEntry,
      unsigned maxDepth) {
    if (dom.isBottom(preCheckState) || dom.isBottom(blockEntry))
      return true;
    const BaseState collapsedEntry = dom.collapse(blockEntry);
    auto lookupCollapsed = [&](const llvm::BasicBlock *b,
                               BaseState &out) -> bool {
      State st = dom.bottom();
      if (!lookupPredEntry(b, st))
        return false;
      out = dom.collapse(st);
      return true;
    };
    for (const auto &kv : preCheckState.partitions()) {
      if (dom.baseDomain().isBottom(kv.second))
        continue;
      BaseState partEntry = dom.baseDomain().bottom();
      for (const auto &ek : blockEntry.partitions()) {
        if (!dom.baseDomain().isBottom(ek.second) &&
            kv.first.isCompatibleWith(ek.first)) {
          partEntry = dom.baseDomain().join(partEntry, ek.second);
        }
      }
      if (dom.baseDomain().isBottom(partEntry))
        partEntry = collapsedEntry;
      if (!BackwardWarningRefuter<BaseDomT>::tryRefute(
              F, checkBB, checkInst, kind, dom.baseDomain(), partEntry,
              kv.second, lookupCollapsed, maxDepth)) {
        return false;
      }
    }
    return true;
  }
};

//===----------------------------------------------------------------------===//
// Product Domain Dispatcher
//===----------------------------------------------------------------------===//

std::optional<PropertyCheckReport> dispatchProductNativePropertyChecks(
    const llvm::Module &M,
    llvm::ArrayRef<const llvm::Function *> entryFunctions,
    const llvm::Function *filterFunction,
    llvm::ArrayRef<PropertyKind> properties, bool interprocedural,
    lotus::AliasAnalysisWrapper *aa, const symabs_ai::HeapRegionOracle *oracle,
    const PlasmaPropertyOptions &options, llvm::StringRef domSpec) {
  if (domSpec.equals_insensitive("GaugeCongruence")) {
    GaugeDomain iDom(nullptr, aa, oracle);
    CongruenceDomain cDom(nullptr, aa, oracle);
    ReducedNumericCongruenceDomain<GaugeDomain> dom(iDom, cDom);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("GaugeSplitWrapped")) {
    GaugeDomain gDom(nullptr, aa, oracle);
    SplitWrappedIntervalDomain swDom(nullptr, aa, oracle);
    GaugeSplitWrappedDomain dom(gDom, swDom);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("IntervalCongruence")) {
    IntervalDomain iDom(nullptr, aa, oracle);
    CongruenceDomain cDom(nullptr, aa, oracle);
    ReducedNumericCongruenceDomain<IntervalDomain> dom(iDom, cDom);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("WrappedCongruence")) {
    WrappedIntervalDomain wDom(nullptr, aa, oracle);
    CongruenceDomain cDom(nullptr, aa, oracle);
    ReducedNumericCongruenceDomain<WrappedIntervalDomain> dom(wDom, cDom);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("SplitWrappedCongruence")) {
    SplitWrappedIntervalDomain swDom(nullptr, aa, oracle);
    CongruenceDomain cDom(nullptr, aa, oracle);
    SplitWrappedCongruenceDomain dom(swDom, cDom);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("OctagonCongruence")) {
    OctagonDomain oDom(nullptr, aa, oracle);
    oDom.setMaxRelationalVars(options.maxRelationalVars);
    CongruenceDomain cDom(nullptr, aa, oracle);
    ReducedNumericCongruenceDomain<OctagonDomain> dom(oDom, cDom);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("OctagonSplitWrapped")) {
    OctagonDomain oDom(nullptr, aa, oracle);
    oDom.setMaxRelationalVars(options.maxRelationalVars);
    SplitWrappedIntervalDomain swDom(nullptr, aa, oracle);
    OctagonSplitWrappedDomain dom(oDom, swDom);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("PackedOctagonSplitWrapped")) {
    PackedOctagonDomain poDom(nullptr, aa, oracle);
    poDom.setMaxPackSize(options.maxPackSize);
    SplitWrappedIntervalDomain swDom(nullptr, aa, oracle);
    PackedOctagonSplitWrappedDomain dom(poDom, swDom);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("OctagonSplitWrappedKnownBits")) {
    OctagonDomain oDom(nullptr, aa, oracle);
    oDom.setMaxRelationalVars(options.maxRelationalVars);
    ReducedSplitWrappedKnownBitsDomain swkbDom(nullptr, aa, oracle);
    OctagonSplitWrappedKnownBitsDomain dom(oDom, swkbDom);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("PackedOctagonSplitWrappedKnownBits")) {
    PackedOctagonDomain poDom(nullptr, aa, oracle);
    poDom.setMaxPackSize(options.maxPackSize);
    ReducedSplitWrappedKnownBitsDomain swkbDom(nullptr, aa, oracle);
    PackedOctagonSplitWrappedKnownBitsDomain dom(poDom, swkbDom);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("ZoneCongruence")) {
    ZoneDomain zDom(nullptr, aa, oracle);
    zDom.setMaxRelationalVars(options.maxRelationalVars);
    CongruenceDomain cDom(nullptr, aa, oracle);
    ReducedNumericCongruenceDomain<ZoneDomain> dom(zDom, cDom);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("ZoneSplitWrapped")) {
    ZoneDomain zDom(nullptr, aa, oracle);
    zDom.setMaxRelationalVars(options.maxRelationalVars);
    SplitWrappedIntervalDomain swDom(nullptr, aa, oracle);
    ZoneSplitWrappedDomain dom(zDom, swDom);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("PackedZoneSplitWrapped")) {
    PackedZoneDomain pzDom(nullptr, aa, oracle);
    pzDom.setMaxPackSize(options.maxPackSize);
    SplitWrappedIntervalDomain swDom(nullptr, aa, oracle);
    PackedZoneSplitWrappedDomain dom(pzDom, swDom);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("ZoneSplitWrappedKnownBits")) {
    ZoneDomain zDom(nullptr, aa, oracle);
    zDom.setMaxRelationalVars(options.maxRelationalVars);
    ReducedSplitWrappedKnownBitsDomain swkbDom(nullptr, aa, oracle);
    ZoneSplitWrappedKnownBitsDomain dom(zDom, swkbDom);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("PackedZoneSplitWrappedKnownBits")) {
    PackedZoneDomain pzDom(nullptr, aa, oracle);
    pzDom.setMaxPackSize(options.maxPackSize);
    ReducedSplitWrappedKnownBitsDomain swkbDom(nullptr, aa, oracle);
    PackedZoneSplitWrappedKnownBitsDomain dom(pzDom, swkbDom);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("SignExplicitValue")) {
    ReducedSignExplicitValueDomain dom(nullptr, aa, oracle);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("TermSplitWrapped")) {
    EqDomain eqDom(nullptr, aa, oracle);
    SplitWrappedIntervalDomain swDom(nullptr, aa, oracle);
    TermNumericDomain<SplitWrappedIntervalDomain> dom(eqDom, swDom);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("PartitionedInterval")) {
    IntervalDomain iDom(nullptr, aa, oracle);
    PartitioningDomain<Transition, IntervalDomain> dom(
        iDom, options.maxPartitions, true, options.maxPartitionKeyVars);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("PartitionedSplitWrapped")) {
    SplitWrappedIntervalDomain swDom(nullptr, aa, oracle);
    PartitioningDomain<Transition, SplitWrappedIntervalDomain> dom(
        swDom, options.maxPartitions, true, options.maxPartitionKeyVars);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  return std::nullopt;
}

} // namespace detail
} // namespace plasma
} // namespace lotus
