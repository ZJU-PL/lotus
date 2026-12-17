//===-- Verification/Plasma/Checker/PropertyCheckerBasicDomains.cpp ---------===//
//
// Native property-checker instantiations for basic numeric & symbolic domains.
//
//===----------------------------------------------------------------------===//

#include "Verification/Plasma/Checker/BackwardWarningRefiner.h"
#include "Verification/Plasma/Checker/NativePropertyRunner.h"
#include "Verification/Plasma/Memory/SingletonScalars.h"

#include "Verification/Plasma/Domain/Numeric/CongruenceDomain.h"
#include "Verification/Plasma/Domain/Numeric/IntervalDomain.h"
#include "Verification/Plasma/Domain/Numeric/KnownBitsDomain.h"
#include "Verification/Plasma/Domain/Numeric/SplitWrappedIntervalDomain.h"
#include "Verification/Plasma/Domain/Numeric/WrappedIntervalDomain.h"
#include "Verification/Plasma/Domain/Symbolic/EqDomain.h"
#include "Verification/Plasma/Domain/Symbolic/ExplicitValueDomain.h"
#include "Verification/Plasma/Domain/Symbolic/LifetimeDomain.h"
#include "Verification/Plasma/Domain/Symbolic/SignDomain.h"
#include "Verification/Plasma/Domain/Symbolic/UninitializedDomain.h"

#include "llvm/IR/Constants.h"
#include "llvm/IR/Type.h"

