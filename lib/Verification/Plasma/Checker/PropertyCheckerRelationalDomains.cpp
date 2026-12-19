//===-- Verification/Plasma/Checker/PropertyCheckerRelationalDomains.cpp ----===//
//
// Native property-checker instantiations for relational numeric & memory
// domains (Octagon, PackedOctagon, Gauge, MemoryPackedOctagon).
//
//===----------------------------------------------------------------------===//

#include "Verification/Plasma/Checker/BackwardWarningRefiner.h"
#include "Verification/Plasma/Checker/NativePropertyRunner.h"
#include "Verification/Plasma/Memory/SingletonScalars.h"

#include "Verification/Plasma/Domain/Core/MemoryValueDomain.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorDomains.h"
#include "Verification/Plasma/Domain/Numeric/GaugeDomain.h"
#include "Verification/Plasma/Domain/Numeric/OctagonDomain.h"
#include "Verification/Plasma/Domain/Numeric/PackedOctagonDomain.h"
#include "Verification/Plasma/Domain/Numeric/PackedZoneDomain.h"
#include "Verification/Plasma/Domain/Numeric/ZoneDomain.h"

#include <type_traits>
#include <utility>

namespace lotus {
namespace plasma {
namespace detail {

template <typename BaseDomain>
struct NativeQueryTraits<BitVectorSoundDomain<BaseDomain>> {
  using State = typename BaseDomain::State;
  static Interval queryInterval(const State &state, const llvm::Value *value) {
    return BitVectorSoundDomain<BaseDomain>::queryInterval(state, value);
  }
  static PointerAbstractValue queryPointer(
      const State &state, const llvm::Value *value,
      const symabs_ai::HeapRegionOracle *oracle) {
    return NativeQueryTraits<BaseDomain>::queryPointer(state, value, oracle);
  }
  static Interval queryPtrRemainingBytes(
      const State &state, const llvm::Value *value,
      const symabs_ai::HeapRegionOracle *oracle) {
    return NativeQueryTraits<BaseDomain>::queryPtrRemainingBytes(state, value,
                                                                 oracle);
  }
  static NonZeroFact queryZeroFact(const State &state,
                                   const llvm::Value *value) {
    if (!value)
      return NonZeroFact::Top;
    if (value->getType()->isPointerTy()) {
      const PointerAbstractValue pv = queryPointer(state, value, nullptr);
      if (pv.isBottom())
        return NonZeroFact::Top;
      if (pv.isDefinitelyNull())
        return NonZeroFact::Zero;
      if (pv.isDefinitelyNonNull())
        return NonZeroFact::NonZero;
      return NonZeroFact::Top;
    }
    const Interval iv = queryInterval(state, value);
    if (iv.isBottom())
      return NonZeroFact::Top;
    if (iv.isPoint() && iv.lo && *iv.lo == 0)
      return NonZeroFact::Zero;
    if (!iv.containsZero())
      return NonZeroFact::NonZero;
    return NonZeroFact::Top;
  }
};

template <typename BaseDomain, std::size_t K>
struct NativeQueryTraits<BitVectorSoundFiniteDisjunctiveDomain<BaseDomain, K>> {
  using Domain = BitVectorSoundFiniteDisjunctiveDomain<BaseDomain, K>;
  using State = typename Domain::State;
  static Interval queryInterval(const State &state, const llvm::Value *value) {
    return Domain::queryInterval(state, value);
  }
  static PointerAbstractValue queryPointer(
      const State &state, const llvm::Value *value,
      const symabs_ai::HeapRegionOracle *oracle) {
    if (state.disjuncts.empty())
      return PointerAbstractValue::bottom();
    PointerAbstractValue acc = PointerAbstractValue::bottom();
    for (const auto &part : state.disjuncts) {
      const PointerAbstractValue pv =
          NativeQueryTraits<BaseDomain>::queryPointer(part, value, oracle);
      acc = acc.isBottom() ? pv : acc.join(pv);
    }
    return acc;
  }
  static Interval queryPtrRemainingBytes(
      const State &state, const llvm::Value *value,
      const symabs_ai::HeapRegionOracle *oracle) {
    if (state.disjuncts.empty())
      return Interval::bottom();
    Interval acc = Interval::bottom();
    for (const auto &part : state.disjuncts) {
      const Interval rem =
          NativeQueryTraits<BaseDomain>::queryPtrRemainingBytes(part, value,
                                                                oracle);
      acc = acc.isBottom() ? rem : acc.join(rem);
    }
    return acc;
  }
  static NonZeroFact queryZeroFact(const State &state,
                                   const llvm::Value *value) {
    if (!value || state.disjuncts.empty())
      return NonZeroFact::Top;
    bool sawZero = false;
    bool sawNonZero = false;
    for (const auto &part : state.disjuncts) {
      const NonZeroFact partFact =
          NativeQueryTraits<BitVectorSoundDomain<BaseDomain>>::queryZeroFact(
              part, value);
      if (partFact == NonZeroFact::Top)
        return NonZeroFact::Top;
      if (partFact == NonZeroFact::Zero)
        sawZero = true;
      else if (partFact == NonZeroFact::NonZero)
        sawNonZero = true;
      if (sawZero && sawNonZero)
        return NonZeroFact::Top;
    }
    if (sawZero)
      return NonZeroFact::Zero;
    if (sawNonZero)
      return NonZeroFact::NonZero;
    return NonZeroFact::Top;
  }
};

template <typename BaseState>
struct NativeEntryGlobalSeeder<FiniteDisjunctiveState<BaseState>> {
  using State = FiniteDisjunctiveState<BaseState>;
  static void seed(
      State &state,
      const std::vector<symabs_ai::HeapRegionOracle::EntryGlobalSlotInit>
          &inits,
      const symabs_ai::HeapRegionOracle *oracle) {
    for (BaseState &part : state.disjuncts)
      NativeEntryGlobalSeeder<BaseState>::seed(part, inits, oracle);
  }
};

template <typename Domain>
struct NativeQueryTraitsNoMemory {
  using State = typename Domain::State;
  static PointerAbstractValue queryPointer(
      const State &, const llvm::Value *,
      const symabs_ai::HeapRegionOracle *) {
    return PointerAbstractValue::top();
  }
  static Interval queryPtrRemainingBytes(
      const State &, const llvm::Value *,
      const symabs_ai::HeapRegionOracle *) {
    return Interval::top();
  }
  static NonZeroFact queryZeroFact(const State &, const llvm::Value *) {
    return NonZeroFact::Top;
  }
};

inline Interval signedNativeIntervalFromBVRange(
    const BitVectorIntervalState &ivState, const llvm::Value *value) {
  if (ivState.isBottom())
    return Interval::bottom();
  if (!value || !value->getType()->isIntegerTy() ||
      value->getType()->getIntegerBitWidth() > 64)
    return Interval::top();
  return machine_integer::fromRange(ivState.getRange(value));
}

inline NonZeroFact zeroFactFromBVRange(const BitVectorIntervalState &ivState,
                                       const llvm::Value *value) {
  if (ivState.isBottom() || !value || !value->getType()->isIntegerTy() ||
      value->getType()->getIntegerBitWidth() > 64)
    return NonZeroFact::Top;
  const llvm::ConstantRange range = ivState.getRange(value);
  if (range.isEmptySet())
    return NonZeroFact::Top;
  if (range.isSingleElement() && range.getSingleElement()->isZero())
    return NonZeroFact::Zero;
  if (!range.contains(llvm::APInt::getNullValue(range.getBitWidth())))
    return NonZeroFact::NonZero;
  return NonZeroFact::Top;
}

template <> struct NativeQueryTraits<BitVectorInequalityDomain>
    : NativeQueryTraitsNoMemory<BitVectorInequalityDomain> {
  static Interval queryInterval(const State &state, const llvm::Value *value) {
    if (state.first.isBottom() || state.second.isBottom())
      return Interval::bottom();
    return signedNativeIntervalFromBVRange(state.second, value);
  }
  static NonZeroFact queryZeroFact(const State &state,
                                   const llvm::Value *value) {
    if (state.first.isBottom() || state.second.isBottom())
      return NonZeroFact::Top;
    return zeroFactFromBVRange(state.second, value);
  }
};

template <> struct NativeQueryTraits<BitVectorMemoryInequalityDomain>
    : NativeQueryTraitsNoMemory<BitVectorMemoryInequalityDomain> {
  static Interval queryInterval(const State &state, const llvm::Value *value) {
    if (state.first.first.isBottom() || state.first.second.isBottom() ||
        state.second.isBottom())
      return Interval::bottom();
    return signedNativeIntervalFromBVRange(state.second, value);
  }
  static NonZeroFact queryZeroFact(const State &state,
                                   const llvm::Value *value) {
    if (state.first.first.isBottom() || state.first.second.isBottom() ||
        state.second.isBottom())
      return NonZeroFact::Top;
    return zeroFactFromBVRange(state.second, value);
  }
};

template <> struct NativeQueryTraits<BitVectorMemoryEqualityDomain>
    : NativeQueryTraitsNoMemory<BitVectorMemoryEqualityDomain> {
  static Interval queryInterval(const State &state, const llvm::Value *value) {
    if (state.first.isBottom() || state.second.isBottom())
      return Interval::bottom();
    if (!value || !value->getType()->isIntegerTy() ||
        value->getType()->getIntegerBitWidth() > 64)
      return Interval::top();
    const unsigned w = value->getType()->getIntegerBitWidth();
    if (auto c = BitVectorEqualityDomain::constantValue(state.second, value, w))
      return machine_integer::fromRange(
          llvm::ConstantRange(llvm::APInt(w, *c)));
    return machine_integer::range(w);
  }
  static NonZeroFact queryZeroFact(const State &state,
                                   const llvm::Value *value) {
    if (state.first.isBottom() || state.second.isBottom() || !value ||
        !value->getType()->isIntegerTy() ||
        value->getType()->getIntegerBitWidth() > 64)
      return NonZeroFact::Top;
    const unsigned w = value->getType()->getIntegerBitWidth();
    if (auto c = BitVectorEqualityDomain::constantValue(state.second, value, w))
      return *c == 0 ? NonZeroFact::Zero : NonZeroFact::NonZero;
    return NonZeroFact::Top;
  }
};

template <typename Domain>
struct NativeEntryGlobalSeederNoop {
  using State = typename Domain::State;
  static void seed(
      State &,
      const std::vector<symabs_ai::HeapRegionOracle::EntryGlobalSlotInit> &,
      const symabs_ai::HeapRegionOracle *) {}
};

template <> struct NativeEntryGlobalSeeder<BitVectorInequalityDomain::State>
    : NativeEntryGlobalSeederNoop<BitVectorInequalityDomain> {};
template <> struct NativeEntryGlobalSeeder<BitVectorMemoryInequalityDomain::State>
    : NativeEntryGlobalSeederNoop<BitVectorMemoryInequalityDomain> {};
template <> struct NativeEntryGlobalSeeder<BitVectorMemoryEqualityDomain::State>
    : NativeEntryGlobalSeederNoop<BitVectorMemoryEqualityDomain> {};

//===----------------------------------------------------------------------===//
// NativeQueryTraits definitions (Relational Domains)
//===----------------------------------------------------------------------===//

Interval NativeQueryTraits<OctagonDomain>::queryInterval(const State &s,
                                                         const llvm::Value *v) {
  return OctagonDomain::queryInterval(s, v);
}

PointerAbstractValue NativeQueryTraits<OctagonDomain>::queryPointer(
    const State &s, const llvm::Value *v,
    const symabs_ai::HeapRegionOracle *oracle) {
  return OctagonDomain::queryPointer(s, v, oracle);
}

Interval NativeQueryTraits<OctagonDomain>::queryPtrRemainingBytes(
    const State &s, const llvm::Value *v,
    const symabs_ai::HeapRegionOracle *oracle) {
  return OctagonDomain::queryPtrRemainingBytes(s, v, oracle);
}

Interval NativeQueryTraits<PackedOctagonDomain>::queryInterval(
    const State &s, const llvm::Value *v) {
  return PackedOctagonDomain::queryInterval(s, v);
}

PointerAbstractValue NativeQueryTraits<PackedOctagonDomain>::queryPointer(
    const State &s, const llvm::Value *v,
    const symabs_ai::HeapRegionOracle *oracle) {
  return PackedOctagonDomain::queryPointer(s, v, oracle);
}

Interval NativeQueryTraits<PackedOctagonDomain>::queryPtrRemainingBytes(
    const State &s, const llvm::Value *v,
    const symabs_ai::HeapRegionOracle *oracle) {
  return PackedOctagonDomain::queryPtrRemainingBytes(s, v, oracle);
}

NonZeroFact NativeQueryTraits<PackedOctagonDomain>::queryZeroFact(
    const State &s, const llvm::Value *v) {
  if (s.isBottom() || s.hasAnyNegativeSelfLoop() || !v)
    return NonZeroFact::Top;
  if (v->getType()->isPointerTy()) {
    const PointerAbstractValue pv =
        PackedOctagonDomain::queryPointer(s, v, nullptr);
    if (pv.isBottom())
      return NonZeroFact::Top;
    if (pv.isDefinitelyNull())
      return NonZeroFact::Zero;
    if (pv.isDefinitelyNonNull())
      return NonZeroFact::NonZero;
    return NonZeroFact::Top;
  }
  const Interval iv = PackedOctagonDomain::queryInterval(s, v);
  if (iv.isBottom())
    return NonZeroFact::Top;
  if (iv.isPoint() && iv.lo && *iv.lo == 0)
    return NonZeroFact::Zero;
  if (!iv.containsZero())
    return NonZeroFact::NonZero;
  return NonZeroFact::Top;
}

Interval NativeQueryTraits<ZoneDomain>::queryInterval(const State &s,
                                                      const llvm::Value *v) {
  return ZoneDomain::queryInterval(s, v);
}

PointerAbstractValue NativeQueryTraits<ZoneDomain>::queryPointer(
    const State &s, const llvm::Value *v,
    const symabs_ai::HeapRegionOracle *oracle) {
  return ZoneDomain::queryPointer(s, v, oracle);
}

Interval NativeQueryTraits<ZoneDomain>::queryPtrRemainingBytes(
    const State &s, const llvm::Value *v,
    const symabs_ai::HeapRegionOracle *oracle) {
  return ZoneDomain::queryPtrRemainingBytes(s, v, oracle);
}

Interval NativeQueryTraits<PackedZoneDomain>::queryInterval(
    const State &s, const llvm::Value *v) {
  return PackedZoneDomain::queryInterval(s, v);
}

PointerAbstractValue NativeQueryTraits<PackedZoneDomain>::queryPointer(
    const State &s, const llvm::Value *v,
    const symabs_ai::HeapRegionOracle *oracle) {
  return PackedZoneDomain::queryPointer(s, v, oracle);
}

Interval NativeQueryTraits<PackedZoneDomain>::queryPtrRemainingBytes(
    const State &s, const llvm::Value *v,
    const symabs_ai::HeapRegionOracle *oracle) {
  return PackedZoneDomain::queryPtrRemainingBytes(s, v, oracle);
}

NonZeroFact NativeQueryTraits<PackedZoneDomain>::queryZeroFact(
    const State &s, const llvm::Value *v) {
  if (s.isBottom() || s.hasAnyInfeasiblePack() || !v)
    return NonZeroFact::Top;
  if (v->getType()->isPointerTy()) {
    const PointerAbstractValue pv =
        PackedZoneDomain::queryPointer(s, v, nullptr);
    if (pv.isBottom())
      return NonZeroFact::Top;
    if (pv.isDefinitelyNull())
      return NonZeroFact::Zero;
    if (pv.isDefinitelyNonNull())
      return NonZeroFact::NonZero;
    return NonZeroFact::Top;
  }
  const Interval iv = PackedZoneDomain::queryInterval(s, v);
  if (iv.isBottom())
    return NonZeroFact::Top;
  if (iv.isPoint() && iv.lo && *iv.lo == 0)
    return NonZeroFact::Zero;
  if (!iv.containsZero())
    return NonZeroFact::NonZero;
  return NonZeroFact::Top;
}

Interval NativeQueryTraits<GaugeDomain>::queryInterval(const State &s,
                                                       const llvm::Value *v) {
  return GaugeDomain::queryInterval(s, v);
}

PointerAbstractValue NativeQueryTraits<GaugeDomain>::queryPointer(
    const State &s, const llvm::Value *v,
    const symabs_ai::HeapRegionOracle *oracle) {
  return GaugeDomain::queryPointer(s, v, oracle);
}

Interval NativeQueryTraits<GaugeDomain>::queryPtrRemainingBytes(
    const State &s, const llvm::Value *v,
    const symabs_ai::HeapRegionOracle *oracle) {
  if (s.isBottom())
    return Interval::bottom();
  const PointerAbstractValue pv = GaugeDomain::queryPointer(s, v, oracle);
  if (pv.isBottom())
    return Interval::bottom();
  if (pv.isDefinitelyNull())
    return Interval::point(0);
  return pv.allocBytes.subtract(pv.offset);
}

template <typename BaseDomT>
struct NativeQueryTraits<MemoryValueDomain<BaseDomT>> {
  using Dom = MemoryValueDomain<BaseDomT>;
  using State = typename Dom::State;
  static Interval queryInterval(const State &s, const llvm::Value *v) {
    if (s.isBottom())
      return Interval::bottom();
    return NativeQueryTraits<BaseDomT>::queryInterval(s.base, v);
  }
  static PointerAbstractValue
  queryPointer(const State &s, const llvm::Value *v,
               const symabs_ai::HeapRegionOracle *oracle) {
    return Dom::queryPointer(s, v, oracle);
  }
  static Interval
  queryPtrRemainingBytes(const State &s, const llvm::Value *v,
                         const symabs_ai::HeapRegionOracle *oracle) {
    if (s.isBottom())
      return Interval::bottom();
    const PointerAbstractValue pv = Dom::queryPointer(s, v, oracle);
    if (pv.isBottom())
      return Interval::bottom();
    if (pv.isDefinitelyNull())
      return Interval::point(0);
    return pv.allocBytes.subtract(pv.offset);
  }
  static NonZeroFact queryZeroFact(const State &s, const llvm::Value *v) {
    if (s.isBottom())
      return NonZeroFact::Top;
    return queryNativeZeroFact<BaseDomT>(s.base, v);
  }
};

//===----------------------------------------------------------------------===//
// Entry Global Seeders (Relational Domains)
//===----------------------------------------------------------------------===//

void NativeEntryGlobalSeeder<OctagonState>::seed(
    OctagonState &st,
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
            eg.key, OctagonDomain::queryPointer(st, eg.value.ptrTarget, oracle));
      }
    }
  }
}

