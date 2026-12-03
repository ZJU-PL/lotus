//===-- Verification/Plasma/Domain/Core/MemoryValueDomain.h -----------------===//
//
// Reusable Relational Memory Functor (modeled on IKOS `memory::ValueDomain`
// and Crab `region_domain` / `array_adaptive`).
//
// Lifts exact singleton memory cells `(regionId, offset, size, type)` into
// first-class synthetic `llvm::Value*` tokens tracked directly inside any
// relational or numeric `BaseDomainT` (`PackedOctagonDomain`, `OctagonDomain`,
// `IntervalDomain`, `SplitWrappedIntervalDomain`, `OctagonSplitWrappedDomain`,
// etc.), paired with:
//   - `RegionMemoryMap` (cell-relocating `copyRange` memcpy/memmove, IKOS
//     safe/unsafe split `memsetRange`, stride-aware `weakUpdateRangeWithStride`,
//     sound adaptive smashing)
//   - `RegionPointerSetMap` (IKOS `MemLocToPointerSet` fallback joining all
//     pointers ever written to a memory region)
//   - Targeted atomic invalidation (`getTargetedAtomicWrite`), so `atomicrmw`
//     and `cmpxchg` invalidate ONLY the targeted region(s) instead of wiping
//     unrelated stack allocas.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Operator.h"
#include "llvm/IR/Value.h"

#include "Verification/Plasma/Support/BlockTransferPolicy.h"
#include "Verification/Plasma/Support/Transition.h"
#include "Verification/Plasma/Domain/Core/AbstractDomain.h"
#include "Verification/Plasma/Domain/Core/DomainTransform.h"
#include "Verification/Plasma/Domain/Primitives/IntervalValue.h"
#include "Verification/Plasma/Domain/Primitives/LinearConstraints.h"
#include "Verification/Plasma/Domain/Primitives/MachineInteger.h"
#include "Verification/Plasma/Domain/Primitives/MemoryEffects.h"
#include "Verification/Plasma/Domain/Primitives/PointerAbstractValue.h"
#include "Verification/Plasma/Memory/HeapRegionOracle.h"
#include "Verification/Plasma/Memory/RegionMemoryMap.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace lotus {
class AliasAnalysisWrapper;
namespace plasma {

/// Companion `MemLocToPointerSet` fallback map (IKOS style) tracking the join
/// of all `PointerAbstractValue`s ever written to each region once initialized.
using RegionPointerSetMap =
    symabs_ai::RegionSummaryFallback<PointerAbstractValue, PointerRegionOps>;

/// Canonical key for a typed memory cell lifted into the base relational store.
struct MemoryCellKey {
  RegionKey region;
  llvm::Type *type = nullptr;

  bool operator==(const MemoryCellKey &other) const {
    return region == other.region && type == other.type;
  }
  bool operator!=(const MemoryCellKey &other) const {
    return !(*this == other);
  }
  bool operator<(const MemoryCellKey &other) const {
    return std::tie(region, type) < std::tie(other.region, other.type);
  }
};

/// Lightweight synthetic `llvm::Value` representing a lifted memory cell inside
/// any `llvm::Value*`-keyed relational or numeric abstract domain.
///
/// Uses `llvm::Value::MemoryDefVal` so `isa<Constant>`, `isa<Instruction>`,
/// `isa<Argument>`, `isa<BasicBlock>`, and `isa<GlobalValue>` are all false,
/// while `getType()` exposes the exact LLVM cell type.
class SyntheticCellValue final : public llvm::Value {
public:
  SyntheticCellValue(llvm::Type *ty, RegionKey key)
      : llvm::Value(ty, llvm::Value::MemoryDefVal), key_(key) {}
  ~SyntheticCellValue() = default;

  const RegionKey &regionKey() const { return key_; }

private:
  RegionKey key_;
};

/// Canonical pool owning stable `SyntheticCellValue` tokens keyed by
/// `MemoryCellKey`. Held via `std::shared_ptr` by both `MemoryValueDomain` and
/// `MemoryValueState` so synthetic `const llvm::Value*` pointers always outlive
/// every state referencing them.
class SyntheticCellPool {
public:
  const llvm::Value *getOrCreate(const RegionKey &key, llvm::Type *ty) {
    if (!key.isValid() || !ty || !ty->isFirstClassType())
      return nullptr;
    std::lock_guard<std::mutex> lock(mutex_);
    const MemoryCellKey cellKey{key, ty};
    auto it = cells_.find(cellKey);
    if (it != cells_.end())
      return it->second.get();
    auto cell = std::make_unique<SyntheticCellValue>(ty, key);
    const llvm::Value *ptr = cell.get();
    reverse_[ptr] = cellKey;
    cells_.emplace(cellKey, std::move(cell));
    return ptr;
  }

  const llvm::Value *find(const RegionKey &key, llvm::Type *ty) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = cells_.find(MemoryCellKey{key, ty});
    return it == cells_.end() ? nullptr : it->second.get();
  }

  std::optional<MemoryCellKey> lookupKey(const llvm::Value *v) const {
    if (!v)
      return std::nullopt;
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = reverse_.find(v);
    if (it == reverse_.end())
      return std::nullopt;
    return it->second;
  }

  bool isSyntheticCell(const llvm::Value *v) const {
    if (!v)
      return false;
    std::lock_guard<std::mutex> lock(mutex_);
    return reverse_.count(v) != 0;
  }

private:
  mutable std::mutex mutex_;
  std::map<MemoryCellKey, std::unique_ptr<SyntheticCellValue>> cells_;
  std::unordered_map<const llvm::Value *, MemoryCellKey> reverse_;
};