namespace lotus {
namespace plasma {
namespace detail {

//===----------------------------------------------------------------------===//
// NativeQueryTraits definitions (Basic Domains)
//===----------------------------------------------------------------------===//

Interval NativeQueryTraits<IntervalDomain>::queryInterval(const State &s,
                                                          const llvm::Value *v) {
  return IntervalDomain::queryInterval(s, v);
}

PointerAbstractValue NativeQueryTraits<IntervalDomain>::queryPointer(
    const State &s, const llvm::Value *v,
    const symabs_ai::HeapRegionOracle *oracle) {
  return IntervalDomain::queryPointer(s, v, oracle);
}

Interval NativeQueryTraits<IntervalDomain>::queryPtrRemainingBytes(
    const State &s, const llvm::Value *v,
    const symabs_ai::HeapRegionOracle *oracle) {
  if (s.isBottom())
    return Interval::bottom();
  const PointerAbstractValue pv = IntervalDomain::queryPointer(s, v, oracle);
  if (pv.isBottom())
    return Interval::bottom();
  if (pv.isDefinitelyNull())
    return Interval::point(0);
  return pv.allocBytes.subtract(pv.offset);
}

Interval NativeQueryTraits<WrappedIntervalDomain>::queryInterval(
    const State &s, const llvm::Value *v) {
  return WrappedIntervalDomain::queryInterval(s, v);
}

PointerAbstractValue NativeQueryTraits<WrappedIntervalDomain>::queryPointer(
    const State &s, const llvm::Value *v,
    const symabs_ai::HeapRegionOracle *oracle) {
  return WrappedIntervalDomain::queryPointer(s, v, oracle);
}

Interval NativeQueryTraits<WrappedIntervalDomain>::queryPtrRemainingBytes(
    const State &s, const llvm::Value *v,
    const symabs_ai::HeapRegionOracle *oracle) {
  if (s.isBottom())
    return Interval::bottom();
  const PointerAbstractValue pv =
      WrappedIntervalDomain::queryPointer(s, v, oracle);
  if (pv.isBottom())
    return Interval::bottom();
  if (pv.isDefinitelyNull())
    return Interval::point(0);
  return pv.allocBytes.subtract(pv.offset);
}

Interval NativeQueryTraits<CongruenceDomain>::queryInterval(
    const State &s, const llvm::Value *v) {
  return CongruenceDomain::queryInterval(s, v);
}

PointerAbstractValue NativeQueryTraits<CongruenceDomain>::queryPointer(
    const State &s, const llvm::Value *v,
    const symabs_ai::HeapRegionOracle *oracle) {
  return CongruenceDomain::queryPointer(s, v, oracle);
}

Interval NativeQueryTraits<CongruenceDomain>::queryPtrRemainingBytes(
    const State &, const llvm::Value *, const symabs_ai::HeapRegionOracle *) {
  return Interval::top();
}

Interval NativeQueryTraits<EqDomain>::queryInterval(const State &s,
                                                    const llvm::Value *v) {
  if (s.isBottom())
    return Interval::bottom();
  if (const auto c = EqDomain::queryConstant(s, v))
    return Interval::point(*c);
  return Interval::top();
}

PointerAbstractValue NativeQueryTraits<EqDomain>::queryPointer(
    const State &s, const llvm::Value *v, const symabs_ai::HeapRegionOracle *) {
  if (s.isBottom())
    return PointerAbstractValue::bottom();
  const Interval iv = queryInterval(s, v);
  if (iv.isPoint() && iv.lo && *iv.lo == 0 && v &&
      v->getType()->isPointerTy() &&
      v->getType()->getPointerAddressSpace() == 0)
    return PointerAbstractValue::nullPtr();
  return PointerAbstractValue::top();
}

Interval NativeQueryTraits<EqDomain>::queryPtrRemainingBytes(
    const State &, const llvm::Value *, const symabs_ai::HeapRegionOracle *) {
  return Interval::top();
}

Interval NativeQueryTraits<ExplicitValueDomain>::queryInterval(
    const State &s, const llvm::Value *v) {
  if (s.isBottom())
    return Interval::bottom();
  if (const auto c = ExplicitValueDomain::queryConstant(s, v))
    return Interval::point(*c);
  return Interval::top();
}

PointerAbstractValue NativeQueryTraits<ExplicitValueDomain>::queryPointer(
    const State &s, const llvm::Value *v, const symabs_ai::HeapRegionOracle *) {
  if (s.isBottom())
    return PointerAbstractValue::bottom();
  const Interval iv = queryInterval(s, v);
  if (iv.isPoint() && iv.lo && *iv.lo == 0 && v &&
      v->getType()->isPointerTy() &&
      v->getType()->getPointerAddressSpace() == 0)
    return PointerAbstractValue::nullPtr();
  return PointerAbstractValue::top();
}

Interval NativeQueryTraits<ExplicitValueDomain>::queryPtrRemainingBytes(
    const State &, const llvm::Value *, const symabs_ai::HeapRegionOracle *) {
  return Interval::top();
}

Interval NativeQueryTraits<SplitWrappedIntervalDomain>::queryInterval(
    const State &s, const llvm::Value *v) {
  return SplitWrappedIntervalDomain::queryInterval(s, v);
}

PointerAbstractValue
NativeQueryTraits<SplitWrappedIntervalDomain>::queryPointer(
    const State &s, const llvm::Value *v,
    const symabs_ai::HeapRegionOracle *oracle) {
  return SplitWrappedIntervalDomain::queryPointer(s, v, oracle);
}

Interval NativeQueryTraits<SplitWrappedIntervalDomain>::queryPtrRemainingBytes(
    const State &s, const llvm::Value *v,
    const symabs_ai::HeapRegionOracle *oracle) {
  if (s.isBottom())
    return Interval::bottom();
  const PointerAbstractValue pv =
      SplitWrappedIntervalDomain::queryPointer(s, v, oracle);
  if (pv.isBottom())
    return Interval::bottom();
  if (pv.isDefinitelyNull())
    return Interval::point(0);
  return pv.allocBytes.subtract(pv.offset);
}

NonZeroFact NativeQueryTraits<SplitWrappedIntervalDomain>::queryZeroFact(
    const State &s, const llvm::Value *v) {
  if (s.isBottom() || !v || !v->getType()->isIntegerTy())
    return NonZeroFact::Top;
  const SplitWrappedInterval sw =
      SplitWrappedIntervalDomain::querySplitWrapped(s, v);
  if (sw.isBottom())
    return NonZeroFact::Top;
  if (sw.isSingleton() && sw.singletonBits() == 0)
    return NonZeroFact::Zero;
  if (!sw.containsZero())
    return NonZeroFact::NonZero;
  return NonZeroFact::Top;
}

Interval NativeQueryTraits<KnownBitsDomain>::queryInterval(
    const State &s, const llvm::Value *v) {
  return KnownBitsDomain::queryInterval(s, v);
}

PointerAbstractValue NativeQueryTraits<KnownBitsDomain>::queryPointer(
    const State &s, const llvm::Value *, const symabs_ai::HeapRegionOracle *) {
  if (s.isBottom())
    return PointerAbstractValue::bottom();
  return PointerAbstractValue::top();
}

Interval NativeQueryTraits<KnownBitsDomain>::queryPtrRemainingBytes(
    const State &s, const llvm::Value *, const symabs_ai::HeapRegionOracle *) {
  if (s.isBottom())
    return Interval::bottom();
  return Interval::top();
}

NonZeroFact NativeQueryTraits<KnownBitsDomain>::queryZeroFact(
    const State &s, const llvm::Value *v) {
  if (s.isBottom() || !v || !v->getType()->isIntegerTy())
    return NonZeroFact::Top;
  const KnownBitsValue kb = KnownBitsDomain::queryKnownBits(s, v);
  if (kb.isBottom())
    return NonZeroFact::Top;
  if (kb.isZero())
    return NonZeroFact::Zero;
  if (kb.isNonZero())
    return NonZeroFact::NonZero;
  return NonZeroFact::Top;
}

Interval NativeQueryTraits<ReducedSplitWrappedKnownBitsDomain>::queryInterval(
    const State &s, const llvm::Value *v) {
  return ReducedSplitWrappedKnownBitsDomain::queryInterval(s, v);
}

PointerAbstractValue
NativeQueryTraits<ReducedSplitWrappedKnownBitsDomain>::queryPointer(
    const State &s, const llvm::Value *v,
    const symabs_ai::HeapRegionOracle *oracle) {
  return ReducedSplitWrappedKnownBitsDomain::queryPointer(s, v, oracle);
}

Interval
NativeQueryTraits<ReducedSplitWrappedKnownBitsDomain>::queryPtrRemainingBytes(
    const State &s, const llvm::Value *v,
    const symabs_ai::HeapRegionOracle *oracle) {
  if (s.isBottom())
    return Interval::bottom();
  const PointerAbstractValue pv =
      ReducedSplitWrappedKnownBitsDomain::queryPointer(s, v, oracle);
  if (pv.isBottom())
    return Interval::bottom();
  if (pv.isDefinitelyNull())
    return Interval::point(0);
  return pv.allocBytes.subtract(pv.offset);
}

NonZeroFact
NativeQueryTraits<ReducedSplitWrappedKnownBitsDomain>::queryZeroFact(
    const State &s, const llvm::Value *v) {
  if (s.isBottom())
    return NonZeroFact::Top;
  const NonZeroFact swNz =
      NativeQueryTraits<SplitWrappedIntervalDomain>::queryZeroFact(
          s.splitWrapped, v);
  if (swNz != NonZeroFact::Top)
    return swNz;
  return NativeQueryTraits<KnownBitsDomain>::queryZeroFact(s.knownBits, v);
}

Interval NativeQueryTraits<SignDomain>::queryInterval(const State &s,
                                                      const llvm::Value *v) {
  if (s.isBottom())
    return Interval::bottom();
  return SignDomain::queryInterval(s, v);
}

PointerAbstractValue NativeQueryTraits<SignDomain>::queryPointer(
    const State &s, const llvm::Value *v, const symabs_ai::HeapRegionOracle *) {
  if (s.isBottom())
    return PointerAbstractValue::bottom();
  if (v && v->getType()->isPointerTy() &&
      v->getType()->getPointerAddressSpace() == 0) {
    const SignValue sv = SignDomain::querySign(s, v);
    if (sv.isBottom())
      return PointerAbstractValue::bottom();
    if (sv.isDefinitelyZero())
      return PointerAbstractValue::nullPtr();
    if (sv.isDefinitelyNonZero()) {
      PointerAbstractValue pv = PointerAbstractValue::top();
      pv.mayBeNull = false;
      return pv;
    }
  }
  return PointerAbstractValue::top();
}

Interval NativeQueryTraits<SignDomain>::queryPtrRemainingBytes(
    const State &s, const llvm::Value *, const symabs_ai::HeapRegionOracle *) {
  if (s.isBottom())
    return Interval::bottom();
  return Interval::top();
}

NonZeroFact NativeQueryTraits<SignDomain>::queryZeroFact(const State &s,
                                                         const llvm::Value *v) {
  if (s.isBottom() || !v)
    return NonZeroFact::Top;
  const SignValue sv = SignDomain::querySign(s, v);
  if (sv.isBottom())
    return NonZeroFact::Top;
  if (sv.isDefinitelyZero())
    return NonZeroFact::Zero;
  if (sv.isDefinitelyNonZero())
    return NonZeroFact::NonZero;
  return NonZeroFact::Top;
}

Interval NativeQueryTraits<UninitializedDomain>::queryInterval(
    const State &s, const llvm::Value *) {
  return s.isBottom() ? Interval::bottom() : Interval::top();
}

PointerAbstractValue NativeQueryTraits<UninitializedDomain>::queryPointer(
    const State &s, const llvm::Value *, const symabs_ai::HeapRegionOracle *) {
  return s.isBottom() ? PointerAbstractValue::bottom()
                      : PointerAbstractValue::top();
}

Interval NativeQueryTraits<UninitializedDomain>::queryPtrRemainingBytes(
    const State &s, const llvm::Value *, const symabs_ai::HeapRegionOracle *) {
  return s.isBottom() ? Interval::bottom() : Interval::top();
}

Interval NativeQueryTraits<LifetimeDomain>::queryInterval(const State &s,
                                                          const llvm::Value *) {
  return s.isBottom() ? Interval::bottom() : Interval::top();
}

PointerAbstractValue NativeQueryTraits<LifetimeDomain>::queryPointer(
    const State &s, const llvm::Value *v,
    const symabs_ai::HeapRegionOracle *oracle) {
  return LifetimeDomain::queryPointer(s, v, oracle);
}

Interval NativeQueryTraits<LifetimeDomain>::queryPtrRemainingBytes(
    const State &s, const llvm::Value *v,
    const symabs_ai::HeapRegionOracle *oracle) {
  if (s.isBottom())
    return Interval::bottom();
  const PointerAbstractValue pv = LifetimeDomain::queryPointer(s, v, oracle);
  if (pv.isBottom())
    return Interval::bottom();
  if (pv.isDefinitelyNull())
    return Interval::point(0);
  return pv.allocBytes.subtract(pv.offset);
}

//===----------------------------------------------------------------------===//
// Entry Global Seeders (Basic Domains)
//===----------------------------------------------------------------------===//

void NativeEntryGlobalSeeder<IntervalState>::seed(
    IntervalState &st,
    const std::vector<symabs_ai::HeapRegionOracle::EntryGlobalSlotInit> &inits,
    const symabs_ai::HeapRegionOracle *oracle) {
  for (const auto &eg : inits) {
    if (!eg.isPointer &&
        eg.value.kind == symabs_ai::ConstantScalarInit::Kind::Integer &&
        eg.intBits >= 1 && eg.intBits <= 64) {
      st.regionMemory().strongUpdate(
          eg.key, Interval::point(nativeScalarValue(eg.value.intVal)));
    } else if (eg.isPointer) {
      if (eg.value.kind == symabs_ai::ConstantScalarInit::Kind::NullPointer) {
        st.pointerRegionMemory().strongUpdate(eg.key,
                                              PointerAbstractValue::nullPtr());
        st.regionMemory().strongUpdate(eg.key, Interval::point(0));
      } else if (eg.value.kind ==
                     symabs_ai::ConstantScalarInit::Kind::Pointer &&
                 eg.value.ptrTarget && oracle) {
        st.pointerRegionMemory().strongUpdate(
            eg.key, IntervalDomain::queryPointer(st, eg.value.ptrTarget, oracle));
      }
    }
  }
}

void NativeEntryGlobalSeeder<ExplicitValueState>::seed(
    ExplicitValueState &st,
    const std::vector<symabs_ai::HeapRegionOracle::EntryGlobalSlotInit> &inits,
    const symabs_ai::HeapRegionOracle *) {
  for (const auto &eg : inits) {
    if (!eg.isPointer &&
        eg.value.kind == symabs_ai::ConstantScalarInit::Kind::Integer &&
        eg.intBits >= 1 && eg.intBits <= 64) {
      st.regionMemory().strongUpdate(
          eg.key, ExplicitValue::constant(eg.value.intVal));
    }
  }
}

void NativeEntryGlobalSeeder<EqState>::seed(
    EqState &st,
    const std::vector<symabs_ai::HeapRegionOracle::EntryGlobalSlotInit> &inits,
    const symabs_ai::HeapRegionOracle *) {
  for (const auto &eg : inits) {
    if (!eg.isPointer &&
        eg.value.kind == symabs_ai::ConstantScalarInit::Kind::Integer &&
        eg.valueType && eg.valueType->isIntegerTy() && eg.intBits >= 1 &&
        eg.intBits <= 64) {
      llvm::Value *c = llvm::ConstantInt::get(
          llvm::cast<llvm::IntegerType>(eg.valueType), eg.value.intVal);
      st.setRegionMemory(eg.key, c);
    } else if (eg.isPointer && eg.valueType && eg.valueType->isPointerTy()) {
      if (eg.value.kind == symabs_ai::ConstantScalarInit::Kind::NullPointer) {
        st.setRegionMemory(
            eg.key, llvm::ConstantPointerNull::get(
                        llvm::cast<llvm::PointerType>(eg.valueType)));
      } else if (eg.value.kind ==
                     symabs_ai::ConstantScalarInit::Kind::Pointer &&
                 eg.value.ptrTarget) {
        st.setRegionMemory(eg.key, eg.value.ptrTarget);
      }
    }
  }
}

void NativeEntryGlobalSeeder<WrappedIntervalState>::seed(
    WrappedIntervalState &st,
    const std::vector<symabs_ai::HeapRegionOracle::EntryGlobalSlotInit> &inits,
    const symabs_ai::HeapRegionOracle *oracle) {
  for (const auto &eg : inits) {
    if (!eg.isPointer &&
        eg.value.kind == symabs_ai::ConstantScalarInit::Kind::Integer &&
        eg.intBits >= 1 && eg.intBits <= 64) {
      st.regionMemory().strongUpdate(
          eg.key, Interval::point(nativeScalarValue(eg.value.intVal)));
    } else if (eg.isPointer) {
      if (eg.value.kind == symabs_ai::ConstantScalarInit::Kind::NullPointer) {
        st.pointerRegionMemory().strongUpdate(eg.key,
                                              PointerAbstractValue::nullPtr());
        st.regionMemory().strongUpdate(eg.key, Interval::point(0));
      } else if (eg.value.kind ==
                     symabs_ai::ConstantScalarInit::Kind::Pointer &&
                 eg.value.ptrTarget && oracle) {
        st.pointerRegionMemory().strongUpdate(
            eg.key,
            WrappedIntervalDomain::queryPointer(st, eg.value.ptrTarget, oracle));
      }
    }
  }
}

void NativeEntryGlobalSeeder<CongruenceState>::seed(
    CongruenceState &st,
    const std::vector<symabs_ai::HeapRegionOracle::EntryGlobalSlotInit> &inits,
    const symabs_ai::HeapRegionOracle *) {
  for (const auto &eg : inits) {
    if (!eg.isPointer &&
        eg.value.kind == symabs_ai::ConstantScalarInit::Kind::Integer &&
        eg.intBits >= 1 && eg.intBits <= 64) {
      st.regionMemory().strongUpdate(
          eg.key, Congruence::constant(nativeScalarValue(eg.value.intVal)));
    }
  }
}

void NativeEntryGlobalSeeder<SplitWrappedIntervalState>::seed(
    SplitWrappedIntervalState &st,
    const std::vector<symabs_ai::HeapRegionOracle::EntryGlobalSlotInit> &inits,
    const symabs_ai::HeapRegionOracle *oracle) {
  for (const auto &eg : inits) {
    if (!eg.isPointer &&
        eg.value.kind == symabs_ai::ConstantScalarInit::Kind::Integer &&
        eg.intBits >= 1 && eg.intBits <= 64) {
      st.regionMemory().strongUpdate(
          eg.key, SplitWrappedInterval::point(eg.value.intVal.getZExtValue(),
                                              eg.intBits));
    } else if (eg.isPointer) {
      if (eg.value.kind == symabs_ai::ConstantScalarInit::Kind::NullPointer) {
        st.pointerRegionMemory().strongUpdate(eg.key,
                                              PointerAbstractValue::nullPtr());
        st.regionMemory().strongUpdate(eg.key,
                                       SplitWrappedInterval::point(0, 64));
      } else if (eg.value.kind ==
                     symabs_ai::ConstantScalarInit::Kind::Pointer &&
                 eg.value.ptrTarget && oracle) {
        st.pointerRegionMemory().strongUpdate(
            eg.key, SplitWrappedIntervalDomain::queryPointer(
                        st, eg.value.ptrTarget, oracle));
      }
    }
  }
}

void NativeEntryGlobalSeeder<KnownBitsState>::seed(
    KnownBitsState &st,
    const std::vector<symabs_ai::HeapRegionOracle::EntryGlobalSlotInit> &inits,
    const symabs_ai::HeapRegionOracle *) {
  for (const auto &eg : inits) {
    if (!eg.isPointer &&
        eg.value.kind == symabs_ai::ConstantScalarInit::Kind::Integer &&
        eg.intBits >= 1 && eg.intBits <= 64) {
      st.regionMemory().strongUpdate(eg.key,
                                     KnownBitsValue::constant(eg.value.intVal));
    }
  }
}

void NativeEntryGlobalSeeder<ReducedSplitWrappedKnownBitsState>::seed(
    ReducedSplitWrappedKnownBitsState &st,
    const std::vector<symabs_ai::HeapRegionOracle::EntryGlobalSlotInit> &inits,
    const symabs_ai::HeapRegionOracle *oracle) {
  NativeEntryGlobalSeeder<SplitWrappedIntervalState>::seed(st.splitWrapped,
                                                           inits, oracle);
  NativeEntryGlobalSeeder<KnownBitsState>::seed(st.knownBits, inits, oracle);
}

void NativeEntryGlobalSeeder<SignState>::seed(
    SignState &st,
    const std::vector<symabs_ai::HeapRegionOracle::EntryGlobalSlotInit> &inits,
    const symabs_ai::HeapRegionOracle *) {
  for (const auto &eg : inits) {
    if (!eg.isPointer &&
        eg.value.kind == symabs_ai::ConstantScalarInit::Kind::Integer &&
        eg.intBits >= 1 && eg.intBits <= 64) {
      st.regionMemory().strongUpdate(eg.key,
                                     SignValue::fromAPInt(eg.value.intVal));
    } else if (eg.isPointer) {
      if (eg.value.kind == symabs_ai::ConstantScalarInit::Kind::NullPointer) {
        st.regionMemory().strongUpdate(eg.key, SignValue::eqz());
      } else if (eg.value.kind ==
                 symabs_ai::ConstantScalarInit::Kind::Pointer) {
        st.regionMemory().strongUpdate(eg.key, SignValue::nez());
      }
    }
  }
}

void NativeEntryGlobalSeeder<UninitializedState>::seed(
    UninitializedState &st,
    const std::vector<symabs_ai::HeapRegionOracle::EntryGlobalSlotInit> &inits,
    const symabs_ai::HeapRegionOracle *) {
  for (const auto &eg : inits) {
    if (eg.key.isValid() && eg.key.offset >= 0 && eg.key.size > 0) {
      st.memory().writeRange(eg.key.regionId, eg.key.offset, eg.key.size,
                             UninitializedValue::initialized(),
                             /*mustAlias=*/true);
    }
  }
}

void NativeEntryGlobalSeeder<LifetimeState>::seed(
    LifetimeState &st,
    const std::vector<symabs_ai::HeapRegionOracle::EntryGlobalSlotInit> &inits,
    const symabs_ai::HeapRegionOracle *) {
  for (const auto &eg : inits) {
    if (eg.key.isValid())
      st.setRegionLifetime(eg.key.regionId, LifetimeValue::allocated());
  }
}

template <> struct DomainInitGlobals<UninitializedDomain> {
  static void seed(UninitializedState &st, const llvm::Module &M,
                   const symabs_ai::HeapRegionOracle *oracle) {
    UninitializedDomain::seedGlobalInitializers(st, M, oracle);
  }
};

template <> struct DomainInitGlobals<LifetimeDomain> {
  static void seed(LifetimeState &st, const llvm::Module &M,
                   const symabs_ai::HeapRegionOracle *oracle) {
    LifetimeDomain::seedGlobals(st, M, oracle);
  }
};

//===----------------------------------------------------------------------===//
// BackwardWarningRefuter definitions (Basic Domains)
//===----------------------------------------------------------------------===//

bool BackwardWarningRefuter<IntervalDomain>::tryRefute(
    const llvm::Function &F, llvm::BasicBlock *checkBB,
    const llvm::Instruction &checkInst, PropertyKind kind,
    const IntervalDomain &dom, const IntervalState &blockEntry,
    const IntervalState &preCheckState,
    llvm::function_ref<bool(const llvm::BasicBlock *, IntervalState &)>
        lookupPredEntry,
    unsigned maxDepth) {
  return tryRefuteBaseDomainBackward(F, checkBB, checkInst, kind, dom,
                                     blockEntry, preCheckState, lookupPredEntry,
                                     maxDepth);
}

bool BackwardWarningRefuter<WrappedIntervalDomain>::tryRefute(
    const llvm::Function &F, llvm::BasicBlock *checkBB,
    const llvm::Instruction &checkInst, PropertyKind kind,
    const WrappedIntervalDomain &dom, const WrappedIntervalState &blockEntry,
    const WrappedIntervalState &preCheckState,
    llvm::function_ref<bool(const llvm::BasicBlock *, WrappedIntervalState &)>
        lookupPredEntry,
    unsigned maxDepth) {
  return tryRefuteBaseDomainBackward(F, checkBB, checkInst, kind, dom,
                                     blockEntry, preCheckState, lookupPredEntry,
                                     maxDepth);
}

bool BackwardWarningRefuter<SplitWrappedIntervalDomain>::tryRefute(
    const llvm::Function &F, llvm::BasicBlock *checkBB,
    const llvm::Instruction &checkInst, PropertyKind kind,
    const SplitWrappedIntervalDomain &dom,
    const SplitWrappedIntervalState &blockEntry,
    const SplitWrappedIntervalState &preCheckState,
    llvm::function_ref<bool(const llvm::BasicBlock *,
                            SplitWrappedIntervalState &)>
        lookupPredEntry,
    unsigned maxDepth) {
  return tryRefuteBaseDomainBackward(F, checkBB, checkInst, kind, dom,
                                     blockEntry, preCheckState, lookupPredEntry,
                                     maxDepth);
}

bool BackwardWarningRefuter<KnownBitsDomain>::tryRefute(
    const llvm::Function &F, llvm::BasicBlock *checkBB,
    const llvm::Instruction &checkInst, PropertyKind kind,
    const KnownBitsDomain &dom, const KnownBitsState &blockEntry,
    const KnownBitsState &preCheckState,
    llvm::function_ref<bool(const llvm::BasicBlock *, KnownBitsState &)>
        lookupPredEntry,
    unsigned maxDepth) {
  return tryRefuteBaseDomainBackward(F, checkBB, checkInst, kind, dom,
                                     blockEntry, preCheckState, lookupPredEntry,
                                     maxDepth);
}

bool BackwardWarningRefuter<CongruenceDomain>::tryRefute(
    const llvm::Function &F, llvm::BasicBlock *checkBB,
    const llvm::Instruction &checkInst, PropertyKind kind,
    const CongruenceDomain &dom, const CongruenceState &blockEntry,
    const CongruenceState &preCheckState,
    llvm::function_ref<bool(const llvm::BasicBlock *, CongruenceState &)>
        lookupPredEntry,
    unsigned maxDepth) {
  return tryRefuteBaseDomainBackward(F, checkBB, checkInst, kind, dom,
                                     blockEntry, preCheckState, lookupPredEntry,
                                     maxDepth);
}

bool BackwardWarningRefuter<ReducedSplitWrappedKnownBitsDomain>::tryRefute(
    const llvm::Function &F, llvm::BasicBlock *checkBB,
    const llvm::Instruction &checkInst, PropertyKind kind,
    const ReducedSplitWrappedKnownBitsDomain &dom,
    const ReducedSplitWrappedKnownBitsState &blockEntry,
    const ReducedSplitWrappedKnownBitsState &preCheckState,
    llvm::function_ref<bool(const llvm::BasicBlock *,
                            ReducedSplitWrappedKnownBitsState &)>
        lookupPredEntry,
    unsigned maxDepth) {
  auto lookupSW = [&](const llvm::BasicBlock *b,
                      SplitWrappedIntervalState &out) -> bool {
    ReducedSplitWrappedKnownBitsState st = dom.bottom();
    if (!lookupPredEntry(b, st))
      return false;
    out = std::move(st.splitWrapped);
    return true;
  };
  if (BackwardWarningRefuter<SplitWrappedIntervalDomain>::tryRefute(
          F, checkBB, checkInst, kind, dom.splitWrappedDomain(),
          blockEntry.splitWrapped, preCheckState.splitWrapped, lookupSW,
          maxDepth)) {
    return true;
  }
  auto lookupKB = [&](const llvm::BasicBlock *b, KnownBitsState &out) -> bool {
    ReducedSplitWrappedKnownBitsState st = dom.bottom();
    if (!lookupPredEntry(b, st))
      return false;
    out = std::move(st.knownBits);
    return true;
  };
  return BackwardWarningRefuter<KnownBitsDomain>::tryRefute(
      F, checkBB, checkInst, kind, dom.knownBitsDomain(), blockEntry.knownBits,
      preCheckState.knownBits, lookupKB, maxDepth);
}

//===----------------------------------------------------------------------===//
// Basic Domain Dispatcher
//===----------------------------------------------------------------------===//

std::optional<PropertyCheckReport> dispatchBasicNativePropertyChecks(
    const llvm::Module &M,
    llvm::ArrayRef<const llvm::Function *> entryFunctions,
    const llvm::Function *filterFunction,
    llvm::ArrayRef<PropertyKind> properties, bool interprocedural,
    lotus::AliasAnalysisWrapper *aa, const symabs_ai::HeapRegionOracle *oracle,
    const PlasmaPropertyOptions &options, llvm::StringRef domSpec) {
  if (domSpec.empty() || domSpec.equals_insensitive("Interval")) {
    IntervalDomain dom(nullptr, aa, oracle);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("Wrapped") ||
      domSpec.equals_insensitive("WrappedInterval")) {
    WrappedIntervalDomain dom(nullptr, aa, oracle);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("SplitWrapped") ||
      domSpec.equals_insensitive("SplitWrappedInterval")) {
    SplitWrappedIntervalDomain dom(nullptr, aa, oracle);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("KnownBits") ||
      domSpec.equals_insensitive("TNum")) {
    KnownBitsDomain dom(nullptr, aa, oracle);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("SplitWrappedKnownBits")) {
    ReducedSplitWrappedKnownBitsDomain dom(nullptr, aa, oracle);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("Congruence")) {
    CongruenceDomain dom(nullptr, aa, oracle);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("Sign")) {
    SignDomain dom(nullptr, aa, oracle);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("Uninitialized")) {
    UninitializedDomain dom(nullptr, aa, oracle);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("Lifetime")) {
    LifetimeDomain dom(nullptr, aa, oracle);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("Eq")) {
    EqDomain dom(nullptr, aa, oracle);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("ExplicitValue")) {
    ExplicitValueDomain dom(nullptr, aa, oracle);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  return std::nullopt;
}

} // namespace detail
} // namespace plasma
} // namespace lotus