void NativeEntryGlobalSeeder<PackedOctagonState>::seed(
    PackedOctagonState &st,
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
            PackedOctagonDomain::queryPointer(st, eg.value.ptrTarget, oracle));
      }
    }
  }
}

void NativeEntryGlobalSeeder<ZoneState>::seed(
    ZoneState &st,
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
            eg.key, ZoneDomain::queryPointer(st, eg.value.ptrTarget, oracle));
      }
    }
  }
}

void NativeEntryGlobalSeeder<PackedZoneState>::seed(
    PackedZoneState &st,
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
            PackedZoneDomain::queryPointer(st, eg.value.ptrTarget, oracle));
      }
    }
  }
}

void NativeEntryGlobalSeeder<GaugeState>::seed(
    GaugeState &st,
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
            eg.key, GaugeDomain::queryPointer(st, eg.value.ptrTarget, oracle));
      }
    }
  }
}

template <typename BaseState>
struct NativeEntryGlobalSeeder<MemoryValueState<BaseState>> {
  static void
  seed(MemoryValueState<BaseState> &st,
       const std::vector<symabs_ai::HeapRegionOracle::EntryGlobalSlotInit>
           &inits,
       const symabs_ai::HeapRegionOracle *oracle) {
    NativeEntryGlobalSeeder<BaseState>::seed(st.base, inits, oracle);
    for (const auto &eg : inits) {
      if (!eg.isPointer &&
          eg.value.kind == symabs_ai::ConstantScalarInit::Kind::Integer &&
          eg.intBits >= 1 && eg.intBits <= 64) {
        st.intervalMemory.strongUpdate(
            eg.key, Interval::point(nativeScalarValue(eg.value.intVal)));
      } else if (eg.isPointer) {
        if (eg.value.kind == symabs_ai::ConstantScalarInit::Kind::NullPointer) {
          st.pointerMemory.strongUpdate(eg.key,
                                        PointerAbstractValue::nullPtr());
          st.intervalMemory.strongUpdate(eg.key, Interval::point(0));
        } else if (eg.value.kind ==
                       symabs_ai::ConstantScalarInit::Kind::Pointer &&
                   eg.value.ptrTarget && oracle) {
          if constexpr (std::is_same_v<BaseState, PackedOctagonState>) {
            st.pointerMemory.strongUpdate(
                eg.key, MemoryValueDomain<PackedOctagonDomain>::queryPointer(
                            st, eg.value.ptrTarget, oracle));
          } else if constexpr (std::is_same_v<BaseState, PackedZoneState>) {
            st.pointerMemory.strongUpdate(
                eg.key, MemoryValueDomain<PackedZoneDomain>::queryPointer(
                            st, eg.value.ptrTarget, oracle));
          }
        }
      }
    }
  }
};