namespace memory_value_detail {

//===----------------------------------------------------------------------===//
// C++17 SFINAE Detection Traits for Generic BaseDomainT Adaptation
//===----------------------------------------------------------------------===//

template <typename T> struct UnwrapOptional { using type = T; };
template <typename T> struct UnwrapOptional<std::optional<T>> {
  using type = T;
};

template <typename T> struct IsStdPair : std::false_type {};
template <typename A, typename B>
struct IsStdPair<std::pair<A, B>> : std::true_type {};

template <typename D, typename = void>
struct HasAssignLinear : std::false_type {};
template <typename D>
struct HasAssignLinear<
    D, std::void_t<decltype(D::assignLinear(
           std::declval<typename D::State &>(),
           std::declval<const llvm::Value *>(),
           std::declval<const LinearExpression &>()))>> : std::true_type {};

template <typename D, typename = void>
struct HasRefineInterval : std::false_type {};
template <typename D>
struct HasRefineInterval<
    D, std::void_t<decltype(D::refineInterval(
           std::declval<typename D::State &>(),
           std::declval<const llvm::Value *>(),
           std::declval<const Interval &>()))>> : std::true_type {};

template <typename D, typename = void>
struct HasQueryInterval : std::false_type {};
template <typename D>
struct HasQueryInterval<
    D, std::void_t<decltype(D::queryInterval(
           std::declval<const typename D::State &>(),
           std::declval<const llvm::Value *>()))>> : std::true_type {};

template <typename D, typename = void>
struct HasQueryPointer : std::false_type {};
template <typename D>
struct HasQueryPointer<
    D, std::void_t<decltype(D::queryPointer(
           std::declval<const typename D::State &>(),
           std::declval<const llvm::Value *>(),
           std::declval<const HeapRegionOracle *>()))>> : std::true_type {};

template <typename D, typename = void>
struct HasQueryDiffBound : std::false_type {};
template <typename D>
struct HasQueryDiffBound<
    D, std::void_t<decltype(D::queryDiffBound(
           std::declval<const typename D::State &>(),
           std::declval<const llvm::Value *>(),
           std::declval<const llvm::Value *>()))>> : std::true_type {};

template <typename D, typename = void>
struct HasResolveOracle : std::false_type {};
template <typename D>
struct HasResolveOracle<
    D, std::void_t<decltype(std::declval<const D &>().resolveOracle(
           std::declval<const llvm::Module *>()))>> : std::true_type {};

template <typename D, typename = void>
struct HasAssumeCondition : std::false_type {};
template <typename D>
struct HasAssumeCondition<
    D, std::void_t<decltype(std::declval<const D &>().assumeCondition(
           std::declval<const typename D::State &>(),
           std::declval<const llvm::Value *>(), std::declval<bool>()))>>
    : std::true_type {};

template <typename D, typename = void>
struct HasFirstAndSecondDomain : std::false_type {};
template <typename D>
struct HasFirstAndSecondDomain<
    D, std::void_t<decltype(std::declval<const D &>().firstDomain()),
                   decltype(std::declval<const D &>().secondDomain())>>
    : std::true_type {};

template <typename D, typename = void> struct HasReduce : std::false_type {};
template <typename D>
struct HasReduce<D, std::void_t<decltype(std::declval<const D &>().reduce(
                        std::declval<typename D::State &>()))>>
    : std::true_type {};

template <typename S, typename = void> struct HasSetBottom : std::false_type {};
template <typename S>
struct HasSetBottom<S, std::void_t<decltype(std::declval<S &>().setBottom(
                           std::declval<bool>()))>> : std::true_type {};

template <typename S, typename = void>
struct HasSetPointer : std::false_type {};
template <typename S>
struct HasSetPointer<
    S, std::void_t<decltype(std::declval<S &>().setPointer(
           std::declval<const llvm::Value *>(),
           std::declval<PointerAbstractValue>()))>> : std::true_type {};

template <typename S, typename = void>
struct HasGetAndSet : std::false_type {};
template <typename S>
struct HasGetAndSet<
    S, std::void_t<decltype(std::declval<const S &>().get(
                       std::declval<const llvm::Value *>())),
                   decltype(std::declval<S &>().set(
                       std::declval<const llvm::Value *>(),
                       UnwrapOptional<decltype(std::declval<const S &>().get(
                           std::declval<const llvm::Value *>()))>::type::top()))>>
    : std::true_type {};

template <typename S, typename = void>
struct HasForgetOrigins : std::false_type {};
template <typename S>
struct HasForgetOrigins<
    S, std::void_t<decltype(std::declval<S &>().forgetOriginRelations(
           std::declval<const llvm::Value *>()))>> : std::true_type {};

template <typename S, typename = void>
struct HasOctagonStateLayout : std::false_type {};
template <typename S>
struct HasOctagonStateLayout<
    S, std::void_t<decltype(std::declval<const S &>().varToIndex()),
                   decltype(std::declval<const S &>().regionToIndex()),
                   decltype(std::declval<const S &>().ptrOffsetToIndex()),
                   decltype(std::declval<const S &>().allocSizeToIndex()),
                   decltype(std::declval<const S &>().closedMatrix().hasNegativeSelfLoop()),
                   decltype(std::declval<const S &>().overflowIntervals()),
                   decltype(std::declval<S &>().setOverflowInterval(
                       std::declval<const llvm::Value *>(),
                       std::declval<Interval>()))>> : std::true_type {};

template <typename S, typename = void>
struct HasPackedOctagonLayout : std::false_type {};
template <typename S>
struct HasPackedOctagonLayout<
    S, std::void_t<decltype(std::declval<S &>().packs()),
                   decltype(std::declval<S &>().packs().findPackId(
                       std::declval<const llvm::Value *>())),
                   decltype(std::declval<S &>().packs().eraseUnary(
                       std::declval<const llvm::Value *>())),
                   decltype(std::declval<S &>().packs().erasePack(
                       std::declval<typename S::PackId>())),
                   decltype(std::declval<const S &>().hasAnyNegativeSelfLoop())>>
    : std::true_type {};

template <typename S, typename = void>
struct HasZoneStateLayout : std::false_type {};
template <typename S>
struct HasZoneStateLayout<
    S, std::void_t<decltype(std::declval<S &>().forgetScalar(
                       std::declval<const llvm::Value *>())),
                   decltype(std::declval<const S &>().closedMatrix().isInfeasible())>>
    : std::true_type {};

template <typename S, typename = void>
struct HasPackedZoneLayout : std::false_type {};
template <typename S>
struct HasPackedZoneLayout<
    S, std::void_t<decltype(std::declval<S &>().packs()),
                   decltype(std::declval<S &>().packs().findPackId(
                       std::declval<const llvm::Value *>())),
                   decltype(std::declval<S &>().packs().eraseUnary(
                       std::declval<const llvm::Value *>())),
                   decltype(std::declval<S &>().packs().erasePack(
                       std::declval<typename S::PackId>())),
                   decltype(std::declval<const S &>().hasAnyInfeasiblePack())>>
    : std::true_type {};

template <typename S, typename = void>
struct HasSplitWrappedKnownBitsPair : std::false_type {};
template <typename S>
struct HasSplitWrappedKnownBitsPair<
    S, std::void_t<decltype(std::declval<S &>().splitWrapped),
                   decltype(std::declval<S &>().knownBits)>> : std::true_type {};

inline int64_t floorHalf64(int64_t x) {
  return x / 2 - ((x < 0 && x % 2 != 0) ? 1 : 0);
}

inline std::optional<int64_t> constantIntValue(const llvm::Value *v) {
  if (!v)
    return std::nullopt;
  if (const auto *ci = llvm::dyn_cast<llvm::ConstantInt>(v)) {
    if (ci->getBitWidth() > 64)
      return std::nullopt;
    return ci->getBitWidth() == 1 ? (ci->isZero() ? int64_t{0} : int64_t{1})
                                  : ci->getSExtValue();
  }
  return std::nullopt;
}

inline bool isFunctionLocalValue(const llvm::Function *F,
                                 const llvm::Value *v) {
  if (!F || !v)
    return false;
  if (const auto *I = llvm::dyn_cast<llvm::Instruction>(v))
    return I->getFunction() == F;
  if (const auto *A = llvm::dyn_cast<llvm::Argument>(v))
    return A->getParent() == F;
  if (const auto *BB = llvm::dyn_cast<llvm::BasicBlock>(v))
    return BB->getParent() == F;
  return false;
}

inline llvm::BasicBlock::const_iterator
segmentBegin(const llvm::BasicBlock *bb,
             const llvm::Instruction *segmentStart) {
  if (segmentStart)
    return segmentStart->getIterator();
  auto it = bb->begin();
  while (it != bb->end() && llvm::isa<llvm::PHINode>(&*it))
    ++it;
  return it;
}

/// Extract guaranteed byte stride of dynamic GEP indices rooted at a fixed-base
/// object (returns 0 if stride cannot be soundly guaranteed).
inline uint64_t extractGepStride(const llvm::Value *ptr,
                                 const llvm::DataLayout &dl,
                                 const llvm::Value *&rootOut) {
  rootOut = ptr ? ptr->stripPointerCasts() : nullptr;
  const auto *gep = llvm::dyn_cast_or_null<llvm::GEPOperator>(rootOut);
  if (!gep)
    return 0;

  auto gcd64 = [](uint64_t a, uint64_t b) {
    while (b != 0) {
      uint64_t t = a % b;
      a = b;
      b = t;
    }
    return a;
  };

  llvm::Type *curTy = gep->getSourceElementType();
  uint64_t strideGcd = 0;
  bool hasDynamic = false;
  for (unsigned i = 0, e = gep->getNumIndices(); i < e; ++i) {
    const llvm::Value *idx = gep->getOperand(1 + i);
    if (i == 0) {
      if (!curTy || !curTy->isSized())
        return 0;
      const llvm::TypeSize ts = dl.getTypeAllocSize(curTy);
      if (ts.isScalable())
        return 0;
      if (!llvm::isa<llvm::ConstantInt>(idx)) {
        hasDynamic = true;
        strideGcd = strideGcd == 0 ? ts.getFixedSize()
                                   : gcd64(strideGcd, ts.getFixedSize());
      }
      continue;
    }
    if (auto *st = llvm::dyn_cast<llvm::StructType>(curTy)) {
      const auto *ci = llvm::dyn_cast<llvm::ConstantInt>(idx);
      if (!ci || !st->isSized())
        return 0;
      const unsigned fieldIdx = static_cast<unsigned>(ci->getZExtValue());
      if (fieldIdx >= st->getNumElements())
        return 0;
      curTy = st->getElementType(fieldIdx);
    } else if (auto *at = llvm::dyn_cast<llvm::ArrayType>(curTy)) {
      curTy = at->getElementType();
      if (!curTy || !curTy->isSized())
        return 0;
      const llvm::TypeSize ts = dl.getTypeAllocSize(curTy);
      if (ts.isScalable())
        return 0;
      if (!llvm::isa<llvm::ConstantInt>(idx)) {
        hasDynamic = true;
        strideGcd = strideGcd == 0 ? ts.getFixedSize()
                                   : gcd64(strideGcd, ts.getFixedSize());
      }
    } else if (auto *vt = llvm::dyn_cast<llvm::VectorType>(curTy)) {
      curTy = vt->getElementType();
      if (!curTy || !curTy->isSized())
        return 0;
      const llvm::TypeSize ts = dl.getTypeAllocSize(curTy);
      if (ts.isScalable())
        return 0;
      if (!llvm::isa<llvm::ConstantInt>(idx)) {
        hasDynamic = true;
        strideGcd = strideGcd == 0 ? ts.getFixedSize()
                                   : gcd64(strideGcd, ts.getFixedSize());
      }
    } else {
      return 0;
    }
  }

  const llvm::Value *basePtr = gep->getPointerOperand()->stripPointerCasts();
  if (llvm::isa<llvm::GEPOperator>(basePtr)) {
    const llvm::Value *innerRoot = nullptr;
    const uint64_t baseStride = extractGepStride(basePtr, dl, innerRoot);
    rootOut = innerRoot;
    if (baseStride == 0) {
      // Check if base GEP had any dynamic index; if so, stride is unknown.
      const auto *baseGep = llvm::cast<llvm::GEPOperator>(basePtr);
      for (unsigned i = 0, e = baseGep->getNumIndices(); i < e; ++i) {
        if (!llvm::isa<llvm::ConstantInt>(baseGep->getOperand(1 + i)))
          return 0;
      }
    } else {
      hasDynamic = true;
      strideGcd = strideGcd == 0 ? baseStride : gcd64(strideGcd, baseStride);
    }
  } else {
    rootOut = basePtr;
  }

  return hasDynamic ? strideGcd : 0;
}

/// Soundly forget scalar variable \p v from any supported Plasma base state.
template <typename StateT>
void forgetScalarInState(StateT &state, const llvm::Value *v) {
  if (!v)
    return;
  if constexpr (IsStdPair<StateT>::value) {
    forgetScalarInState(state.first, v);
    forgetScalarInState(state.second, v);
  } else if constexpr (HasSplitWrappedKnownBitsPair<StateT>::value) {
    forgetScalarInState(state.splitWrapped, v);
    forgetScalarInState(state.knownBits, v);
  } else if constexpr (HasPackedOctagonLayout<StateT>::value) {
    if (state.isBottom())
      return;
    state.packs().eraseUnary(v);
    auto packIdOpt = state.packs().findPackId(v);
    if (!packIdOpt)
      return;
    const auto packId = *packIdOpt;
    const auto *entry = state.packs().getPackEntry(packId);
    if (!entry || !entry->domain)
      return;
    const auto &dom = *entry->domain;
    const auto &closed = dom.closedMatrix();
    if (closed.hasNegativeSelfLoop()) {
      state.setBottom(true);
      return;
    }
    std::vector<std::pair<const llvm::Value *, std::size_t>> rem;
    rem.reserve(dom.indexToVar.size());
    for (std::size_t i = 0; i < dom.indexToVar.size(); ++i) {
      if (dom.indexToVar[i] != nullptr && dom.indexToVar[i] != v)
        rem.emplace_back(dom.indexToVar[i], i);
    }
    if (rem.empty()) {
      state.packs().erasePack(packId);
    } else if (rem.size() == 1) {
      const std::size_t idx = rem[0].second;
      std::optional<int64_t> lo, hi;
      if (auto l = closed.get(2 * idx, 2 * idx + 1))
        lo = -floorHalf64(*l);
      if (auto h = closed.get(2 * idx + 1, 2 * idx))
        hi = floorHalf64(*h);
      Interval iv =
          (lo && hi && *lo > *hi) ? Interval::bottom() : Interval{lo, hi, false};
      state.packs().erasePack(packId);
      if (iv.isBottom())
        state.setBottom(true);
      else if (!iv.isTop())
        state.packs().setUnary(rem[0].first, iv);
    } else {
      using PackT = typename std::remove_const<
          typename StateT::PackPtr::element_type>::type;
      PackT sub(rem.size());
      std::vector<std::size_t> copy(2 * rem.size(), closed.dim());
      std::vector<const llvm::Value *> varList;
      varList.reserve(rem.size());
      for (std::size_t k = 0; k < rem.size(); ++k) {
        sub.varToIndex[rem[k].first] = k;
        sub.indexToVar[k] = rem[k].first;
        varList.push_back(rem[k].first);
        copy[2 * k] = 2 * rem[k].second;
        copy[2 * k + 1] = 2 * rem[k].second + 1;
      }
      sub.matrix = closed.rearrange(copy);
      sub.isClosed = true;
      sub.matrix.shrinkToFit();
      state.packs().replacePackWithComponents(
          packId,
          {{std::move(varList), std::make_shared<const PackT>(std::move(sub))}});
    }
  } else if constexpr (HasPackedZoneLayout<StateT>::value) {
    if (state.isBottom())
      return;
    state.packs().eraseUnary(v);
    auto packIdOpt = state.packs().findPackId(v);
    if (!packIdOpt)
      return;
    const auto packId = *packIdOpt;
    const auto *entry = state.packs().getPackEntry(packId);
    if (!entry || !entry->domain)
      return;
    const auto &dom = *entry->domain;
    const auto &closed = dom.closedMatrix();
    if (closed.isInfeasible()) {
      state.setBottom(true);
      return;
    }
    std::vector<std::pair<const llvm::Value *, std::size_t>> rem;
    rem.reserve(dom.indexToVar.size());
    for (std::size_t i = 0; i < dom.indexToVar.size(); ++i) {
      if (dom.indexToVar[i] != nullptr && dom.indexToVar[i] != v)
        rem.emplace_back(dom.indexToVar[i], i);
    }
    if (rem.empty()) {
      state.packs().erasePack(packId);
    } else if (rem.size() == 1) {
      const std::size_t idx = rem[0].second;
      const auto lo = closed.getLo(idx);
      const auto hi = closed.getHi(idx);
      Interval iv =
          (lo && hi && *lo > *hi) ? Interval::bottom() : Interval{lo, hi, false};
      state.packs().erasePack(packId);
      if (iv.isBottom())
        state.setBottom(true);
      else if (!iv.isTop())
        state.packs().setUnary(rem[0].first, iv);
    } else {
      using PackT = typename std::remove_const<
          typename StateT::PackPtr::element_type>::type;
      PackT sub(rem.size());
      std::vector<std::size_t> copy(rem.size(), closed.numVars());
      std::vector<const llvm::Value *> varList;
      varList.reserve(rem.size());
      for (std::size_t k = 0; k < rem.size(); ++k) {
        sub.varToIndex[rem[k].first] = k;
        sub.indexToVar[k] = rem[k].first;
        varList.push_back(rem[k].first);
        copy[k] = rem[k].second;
      }
      sub.matrix = closed.rearrange(copy);
      sub.isClosed = sub.matrix.isSparseClosed();
      sub.matrix.shrinkToFit();
      state.packs().replacePackWithComponents(
          packId,
          {{std::move(varList), std::make_shared<const PackT>(std::move(sub))}});
    }
  } else if constexpr (HasZoneStateLayout<StateT>::value) {
    state.forgetScalar(v);
  } else if constexpr (HasOctagonStateLayout<StateT>::value) {
    if (state.isBottom())
      return;
    if (state.getOverflowInterval(v).has_value())
      state.setOverflowInterval(v, Interval::top());
    auto vars = state.varToIndex();
    auto found = vars.find(v);
    if (found == vars.end())
      return;
    auto matrix = state.closedMatrix();
    matrix.relaxVarInPlace(found->second);
    vars.erase(found);
    StateT rebuilt(std::move(vars), state.regionToIndex(),
                   state.ptrOffsetToIndex(), state.allocSizeToIndex(),
                   std::move(matrix));
    rebuilt.compactUnconstrainedVars();
    for (const auto &entry : state.memory())
      rebuilt.setMemory(entry.first, entry.second);
    rebuilt.regionMemory() = state.regionMemory();
    rebuilt.pointerRegionMemory() = state.pointerRegionMemory();
    rebuilt.pointers() = state.pointers();
    rebuilt.zeroInitRegions() = state.zeroInitRegions();
    for (const auto &entry : state.overflowIntervals()) {
      if (!rebuilt.varToIndex().count(entry.first))
        rebuilt.setOverflowInterval(entry.first, entry.second);
    }
    state = std::move(rebuilt);
  } else if constexpr (HasGetAndSet<StateT>::value) {
    using ValT = typename UnwrapOptional<decltype(state.get(v))>::type;
    state.set(v, ValT::top());
    if constexpr (HasForgetOrigins<StateT>::value)
      state.forgetOriginRelations(v);
  }
}

template <typename StateT>
void setPointerInState(StateT &state, const llvm::Value *v,
                       const PointerAbstractValue &pv) {
  if (!v)
    return;
  if constexpr (IsStdPair<StateT>::value) {
    setPointerInState(state.first, v, pv);
    setPointerInState(state.second, v, pv);
  } else if constexpr (HasSplitWrappedKnownBitsPair<StateT>::value) {
    setPointerInState(state.splitWrapped, v, pv);
  } else if constexpr (HasSetPointer<StateT>::value) {
    state.setPointer(v, pv);
  }
}

template <typename DomainT>
Interval queryIntervalInDomain(const typename DomainT::State &state,
                               const llvm::Value *v) {
  if (!v)
    return Interval::top();
  if (auto c = constantIntValue(v))
    return Interval::point(*c);
  if constexpr (HasQueryInterval<DomainT>::value) {
    return DomainT::queryInterval(state, v);
  } else {
    (void)state;
    return Interval::top();
  }
}

template <typename DomainT>
PointerAbstractValue queryPointerInDomain(const typename DomainT::State &state,
                                          const llvm::Value *v,
                                          const HeapRegionOracle *oracle) {
  if (!v || !v->getType()->isPointerTy())
    return PointerAbstractValue::top();
  if constexpr (HasQueryPointer<DomainT>::value) {
    return DomainT::queryPointer(state, v, oracle);
  } else {
    (void)state;
    (void)oracle;
    return PointerAbstractValue::top();
  }
}

template <typename DomainT>
void refineIntervalInDomain(const DomainT &dom, typename DomainT::State &state,
                            const llvm::Value *v, const Interval &iv) {
  if (!v || iv.isTop())
    return;
  if constexpr (HasFirstAndSecondDomain<DomainT>::value) {
    refineIntervalInDomain(dom.firstDomain(), state.first, v, iv);
    refineIntervalInDomain(dom.secondDomain(), state.second, v, iv);
    if constexpr (HasReduce<DomainT>::value)
      dom.reduce(state);
  } else if constexpr (HasRefineInterval<DomainT>::value) {
    DomainT::refineInterval(state, v, iv);
  } else if constexpr (HasSplitWrappedKnownBitsPair<
                           typename DomainT::State>::value) {
    if (v->getType()->isIntegerTy()) {
      const unsigned bits = v->getType()->getIntegerBitWidth();
      if (bits >= 1 && bits <= 64) {
        auto cr = machine_integer::toRange(iv, bits);
        auto sw = decltype(state.splitWrapped.get(v))::value_type::
            fromConstantRange(cr);
        auto cur = state.splitWrapped.get(v);
        state.splitWrapped.set(v, cur ? cur->meet(sw) : sw);
      }
    }
  } else {
    (void)dom;
    (void)state;
  }
}

/// Assign `dst := src` inside `BaseDomainT`, preserving exact relational
/// equality (`dst == src`) whenever `BaseDomainT` (or a component of a
/// `ReducedDomainProduct`) supports `assignLinear`.
template <typename DomainT>
void assignValueInDomain(const DomainT &dom, typename DomainT::State &state,
                         const llvm::Value *dst, const llvm::Value *src) {
  if (!dst || !src || dst == src)
    return;
  if (!dst->getType()->isIntegerTy() ||
      dst->getType()->getIntegerBitWidth() > 64) {
    forgetScalarInState(state, dst);
    return;
  }
  if constexpr (HasFirstAndSecondDomain<DomainT>::value) {
    assignValueInDomain(dom.firstDomain(), state.first, dst, src);
    assignValueInDomain(dom.secondDomain(), state.second, dst, src);
    if constexpr (HasReduce<DomainT>::value)
      dom.reduce(state);
  } else if constexpr (HasAssignLinear<DomainT>::value) {
    if (src->getType()->isIntegerTy() &&
        src->getType()->getIntegerBitWidth() <= 64) {
      LinearExpression expr;
      if (auto c = constantIntValue(src)) {
        expr.constant = *c;
      } else if (!llvm::isa<llvm::Constant>(src)) {
        expr.terms[src] = 1;
      } else {
        forgetScalarInState(state, dst);
        refineIntervalInDomain(dom, state, dst,
                               queryIntervalInDomain<DomainT>(state, src));
        return;
      }
      DomainT::assignLinear(state, dst, expr);
      return;
    }
    forgetScalarInState(state, dst);
    refineIntervalInDomain(dom, state, dst,
                           queryIntervalInDomain<DomainT>(state, src));
  } else {
    const Interval iv = queryIntervalInDomain<DomainT>(state, src);
    forgetScalarInState(state, dst);
    refineIntervalInDomain(dom, state, dst, iv);
  }
}

/// Query tightest known upper bound `c` for `v1 - v2 <= c` in `BaseDomainT`.
template <typename DomainT>
std::optional<int64_t> queryDiffBoundInDomain(
    const typename DomainT::State &state, const llvm::Value *v1,
    const llvm::Value *v2) {
  if (!v1 || !v2)
    return std::nullopt;
  if (v1 == v2)
    return int64_t{0};
  if constexpr (HasQueryDiffBound<DomainT>::value) {
    return DomainT::queryDiffBound(state, v1, v2);
  } else if constexpr (HasOctagonStateLayout<typename DomainT::State>::value) {
    if (state.isBottom() || state.hasNegativeSelfLoop())
      return std::nullopt;
    auto it1 = state.varToIndex().find(v1);
    auto it2 = state.varToIndex().find(v2);
    if (it1 != state.varToIndex().end() && it2 != state.varToIndex().end()) {
      const auto &closed = state.closedMatrix();
      // Matrix entry (src, dst) stores sign(dst)*v_dst - sign(src)*v_src <= c.
      // For v1 - v2 <= c: dst = 2*idx1 (+v1), src = 2*idx2 (+v2).
      if (auto edge = closed.get(2 * it2->second, 2 * it1->second))
        return *edge;
    }
    const Interval diff = queryIntervalInDomain<DomainT>(state, v1).subtract(
        queryIntervalInDomain<DomainT>(state, v2));
    return diff.hi;
  } else if constexpr (HasFirstAndSecondDomain<DomainT>::value) {
    using D1 = typename std::decay<
        decltype(std::declval<const DomainT &>().firstDomain())>::type;
    using D2 = typename std::decay<
        decltype(std::declval<const DomainT &>().secondDomain())>::type;
    auto b1 = queryDiffBoundInDomain<D1>(state.first, v1, v2);
    auto b2 = queryDiffBoundInDomain<D2>(state.second, v1, v2);
    if (b1 && b2)
      return std::min(*b1, *b2);
    return b1 ? b1 : b2;
  } else {
    const Interval diff = queryIntervalInDomain<DomainT>(state, v1).subtract(
        queryIntervalInDomain<DomainT>(state, v2));
    return diff.hi;
  }
}

} // namespace memory_value_detail

//===----------------------------------------------------------------------===//
// MemoryValueState
//===----------------------------------------------------------------------===//

template <typename BaseStateT> struct MemoryValueState {
  using BaseState = BaseStateT;
  using IntervalRegionMap = RegionMemoryMap<Interval, IntervalRegionOps>;
  using PointerRegionMap =
      RegionMemoryMap<PointerAbstractValue, PointerRegionOps>;

  bool isBottom_ = false;
  BaseStateT base;
  IntervalRegionMap intervalMemory;
  PointerRegionMap pointerMemory;
  RegionPointerSetMap pointerSets;
  std::unordered_map<const llvm::Value *, PointerAbstractValue> pointers;
  std::set<uint32_t> zeroInitRegions;
  std::map<MemoryCellKey, const llvm::Value *> activeCells;
  std::shared_ptr<SyntheticCellPool> cellPool;

  MemoryValueState() = default;
  explicit MemoryValueState(bool isBot) : isBottom_(isBot) {}
  MemoryValueState(BaseStateT b, std::shared_ptr<SyntheticCellPool> pool)
      : isBottom_(false), base(std::move(b)), cellPool(std::move(pool)) {}

  bool isBottom() const { return isBottom_; }
  void setBottom(bool b) {
    isBottom_ = b;
    if (isBottom_) {
      if constexpr (memory_value_detail::HasSetBottom<BaseStateT>::value)
        base.setBottom(true);
      intervalMemory.clear();
      pointerMemory.clear();
      pointerSets.clear();
      pointers.clear();
      zeroInitRegions.clear();
      activeCells.clear();
    }
  }

  std::optional<PointerAbstractValue> getPointer(const llvm::Value *v) const {
    auto it = pointers.find(v);
    if (it == pointers.end())
      return std::nullopt;
    return it->second;
  }

  void setPointer(const llvm::Value *v, PointerAbstractValue pv) {
    if (!v || isBottom_)
      return;
    if (pv.isBottom()) {
      setBottom(true);
      return;
    }
    if (pv.isTop())
      pointers.erase(v);
    else
      pointers[v] = std::move(pv);
  }

  bool operator==(const MemoryValueState &other) const {
    if (isBottom_ != other.isBottom_)
      return false;
    if (isBottom_)
      return true;
    return base == other.base && intervalMemory == other.intervalMemory &&
           pointerMemory == other.pointerMemory &&
           pointerSets == other.pointerSets && pointers == other.pointers &&
           zeroInitRegions == other.zeroInitRegions &&
           activeCells == other.activeCells;
  }
  bool operator!=(const MemoryValueState &other) const {
    return !(*this == other);
  }
};

//===----------------------------------------------------------------------===//
// MemoryValueDomain<BaseDomainT>
//===----------------------------------------------------------------------===//