//===----------------------------------------------------------------------===//
// BackwardWarningRefuter definition (OctagonDomain)
//===----------------------------------------------------------------------===//

bool BackwardWarningRefuter<OctagonDomain>::tryRefute(
    const llvm::Function &F, llvm::BasicBlock *checkBB,
    const llvm::Instruction &checkInst, PropertyKind kind,
    const OctagonDomain &dom, const OctagonState &blockEntry,
    const OctagonState &preCheckState,
    llvm::function_ref<bool(const llvm::BasicBlock *, OctagonState &)>
        lookupPredEntry,
    unsigned maxDepth) {
  return tryRefuteBaseDomainBackward(F, checkBB, checkInst, kind, dom,
                                     blockEntry, preCheckState, lookupPredEntry,
                                     maxDepth);
}

bool BackwardWarningRefuter<ZoneDomain>::tryRefute(
    const llvm::Function &F, llvm::BasicBlock *checkBB,
    const llvm::Instruction &checkInst, PropertyKind kind,
    const ZoneDomain &dom, const ZoneState &blockEntry,
    const ZoneState &preCheckState,
    llvm::function_ref<bool(const llvm::BasicBlock *, ZoneState &)>
        lookupPredEntry,
    unsigned maxDepth) {
  return tryRefuteBaseDomainBackward(F, checkBB, checkInst, kind, dom,
                                     blockEntry, preCheckState, lookupPredEntry,
                                     maxDepth);
}

//===----------------------------------------------------------------------===//
// Relational Domain Dispatcher & Octagon Pre-Filter Helper
//===----------------------------------------------------------------------===//

PropertyCheckReport runOctagonNativePropertyChecks(
    const llvm::Module &M,
    llvm::ArrayRef<const llvm::Function *> entryFunctions,
    const llvm::Function *filterFunction,
    llvm::ArrayRef<PropertyKind> properties, bool interprocedural,
    lotus::AliasAnalysisWrapper *aa, const symabs_ai::HeapRegionOracle *oracle,
    const PlasmaPropertyOptions &options) {
  OctagonDomain octDom(nullptr, aa, oracle);
  octDom.setMaxRelationalVars(options.maxRelationalVars);
  return runNativePropertyChecks(M, entryFunctions, filterFunction, octDom,
                                 properties, interprocedural, oracle, &options);
}

std::optional<PropertyCheckReport> dispatchRelationalNativePropertyChecks(
    const llvm::Module &M,
    llvm::ArrayRef<const llvm::Function *> entryFunctions,
    const llvm::Function *filterFunction,
    llvm::ArrayRef<PropertyKind> properties, bool interprocedural,
    lotus::AliasAnalysisWrapper *aa, const symabs_ai::HeapRegionOracle *oracle,
    const PlasmaPropertyOptions &options, llvm::StringRef domSpec) {
  if (domSpec.equals_insensitive("BVSOctagon") ||
      domSpec.equals_insensitive("BVS") ||
      domSpec.equals_insensitive("BVS(OCT)")) {
    OctagonDomain base(nullptr, aa, oracle);
    base.setMaxRelationalVars(options.maxRelationalVars);
    BitVectorSoundDomain<OctagonDomain> dom(std::move(base));
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("BVSFD2Octagon") ||
      domSpec.equals_insensitive("BVSFD4Octagon") ||
      domSpec.equals_insensitive("BVSFD8Octagon") ||
      domSpec.equals_insensitive("BVSFD2") ||
      domSpec.equals_insensitive("BVSFD4") ||
      domSpec.equals_insensitive("BVSFD8") ||
      domSpec.equals_insensitive("BVSFD2(OCT)") ||
      domSpec.equals_insensitive("BVSFD4(OCT)") ||
      domSpec.equals_insensitive("BVSFD8(OCT)")) {
    OctagonDomain base(nullptr, aa, oracle);
    base.setMaxRelationalVars(options.maxRelationalVars);
    if (domSpec.equals_insensitive("BVSFD4Octagon") ||
        domSpec.equals_insensitive("BVSFD4") ||
        domSpec.equals_insensitive("BVSFD4(OCT)")) {
      BitVectorSoundFiniteDisjunctiveDomain<OctagonDomain, 4> dom(
          std::move(base));
      return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                     properties, interprocedural, oracle,
                                     &options);
    }
    if (domSpec.equals_insensitive("BVSFD8Octagon") ||
        domSpec.equals_insensitive("BVSFD8") ||
        domSpec.equals_insensitive("BVSFD8(OCT)")) {
      BitVectorSoundFiniteDisjunctiveDomain<OctagonDomain, 8> dom(
          std::move(base));
      return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                     properties, interprocedural, oracle,
                                     &options);
    }
    BitVectorSoundFiniteDisjunctiveDomain<OctagonDomain, 2> dom(std::move(base));
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("BVSZone")) {
    ZoneDomain base(nullptr, aa, oracle);
    base.setMaxRelationalVars(options.maxRelationalVars);
    BitVectorSoundDomain<ZoneDomain> dom(std::move(base));
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("BVSFD2Zone") ||
      domSpec.equals_insensitive("BVSFD4Zone")) {
    ZoneDomain base(nullptr, aa, oracle);
    base.setMaxRelationalVars(options.maxRelationalVars);
    if (domSpec.equals_insensitive("BVSFD4Zone")) {
      BitVectorSoundFiniteDisjunctiveDomain<ZoneDomain, 4> dom(std::move(base));
      return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                     properties, interprocedural, oracle,
                                     &options);
    }
    BitVectorSoundFiniteDisjunctiveDomain<ZoneDomain, 2> dom(std::move(base));
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("BVME")) {
    const auto endian = M.getDataLayout().isBigEndian()
                            ? BitVectorMemoryEndianness::Big
                            : BitVectorMemoryEndianness::Little;
    BitVectorMemoryEqualityDomain dom(endian);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("BVI")) {
    BitVectorInequalityDomain dom;
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("BVMI")) {
    const auto endian = M.getDataLayout().isBigEndian()
                            ? BitVectorMemoryEndianness::Big
                            : BitVectorMemoryEndianness::Little;
    BitVectorMemoryInequalityDomain dom(endian);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("Octagon")) {
    OctagonDomain dom(nullptr, aa, oracle);
    dom.setMaxRelationalVars(options.maxRelationalVars);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("PackedOctagon")) {
    PackedOctagonDomain dom(nullptr, aa, oracle);
    dom.setMaxPackSize(options.maxPackSize);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("Gauge")) {
    GaugeDomain dom(nullptr, aa, oracle);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("MemoryPackedOctagon")) {
    PackedOctagonDomain poDom(nullptr, aa, oracle);
    poDom.setMaxPackSize(options.maxPackSize);
    MemoryValueDomain<PackedOctagonDomain> dom(std::move(poDom), oracle, aa);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("Zone")) {
    ZoneDomain dom(nullptr, aa, oracle);
    dom.setMaxRelationalVars(options.maxRelationalVars);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("PackedZone")) {
    PackedZoneDomain dom(nullptr, aa, oracle);
    dom.setMaxPackSize(options.maxPackSize);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  if (domSpec.equals_insensitive("MemoryPackedZone")) {
    PackedZoneDomain pzDom(nullptr, aa, oracle);
    pzDom.setMaxPackSize(options.maxPackSize);
    MemoryValueDomain<PackedZoneDomain> dom(std::move(pzDom), oracle, aa);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, interprocedural, oracle,
                                   &options);
  }
  return std::nullopt;
}

} // namespace detail
} // namespace plasma
} // namespace lotus