/// Reusable relational memory domain functor lifting exact memory cells into
/// synthetic `llvm::Value*` tokens tracked by `BaseDomainT`, paired with
/// `RegionMemoryMap` intrinsics/strided writes, `RegionPointerSetMap`
/// (`MemLocToPointerSet`), and targeted atomic invalidation.
template <typename BaseDomainT>
class MemoryValueDomain final
    : public AbstractDomain<Transition,
                            MemoryValueState<typename BaseDomainT::State>> {
public:
  using BaseDomain = BaseDomainT;
  using BaseState = typename BaseDomainT::State;
  using State = MemoryValueState<BaseState>;

  MemoryValueDomain()
      : ownedBase_(std::in_place), base_(&*ownedBase_),
        cellPool_(std::make_shared<SyntheticCellPool>()) {}

  explicit MemoryValueDomain(BaseDomainT baseDomain,
                             const HeapRegionOracle *oracle = nullptr,
                             lotus::AliasAnalysisWrapper *aa = nullptr)
      : ownedBase_(std::move(baseDomain)), base_(&*ownedBase_), oracle_(oracle),
        aliasAnalysis_(aa), cellPool_(std::make_shared<SyntheticCellPool>()) {}

  explicit MemoryValueDomain(const BaseDomainT *baseDomain,
                             const HeapRegionOracle *oracle = nullptr,
                             lotus::AliasAnalysisWrapper *aa = nullptr)
      : ownedBase_(baseDomain ? std::nullopt : std::optional<BaseDomainT>(std::in_place)),
        base_(baseDomain ? baseDomain : &*ownedBase_), oracle_(oracle),
        aliasAnalysis_(aa), cellPool_(std::make_shared<SyntheticCellPool>()) {}

  MemoryValueDomain(const MemoryValueDomain &other)
      : ownedBase_(other.ownedBase_),
        base_(ownedBase_ ? &*ownedBase_ : other.base_), oracle_(other.oracle_),
        aliasAnalysis_(other.aliasAnalysis_),
        blockTransferPolicy_(other.blockTransferPolicy_),
        cellPool_(other.cellPool_) {}

  MemoryValueDomain(MemoryValueDomain &&other) noexcept
      : ownedBase_(std::move(other.ownedBase_)),
        base_(ownedBase_ ? &*ownedBase_ : other.base_), oracle_(other.oracle_),
        aliasAnalysis_(other.aliasAnalysis_),
        blockTransferPolicy_(other.blockTransferPolicy_),
        cellPool_(std::move(other.cellPool_)) {}

  MemoryValueDomain &operator=(const MemoryValueDomain &other) {
    if (this != &other) {
      ownedBase_ = other.ownedBase_;
      base_ = ownedBase_ ? &*ownedBase_ : other.base_;
      oracle_ = other.oracle_;
      aliasAnalysis_ = other.aliasAnalysis_;
      blockTransferPolicy_ = other.blockTransferPolicy_;
      cellPool_ = other.cellPool_;
      ownedOracle_.reset();
      ownedOracleModule_ = nullptr;
    }
    return *this;
  }

  MemoryValueDomain &operator=(MemoryValueDomain &&other) noexcept {
    if (this != &other) {
      ownedBase_ = std::move(other.ownedBase_);
      base_ = ownedBase_ ? &*ownedBase_ : other.base_;
      oracle_ = other.oracle_;
      aliasAnalysis_ = other.aliasAnalysis_;
      blockTransferPolicy_ = other.blockTransferPolicy_;
      cellPool_ = std::move(other.cellPool_);
      ownedOracle_.reset();
      ownedOracleModule_ = nullptr;
    }
    return *this;
  }

  const BaseDomainT &baseDomain() const { return *base_; }

  void setRegionOracle(const HeapRegionOracle *oracle) { oracle_ = oracle; }
  const HeapRegionOracle *getRegionOracle() const { return oracle_; }

  void setAliasAnalysis(lotus::AliasAnalysisWrapper *aa) {
    aliasAnalysis_ = aa;
    ownedOracle_.reset();
    ownedOracleModule_ = nullptr;
  }
  lotus::AliasAnalysisWrapper *getAliasAnalysis() const {
    return aliasAnalysis_;
  }

  void setBlockTransferPolicy(const BlockTransferPolicy *policy) {
    blockTransferPolicy_ = policy;
  }
  const BlockTransferPolicy *getBlockTransferPolicy() const {
    return blockTransferPolicy_;
  }

  const std::shared_ptr<SyntheticCellPool> &cellPool() const {
    return cellPool_;
  }

  const HeapRegionOracle *resolveOracle(const llvm::Module *M) const {
    if (oracle_)
      return oracle_;
    if constexpr (memory_value_detail::HasResolveOracle<BaseDomainT>::value) {
      if (const HeapRegionOracle *baseOracle = base_->resolveOracle(M))
        return baseOracle;
    }
    if (!M)
      return nullptr;
    if (ownedOracle_ && ownedOracleModule_ == M)
      return ownedOracle_.get();
    ownedOracle_ = std::make_shared<HeapRegionOracle>(*M, aliasAnalysis_);
    ownedOracleModule_ = M;
    return ownedOracle_.get();
  }

  //===--------------------------------------------------------------------===//
  // AbstractDomain Lattice Operations
  //===--------------------------------------------------------------------===//

  State top() const override { return State(base_->top(), cellPool_); }

  State bottom() const override {
    State s(true);
    s.base = base_->bottom();
    s.cellPool = cellPool_;
    return s;
  }

  bool isBottom(const State &s) const override {
    return s.isBottom_ || base_->isBottom(s.base);
  }

  bool isTop(const State &s) const override {
    if (isBottom(s))
      return false;
    return base_->isTop(s.base) && s.intervalMemory.empty() &&
           s.pointerMemory.empty() && s.pointerSets.empty() &&
           s.pointers.empty() && s.zeroInitRegions.empty();
  }

  bool leq(const State &a, const State &b) const override {
    if (isBottom(a))
      return true;
    if (isBottom(b))
      return false;
    if (!base_->leq(a.base, b.base))
      return false;
    if (!a.intervalMemory.leq(b.intervalMemory))
      return false;
    if (!a.pointerMemory.leq(b.pointerMemory))
      return false;
    if (!a.pointerSets.leq(b.pointerSets))
      return false;
    for (const auto &kv : b.pointers) {
      const PointerAbstractValue pa =
          a.getPointer(kv.first).value_or(PointerAbstractValue::top());
      if (!pa.leq(kv.second))
        return false;
    }
    for (uint32_t z : b.zeroInitRegions) {
      if (a.zeroInitRegions.count(z) == 0)
        return false;
    }
    return true;
  }

  State join(const State &a, const State &b) const override {
    if (isBottom(a))
      return b;
    if (isBottom(b))
      return a;
    State r(base_->join(a.base, b.base), pickPool(a, b));
    r.intervalMemory = a.intervalMemory;
    r.intervalMemory.joinWith(b.intervalMemory);
    r.pointerMemory = a.pointerMemory;
    r.pointerMemory.joinWith(b.pointerMemory);
    r.pointerSets = a.pointerSets;
    r.pointerSets.joinWith(b.pointerSets);
    for (const auto &kv : a.pointers) {
      auto ob = b.getPointer(kv.first);
      if (!ob)
        continue;
      r.setPointer(kv.first, kv.second.join(*ob));
    }
    for (uint32_t z : a.zeroInitRegions) {
      if (b.zeroInitRegions.count(z) != 0)
        r.zeroInitRegions.insert(z);
    }
    for (const auto &kv : a.activeCells) {
      auto it = b.activeCells.find(kv.first);
      if (it != b.activeCells.end() && it->second == kv.second)
        r.activeCells.emplace(kv.first, kv.second);
    }
    return r;
  }

  State widen(const State &prev, const State &next) const override {
    if (isBottom(next))
      return prev;
    if (isBottom(prev))
      return next;
    State r(base_->widen(prev.base, next.base), pickPool(prev, next));
    r.intervalMemory = prev.intervalMemory;
    r.intervalMemory.widenWith(next.intervalMemory);
    r.pointerMemory = prev.pointerMemory;
    r.pointerMemory.widenWith(next.pointerMemory);
    r.pointerSets = prev.pointerSets;
    r.pointerSets.widenWith(next.pointerSets);
    for (const auto &kv : next.pointers) {
      auto op = prev.getPointer(kv.first);
      if (!op)
        continue;
      r.setPointer(kv.first, op->widen(kv.second));
    }
    for (uint32_t z : prev.zeroInitRegions) {
      if (next.zeroInitRegions.count(z) != 0)
        r.zeroInitRegions.insert(z);
    }
    for (const auto &kv : prev.activeCells) {
      auto it = next.activeCells.find(kv.first);
      if (it != next.activeCells.end() && it->second == kv.second)
        r.activeCells.emplace(kv.first, kv.second);
    }
    return r;
  }

  State
  widenWithThresholds(const State &prev, const State &next,
                      const std::vector<int64_t> &thresholds) const override {
    if (isBottom(next))
      return prev;
    if (isBottom(prev))
      return next;
    if (thresholds.empty())
      return widen(prev, next);
    State r(base_->widenWithThresholds(prev.base, next.base, thresholds),
            pickPool(prev, next));
    r.intervalMemory = prev.intervalMemory;
    r.intervalMemory.widenWithFn(next.intervalMemory,
                                 [&](const Interval &a, const Interval &b) {
                                   return a.widenWithThresholds(b, thresholds);
                                 });
    r.pointerMemory = prev.pointerMemory;
    r.pointerMemory.widenWithFn(
        next.pointerMemory,
        [&](const PointerAbstractValue &a, const PointerAbstractValue &b) {
          return a.widenWithThresholds(b, thresholds);
        });
    r.pointerSets = prev.pointerSets;
    r.pointerSets.widenWithFn(
        next.pointerSets,
        [&](const PointerAbstractValue &a, const PointerAbstractValue &b) {
          return a.widenWithThresholds(b, thresholds);
        });
    for (const auto &kv : next.pointers) {
      auto op = prev.getPointer(kv.first);
      if (!op)
        continue;
      r.setPointer(kv.first, op->widenWithThresholds(kv.second, thresholds));
    }
    for (uint32_t z : prev.zeroInitRegions) {
      if (next.zeroInitRegions.count(z) != 0)
        r.zeroInitRegions.insert(z);
    }
    for (const auto &kv : prev.activeCells) {
      auto it = next.activeCells.find(kv.first);
      if (it != next.activeCells.end() && it->second == kv.second)
        r.activeCells.emplace(kv.first, kv.second);
    }
    return r;
  }

  State meet(const State &a, const State &b) const override {
    if (isBottom(a) || isBottom(b))
      return bottom();
    BaseState metBase = base_->supportsMeet() ? base_->meet(a.base, b.base)
                                              : base_->narrow(a.base, b.base);
    if (base_->isBottom(metBase))
      return bottom();
    State r(std::move(metBase), pickPool(a, b));
    bool hitBottom = false;
    r.intervalMemory = a.intervalMemory;
    r.intervalMemory.meetWithFn(b.intervalMemory,
                                [&](const Interval &x, const Interval &y) {
                                  Interval m = x.intersect(y);
                                  if (m.isBottom())
                                    hitBottom = true;
                                  return m;
                                });
    if (hitBottom)
      return bottom();
    r.pointerMemory = a.pointerMemory;
    r.pointerMemory.meetWithFn(
        b.pointerMemory,
        [&](const PointerAbstractValue &x, const PointerAbstractValue &y) {
          PointerAbstractValue m = x.narrow(y);
          if (m.isBottom())
            hitBottom = true;
          return m;
        });
    if (hitBottom)
      return bottom();
    r.pointerSets = a.pointerSets;
    r.pointerSets.meetWithFn(
        b.pointerSets,
        [&](const PointerAbstractValue &x, const PointerAbstractValue &y) {
          PointerAbstractValue m = x.narrow(y);
          if (m.isBottom())
            hitBottom = true;
          return m;
        });
    if (hitBottom)
      return bottom();
    for (const auto &kv : a.pointers) {
      auto ob = b.getPointer(kv.first);
      PointerAbstractValue pv = ob ? kv.second.narrow(*ob) : kv.second;
      if (pv.isBottom())
        return bottom();
      r.setPointer(kv.first, std::move(pv));
    }
    for (const auto &kv : b.pointers) {
      if (!a.getPointer(kv.first).has_value())
        r.setPointer(kv.first, kv.second);
    }
    r.zeroInitRegions = a.zeroInitRegions;
    r.zeroInitRegions.insert(b.zeroInitRegions.begin(),
                             b.zeroInitRegions.end());
    r.activeCells = a.activeCells;
    for (const auto &kv : b.activeCells)
      r.activeCells.emplace(kv.first, kv.second);
    // Propagate intersected intervalMemory facts into active synthetic tokens.
    for (const auto &kv : r.activeCells) {
      const Interval memIv = r.intervalMemory.lookup(kv.first.region);
      if (!memIv.isTop()) {
        memory_value_detail::refineIntervalInDomain(*base_, r.base, kv.second,
                                                    memIv);
        if (base_->isBottom(r.base))
          return bottom();
      }
    }
    return r;
  }

  bool supportsMeet() const override { return base_->supportsMeet(); }

  State narrow(const State &prev, const State &next) const override {
    if (isBottom(prev) || isBottom(next))
      return bottom();
    BaseState narBase = base_->narrow(prev.base, next.base);
    if (base_->isBottom(narBase))
      return bottom();
    State r(std::move(narBase), pickPool(prev, next));
    bool hitBottom = false;
    r.intervalMemory = prev.intervalMemory;
    r.intervalMemory.narrowWithFn(next.intervalMemory,
                                  [&](const Interval &x, const Interval &y) {
                                    Interval n = x.narrow(y);
                                    if (n.isBottom())
                                      hitBottom = true;
                                    return n;
                                  });
    if (hitBottom)
      return bottom();
    r.pointerMemory = prev.pointerMemory;
    r.pointerMemory.narrowWithFn(
        next.pointerMemory,
        [&](const PointerAbstractValue &x, const PointerAbstractValue &y) {
          PointerAbstractValue n = x.narrow(y);
          if (n.isBottom())
            hitBottom = true;
          return n;
        });
    if (hitBottom)
      return bottom();
    r.pointerSets = prev.pointerSets;
    r.pointerSets.narrowWithFn(
        next.pointerSets,
        [&](const PointerAbstractValue &x, const PointerAbstractValue &y) {
          PointerAbstractValue n = x.narrow(y);
          if (n.isBottom())
            hitBottom = true;
          return n;
        });
    if (hitBottom)
      return bottom();
    for (const auto &kv : prev.pointers) {
      auto on = next.getPointer(kv.first);
      PointerAbstractValue pv = on ? kv.second.narrow(*on) : kv.second;
      if (pv.isBottom())
        return bottom();
      r.setPointer(kv.first, std::move(pv));
    }
    for (const auto &kv : next.pointers) {
      if (!prev.getPointer(kv.first).has_value())
        r.setPointer(kv.first, kv.second);
    }
    r.zeroInitRegions = prev.zeroInitRegions;
    r.zeroInitRegions.insert(next.zeroInitRegions.begin(),
                             next.zeroInitRegions.end());
    r.activeCells = prev.activeCells;
    for (const auto &kv : next.activeCells)
      r.activeCells.emplace(kv.first, kv.second);
    return r;
  }

  State
  narrowWithThresholds(const State &prev, const State &next,
                       const std::vector<int64_t> &thresholds) const override {
    if (isBottom(prev) || isBottom(next))
      return bottom();
    if (thresholds.empty())
      return narrow(prev, next);
    BaseState narBase =
        base_->narrowWithThresholds(prev.base, next.base, thresholds);
    if (base_->isBottom(narBase))
      return bottom();
    State r(std::move(narBase), pickPool(prev, next));
    bool hitBottom = false;
    r.intervalMemory = prev.intervalMemory;
    r.intervalMemory.narrowWithFn(
        next.intervalMemory, [&](const Interval &x, const Interval &y) {
          Interval n = x.narrowWithThresholds(y, thresholds);
          if (n.isBottom())
            hitBottom = true;
          return n;
        });
    if (hitBottom)
      return bottom();
    r.pointerMemory = prev.pointerMemory;
    r.pointerMemory.narrowWithFn(
        next.pointerMemory,
        [&](const PointerAbstractValue &x, const PointerAbstractValue &y) {
          PointerAbstractValue n = x.narrow(y);
          if (!n.isBottom() && !n.isDefinitelyNull()) {
            n.offset = x.offset.narrowWithThresholds(y.offset, thresholds);
            n.allocBytes =
                x.allocBytes.narrowWithThresholds(y.allocBytes, thresholds);
            if (n.offset.isBottom() || n.allocBytes.isBottom())
              n = n.mayBeNull ? PointerAbstractValue::nullPtr()
                              : PointerAbstractValue::bottom();
          }
          if (n.isBottom())
            hitBottom = true;
          return n;
        });
    if (hitBottom)
      return bottom();
    r.pointerSets = prev.pointerSets;
    r.pointerSets.narrowWithFn(
        next.pointerSets,
        [&](const PointerAbstractValue &x, const PointerAbstractValue &y) {
          PointerAbstractValue n = x.narrow(y);
          if (n.isBottom())
            hitBottom = true;
          return n;
        });
    if (hitBottom)
      return bottom();
    for (const auto &kv : prev.pointers) {
      auto on = next.getPointer(kv.first);
      PointerAbstractValue pv = on ? kv.second.narrow(*on) : kv.second;
      if (pv.isBottom())
        return bottom();
      r.setPointer(kv.first, std::move(pv));
    }
    for (const auto &kv : next.pointers) {
      if (!prev.getPointer(kv.first).has_value())
        r.setPointer(kv.first, kv.second);
    }
    r.zeroInitRegions = prev.zeroInitRegions;
    r.zeroInitRegions.insert(next.zeroInitRegions.begin(),
                             next.zeroInitRegions.end());
    r.activeCells = prev.activeCells;
    for (const auto &kv : next.activeCells)
      r.activeCells.emplace(kv.first, kv.second);
    return r;
  }

  bool supportsNarrowing() const override { return base_->supportsNarrowing(); }

  //===--------------------------------------------------------------------===//
  // Forward Transfer & Interprocedural Operations
  //===--------------------------------------------------------------------===//

  State assumeCondition(const State &in, const llvm::Value *condition,
                        bool truthy = true) const {
    if (isBottom(in))
      return bottom();
    State out = in;
    if constexpr (memory_value_detail::HasAssumeCondition<BaseDomainT>::value) {
      out.base = base_->assumeCondition(in.base, condition, truthy);
      if (base_->isBottom(out.base))
        return bottom();
    }
    return out;
  }

  State post(const Transition &t, const State &in) const override {
    if (isBottom(in))
      return bottom();
    if (t.kind != TransitionKind::Edge || !t.source)
      return in;

    State out = in;
    if (!out.cellPool)
      out.cellPool = cellPool_;

    const llvm::BasicBlock *bb = t.source;
    const llvm::Function *F = bb->getParent();
    const llvm::Module *M = F ? F->getParent() : nullptr;
    const HeapRegionOracle *O = resolveOracle(M);
    const llvm::DataLayout *dl = M ? &M->getDataLayout() : nullptr;

    if (blockTransferPolicy_ && blockTransferPolicy_->useBlockWise(bb)) {
      // Conservative block-wise havoc path: delegate scalar havoc to base and
      // invalidate memory if any instruction in the segment writes memory.
      for (auto it = memory_value_detail::segmentBegin(bb, t.segmentStart),
                end = bb->end();
           it != end && &*it != t.stopBefore && !it->isTerminator(); ++it) {
        if (it->mayWriteToMemory()) {
          havocAllMemory(out);
          break;
        }
      }
      out.base = base_->post(t, out.base);
      if (base_->isBottom(out.base))
        return bottom();
      return out;
    }

    const llvm::Instruction *runStart = nullptr;
    auto flushRun = [&](const llvm::Instruction *runEnd) {
      if (!runStart || runStart == runEnd) {
        runStart = nullptr;
        return;
      }
      Transition segT;
      segT.kind = TransitionKind::Edge;
      segT.source = t.source;
      segT.target = nullptr;
      segT.segmentStart = runStart;
      segT.stopBefore = runEnd;
      out.base = base_->post(segT, out.base);
      runStart = nullptr;
    };

    for (auto it = memory_value_detail::segmentBegin(bb, t.segmentStart),
              end = bb->end();
         it != end && &*it != t.stopBefore && !it->isTerminator(); ++it) {
      const llvm::Instruction &inst = *it;
      if (!isInterceptedMemoryInst(inst)) {
        if (!runStart)
          runStart = &inst;
        continue;
      }

      flushRun(&inst);
      if (isBottom(out))
        return bottom();

      transferMemoryInstruction(inst, F, O, dl, out);
      if (isBottom(out))
        return bottom();
    }

    if (runStart) {
      const llvm::Instruction *stop =
          t.stopBefore ? t.stopBefore : bb->getTerminator();
      flushRun(stop);
      if (isBottom(out))
        return bottom();
    }

    // Apply terminator branch condition refinement + incoming PHIs on target.
    if (t.stopBefore == nullptr && t.target != nullptr) {
      Transition termT = t;
      termT.segmentStart = bb->getTerminator();
      termT.stopBefore = nullptr;
      out.base = base_->post(termT, out.base);
      if (base_->isBottom(out.base))
        return bottom();

      // Propagate pointer PHIs at target block entry.
      if (t.landsAtBlockEntry()) {
        std::vector<std::pair<const llvm::Value *, PointerAbstractValue>>
            phiPtrs;
        for (const auto &phi : t.target->phis()) {
          if (!phi.getType()->isPointerTy())
            continue;
          const int idx = phi.getBasicBlockIndex(t.source);
          if (idx < 0)
            continue;
          const llvm::Value *inc =
              phi.getIncomingValue(static_cast<unsigned>(idx));
          phiPtrs.emplace_back(&phi, queryPointer(out, inc, O));
        }
        for (const auto &entry : phiPtrs) {
          out.setPointer(entry.first, entry.second);
          memory_value_detail::setPointerInState(out.base, entry.first,
                                                 entry.second);
        }
      }
    }

    return out;
  }

  State postCall(const Transition &t, const State &callerState) const override {
    if (isBottom(callerState))
      return bottom();

    const llvm::Function *callerFn =
        t.call ? t.call->getFunction()
               : (t.source ? t.source->getParent() : nullptr);
    const llvm::Function *calleeFn = t.callee;
    const llvm::Module *M =
        calleeFn ? calleeFn->getParent()
                 : (callerFn ? callerFn->getParent() : nullptr);
    const HeapRegionOracle *O = resolveOracle(M);

    // Forget caller-private synthetic cells from a temporary copy of base
    // before projecting via baseDomain_.postCall so caller-private cells do
    // not leak into the callee.
    State projected = callerState;
    if (!projected.cellPool)
      projected.cellPool = cellPool_;

    if (O && callerFn) {
      auto isPrivate = [&](uint32_t rid) {
        return O->isStrictlyLocalTo(rid, *callerFn);
      };
      projected.intervalMemory.eraseIf(
          [&](const RegionKey &k) { return isPrivate(k.regionId); });
      projected.pointerMemory.eraseIf(
          [&](const RegionKey &k) { return isPrivate(k.regionId); });
      projected.pointerSets.eraseIf(isPrivate);
      for (auto it = projected.zeroInitRegions.begin();
           it != projected.zeroInitRegions.end();) {
        if (isPrivate(*it))
          it = projected.zeroInitRegions.erase(it);
        else
          ++it;
      }
      for (auto it = projected.activeCells.begin();
           it != projected.activeCells.end();) {
        if (isPrivate(it->first.region.regionId)) {
          memory_value_detail::forgetScalarInState(projected.base, it->second);
          it = projected.activeCells.erase(it);
        } else {
          ++it;
        }
      }
    } else {
      havocAllMemory(projected);
    }

    projected.base = base_->postCall(t, projected.base);
    if (base_->isBottom(projected.base))
      return bottom();

    // Project pointer register map to callee arguments.
    std::unordered_map<const llvm::Value *, PointerAbstractValue> calleePtrs;
    if (t.call && calleeFn) {
      unsigned argIdx = 0;
      for (const auto &arg : calleeFn->args()) {
        if (argIdx >= t.call->arg_size())
          break;
        if (arg.getType()->isPointerTy()) {
          const llvm::Value *actual = t.call->getArgOperand(argIdx);
          PointerAbstractValue pv = queryPointer(callerState, actual, O);
          if (!pv.isTop()) {
            calleePtrs.emplace(&arg, pv);
            memory_value_detail::setPointerInState(projected.base, &arg, pv);
          }
        }
        ++argIdx;
      }
    }
    projected.pointers = std::move(calleePtrs);
    return projected;
  }

  State postReturn(const Transition &t, const State &callerState,
                   const State &calleeSummary) const override {
    if (isBottom(callerState) || isBottom(calleeSummary))
      return bottom();

    const llvm::Function *callerFn =
        t.call ? t.call->getFunction()
               : (t.source ? t.source->getParent() : nullptr);
    const llvm::Function *calleeFn = t.callee;
    const llvm::Module *M =
        calleeFn ? calleeFn->getParent()
                 : (callerFn ? callerFn->getParent() : nullptr);
    const HeapRegionOracle *O = resolveOracle(M);

    // Strip non-strictly-local synthetic cells from callerBase (so stale
    // pre-call global/escaped facts do not override or conflict with callee
    // updates), and strip callee-local allocas from calleeBase (so callee
    // locals never leak into caller).
    BaseState cleanCallerBase = callerState.base;
    BaseState cleanCalleeBase = calleeSummary.base;

    std::map<MemoryCellKey, const llvm::Value *> mergedCells;
    if (O && callerFn) {
      for (const auto &kv : callerState.activeCells) {
        if (O->isStrictlyLocalTo(kv.first.region.regionId, *callerFn)) {
          mergedCells.emplace(kv.first, kv.second);
        } else {
          memory_value_detail::forgetScalarInState(cleanCallerBase, kv.second);
        }
      }
      for (const auto &kv : calleeSummary.activeCells) {
        const uint32_t rid = kv.first.region.regionId;
        const bool isCalleeLocal =
            calleeFn && O->isLocalAllocaOf(rid, *calleeFn);
        const bool isCallerPrivate = O->isStrictlyLocalTo(rid, *callerFn);
        if (isCalleeLocal || isCallerPrivate) {
          memory_value_detail::forgetScalarInState(cleanCalleeBase, kv.second);
        } else {
          mergedCells.emplace(kv.first, kv.second);
        }
      }
    } else {
      for (const auto &kv : callerState.activeCells)
        memory_value_detail::forgetScalarInState(cleanCallerBase, kv.second);
      for (const auto &kv : calleeSummary.activeCells)
        memory_value_detail::forgetScalarInState(cleanCalleeBase, kv.second);
    }

    BaseState mergedBase =
        base_->postReturn(t, cleanCallerBase, cleanCalleeBase);
    if (base_->isBottom(mergedBase))
      return bottom();

    State out(std::move(mergedBase), pickPool(callerState, calleeSummary));
    out.activeCells = std::move(mergedCells);
    out.pointers = callerState.pointers;

    // Combine memory maps: calleeSummary provides shared/escaped/global memory,
    // minus callee-local allocas, plus caller-strictly-local regions restored
    // verbatim from callerState.
    if (O && callerFn) {
      out.intervalMemory = calleeSummary.intervalMemory;
      out.pointerMemory = calleeSummary.pointerMemory;
      out.pointerSets = calleeSummary.pointerSets;
      out.zeroInitRegions = calleeSummary.zeroInitRegions;

      auto dropFromCallee = [&](uint32_t rid) {
        return (calleeFn && O->isLocalAllocaOf(rid, *calleeFn)) ||
               O->isStrictlyLocalTo(rid, *callerFn);
      };
      out.intervalMemory.eraseIf(
          [&](const RegionKey &k) { return dropFromCallee(k.regionId); });
      out.pointerMemory.eraseIf(
          [&](const RegionKey &k) { return dropFromCallee(k.regionId); });
      out.pointerSets.eraseIf(dropFromCallee);
      for (auto it = out.zeroInitRegions.begin();
           it != out.zeroInitRegions.end();) {
        if (dropFromCallee(*it))
          it = out.zeroInitRegions.erase(it);
        else
          ++it;
      }

      std::set<uint32_t> privateRegions;
      for (const auto &kv : callerState.intervalMemory.entries())
        if (O->isStrictlyLocalTo(kv.first.regionId, *callerFn))
          privateRegions.insert(kv.first.regionId);
      for (const auto &kv : callerState.intervalMemory.smashedEntries())
        if (O->isStrictlyLocalTo(kv.first, *callerFn))
          privateRegions.insert(kv.first);
      for (const auto &kv : callerState.pointerMemory.entries())
        if (O->isStrictlyLocalTo(kv.first.regionId, *callerFn))
          privateRegions.insert(kv.first.regionId);
      for (const auto &kv : callerState.pointerMemory.smashedEntries())
        if (O->isStrictlyLocalTo(kv.first, *callerFn))
          privateRegions.insert(kv.first);
      for (const auto &kv : callerState.pointerSets.entries())
        if (O->isStrictlyLocalTo(kv.first, *callerFn))
          privateRegions.insert(kv.first);
      for (uint32_t z : callerState.zeroInitRegions)
        if (O->isStrictlyLocalTo(z, *callerFn))
          privateRegions.insert(z);

      for (uint32_t rid : privateRegions) {
        out.intervalMemory.copyRegionFrom(callerState.intervalMemory, rid);
        out.pointerMemory.copyRegionFrom(callerState.pointerMemory, rid);
        out.pointerSets.copyRegionFrom(callerState.pointerSets, rid);
        if (callerState.zeroInitRegions.count(rid))
          out.zeroInitRegions.insert(rid);
      }
    }

    // Bind returned pointer value at the call site if applicable.
    if (t.call && t.call->getType()->isPointerTy()) {
      out.pointers.erase(t.call);
      if (calleeFn) {
        PointerAbstractValue retPtr = PointerAbstractValue::bottom();
        bool sawRet = false;
        for (const auto &bb : *calleeFn) {
          if (const auto *ret =
                  llvm::dyn_cast<llvm::ReturnInst>(bb.getTerminator())) {
            if (const llvm::Value *rv = ret->getReturnValue()) {
              retPtr = retPtr.join(queryPointer(calleeSummary, rv, O));
              sawRet = true;
            }
          }
        }
        if (sawRet && !retPtr.isBottom()) {
          out.setPointer(t.call, retPtr);
          memory_value_detail::setPointerInState(out.base, t.call, retPtr);
        }
      }
    }

    return out;
  }

  bool supportsBackwardPost() const override {
    return base_->supportsBackwardPost();
  }

  State backwardPost(const Transition &t, const State &preInvariant,
                     const State &postState) const override {
    if (isBottom(preInvariant) || isBottom(postState))
      return bottom();
    if (!base_->supportsBackwardPost() || t.kind != TransitionKind::Edge ||
        !t.source) {
      return preInvariant;
    }
    const llvm::BasicBlock *bb = t.source;
    if (blockTransferPolicy_ && blockTransferPolicy_->useBlockWise(bb))
      return preInvariant;
    for (auto it = memory_value_detail::segmentBegin(bb, t.segmentStart),
              end = bb->end();
         it != end && &*it != t.stopBefore && !it->isTerminator(); ++it) {
      if (isInterceptedMemoryInst(*it))
        return preInvariant;
    }
    State out = preInvariant;
    out.base = base_->backwardPost(t, preInvariant.base, postState.base);
    if (base_->isBottom(out.base))
      return bottom();
    return out;
  }

  template <typename B = BaseDomainT,
            std::enable_if_t<domain_transform::HasForgetVar<B>::value, int> = 0>
  State forget(State s, const llvm::Value *v) const {
    if (isBottom(s) || !v || llvm::isa<llvm::Constant>(v))
      return s;
    s.pointers.erase(v);
    s.base = base_->forget(std::move(s.base), v);
    return isBottom(s) ? bottom() : s;
  }

  template <typename B = BaseDomainT,
            std::enable_if_t<domain_transform::HasForgetVars<B>::value, int> = 0>
  State forget(State s, const std::vector<const llvm::Value *> &vars) const {
    if (isBottom(s) || vars.empty())
      return s;
    for (const llvm::Value *v : vars) {
      if (v && !llvm::isa<llvm::Constant>(v))
        s.pointers.erase(v);
    }
    s.base = base_->forget(std::move(s.base), vars);
    return isBottom(s) ? bottom() : s;
  }

  template <typename B = BaseDomainT,
            std::enable_if_t<domain_transform::HasProject<B>::value, int> = 0>
  State project(State s, const std::set<const llvm::Value *> &keep) const {
    if (isBottom(s))
      return bottom();
    for (auto it = s.pointers.begin(); it != s.pointers.end();) {
      if (it->first && !llvm::isa<llvm::Constant>(it->first) &&
          keep.count(it->first) == 0)
        it = s.pointers.erase(it);
      else
        ++it;
    }
    std::set<const llvm::Value *> baseKeep = keep;
    for (const auto &kv : s.activeCells) {
      if (kv.second)
        baseKeep.insert(kv.second);
    }
    s.base = base_->project(std::move(s.base), baseKeep);
    return isBottom(s) ? bottom() : s;
  }

  template <typename B = BaseDomainT,
            std::enable_if_t<domain_transform::HasRename<B>::value, int> = 0>
  State rename(
      State s,
      const std::map<const llvm::Value *, const llvm::Value *> &names) const {
    domain_transform::validateVariableRenaming(names, true);
    if (isBottom(s) || names.empty())
      return s;
    std::vector<std::pair<const llvm::Value *, PointerAbstractValue>> saved;
    saved.reserve(names.size());
    for (const auto &entry : names) {
      auto it = s.pointers.find(entry.first);
      if (it != s.pointers.end() && !it->second.isTop())
        saved.emplace_back(entry.second, it->second);
    }
    for (const auto &entry : names) {
      if (!names.count(entry.second))
        s.pointers.erase(entry.second);
      s.pointers.erase(entry.first);
    }
    for (auto &item : saved)
      s.pointers.emplace(item.first, std::move(item.second));
    s.base = base_->rename(std::move(s.base), names);
    return isBottom(s) ? bottom() : s;
  }

  template <typename B = BaseDomainT,
            std::enable_if_t<domain_transform::HasExpand<B>::value, int> = 0>
  State expand(State s, const llvm::Value *var,
               const llvm::Value *newVar) const {
    domain_transform::validateExpandPair(var, newVar, true);
    if (isBottom(s) || var == newVar)
      return s;
    s.pointers.erase(newVar);
    if (auto it = s.pointers.find(var);
        it != s.pointers.end() && !it->second.isTop()) {
      s.pointers.emplace(newVar, it->second);
    }
    s.base = base_->expand(std::move(s.base), var, newVar);
    return isBottom(s) ? bottom() : s;
  }

  template <typename B = BaseDomainT,
            std::enable_if_t<domain_transform::HasMinimize<B>::value, int> = 0>
  State minimize(State s) const {
    if (isBottom(s))
      return bottom();
    domain_transform::pruneExplicitTop(
        s.pointers, [](const PointerAbstractValue &pv) { return pv.isTop(); });
    s.base = base_->minimize(std::move(s.base));
    return isBottom(s) ? bottom() : s;
  }

  bool supportsForget() const override { return base_->supportsForget(); }
  State forgetVars(State s,
                   const std::vector<const llvm::Value *> &vars) const override {
    if (!base_->supportsForget())
      return s;
    if (isBottom(s) || vars.empty())
      return s;
    for (const llvm::Value *v : vars) {
      if (v && !llvm::isa<llvm::Constant>(v))
        s.pointers.erase(v);
    }
    s.base = base_->forgetVars(std::move(s.base), vars);
    return isBottom(s) ? bottom() : s;
  }

  bool supportsProject() const override { return base_->supportsProject(); }
  State projectVars(State s,
                    const std::set<const llvm::Value *> &keep) const override {
    if (!base_->supportsProject())
      return s;
    if (isBottom(s))
      return bottom();
    for (auto it = s.pointers.begin(); it != s.pointers.end();) {
      if (it->first && !llvm::isa<llvm::Constant>(it->first) &&
          keep.count(it->first) == 0)
        it = s.pointers.erase(it);
      else
        ++it;
    }
    std::set<const llvm::Value *> baseKeep = keep;
    for (const auto &kv : s.activeCells) {
      if (kv.second)
        baseKeep.insert(kv.second);
    }
    s.base = base_->projectVars(std::move(s.base), baseKeep);
    return isBottom(s) ? bottom() : s;
  }

  bool supportsRename() const override { return base_->supportsRename(); }
  State renameVars(
      State s,
      const std::map<const llvm::Value *, const llvm::Value *> &names)
      const override {
    if (!base_->supportsRename())
      return s;
    domain_transform::validateVariableRenaming(names, true);
    if (isBottom(s) || names.empty())
      return s;
    std::vector<std::pair<const llvm::Value *, PointerAbstractValue>> saved;
    saved.reserve(names.size());
    for (const auto &entry : names) {
      auto it = s.pointers.find(entry.first);
      if (it != s.pointers.end() && !it->second.isTop())
        saved.emplace_back(entry.second, it->second);
    }
    for (const auto &entry : names) {
      if (!names.count(entry.second))
        s.pointers.erase(entry.second);
      s.pointers.erase(entry.first);
    }
    for (auto &item : saved)
      s.pointers.emplace(item.first, std::move(item.second));
    s.base = base_->renameVars(std::move(s.base), names);
    return isBottom(s) ? bottom() : s;
  }

  bool supportsExpand() const override { return base_->supportsExpand(); }
  State expandVar(State s, const llvm::Value *var,
                  const llvm::Value *newVar) const override {
    if (!base_->supportsExpand())
      return s;
    domain_transform::validateExpandPair(var, newVar, true);
    if (isBottom(s) || var == newVar)
      return s;
    s.pointers.erase(newVar);
    if (auto it = s.pointers.find(var);
        it != s.pointers.end() && !it->second.isTop()) {
      s.pointers.emplace(newVar, it->second);
    }
    s.base = base_->expandVar(std::move(s.base), var, newVar);
    return isBottom(s) ? bottom() : s;
  }

  bool supportsMinimize() const override { return base_->supportsMinimize(); }
  State minimizeState(State s) const override {
    if (!base_->supportsMinimize())
      return s;
    if (isBottom(s))
      return bottom();
    domain_transform::pruneExplicitTop(
        s.pointers, [](const PointerAbstractValue &pv) { return pv.isTop(); });
    s.base = base_->minimizeState(std::move(s.base));
    return isBottom(s) ? bottom() : s;
  }

  //===--------------------------------------------------------------------===//
  // Queries (Scalar, Pointer, PointerSet, and Relational Cell Queries)
  //===--------------------------------------------------------------------===//

  static Interval queryInterval(const State &state, const llvm::Value *v) {
    if (state.isBottom_)
      return Interval::bottom();
    return memory_value_detail::queryIntervalInDomain<BaseDomainT>(state.base,
                                                                   v);
  }

  static PointerAbstractValue
  queryPointer(const State &state, const llvm::Value *v,
               const HeapRegionOracle *oracle = nullptr) {
    if (state.isBottom_)
      return PointerAbstractValue::bottom();
    if (!v || !v->getType()->isPointerTy())
      return PointerAbstractValue::top();
    if (const auto *cpn = llvm::dyn_cast<llvm::ConstantPointerNull>(v)) {
      if (cpn->getType()->getPointerAddressSpace() == 0)
        return PointerAbstractValue::nullPtr();
      return PointerAbstractValue::top();
    }
    PointerAbstractValue basePv =
        memory_value_detail::queryPointerInDomain<BaseDomainT>(state.base, v,
                                                               oracle);
    if (auto own = state.getPointer(v)) {
      if (basePv.isTop())
        return *own;
      PointerAbstractValue met = basePv.narrow(*own);
      return met.isBottom() ? *own : met;
    }
    return basePv;
  }

  /// Query the IKOS-style `MemLocToPointerSet` fallback for \p regionId.
  static PointerAbstractValue queryPointerSet(const State &state,
                                              uint32_t regionId) {
    if (state.isBottom_)
      return PointerAbstractValue::bottom();
    PointerAbstractValue ps = state.pointerSets.lookup(regionId);
    if (ps.isTop() && state.zeroInitRegions.count(regionId) != 0)
      return PointerAbstractValue::nullPtr();
    return ps;
  }

  /// Query the tightest known upper bound `c` for `v1 - v2 <= c`.
  static std::optional<int64_t> queryDiffBound(const State &state,
                                               const llvm::Value *v1,
                                               const llvm::Value *v2) {
    if (state.isBottom_)
      return std::nullopt;
    return memory_value_detail::queryDiffBoundInDomain<BaseDomainT>(state.base,
                                                                    v1, v2);
  }

  /// Look up the synthetic `llvm::Value*` token for an active lifted cell.
  const llvm::Value *findCellToken(const State &state, const RegionKey &key,
                                   llvm::Type *ty = nullptr) const {
    if (state.isBottom_)
      return nullptr;
    if (ty) {
      auto it = state.activeCells.find(MemoryCellKey{key, ty});
      return it == state.activeCells.end() ? nullptr : it->second;
    }
    for (const auto &kv : state.activeCells) {
      if (kv.first.region == key)
        return kv.second;
    }
    return nullptr;
  }

  /// Query the interval of a memory cell, intersecting its lifted relational
  /// token (if active) with `intervalMemory` and `zeroInitRegions`.
  Interval queryCellInterval(const State &state, const RegionKey &key,
                             llvm::Type *ty = nullptr) const {
    if (isBottom(state))
      return Interval::bottom();
    Interval iv = state.intervalMemory.lookup(key);
    if (iv.isTop() && state.zeroInitRegions.count(key.regionId) != 0)
      iv = Interval::point(0);
    if (const llvm::Value *tok = findCellToken(state, key, ty))
      iv = iv.intersect(queryInterval(state, tok));
    return iv;
  }

  /// Query the relational difference interval `cell(key) - other`.
  /// When `BaseDomainT` tracks relational difference bounds (e.g.,
  /// `PackedOctagonDomain`, `OctagonDomain`, `OctagonSplitWrappedDomain`) and
  /// `key` is lifted, returns exact difference bounds (e.g., `[0, 0]` when
  /// `cell(key) == other`, even if `other` itself is unconstrained!).
  Interval queryCellRelation(const State &state, const RegionKey &key,
                             const llvm::Value *other,
                             llvm::Type *ty = nullptr) const {
    if (isBottom(state))
      return Interval::bottom();
    if (!other)
      return Interval::top();
    Interval res = queryCellInterval(state, key, ty)
                       .subtract(queryInterval(state, other));
    if (const llvm::Value *tok = findCellToken(state, key, ty)) {
      if (auto hi = queryDiffBound(state, tok, other))
        res = res.intersect(Interval{std::nullopt, *hi, false});
      if (auto negLo = queryDiffBound(state, other, tok)) {
        if (*negLo != std::numeric_limits<int64_t>::min())
          res = res.intersect(Interval{-*negLo, std::nullopt, false});
      }
    }
    return res;
  }

  /// Query the relational difference interval `cell(lhsKey) - cell(rhsKey)`
  /// between two memory cells.
  Interval queryCellRelation(const State &state, const RegionKey &lhsKey,
                             const RegionKey &rhsKey,
                             llvm::Type *lhsTy = nullptr,
                             llvm::Type *rhsTy = nullptr) const {
    if (isBottom(state))
      return Interval::bottom();
    if (lhsKey == rhsKey && lhsKey.isSingletonScalar() &&
        (!lhsTy || !rhsTy || lhsTy == rhsTy))
      return Interval::point(0);
    Interval res = queryCellInterval(state, lhsKey, lhsTy)
                       .subtract(queryCellInterval(state, rhsKey, rhsTy));
    const llvm::Value *lhsTok = findCellToken(state, lhsKey, lhsTy);
    const llvm::Value *rhsTok = findCellToken(state, rhsKey, rhsTy);
    if (lhsTok && rhsTok) {
      if (auto hi = queryDiffBound(state, lhsTok, rhsTok))
        res = res.intersect(Interval{std::nullopt, *hi, false});
      if (auto negLo = queryDiffBound(state, rhsTok, lhsTok)) {
        if (*negLo != std::numeric_limits<int64_t>::min())
          res = res.intersect(Interval{-*negLo, std::nullopt, false});
      }
    }
    return res;
  }

private:
  std::shared_ptr<SyntheticCellPool> pickPool(const State &a,
                                              const State &b) const {
    if (a.cellPool)
      return a.cellPool;
    if (b.cellPool)
      return b.cellPool;
    return cellPool_;
  }

  static bool isInterceptedMemoryInst(const llvm::Instruction &inst) {
    return llvm::isa<llvm::StoreInst>(inst) ||
           llvm::isa<llvm::LoadInst>(inst) ||
           llvm::isa<llvm::AllocaInst>(inst) ||
           llvm::isa<llvm::AtomicRMWInst>(inst) ||
           llvm::isa<llvm::AtomicCmpXchgInst>(inst) ||
           llvm::isa<llvm::MemIntrinsic>(inst) ||
           llvm::isa<llvm::CallBase>(inst) || inst.mayWriteToMemory();
  }

  static void forgetOverlappingActiveCells(State &state, const RegionKey &key,
                                           const MemoryCellKey *exceptKey = nullptr) {
    for (auto it = state.activeCells.begin(); it != state.activeCells.end();) {
      if (exceptKey && it->first == *exceptKey) {
        ++it;
        continue;
      }
      if (key.overlaps(it->first.region)) {
        memory_value_detail::forgetScalarInState(state.base, it->second);
        it = state.activeCells.erase(it);
      } else {
        ++it;
      }
    }
  }

  static void forgetActiveCellsInRange(State &state, uint32_t regionId,
                                       int64_t lo, uint64_t len) {
    if (!regionId)
      return;
    const bool whole = (lo < 0);
    const __int128 rLo = lo;
    const __int128 rHi = rLo + static_cast<__int128>(len);
    for (auto it = state.activeCells.begin(); it != state.activeCells.end();) {
      if (it->first.region.regionId != regionId) {
        ++it;
        continue;
      }
      bool hits = whole || it->first.region.isWholeObject();
      if (!hits && len > 0) {
        const __int128 cLo = it->first.region.offset;
        const __int128 cHi = cLo + static_cast<__int128>(it->first.region.size);
        hits = (cLo < rHi && rLo < cHi);
      }
      if (hits) {
        memory_value_detail::forgetScalarInState(state.base, it->second);
        it = state.activeCells.erase(it);
      } else {
        ++it;
      }
    }
  }

  static void havocRegion(State &state, uint32_t regionId) {
    if (!regionId)
      return;
    forgetActiveCellsInRange(state, regionId, -1, 0);
    state.intervalMemory.havocRegionId(regionId);
    state.pointerMemory.havocRegionId(regionId);
    state.pointerSets.havocRegion(regionId);
    state.zeroInitRegions.erase(regionId);
  }

  static void havocRegionKeys(State &state,
                              const std::vector<RegionKey> &keys) {
    for (const auto &key : keys) {
      if (!key.isValid())
        continue;
      if (key.isWholeObject()) {
        havocRegion(state, key.regionId);
      } else {
        forgetOverlappingActiveCells(state, key);
        state.intervalMemory.havocRegions({key});
        state.pointerMemory.havocRegions({key});
        state.pointerSets.havocRegion(key.regionId);
        state.zeroInitRegions.erase(key.regionId);
      }
    }
  }

  static void havocAllMemory(State &state) {
    for (const auto &kv : state.activeCells)
      memory_value_detail::forgetScalarInState(state.base, kv.second);
    state.activeCells.clear();
    state.intervalMemory.clear();
    state.pointerMemory.clear();
    state.pointerSets.clear();
    state.zeroInitRegions.clear();
  }

  static void havocNonConfinedMemory(State &state, const llvm::Function &F,
                                     const HeapRegionOracle *O) {
    if (!O) {
      havocAllMemory(state);
      return;
    }
    std::vector<MemoryCellKey> dropCells;
    for (const auto &kv : state.activeCells) {
      if (!O->isStrictlyLocalTo(kv.first.region.regionId, F))
        dropCells.push_back(kv.first);
    }
    for (const auto &k : dropCells) {
      auto it = state.activeCells.find(k);
      if (it != state.activeCells.end()) {
        memory_value_detail::forgetScalarInState(state.base, it->second);
        state.activeCells.erase(it);
      }
    }
    std::set<uint32_t> nonConfined;
    for (const auto &kv : state.intervalMemory.entries())
      if (!O->isStrictlyLocalTo(kv.first.regionId, F))
        nonConfined.insert(kv.first.regionId);
    for (const auto &kv : state.intervalMemory.smashedEntries())
      if (!O->isStrictlyLocalTo(kv.first, F))
        nonConfined.insert(kv.first);
    for (const auto &kv : state.pointerMemory.entries())
      if (!O->isStrictlyLocalTo(kv.first.regionId, F))
        nonConfined.insert(kv.first.regionId);
    for (const auto &kv : state.pointerMemory.smashedEntries())
      if (!O->isStrictlyLocalTo(kv.first, F))
        nonConfined.insert(kv.first);
    for (const auto &kv : state.pointerSets.entries())
      if (!O->isStrictlyLocalTo(kv.first, F))
        nonConfined.insert(kv.first);
    for (uint32_t z : state.zeroInitRegions)
      if (!O->isStrictlyLocalTo(z, F))
        nonConfined.insert(z);
    for (uint32_t rid : nonConfined) {
      state.intervalMemory.havocRegionId(rid);
      state.pointerMemory.havocRegionId(rid);
      state.pointerSets.havocRegion(rid);
      state.zeroInitRegions.erase(rid);
    }
  }

  /// Synchronize active lifted cell bounds in \p regionId back into
  /// `intervalMemory` before bulk region operations (`copyRange`).
  void syncActiveCellsToIntervalMap(State &state, uint32_t regionId) const {
    for (const auto &kv : state.activeCells) {
      if (kv.first.region.regionId != regionId)
        continue;
      const Interval iv = queryInterval(state, kv.second);
      if (!iv.isTop()) {
        state.intervalMemory.refineCellWithFn(
            kv.first.region, iv,
            [](const Interval &a, const Interval &b) { return a.intersect(b); });
      }
    }
  }

  /// Refine oracle access using dynamic pointer offset from `queryPointer`.
  ResolvedAccess resolveAccessWithPointers(const State &state,
                                           const llvm::Function *F,
                                           const llvm::Instruction *ctxInst,
                                           const llvm::Value *ptr,
                                           uint64_t accessBytes,
                                           llvm::Type *accessType,
                                           const HeapRegionOracle *O) const {
    if (!O || !F)
      return ResolvedAccess{};
    ResolvedAccess acc =
        O->resolveAccess(*F, ctxInst, ptr, accessBytes, accessType);
    if (acc.kind == AccessResolutionKind::ExactTargets &&
        acc.targets.size() == 1 && acc.targets.front().offset < 0) {
      const PointerAbstractValue pv = queryPointer(state, ptr, O);
      if (pv.offset.isPoint() && *pv.offset.lo >= 0) {
        acc.targets.front().offset = *pv.offset.lo;
        if (O->isSingleLiveObjectRegion(acc.targets.front().regionId))
          acc.targets.front().isSummary = false;
      }
    }
    return acc;
  }

  void transferSingleInstructionInBase(const llvm::Instruction &inst,
                                       State &state) const {
    Transition segT;
    segT.kind = TransitionKind::Edge;
    segT.source = const_cast<llvm::BasicBlock *>(inst.getParent());
    segT.target = nullptr;
    segT.segmentStart = &inst;
    segT.stopBefore = inst.getNextNode();
    state.base = base_->post(segT, state.base);
  }

  void transferMemoryInstruction(const llvm::Instruction &inst,
                                 const llvm::Function *F,
                                 const HeapRegionOracle *O,
                                 const llvm::DataLayout *dl,
                                 State &state) const {
    // 1. AllocaInst: delegate pointer creation to base, reset stale loop facts.
    if (const auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(&inst)) {
      transferSingleInstructionInBase(inst, state);
      if (O && F) {
        if (auto rid = O->getCanonicalAllocationRegionId(*F, *alloca)) {
          havocRegion(state, *rid);
          Interval allocSz = Interval::top();
          if (auto sz = O->getConstantObjectSizeBytes(*rid)) {
            if (*sz <=
                static_cast<uint64_t>(std::numeric_limits<int64_t>::max()))
              allocSz = Interval::point(static_cast<int64_t>(*sz));
          }
          PointerAbstractValue pv = PointerAbstractValue::singleton(
              *rid, Interval::point(0), allocSz, false);
          state.setPointer(alloca, pv);
          memory_value_detail::setPointerInState(state.base, alloca, pv);
        }
      }
      return;
    }

    // 2. StoreInst: relational cell lifting + stride-aware weak updates +
    //    MemLocToPointerSet maintenance.
    if (const auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
      transferStore(*store, F, O, dl, state);
      return;
    }

    // 3. LoadInst: relational equality restoration from lifted synthetic cells
    //    + RegionMemoryMap + MemLocToPointerSet fallback.
    if (const auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
      transferLoad(*load, F, O, dl, state);
      return;
    }

    // 4. Targeted Atomics (`atomicrmw` / `cmpxchg`): invalidate ONLY targeted
    //    region(s) using `getTargetedAtomicWrite`!
    if (llvm::isa<llvm::AtomicRMWInst>(inst) ||
        llvm::isa<llvm::AtomicCmpXchgInst>(inst)) {
      memory_value_detail::forgetScalarInState(state.base, &inst);
      state.pointers.erase(&inst);
      if (O && F && dl) {
        if (auto targeted = getTargetedAtomicWrite(inst, *dl)) {
          const ResolvedAccess acc = resolveAccessWithPointers(
              state, F, &inst, targeted->pointer, targeted->accessBytes,
              targeted->accessType, O);
          if (acc.kind == AccessResolutionKind::ExactTargets) {
            havocRegionKeys(state, acc.targets);
            return;
          }
          if (acc.kind == AccessResolutionKind::NullOnly)
            return;
        }
        havocNonConfinedMemory(state, *F, O);
        return;
      }
      havocAllMemory(state);
      return;
    }

    // 5. Memory Intrinsics (`memcpy`, `memmove`, `memset`).
    if (const auto *memCopy = llvm::dyn_cast<llvm::MemTransferInst>(&inst)) {
      transferMemCopy(*memCopy, F, O, dl, state);
      return;
    }
    if (const auto *memSet = llvm::dyn_cast<llvm::MemSetInst>(&inst)) {
      transferMemSet(*memSet, F, O, dl, state);
      return;
    }

    // 6. General CallBase: delegate scalar/alloc return handling to base, apply
    //    oracle ModRef to memory maps and synthetic cells.
    if (const auto *cb = llvm::dyn_cast<llvm::CallBase>(&inst)) {
      transferCall(*cb, F, O, state);
      return;
    }

    // 7. Any other memory-writing instruction: conservative havoc.
    if (needsConservativeMemoryHavocWithTargetedAtomics(inst, O != nullptr))
      havocAllMemory(state);
    transferSingleInstructionInBase(inst, state);
  }

  void transferStore(const llvm::StoreInst &store, const llvm::Function *F,
                     const HeapRegionOracle *O, const llvm::DataLayout *dl,
                     State &state) const {
    const llvm::Value *ptr = store.getPointerOperand();
    const llvm::Value *val = store.getValueOperand();
    llvm::Type *valTy = val->getType();
    if (!O || !F || !dl || !valTy || !valTy->isSized() ||
        llvm::isa<llvm::ScalableVectorType>(valTy)) {
      havocAllMemory(state);
      return;
    }
    const llvm::TypeSize ts = dl->getTypeStoreSize(valTy);
    if (ts.isScalable()) {
      havocAllMemory(state);
      return;
    }
    const uint64_t storeBytes = ts.getFixedSize();
    const ResolvedAccess acc =
        resolveAccessWithPointers(state, F, &store, ptr, storeBytes, valTy, O);

    if (acc.kind == AccessResolutionKind::NullOnly)
      return;
    if (acc.kind != AccessResolutionKind::ExactTargets || acc.targets.empty()) {
      havocAllMemory(state);
      return;
    }

    // Case A: Exact singleton scalar strong update -> lift into BaseDomainT!
    if (acc.canStrongUpdate()) {
      const RegionKey key = acc.targets.front();
      if (valTy->isIntegerTy() && valTy->getIntegerBitWidth() <= 64) {
        const MemoryCellKey cellKey{key, valTy};
        forgetOverlappingActiveCells(state, key, &cellKey);
        const llvm::Value *tok = state.cellPool->getOrCreate(key, valTy);
        if (tok) {
          memory_value_detail::assignValueInDomain(*base_, state.base, tok,
                                                   val);
          if (base_->isBottom(state.base)) {
            state.setBottom(true);
            return;
          }
          state.activeCells[cellKey] = tok;
        }
        const Interval valIv = queryInterval(state, val);
        state.intervalMemory.strongUpdate(key, valIv);
        state.pointerMemory.havocRegions({key});
        if (valIv == Interval::point(0)) {
          state.pointerSets.recordWrite(key.regionId,
                                        PointerAbstractValue::nullPtr());
        } else {
          state.pointerSets.havocRegion(key.regionId);
          state.zeroInitRegions.erase(key.regionId);
        }
      } else if (valTy->isPointerTy()) {
        forgetOverlappingActiveCells(state, key);
        const PointerAbstractValue pv = queryPointer(state, val, O);
        state.pointerMemory.strongUpdate(key, pv);
        state.intervalMemory.havocRegions({key});
        // If this store covers the entire single-live-object slot, initialize
        // `pointerSets[regionId]` directly; otherwise accumulate via join.
        const auto objSz = O->getConstantObjectSizeBytes(key.regionId);
        if (key.offset == 0 && objSz && *objSz == storeBytes &&
            O->isSingleLiveObjectRegion(key.regionId)) {
          state.pointerSets.initializeRegion(key.regionId, pv);
        } else {
          state.pointerSets.recordWrite(key.regionId, pv);
        }
        if (!pv.isDefinitelyNull())
          state.zeroInitRegions.erase(key.regionId);
      } else {
        forgetOverlappingActiveCells(state, key);
        state.intervalMemory.havocRegions({key});
        state.pointerMemory.havocRegions({key});
        state.pointerSets.havocRegion(key.regionId);
        state.zeroInitRegions.erase(key.regionId);
      }
      return;
    }

    // Case B: Single region with dynamic/range offset -> stride-aware IKOS
    // `weakUpdateRangeWithStride`!
    if (acc.targets.size() == 1 && acc.targets.front().offset < 0) {
      const uint32_t rid = acc.targets.front().regionId;
      const PointerAbstractValue pvPtr = queryPointer(state, ptr, O);
      if (pvPtr.offset.lo && pvPtr.offset.hi && *pvPtr.offset.lo >= 0 &&
          *pvPtr.offset.lo <= *pvPtr.offset.hi) {
        const int64_t minOff = *pvPtr.offset.lo;
        const int64_t maxOff = *pvPtr.offset.hi;
        const llvm::Value *root = nullptr;
        uint64_t stride = memory_value_detail::extractGepStride(ptr, *dl, root);
        // Stride is guaranteed only when the GEP root has a constant base
        // offset (alloca, global, or singleton-offset pointer).
        if (stride > 0 && root && !llvm::isa<llvm::AllocaInst>(root) &&
            !llvm::isa<llvm::GlobalVariable>(root)) {
          const PointerAbstractValue rootPv = queryPointer(state, root, O);
          if (!rootPv.offset.isPoint())
            stride = 0;
        }
        const uint64_t span =
            static_cast<uint64_t>(maxOff - minOff) + storeBytes;
        forgetActiveCellsInRange(state, rid, minOff, span);
        if (valTy->isIntegerTy() && valTy->getIntegerBitWidth() <= 64) {
          const Interval valIv = queryInterval(state, val);
          state.intervalMemory.weakUpdateRangeWithStride(
              rid, minOff, maxOff, stride, storeBytes, valIv);
          state.pointerMemory.weakUpdateRangeWithStride(
              rid, minOff, maxOff, stride, storeBytes,
              PointerAbstractValue::top());
          if (valIv == Interval::point(0)) {
            state.pointerSets.recordWrite(rid, PointerAbstractValue::nullPtr());
          } else {
            state.pointerSets.havocRegion(rid);
            state.zeroInitRegions.erase(rid);
          }
        } else if (valTy->isPointerTy()) {
          const PointerAbstractValue valPv = queryPointer(state, val, O);
          state.pointerMemory.weakUpdateRangeWithStride(
              rid, minOff, maxOff, stride, storeBytes, valPv);
          state.intervalMemory.weakUpdateRangeWithStride(
              rid, minOff, maxOff, stride, storeBytes, Interval::top());
          state.pointerSets.recordWrite(rid, valPv);
          if (!valPv.isDefinitelyNull())
            state.zeroInitRegions.erase(rid);
        } else {
          state.intervalMemory.weakUpdateRangeWithStride(
              rid, minOff, maxOff, stride, storeBytes, Interval::top());
          state.pointerMemory.weakUpdateRangeWithStride(
              rid, minOff, maxOff, stride, storeBytes,
              PointerAbstractValue::top());
          state.pointerSets.havocRegion(rid);
          state.zeroInitRegions.erase(rid);
        }
        return;
      }
    }

    // Case C: Multi-target may-alias or unbounded unknown offset -> weak update.
    for (const auto &key : acc.targets) {
      forgetOverlappingActiveCells(state, key);
      if (valTy->isIntegerTy() && valTy->getIntegerBitWidth() <= 64) {
        const Interval valIv = queryInterval(state, val);
        state.intervalMemory.weakUpdate(key, valIv);
        state.pointerMemory.havocRegions({key});
        if (valIv == Interval::point(0)) {
          state.pointerSets.recordWrite(key.regionId,
                                        PointerAbstractValue::nullPtr());
        } else {
          state.pointerSets.havocRegion(key.regionId);
          state.zeroInitRegions.erase(key.regionId);
        }
      } else if (valTy->isPointerTy()) {
        const PointerAbstractValue valPv = queryPointer(state, val, O);
        state.pointerMemory.weakUpdate(key, valPv);
        state.intervalMemory.havocRegions({key});
        state.pointerSets.recordWrite(key.regionId, valPv);
        if (!valPv.isDefinitelyNull())
          state.zeroInitRegions.erase(key.regionId);
      } else {
        state.intervalMemory.havocRegions({key});
        state.pointerMemory.havocRegions({key});
        state.pointerSets.havocRegion(key.regionId);
        state.zeroInitRegions.erase(key.regionId);
      }
    }
  }

  void transferLoad(const llvm::LoadInst &load, const llvm::Function *F,
                    const HeapRegionOracle *O, const llvm::DataLayout *dl,
                    State &state) const {
    const llvm::Value *ptr = load.getPointerOperand();
    llvm::Type *loadTy = load.getType();
    memory_value_detail::forgetScalarInState(state.base, &load);
    state.pointers.erase(&load);

    if (!O || !F || !dl || !loadTy || !loadTy->isSized())
      return;
    const llvm::TypeSize ts = dl->getTypeStoreSize(loadTy);
    if (ts.isScalable())
      return;
    const uint64_t loadBytes = ts.getFixedSize();
    const ResolvedAccess acc =
        resolveAccessWithPointers(state, F, &load, ptr, loadBytes, loadTy, O);
    if (acc.kind != AccessResolutionKind::ExactTargets || acc.targets.empty())
      return;

    if (loadTy->isIntegerTy() && loadTy->getIntegerBitWidth() <= 64) {
      if (acc.targets.size() == 1 && !acc.targets.front().isWholeObject()) {
        const RegionKey &key = acc.targets.front();
        const MemoryCellKey cellKey{key, loadTy};
        auto it = state.activeCells.find(cellKey);
        if (it != state.activeCells.end()) {
          // Exact relational hit: restore `load == tok` in BaseDomainT!
          memory_value_detail::assignValueInDomain(*base_, state.base, &load,
                                                   it->second);
          Interval memIv = state.intervalMemory.lookup(key);
          if (memIv.isTop())
            memIv = lookupConstantGlobalInterval(O, key, loadTy);
          if (memIv.isTop() && state.zeroInitRegions.count(key.regionId) != 0)
            memIv = Interval::point(0);
          if (!memIv.isTop())
            memory_value_detail::refineIntervalInDomain(*base_, state.base,
                                                        &load, memIv);
          if (base_->isBottom(state.base))
            state.setBottom(true);
          return;
        }

        // Non-relational hit: refine `load` from intervalMemory / global init /
        // zeroInitRegions, and lift singleton cell so subsequent loads establish
        // relational equality `load2 == load1`.
        Interval memIv = state.intervalMemory.lookup(key);
        if (memIv.isTop())
          memIv = lookupConstantGlobalInterval(O, key, loadTy);
        if (memIv.isTop() && state.zeroInitRegions.count(key.regionId) != 0)
          memIv = Interval::point(0);
        if (!memIv.isTop()) {
          memory_value_detail::refineIntervalInDomain(*base_, state.base, &load,
                                                      memIv);
        }
        if (key.isSingletonScalar() && !base_->isBottom(state.base)) {
          if (const llvm::Value *tok = state.cellPool->getOrCreate(key, loadTy)) {
            memory_value_detail::assignValueInDomain(*base_, state.base, tok,
                                                     &load);
            state.activeCells[cellKey] = tok;
          }
        }
        if (base_->isBottom(state.base))
          state.setBottom(true);
        return;
      }

      // Multi-target or unknown-offset load: join across all targets.
      Interval joined = Interval::bottom();
      for (const auto &key : acc.targets) {
        Interval cellIv = queryCellInterval(state, key, loadTy);
        if (cellIv.isTop()) {
          if (key.isWholeObject()) {
            if (auto arrRange =
                    O->lookupConstantGlobalArrayRange(key.regionId, loadTy)) {
              cellIv = Interval{arrRange->first, arrRange->second, false};
            }
          } else {
            cellIv = lookupConstantGlobalInterval(O, key, loadTy);
          }
        }
        joined = joined.join(cellIv);
        if (joined.isTop())
          break;
      }
      if (!joined.isTop() && !joined.isBottom()) {
        memory_value_detail::refineIntervalInDomain(*base_, state.base, &load,
                                                    joined);
        if (base_->isBottom(state.base))
          state.setBottom(true);
      }
      return;
    }

    if (loadTy->isPointerTy()) {
      PointerAbstractValue joined = PointerAbstractValue::bottom();
      for (const auto &key : acc.targets) {
        PointerAbstractValue cellPv = state.pointerMemory.lookup(key);
        const PointerAbstractValue fallback =
            queryPointerSet(state, key.regionId);
        if (cellPv.isTop()) {
          cellPv = fallback;
        } else if (!fallback.isTop()) {
          PointerAbstractValue narrowed = cellPv.narrow(fallback);
          if (!narrowed.isBottom())
            cellPv = std::move(narrowed);
        }
        if (cellPv.isTop() && !key.isWholeObject()) {
          if (auto init = O->lookupGlobalInitForRegion(key, false, loadTy)) {
            if (init->kind == ConstantScalarInit::Kind::NullPointer)
              cellPv = PointerAbstractValue::nullPtr();
            else if (init->kind == ConstantScalarInit::Kind::Pointer &&
                     init->ptrTarget)
              cellPv = queryPointer(state, init->ptrTarget, O);
          }
        }
        joined = joined.join(cellPv);
        if (joined.isTop())
          break;
      }
      if (!joined.isBottom() && !joined.isTop()) {
        state.setPointer(&load, joined);
        memory_value_detail::setPointerInState(state.base, &load, joined);
      }
    }
  }

  void transferMemCopy(const llvm::MemTransferInst &mc, const llvm::Function *F,
                       const HeapRegionOracle *O, const llvm::DataLayout *dl,
                       State &state) const {
    const Interval lenIv = queryInterval(state, mc.getLength());
    if (lenIv == Interval::point(0))
      return;
    if (!O || !F || !dl) {
      havocAllMemory(state);
      return;
    }

    const ResolvedAccess dstAcc =
        resolveAccessWithPointers(state, F, &mc, mc.getRawDest(), 0, nullptr, O);
    if (dstAcc.kind == AccessResolutionKind::NullOnly)
      return;
    if (dstAcc.kind != AccessResolutionKind::ExactTargets ||
        dstAcc.targets.empty()) {
      havocAllMemory(state);
      return;
    }

    const ResolvedAccess srcAcc = resolveAccessWithPointers(
        state, F, &mc, mc.getRawSource(), 0, nullptr, O);
    const bool knownLen = lenIv.isPoint() && *lenIv.lo > 0;
    const uint64_t numBytes = knownLen ? static_cast<uint64_t>(*lenIv.lo) : 0;

    if (knownLen && srcAcc.kind == AccessResolutionKind::ExactTargets &&
        srcAcc.targets.size() == 1) {
      const uint32_t srcRid = srcAcc.targets.front().regionId;
      int64_t srcOff = srcAcc.targets.front().offset;
      if (srcOff < 0) {
        const PointerAbstractValue spv = queryPointer(state, mc.getRawSource(), O);
        if (spv.offset.isPoint() && *spv.offset.lo >= 0)
          srcOff = *spv.offset.lo;
      }

      syncActiveCellsToIntervalMap(state, srcRid);

      // Snapshot relational active cells from src completely inside
      // `[srcOff, srcOff + numBytes)` BEFORE modifying dst (memmove-safe!).
      struct RelocatedToken {
        int64_t relOffset = 0;
        uint64_t size = 0;
        llvm::Type *type = nullptr;
        const llvm::Value *srcTok = nullptr;
      };
      std::vector<RelocatedToken> relocatedTokens;
      if (srcOff >= 0) {
        const __int128 sLo = srcOff;
        const __int128 sHi = sLo + static_cast<__int128>(numBytes);
        for (const auto &kv : state.activeCells) {
          if (kv.first.region.regionId != srcRid ||
              kv.first.region.isWholeObject())
            continue;
          const __int128 cLo = kv.first.region.offset;
          const __int128 cHi = cLo + static_cast<__int128>(kv.first.region.size);
          if (cLo >= sLo && cHi <= sHi) {
            relocatedTokens.push_back(
                RelocatedToken{static_cast<int64_t>(cLo - sLo),
                               kv.first.region.size, kv.first.type, kv.second});
          }
        }
      }

      const PointerAbstractValue srcPtrSet = queryPointerSet(state, srcRid);
      const bool singleDst = dstAcc.targets.size() == 1;
      for (const auto &dstTarget : dstAcc.targets) {
        const uint32_t dstRid = dstTarget.regionId;
        int64_t dstOff = dstTarget.offset;
        if (dstOff < 0) {
          const PointerAbstractValue dpv =
              queryPointer(state, mc.getRawDest(), O);
          if (dpv.offset.isPoint() && *dpv.offset.lo >= 0)
            dstOff = *dpv.offset.lo;
        }
        const bool dstMustAlias =
            singleDst && !dstTarget.isSummary &&
            O->isSingleLiveObjectRegion(dstRid);

        // If copying into the same region with overlapping relational tokens,
        // avoid clobbering source tokens before reading them: we only copy
        // tokens directly when dstRid != srcRid or offsets do not collide.
        const bool canRelocateRelational =
            dstMustAlias && srcOff >= 0 && dstOff >= 0 &&
            (dstRid != srcRid || dstOff == srcOff);
        if (!canRelocateRelational) {
          forgetActiveCellsInRange(state, dstRid, dstOff, numBytes);
        } else if (dstRid != srcRid) {
          forgetActiveCellsInRange(state, dstRid, dstOff, numBytes);
        }

        state.intervalMemory.copyRange(dstRid, dstOff, srcRid, srcOff, numBytes,
                                       dstMustAlias);
        state.pointerMemory.copyRange(dstRid, dstOff, srcRid, srcOff, numBytes,
                                      dstMustAlias);

        if (canRelocateRelational && dstRid != srcRid) {
          for (const auto &rt : relocatedTokens) {
            const __int128 newOff =
                static_cast<__int128>(dstOff) + static_cast<__int128>(rt.relOffset);
            if (newOff < 0 ||
                newOff > static_cast<__int128>(
                             std::numeric_limits<int64_t>::max()))
              continue;
            RegionKey dstKey{dstRid, static_cast<int64_t>(newOff), rt.size,
                             false};
            if (const llvm::Value *dstTok =
                    state.cellPool->getOrCreate(dstKey, rt.type)) {
              memory_value_detail::assignValueInDomain(*base_, state.base,
                                                       dstTok, rt.srcTok);
              state.activeCells[MemoryCellKey{dstKey, rt.type}] = dstTok;
            }
          }
        }

        if (srcPtrSet.isTop())
          state.pointerSets.havocRegion(dstRid);
        else
          state.pointerSets.recordWrite(dstRid, srcPtrSet);
        if (state.zeroInitRegions.count(srcRid) == 0)
          state.zeroInitRegions.erase(dstRid);
      }
      return;
    }

    // Fallback when length or source is unknown: invalidate only dst targets.
    for (const auto &dstTarget : dstAcc.targets)
      havocRegion(state, dstTarget.regionId);
  }

  void transferMemSet(const llvm::MemSetInst &ms, const llvm::Function *F,
                      const HeapRegionOracle *O, const llvm::DataLayout *dl,
                      State &state) const {
    const Interval lenIv = queryInterval(state, ms.getLength());
    if (lenIv == Interval::point(0))
      return;
    if (!O || !F || !dl) {
      havocAllMemory(state);
      return;
    }

    const ResolvedAccess dstAcc =
        resolveAccessWithPointers(state, F, &ms, ms.getRawDest(), 0, nullptr, O);
    if (dstAcc.kind == AccessResolutionKind::NullOnly)
      return;
    if (dstAcc.kind != AccessResolutionKind::ExactTargets ||
        dstAcc.targets.empty()) {
      havocAllMemory(state);
      return;
    }

    const Interval valIv = queryInterval(state, ms.getValue());
    const bool isZeroFill = (valIv == Interval::point(0));
    const PointerAbstractValue dstPv = queryPointer(state, ms.getRawDest(), O);
    const bool singleDst = dstAcc.targets.size() == 1;

    for (const auto &dstTarget : dstAcc.targets) {
      const uint32_t rid = dstTarget.regionId;
      const bool mustAlias =
          singleDst && !dstTarget.isSummary && O->isSingleLiveObjectRegion(rid);

      Interval offIv = dstTarget.offset >= 0 ? Interval::point(dstTarget.offset)
                                             : dstPv.offset;

      // Compute IKOS safe/unsafe byte ranges.
      int64_t unsafeOff = -1;
      uint64_t unsafeLen = 0;
      int64_t safeOff = -1;
      uint64_t safeLen = 0;
      if (offIv.lo && offIv.hi && *offIv.lo >= 0 && *offIv.lo <= *offIv.hi &&
          lenIv.lo && lenIv.hi && *lenIv.lo >= 0 && *lenIv.lo <= *lenIv.hi) {
        const __int128 uLo = *offIv.lo;
        const __int128 uHi =
            static_cast<__int128>(*offIv.hi) + static_cast<__int128>(*lenIv.hi);
        if (uHi >= uLo &&
            uHi - uLo <= static_cast<__int128>(
                             std::numeric_limits<uint64_t>::max())) {
          unsafeOff = *offIv.lo;
          unsafeLen = static_cast<uint64_t>(uHi - uLo);
        }
        const __int128 sLo = *offIv.hi;
        const __int128 sHi =
            static_cast<__int128>(*offIv.lo) + static_cast<__int128>(*lenIv.lo);
        if (sHi > sLo &&
            sHi - sLo <= static_cast<__int128>(
                             std::numeric_limits<uint64_t>::max())) {
          safeOff = *offIv.hi;
          safeLen = static_cast<uint64_t>(sHi - sLo);
        }
      }

      // Check whole-object zero initialization.
      const auto objSz = O->getConstantObjectSizeBytes(rid);
      if (isZeroFill && mustAlias && safeOff == 0 && objSz &&
          safeLen >= *objSz) {
        forgetActiveCellsInRange(state, rid, -1, 0);
        state.intervalMemory.setSmashed(rid, Interval::point(0), 0);
        state.pointerMemory.setSmashed(rid, PointerAbstractValue::nullPtr(), 0);
        state.pointerSets.initializeRegion(rid,
                                           PointerAbstractValue::nullPtr());
        state.zeroInitRegions.insert(rid);
        continue;
      }

      forgetActiveCellsInRange(state, rid, unsafeOff, unsafeLen);
      if (isZeroFill) {
        state.intervalMemory.memsetRange(rid, safeOff, safeLen, unsafeOff,
                                         unsafeLen, Interval::point(0),
                                         mustAlias);
        state.pointerMemory.memsetRange(rid, safeOff, safeLen, unsafeOff,
                                        unsafeLen,
                                        PointerAbstractValue::nullPtr(),
                                        mustAlias);
        state.pointerSets.recordWrite(rid, PointerAbstractValue::nullPtr());
        state.zeroInitRegions.erase(rid);
      } else {
        const Interval fillIv =
            (safeLen == 1) ? valIv : Interval::top();
        state.intervalMemory.memsetRange(rid, safeOff, safeLen, unsafeOff,
                                         unsafeLen, fillIv, mustAlias);
        state.pointerMemory.memsetRange(rid, -1, 0, unsafeOff, unsafeLen,
                                        PointerAbstractValue::top(), false);
        state.pointerSets.havocRegion(rid);
        state.zeroInitRegions.erase(rid);
      }
    }
  }

  void transferCall(const llvm::CallBase &cb, const llvm::Function *F,
                    const HeapRegionOracle *O, State &state) const {
    // Let BaseDomainT compute scalar/allocation return value effects.
    transferSingleInstructionInBase(cb, state);
    if (base_->isBottom(state.base)) {
      state.setBottom(true);
      return;
    }
    state.pointers.erase(&cb);

    if (!O || !F) {
      if (cb.mayWriteToMemory())
        havocAllMemory(state);
      return;
    }

    const CallModRefEffect eff = O->resolveModRef(cb);

    if (eff.returnsFreshAllocation) {
      if (auto rid = O->getCanonicalAllocationRegionId(*F, cb)) {
        if (eff.returnsZeroInitialized) {
          forgetActiveCellsInRange(state, *rid, -1, 0);
          state.intervalMemory.setSmashed(*rid, Interval::point(0), 0);
          state.pointerMemory.setSmashed(*rid, PointerAbstractValue::nullPtr(),
                                         0);
          state.pointerSets.initializeRegion(*rid,
                                             PointerAbstractValue::nullPtr());
          state.zeroInitRegions.insert(*rid);
        } else {
          havocRegion(state, *rid);
        }
        Interval allocSz = Interval::top();
        if (eff.freshAllocSizeBytes &&
            *eff.freshAllocSizeBytes <=
                static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
          allocSz = Interval::point(
              static_cast<int64_t>(*eff.freshAllocSizeBytes));
        }
        PointerAbstractValue pv = PointerAbstractValue::singleton(
            *rid, Interval::point(0), allocSz, /*nullable=*/true);
        state.setPointer(&cb, pv);
        memory_value_detail::setPointerInState(state.base, &cb, pv);
      }
    }

    if (eff.modifiesUnknownMemory) {
      auto shouldDrop = [&](uint32_t rid) {
        return !O->isStackConfinedTo(rid, *F);
      };
      for (auto it = state.activeCells.begin(); it != state.activeCells.end();) {
        if (shouldDrop(it->first.region.regionId)) {
          memory_value_detail::forgetScalarInState(state.base, it->second);
          it = state.activeCells.erase(it);
        } else {
          ++it;
        }
      }
      state.intervalMemory.eraseIf(
          [&](const RegionKey &k) { return shouldDrop(k.regionId); });
      state.pointerMemory.eraseIf(
          [&](const RegionKey &k) { return shouldDrop(k.regionId); });
      state.pointerSets.eraseIf(shouldDrop);
      for (auto it = state.zeroInitRegions.begin();
           it != state.zeroInitRegions.end();) {
        if (shouldDrop(*it))
          it = state.zeroInitRegions.erase(it);
        else
          ++it;
      }
    } else {
      if (eff.modifiesEscapedOrGlobals) {
        auto shouldDrop = [&](uint32_t rid) {
          return !O->isStrictlyLocalTo(rid, *F);
        };
        for (auto it = state.activeCells.begin();
             it != state.activeCells.end();) {
          if (shouldDrop(it->first.region.regionId)) {
            memory_value_detail::forgetScalarInState(state.base, it->second);
            it = state.activeCells.erase(it);
          } else {
            ++it;
          }
        }
        state.intervalMemory.eraseIf(
            [&](const RegionKey &k) { return shouldDrop(k.regionId); });
        state.pointerMemory.eraseIf(
            [&](const RegionKey &k) { return shouldDrop(k.regionId); });
        state.pointerSets.eraseIf(shouldDrop);
        for (auto it = state.zeroInitRegions.begin();
             it != state.zeroInitRegions.end();) {
          if (shouldDrop(*it))
            it = state.zeroInitRegions.erase(it);
          else
            ++it;
        }
      }
      havocRegionKeys(state, eff.modifiedRegions);
    }
  }

  static Interval lookupConstantGlobalInterval(const HeapRegionOracle *O,
                                               const RegionKey &key,
                                               llvm::Type *loadTy) {
    if (!O)
      return Interval::top();
    auto init = O->lookupGlobalInitForRegion(key, false, loadTy);
    if (!init || init->kind != ConstantScalarInit::Kind::Integer ||
        init->intVal.getBitWidth() > 64)
      return Interval::top();
    const int64_t v = init->intVal.getBitWidth() == 1
                          ? static_cast<int64_t>(init->intVal.getZExtValue())
                          : init->intVal.getSExtValue();
    return Interval::point(v);
  }

  std::optional<BaseDomainT> ownedBase_;
  const BaseDomainT *base_ = nullptr;
  const HeapRegionOracle *oracle_ = nullptr;
  lotus::AliasAnalysisWrapper *aliasAnalysis_ = nullptr;
  const BlockTransferPolicy *blockTransferPolicy_ = nullptr;
  std::shared_ptr<SyntheticCellPool> cellPool_;
  mutable std::shared_ptr<const HeapRegionOracle> ownedOracle_;
  mutable const llvm::Module *ownedOracleModule_ = nullptr;
};

} // namespace plasma
} // namespace lotus
