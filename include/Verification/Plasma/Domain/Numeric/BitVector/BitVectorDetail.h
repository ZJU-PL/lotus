//===-- Verification/Plasma/Domain/Numeric/BitVector/BitVectorDetail.h --------------===//
//
// Shared internal helpers for the bit-vector numerical domains.  This header
// is an implementation detail and is not part of the public domain API.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/IR/ConstantRange.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Operator.h"
#include "llvm/IR/Value.h"
#include "llvm/Support/raw_ostream.h"

#include "Verification/Plasma/Domain/Core/AbstractDomain.h"
#include "Verification/Plasma/Domain/Core/DomainTransform.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorWrap.h"
#include "Verification/Plasma/Domain/Primitives/Integer.h"
#include "Verification/Plasma/Domain/Primitives/IntervalValue.h"
#include "Verification/Plasma/Domain/Primitives/LinearConstraints.h"
#include "Verification/Plasma/Domain/Primitives/MachineInteger.h"
#include "Verification/Plasma/Memory/HeapRegionOracle.h"
#include "Verification/Plasma/Support/Transition.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace lotus {
namespace plasma {
namespace bitvector_detail {

//===----------------------------------------------------------------------===//
// Synthetic LLVM Value tokens for view variables (U, S) and reinterpretation
// vocabularies (V, V', t, t', t'').
//===----------------------------------------------------------------------===//

/// Lightweight synthetic `llvm::Value` carrying an exact LLVM type while
/// returning false for `isa<Constant>`, `isa<Instruction>`, `isa<Argument>`,
/// `isa<BasicBlock>`, and `isa<GlobalValue>`.
class SyntheticBitVectorValue final : public llvm::Value {
public:
  SyntheticBitVectorValue(llvm::Type *ty, std::string tag)
      : llvm::Value(ty, llvm::Value::MemoryDefVal), tag_(std::move(tag)) {}
  ~SyntheticBitVectorValue() = default;

  const std::string &tag() const { return tag_; }

private:
  std::string tag_;
};

/// Canonical pool owning stable `SyntheticBitVectorValue` tokens. Held via
/// `std::shared_ptr` so synthetic `const llvm::Value*` pointers always outlive
/// every state referencing them.
class SyntheticBitVectorVarPool {
public:
  const llvm::Value *getOrCreate(const std::string &key, llvm::Type *ty) {
    if (!ty || !ty->isFirstClassType())
      return nullptr;
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = named_.find(std::make_pair(key, ty));
    if (it != named_.end())
      return it->second.get();
    auto val = std::make_unique<SyntheticBitVectorValue>(ty, key);
    const llvm::Value *ptr = val.get();
    reverse_[ptr] = key;
    named_.emplace(std::make_pair(key, ty), std::move(val));
    return ptr;
  }

  const llvm::Value *getOrCreateForOrigin(const std::string &kind,
                                          const llvm::Value *origin,
                                          llvm::Type *ty) {
    if (!ty || !ty->isFirstClassType())
      return nullptr;
    std::lock_guard<std::mutex> lock(mutex_);
    const auto key = std::make_tuple(kind, origin, ty);
    auto it = byOrigin_.find(key);
    if (it != byOrigin_.end())
      return it->second.get();
    std::string tag = kind + "_" + std::to_string(nextId_++);
    auto val = std::make_unique<SyntheticBitVectorValue>(ty, tag);
    const llvm::Value *ptr = val.get();
    reverse_[ptr] = tag;
    byOrigin_.emplace(key, std::move(val));
    return ptr;
  }

  const llvm::Value *createFresh(const std::string &prefix, llvm::Type *ty) {
    if (!ty || !ty->isFirstClassType())
      return nullptr;
    std::lock_guard<std::mutex> lock(mutex_);
    std::string tag = prefix + "_" + std::to_string(nextId_++);
    auto val = std::make_unique<SyntheticBitVectorValue>(ty, tag);
    const llvm::Value *ptr = val.get();
    reverse_[ptr] = tag;
    fresh_.push_back(std::move(val));
    return ptr;
  }

  bool isSynthetic(const llvm::Value *v) const {
    if (!v)
      return false;
    std::lock_guard<std::mutex> lock(mutex_);
    return reverse_.count(v) != 0;
  }

  std::optional<std::string> tagOf(const llvm::Value *v) const {
    if (!v)
      return std::nullopt;
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = reverse_.find(v);
    if (it == reverse_.end())
      return std::nullopt;
    return it->second;
  }

private:
  mutable std::mutex mutex_;
  std::uint64_t nextId_ = 0;
  std::map<std::pair<std::string, llvm::Type *>,
           std::unique_ptr<SyntheticBitVectorValue>>
      named_;
  std::map<std::tuple<std::string, const llvm::Value *, llvm::Type *>,
           std::unique_ptr<SyntheticBitVectorValue>>
      byOrigin_;
  std::vector<std::unique_ptr<SyntheticBitVectorValue>> fresh_;
  std::unordered_map<const llvm::Value *, std::string> reverse_;
};

//===----------------------------------------------------------------------===//
// Domain capability traits
//===----------------------------------------------------------------------===//

template <typename D, typename = void>
struct HasQueryInterval : std::false_type {};
template <typename D>
struct HasQueryInterval<D, std::void_t<decltype(D::queryInterval(
                               std::declval<const typename D::State &>(),
                               std::declval<const llvm::Value *>()))>>
    : std::true_type {};

template <typename D, typename = void>
struct HasQueryDiffBound : std::false_type {};
template <typename D>
struct HasQueryDiffBound<D, std::void_t<decltype(D::queryDiffBound(
                                std::declval<const typename D::State &>(),
                                std::declval<const llvm::Value *>(),
                                std::declval<const llvm::Value *>()))>>
    : std::true_type {};

template <typename D, typename = void>
struct HasQuerySumInterval : std::false_type {};
template <typename D>
struct HasQuerySumInterval<D, std::void_t<decltype(D::querySumInterval(
                                  std::declval<const typename D::State &>(),
                                  std::declval<const llvm::Value *>(),
                                  std::declval<const llvm::Value *>()))>>
    : std::true_type {};

template <typename D, typename = void>
struct HasTrackedVariables : std::false_type {};
template <typename D>
struct HasTrackedVariables<D, std::void_t<decltype(D::trackedVariables(
                                  std::declval<const typename D::State &>()))>>
    : std::true_type {};

template <typename D, typename = void>
struct HasQueryPointer : std::false_type {};
template <typename D>
struct HasQueryPointer<D, std::void_t<decltype(D::queryPointer(
                              std::declval<const typename D::State &>(),
                              std::declval<const llvm::Value *>(),
                              std::declval<const HeapRegionOracle *>()))>>
    : std::true_type {};

template <typename D, typename = void>
struct HasQueryPtrRemainingBytes : std::false_type {};
template <typename D>
struct HasQueryPtrRemainingBytes<
    D, std::void_t<decltype(D::queryPtrRemainingBytes(
           std::declval<const typename D::State &>(),
           std::declval<const llvm::Value *>(),
           std::declval<const HeapRegionOracle *>()))>> : std::true_type {};

template <typename D, typename = void>
struct HasRefineInterval : std::false_type {};
template <typename D>
struct HasRefineInterval<D, std::void_t<decltype(D::refineInterval(
                                std::declval<typename D::State &>(),
                                std::declval<const llvm::Value *>(),
                                std::declval<const Interval &>()))>>
    : std::true_type {};

template <typename D, typename = void>
struct HasGetMaxRelationalVars : std::false_type {};
template <typename D>
struct HasGetMaxRelationalVars<
    D, std::void_t<decltype(std::declval<const D &>().getMaxRelationalVars())>>
    : std::true_type {};

template <typename D, typename = void>
struct HasGetMaxPackSize : std::false_type {};
template <typename D>
struct HasGetMaxPackSize<
    D, std::void_t<decltype(std::declval<const D &>().getMaxPackSize())>>
    : std::true_type {};

template <typename S, typename = void>
struct HasVarToIndex : std::false_type {};
template <typename S>
struct HasVarToIndex<S, std::void_t<decltype(std::declval<const S &>().varToIndex())>>
    : std::true_type {};

template <typename S, typename = void>
struct HasOctagonClosedMatrix : std::false_type {};
template <typename S>
struct HasOctagonClosedMatrix<
    S, std::void_t<decltype(std::declval<const S &>().varToIndex()),
                   decltype(std::declval<const S &>().hasNegativeSelfLoop()),
                   decltype(std::declval<const S &>().closedMatrix().get(
                       std::size_t{0}, std::size_t{0}))>> : std::true_type {};

template <typename S, typename = void>
struct HasPackedOctagonPacks : std::false_type {};
template <typename S>
struct HasPackedOctagonPacks<
    S, std::void_t<decltype(std::declval<const S &>().hasAnyNegativeSelfLoop()),
                   decltype(std::declval<const S &>().packs().findPackId(
                       std::declval<const llvm::Value *>())),
                   decltype(std::declval<const S &>()
                                .packs()
                                .getPack(0)
                                ->closedMatrix()
                                .get(std::size_t{0}, std::size_t{0}))>>
    : std::true_type {};

template <typename D, typename = void>
struct HasShiftVar : std::false_type {};
template <typename D>
struct HasShiftVar<D, std::void_t<decltype(D::shiftVar(
                          std::declval<typename D::State &>(),
                          std::declval<const llvm::Value *>(),
                          std::declval<int64_t>()))>> : std::true_type {};

template <typename D, typename = void>
struct HasAssignAffineUnwrapped : std::false_type {};
template <typename D>
struct HasAssignAffineUnwrapped<
    D, std::void_t<decltype(D::assignAffineUnwrapped(
           std::declval<typename D::State &>(),
           std::declval<const llvm::Value *>(),
           std::declval<const llvm::Value *>(), std::declval<int>(),
           std::declval<int64_t>()))>> : std::true_type {};

template <typename D, typename = void>
struct HasAddConstraints : std::false_type {};
template <typename D>
struct HasAddConstraints<
    D, std::void_t<decltype(D::addConstraints(
           std::declval<typename D::State &>(),
           std::declval<const std::vector<LinearConstraint> &>()))>>
    : std::true_type {};

template <typename D, typename = void>
struct HasAssignLinear : std::false_type {};
template <typename D>
struct HasAssignLinear<D, std::void_t<decltype(D::assignLinear(
                              std::declval<typename D::State &>(),
                              std::declval<const llvm::Value *>(),
                              std::declval<const LinearExpression &>()))>>
    : std::true_type {};

template <typename D, typename = void>
struct HasSetInterval : std::false_type {};
template <typename D>
struct HasSetInterval<
    D, std::void_t<decltype(std::declval<typename D::State &>().set(
           std::declval<const llvm::Value *>(), std::declval<Interval>()))>>
    : std::true_type {};

template <typename D, typename = void>
struct HasAssumeCondition : std::false_type {};
template <typename D>
struct HasAssumeCondition<
    D, std::void_t<decltype(std::declval<const D &>().assumeCondition(
           std::declval<const typename D::State &>(),
           std::declval<const llvm::Value *>(), std::declval<bool>()))>>
    : std::true_type {};

template <typename D, typename = void> struct HasForget : std::false_type {};
template <typename D>
struct HasForget<D, std::void_t<decltype(std::declval<const D &>().forget(
                        std::declval<typename D::State>(),
                        std::declval<const llvm::Value *>()))>>
    : std::true_type {};

template <typename S, typename = void>
struct HasConnectedVariablePacks : std::false_type {};
template <typename S>
struct HasConnectedVariablePacks<
    S, std::void_t<decltype(std::declval<const S &>().connectedVariablePacks())>>
    : std::true_type {};

template <typename S, typename = void> struct HasPrint : std::false_type {};
template <typename S>
struct HasPrint<S, std::void_t<decltype(std::declval<const S &>().print(
                       std::declval<llvm::raw_ostream &>()))>>
    : std::true_type {};

template <typename D, typename = void> struct HasDomainPrint : std::false_type {};
template <typename D>
struct HasDomainPrint<
    D, std::void_t<decltype(std::declval<const D &>().print(
           std::declval<llvm::raw_ostream &>(),
           std::declval<const typename D::State &>()))>> : std::true_type {};

template <typename D>
struct CanAddConstraints
    : std::integral_constant<bool, HasAddConstraints<D>::value ||
                                       HasRefineInterval<D>::value> {};

template <typename D>
struct CanShiftVar
    : std::integral_constant<bool, HasShiftVar<D>::value ||
                                       (HasSetInterval<D>::value &&
                                        !HasAddConstraints<D>::value) ||
                                       CanAddConstraints<D>::value> {};

template <typename D>
struct CanAssignAffineUnwrapped
    : std::integral_constant<bool, HasAssignAffineUnwrapped<D>::value ||
                                       (HasSetInterval<D>::value &&
                                        !HasAddConstraints<D>::value) ||
                                       CanAddConstraints<D>::value> {};

template <typename D>
struct SupportsLazyBitVectorTransfer
    : std::integral_constant<bool, CanShiftVar<D>::value &&
                                       CanAssignAffineUnwrapped<D>::value &&
                                       CanAddConstraints<D>::value> {};

inline bool isUndefOrPoison(const llvm::Value *value) {
  return value && (llvm::isa<llvm::UndefValue>(value) ||
                   llvm::isa<llvm::PoisonValue>(value));
}

template <typename D>
Interval queryInterval(const D &domain, const typename D::State &state,
                       const llvm::Value *value) {
  (void)domain;
  if constexpr (HasQueryInterval<D>::value)
    return D::queryInterval(state, value);
  else
    return Interval::top();
}

template <typename D>
std::optional<int64_t>
queryDiffBoundDirect(const D &domain, const typename D::State &state,
                     const llvm::Value *v1, const llvm::Value *v2) {
  if (!v1 || !v2 || domain.isBottom(state) || isUndefOrPoison(v1) ||
      isUndefOrPoison(v2))
    return std::nullopt;
  if (v1 == v2)
    return int64_t{0};
  if constexpr (HasQueryDiffBound<D>::value) {
    return D::queryDiffBound(state, v1, v2);
  } else if constexpr (HasOctagonClosedMatrix<typename D::State>::value) {
    if (state.hasNegativeSelfLoop())
      return std::nullopt;
    auto it1 = state.varToIndex().find(v1);
    auto it2 = state.varToIndex().find(v2);
    if (it1 != state.varToIndex().end() && it2 != state.varToIndex().end()) {
      const auto &closed = state.closedMatrix();
      if (closed.hasNegativeSelfLoop())
        return std::nullopt;
      std::optional<int64_t> hi = closed.get(2 * it2->second, 2 * it1->second);
      if (auto h2 = closed.get(2 * it1->second + 1, 2 * it2->second + 1))
        hi = hi ? std::min(*hi, *h2) : h2;
      return hi;
    }
    return std::nullopt;
  } else {
    return std::nullopt;
  }
}

template <typename D>
Interval queryRelationalDiffInterval(const D &domain,
                                     const typename D::State &state,
                                     const llvm::Value *lhs,
                                     const llvm::Value *rhs) {
  if (isUndefOrPoison(lhs) || isUndefOrPoison(rhs))
    return Interval::top();
  Interval out =
      queryInterval(domain, state, lhs).subtract(queryInterval(domain, state, rhs));
  if (out.isBottom())
    return out;
  auto hi = queryDiffBoundDirect(domain, state, lhs, rhs);
  std::optional<int64_t> lo;
  if (auto negLo = queryDiffBoundDirect(domain, state, rhs, lhs)) {
    int64_t lb;
    if (!__builtin_sub_overflow(int64_t{0}, *negLo, &lb))
      lo = lb;
  }
  if (lo || hi)
    out = out.intersect(Interval{lo, hi, false});
  return out;
}

template <typename D>
Interval queryRelationalSumInterval(const D &domain,
                                    const typename D::State &state,
                                    const llvm::Value *lhs,
                                    const llvm::Value *rhs) {
  if (isUndefOrPoison(lhs) || isUndefOrPoison(rhs))
    return Interval::top();
  if constexpr (HasQuerySumInterval<D>::value) {
    return D::querySumInterval(state, lhs, rhs);
  } else {
    Interval box =
        queryInterval(domain, state, lhs).add(queryInterval(domain, state, rhs));
    if (box.isBottom())
      return box;
    if constexpr (HasOctagonClosedMatrix<typename D::State>::value) {
      if (state.hasNegativeSelfLoop())
        return Interval::bottom();
      auto it1 = state.varToIndex().find(lhs);
      auto it2 = state.varToIndex().find(rhs);
      if (it1 != state.varToIndex().end() && it2 != state.varToIndex().end()) {
        const auto &closed = state.closedMatrix();
        if (closed.hasNegativeSelfLoop())
          return Interval::bottom();
        std::optional<int64_t> relHi =
            closed.get(2 * it2->second + 1, 2 * it1->second);
        if (auto h2 = closed.get(2 * it1->second + 1, 2 * it2->second))
          relHi = relHi ? std::min(*relHi, *h2) : h2;
        std::optional<int64_t> relLo;
        std::optional<int64_t> negHi =
            closed.get(2 * it2->second, 2 * it1->second + 1);
        if (auto n2 = closed.get(2 * it1->second, 2 * it2->second + 1))
          negHi = negHi ? std::min(*negHi, *n2) : n2;
        if (negHi) {
          int64_t lb;
          if (!__builtin_sub_overflow(int64_t{0}, *negHi, &lb))
            relLo = lb;
        }
        box = box.intersect(Interval{relLo, relHi, false});
      }
    } else if constexpr (HasPackedOctagonPacks<typename D::State>::value) {
      if (state.hasAnyNegativeSelfLoop())
        return Interval::bottom();
      auto id1 = state.packs().findPackId(lhs);
      auto id2 = state.packs().findPackId(rhs);
      if (id1 && id2 && *id1 == *id2) {
        if (auto pack = state.packs().getPack(*id1)) {
          auto it1 = pack->varToIndex.find(lhs);
          auto it2 = pack->varToIndex.find(rhs);
          if (it1 != pack->varToIndex.end() && it2 != pack->varToIndex.end()) {
            const auto &closed = pack->closedMatrix();
            if (closed.hasNegativeSelfLoop())
              return Interval::bottom();
            std::optional<int64_t> relHi =
                closed.get(2 * it2->second + 1, 2 * it1->second);
            if (auto h2 = closed.get(2 * it1->second + 1, 2 * it2->second))
              relHi = relHi ? std::min(*relHi, *h2) : h2;
            std::optional<int64_t> relLo;
            std::optional<int64_t> negHi =
                closed.get(2 * it2->second, 2 * it1->second + 1);
            if (auto n2 = closed.get(2 * it1->second, 2 * it2->second + 1))
              negHi = negHi ? std::min(*negHi, *n2) : n2;
            if (negHi) {
              int64_t lb;
              if (!__builtin_sub_overflow(int64_t{0}, *negHi, &lb))
                relLo = lb;
            }
            box = box.intersect(Interval{relLo, relHi, false});
          }
        }
      }
    }
    return box;
  }
}

template <typename D>
std::vector<const llvm::Value *>
trackedVariables(const typename D::State &state) {
  if constexpr (HasTrackedVariables<D>::value)
    return D::trackedVariables(state);
  else
    return {};
}

template <typename D>
void refineInterval(const D &, typename D::State &state,
                    const llvm::Value *value, const Interval &interval) {
  if constexpr (HasRefineInterval<D>::value)
    D::refineInterval(state, value, interval);
  else if constexpr (HasSetInterval<D>::value) {
    if (value && !llvm::isa<llvm::Constant>(value))
      state.set(value, interval);
  } else {
    (void)state, (void)value, (void)interval;
  }
}

template <typename D>
bool addConstraints(const D &domain, typename D::State &state,
                    const std::vector<LinearConstraint> &constraints,
                    std::size_t extraPackCap = 0) {
  if (domain.isBottom(state) || constraints.empty())
    return true;
  if constexpr (HasAddConstraints<D>::value) {
    if constexpr (HasGetMaxRelationalVars<D>::value) {
      std::size_t cap = domain.getMaxRelationalVars();
      if constexpr (HasVarToIndex<typename D::State>::value)
        cap = std::max<std::size_t>(cap, state.varToIndex().size() + 4);
      D::addConstraints(state, constraints, cap + extraPackCap);
    } else if constexpr (HasGetMaxPackSize<D>::value) {
      D::addConstraints(state, constraints,
                        domain.getMaxPackSize() + extraPackCap);
    } else {
      D::addConstraints(state, constraints);
    }
    return true;
  } else if constexpr (HasRefineInterval<D>::value) {
    if (!solveLinearConstraints(
            constraints,
            [&](const llvm::Value *v) { return queryInterval(domain, state, v); },
            [&](const llvm::Value *v, const Interval &iv) {
              refineInterval(domain, state, v, iv);
              return !domain.isBottom(state);
            },
            /*cycles=*/8, /*localRefinement=*/HasSetInterval<D>::value)) {
      state = domain.bottom();
    }
    return true;
  } else {
    (void)domain, (void)state, (void)constraints, (void)extraPackCap;
    return false;
  }
}

template <typename D>
bool shiftVar(const D &domain, typename D::State &state,
              const llvm::Value *value, int64_t delta) {
  if (!value || delta == 0 || domain.isBottom(state) ||
      llvm::isa<llvm::Constant>(value) ||
      (!value->getType()->isIntegerTy() && !value->getType()->isPointerTy()))
    return true;
  if constexpr (HasShiftVar<D>::value) {
    if constexpr (HasGetMaxPackSize<D>::value)
      D::shiftVar(state, value, delta, domain.getMaxPackSize());
    else
      D::shiftVar(state, value, delta);
    return true;
  } else if constexpr (HasSetInterval<D>::value && !HasAddConstraints<D>::value) {
    Interval cur = queryInterval(domain, state, value);
    if (cur.isBottom())
      state = domain.bottom();
    else
      state.set(value, cur.add(Interval::point(delta)));
    return true;
  } else if constexpr (CanAddConstraints<D>::value) {
    if (!domain.supportsRename() || !domain.supportsForget())
      return false;
    SyntheticBitVectorValue tmpVal(value->getType(), "bv_shift_tmp");
    const llvm::Value *tmp = &tmpVal;
    state = domain.renameVars(std::move(state), {{value, tmp}});
    if (domain.isBottom(state))
      return true;
    LinearExpression eq;
    eq.terms[value] = 1;
    eq.terms[tmp] = -1;
    eq.constant = -Integer(delta);
    addConstraints(domain, state,
                   {LinearConstraint{std::move(eq), LinearRelation::Equal}},
                   /*extraPackCap=*/1);
    if (!domain.isBottom(state))
      state = domain.forgetVars(std::move(state), {tmp});
    return true;
  } else {
    return false;
  }
}

template <typename D>
bool assignAffineUnwrapped(const D &domain, typename D::State &state,
                           const llvm::Value *dst, const llvm::Value *src,
                           int sign, int64_t offset) {
  if (!dst || domain.isBottom(state) || llvm::isa<llvm::Constant>(dst) ||
      (sign != 1 && sign != -1) ||
      (!dst->getType()->isIntegerTy() && !dst->getType()->isPointerTy()))
    return true;
  if constexpr (HasAssignAffineUnwrapped<D>::value) {
    if constexpr (HasGetMaxPackSize<D>::value)
      D::assignAffineUnwrapped(state, dst, src, sign, offset,
                               domain.getMaxPackSize());
    else
      D::assignAffineUnwrapped(state, dst, src, sign, offset);
    return true;
  } else if constexpr (HasSetInterval<D>::value && !HasAddConstraints<D>::value) {
    if (!src) {
      state.set(dst, Interval::point(offset));
      return true;
    }
    if (isUndefOrPoison(src)) {
      state.set(dst, Interval::top());
      return true;
    }
    Interval cur = queryInterval(domain, state, src);
    if (cur.isBottom()) {
      state = domain.bottom();
      return true;
    }
    if (sign < 0)
      cur = cur.negate();
    state.set(dst, cur.add(Interval::point(offset)));
    return true;
  } else if constexpr (CanAddConstraints<D>::value) {
    if (!domain.supportsForget())
      return false;
    if (!src) {
      state = domain.forgetVars(std::move(state), {dst});
      refineInterval(domain, state, dst, Interval::point(offset));
      return true;
    }
    if (isUndefOrPoison(src)) {
      state = domain.forgetVars(std::move(state), {dst});
      return true;
    }
    if (const auto *ci = llvm::dyn_cast<llvm::ConstantInt>(src)) {
      state = domain.forgetVars(std::move(state), {dst});
      if (ci->getBitWidth() <= 64) {
        const int64_t cv = ci->getBitWidth() == 1 ? (ci->isZero() ? 0 : 1)
                                                  : ci->getSExtValue();
        const __int128 val = static_cast<__int128>(sign) * cv + offset;
        if (val >= std::numeric_limits<int64_t>::min() &&
            val <= std::numeric_limits<int64_t>::max())
          refineInterval(domain, state, dst,
                         Interval::point(static_cast<int64_t>(val)));
      }
      return true;
    }
    if (const auto *cpn = llvm::dyn_cast<llvm::ConstantPointerNull>(src)) {
      state = domain.forgetVars(std::move(state), {dst});
      if (cpn->getType()->getPointerAddressSpace() == 0)
        refineInterval(domain, state, dst, Interval::point(offset));
      return true;
    }
    if (llvm::isa<llvm::Constant>(src)) {
      state = domain.forgetVars(std::move(state), {dst});
      return true;
    }
    if (dst == src) {
      if (sign == 1 && offset == 0)
        return true;
      if (!domain.supportsRename())
        return false;
      SyntheticBitVectorValue tmpVal(dst->getType(), "bv_aff_tmp");
      const llvm::Value *tmp = &tmpVal;
      state = domain.renameVars(std::move(state), {{dst, tmp}});
      if (domain.isBottom(state))
        return true;
      LinearExpression eq;
      eq.terms[dst] = 1;
      eq.terms[tmp] = -sign;
      eq.constant = -Integer(offset);
      addConstraints(domain, state,
                     {LinearConstraint{std::move(eq), LinearRelation::Equal}},
                     /*extraPackCap=*/1);
      if (!domain.isBottom(state))
        state = domain.forgetVars(std::move(state), {tmp});
      return true;
    }
    state = domain.forgetVars(std::move(state), {dst});
    if (domain.isBottom(state))
      return true;
    LinearExpression eq;
    eq.terms[dst] = 1;
    eq.terms[src] = -sign;
    eq.constant = -Integer(offset);
    addConstraints(domain, state,
                   {LinearConstraint{std::move(eq), LinearRelation::Equal}});
    return true;
  } else {
    return false;
  }
}

template <typename D>
void assignLinear(const D &, typename D::State &state, const llvm::Value *value,
                  const LinearExpression &expression) {
  if constexpr (HasAssignLinear<D>::value)
    D::assignLinear(state, value, expression);
  else
    (void)state, (void)value, (void)expression;
}

template <typename D>
void setInterval(const D &, typename D::State &state, const llvm::Value *value,
                 const Interval &interval) {
  if constexpr (HasSetInterval<D>::value)
    state.set(value, interval);
  else
    (void)state, (void)value, (void)interval;
}

template <typename D>
std::pair<typename D::State, bool>
forgetSingle(const D &domain, typename D::State state,
             const llvm::Value *value) {
  if constexpr (HasForget<D>::value) {
    return {domain.forget(std::move(state), value), true};
  } else if (domain.supportsForget()) {
    return {domain.forgetVars(std::move(state), {value}), true};
  } else {
    return {std::move(state), false};
  }
}

template <typename D>
typename D::State forget(const D &domain, typename D::State state,
                         const llvm::Value *value) {
  return forgetSingle(domain, std::move(state), value).first;
}

template <typename D>
typename D::State assumeConditionIfSupported(const D &domain,
                                             const typename D::State &state,
                                             const llvm::Value *condition,
                                             bool truthy) {
  if constexpr (HasAssumeCondition<D>::value)
    return domain.assumeCondition(state, condition, truthy);
  else {
    (void)domain, (void)condition, (void)truthy;
    return state;
  }
}

/// Compute the subset of variables in `state` that transitively depend on
/// `target` via relational constraints (VMCAI'17 `DependentVoc_t(i)`).
template <typename D>
std::set<const llvm::Value *>
dependentVocabulary(const D &domain, const typename D::State &state,
                    const llvm::Value *target) {
  (void)domain;
  std::set<const llvm::Value *> deps;
  if (!target)
    return deps;
  if constexpr (HasConnectedVariablePacks<typename D::State>::value) {
    for (const auto &pack : state.connectedVariablePacks()) {
      if (std::find(pack.begin(), pack.end(), target) != pack.end()) {
        for (const llvm::Value *v : pack)
          if (v && v != target)
            deps.insert(v);
      }
    }
    return deps;
  }
  for (const llvm::Value *v : trackedVariables<D>(state))
    if (v && v != target)
      deps.insert(v);
  return deps;
}

//===----------------------------------------------------------------------===//
// Wrap-around (VMCAI'17 Algorithm 1) & Box Distance (VMCAI'17 Section 4.1)
//===----------------------------------------------------------------------===//

inline bool validWrapType(BitVectorWrapType type) {
  return type.bitWidth >= 1 && type.bitWidth <= 64;
}

inline Interval wrapRange(BitVectorWrapType type) {
  if (type.isUnsigned)
    return machine_integer::unsignedRange(type.bitWidth);
  return machine_integer::range(type.bitWidth);
}

inline Integer wrapMinimum(BitVectorWrapType type) {
  if (type.isUnsigned)
    return Integer(0);
  if (type.bitWidth == 1)
    return Integer(0);
  return -Integer::powerOfTwo(type.bitWidth - 1);
}

inline Integer wrapPeriod(BitVectorWrapType type) {
  return Integer::powerOfTwo(type.bitWidth);
}

inline bool intervalWithinRange(const Interval &current,
                                const Interval &range) {
  if (current.isBottom() || range.isBottom())
    return false;
  if (range.lo && (!current.lo || *current.lo < *range.lo))
    return false;
  if (range.hi && (!current.hi || *current.hi > *range.hi))
    return false;
  return true;
}

inline std::optional<int64_t> asInt64(const Integer &value) {
  return value.fitsInt64() ? std::optional<int64_t>(value.int64())
                           : std::nullopt;
}

inline Interval intervalFromIntegers(const Integer &lo, const Integer &hi) {
  if (lo > hi)
    return Interval::bottom();
  const Integer min64(std::numeric_limits<int64_t>::min());
  const Integer max64(std::numeric_limits<int64_t>::max());
  std::optional<int64_t> loOpt;
  if (lo.fitsInt64())
    loOpt = lo.int64();
  else if (lo > max64)
    loOpt = std::numeric_limits<int64_t>::max();
  std::optional<int64_t> hiOpt;
  if (hi.fitsInt64())
    hiOpt = hi.int64();
  else if (hi < min64)
    hiOpt = std::numeric_limits<int64_t>::min();
  return Interval{loOpt, hiOpt, false};
}

/// Return all concrete wrap quadrants `(qlo, qhi)` intersecting `value`
/// together with their quadrant index `q = floor((v - m) / s)`.
/// Empty return indicates either bottom or too many quadrants (> maxQuadrants)
/// / unbounded input, in which case the caller falls back to `RM_{v}(a) ⊓ b`.
struct WrapQuadrant {
  Integer q = 0;
  Integer lo = 0;
  Integer hi = 0;
};

inline std::vector<WrapQuadrant>
wrapQuadrants(const Interval &value, BitVectorWrapType type,
              std::size_t maxQuadrants) {
  std::vector<WrapQuadrant> result;
  if (value.isBottom() || !validWrapType(type))
    return result;
  if (!value.lo || !value.hi)
    return result;
  const Integer minimum = wrapMinimum(type);
  const Integer period = wrapPeriod(type);
  const Integer maximum = minimum + period - 1;
  const Integer lowerQ = floorDivide(Integer(*value.lo) - minimum, period);
  const Integer upperQ = floorDivide(Integer(*value.hi) - minimum, period);
  if (upperQ < lowerQ || (upperQ - lowerQ) > Integer(maxQuadrants))
    return result;
  for (Integer q = lowerQ; q <= upperQ; q = q + 1) {
    const Integer qlo = std::max(Integer(*value.lo), minimum + q * period);
    const Integer qhi = std::min(Integer(*value.hi), maximum + q * period);
    if (qlo <= qhi)
      result.push_back(WrapQuadrant{q, qlo, qhi});
  }
  return result;
}

/// Implement VMCAI'17 Algorithm 1 (`WRAP`) for a single variable and return
/// one base-domain state per feasible quadrant.
///
/// Crucially, quadrant displacement `v := v - q * 2^w` uses an **unwrapped
/// mathematical-integer** shift (`D::shiftVar`), never a bit-width-normalized
/// machine assignment (which would zero out `-q * 2^w` mod `2^w` and intersect
/// out-of-range quadrants to bottom).
template <typename D>
std::vector<typename D::State>
wrapDisjuncts(const D &domain, const typename D::State &input,
              const llvm::Value *value, BitVectorWrapType type,
              std::size_t maxQuadrants = 16) {
  using State = typename D::State;
  if (domain.isBottom(input))
    return {};
  if (!value || !value->getType()->isIntegerTy() || !validWrapType(type))
    return {input};
  const Interval current = queryInterval(domain, input, value);
  if (current.isBottom())
    return {};
  const Interval range = wrapRange(type);
  if (intervalWithinRange(current, range))
    return {input};

  auto fallbackBound = [&](const State &src) -> std::vector<State> {
    auto [bounded, forgot] = forgetSingle(domain, src, value);
    if (!forgot)
      return {domain.top()};
    refineInterval(domain, bounded, value, range);
    return domain.isBottom(bounded) ? std::vector<State>{}
                                    : std::vector<State>{bounded};
  };

  const auto quadrants = wrapQuadrants(current, type, maxQuadrants);
  if (quadrants.empty())
    return fallbackBound(input);

  std::vector<State> result;
  result.reserve(quadrants.size());
  const Integer period = wrapPeriod(type);
  for (const auto &quadrant : quadrants) {
    State branch = input;
    const Interval oldRange = intervalFromIntegers(quadrant.lo, quadrant.hi);
    refineInterval(domain, branch, value, oldRange);
    if (domain.isBottom(branch))
      continue;
    if (quadrant.q != 0) {
      const Integer delta = -quadrant.q * period;
      bool displaced = false;
      if (delta.fitsInt64() && CanShiftVar<D>::value) {
        displaced = shiftVar(domain, branch, value, delta.int64());
      } else if constexpr (HasSetInterval<D>::value) {
        const Integer shiftedLo = quadrant.lo + delta;
        const Integer shiftedHi = quadrant.hi + delta;
        setInterval(domain, branch, value,
                    intervalFromIntegers(shiftedLo, shiftedHi));
        displaced = true;
      }
      if (!displaced) {
        // Sound fallback when delta cannot be represented directly in the base
        // carrier (e.g., 64-bit unsigned displacement of ±2^64 in int64 DBMs):
        // forget `value` and re-impose the target shifted interval (intersected
        // with type range).
        auto [unconstrained, forgot] = forgetSingle(domain, branch, value);
        if (!forgot)
          return {domain.top()};
        branch = std::move(unconstrained);
        const Interval shifted =
            intervalFromIntegers(quadrant.lo + delta, quadrant.hi + delta);
        refineInterval(domain, branch, value, shifted);
      }
    }
    refineInterval(domain, branch, value, range);
    if (!domain.isBottom(branch))
      result.push_back(std::move(branch));
  }
  return result;
}

inline std::tuple<unsigned, uint64_t> intervalDistance(const Interval &a,
                                                       const Interval &b) {
  if (a.isBottom() || b.isBottom())
    return {0, 0};
  const bool incompatible =
      (!a.lo && b.lo) || (a.lo && !b.lo) || (!a.hi && b.hi) || (a.hi && !b.hi);
  if (incompatible)
    return {1, 0};
  if ((!a.hi || !b.lo || *a.hi >= *b.lo) && (!b.hi || !a.lo || *b.hi >= *a.lo))
    return {0, 0};
  __int128 gap = 0;
  if (a.hi && b.lo && *a.hi < *b.lo)
    gap = static_cast<__int128>(*b.lo) - *a.hi;
  else if (b.hi && a.lo && *b.hi < *a.lo)
    gap = static_cast<__int128>(*a.lo) - *b.hi;
  if (gap < 0)
    gap = 0;
  if (gap > std::numeric_limits<uint64_t>::max())
    gap = std::numeric_limits<uint64_t>::max();
  return {0, static_cast<uint64_t>(gap)};
}

template <typename D>
std::tuple<unsigned, uint64_t> distance(const D &domain,
                                        const typename D::State &a,
                                        const typename D::State &b) {
  unsigned incompatible = 0;
  uint64_t gap = 0;
  auto vars = trackedVariables<D>(a);
  auto other = trackedVariables<D>(b);
  vars.insert(vars.end(), other.begin(), other.end());
  std::sort(vars.begin(), vars.end());
  vars.erase(std::unique(vars.begin(), vars.end()), vars.end());
  for (const llvm::Value *v : vars) {
    const auto d = intervalDistance(queryInterval(domain, a, v),
                                    queryInterval(domain, b, v));
    incompatible += std::get<0>(d);
    if (std::numeric_limits<uint64_t>::max() - gap < std::get<1>(d))
      gap = std::numeric_limits<uint64_t>::max();
    else
      gap += std::get<1>(d);
  }
  return {incompatible, gap};
}

template <typename S> void printState(const S &state, llvm::raw_ostream &out) {
  if constexpr (HasPrint<S>::value)
    state.print(out);
  else
    out << "<abstract state>\n";
}

template <typename D>
void printDomainState(const D &domain, const typename D::State &state,
                      llvm::raw_ostream &out) {
  if constexpr (HasDomainPrint<D>::value)
    domain.print(out, state);
  else
    printState(state, out);
}

template <typename D>
void applyForEach(
    const D &domain, typename D::State &state,
    const std::vector<const llvm::Value *> &vars,
    const std::function<void(typename D::State &, const llvm::Value *)> &fn) {
  for (const llvm::Value *v : vars)
    fn(state, v);
  (void)domain;
}

inline std::vector<const llvm::Value *>
transitionResults(const Transition &transition) {
  std::vector<const llvm::Value *> result;
  if (!transition.source)
    return result;
  bool active = transition.segmentStart == nullptr;
  for (const llvm::Instruction &instruction : *transition.source) {
    if (!active && &instruction == transition.segmentStart)
      active = true;
    if (!active)
      continue;
    if (transition.stopBefore && &instruction == transition.stopBefore)
      break;
    if (instruction.getType()->isIntegerTy())
      result.push_back(&instruction);
  }
  if (transition.target && transition.landsAtBlockEntry()) {
    for (const llvm::PHINode &phi : transition.target->phis())
      if (phi.getType()->isIntegerTy())
        result.push_back(&phi);
  }
  return result;
}

//===----------------------------------------------------------------------===//
// Linear expression and LLVM address/range utilities
//===----------------------------------------------------------------------===//

inline bool sameExpression(const LinearExpression &a,
                           const LinearExpression &b) {
  return a.constant == b.constant && a.terms == b.terms;
}

inline bool lessExpression(const LinearExpression &a,
                           const LinearExpression &b) {
  if (a.constant != b.constant)
    return a.constant < b.constant;
  auto ia = a.terms.begin(), ib = b.terms.begin();
  while (ia != a.terms.end() && ib != b.terms.end()) {
    if (ia->first != ib->first)
      return ia->first < ib->first;
    if (ia->second != ib->second)
      return ia->second < ib->second;
    ++ia;
    ++ib;
  }
  return ia == a.terms.end() && ib != b.terms.end();
}

inline LinearExpression negateExpression(const LinearExpression &input) {
  LinearExpression out;
  out.add(input, -1);
  return out;
}

inline bool containsVariable(const LinearExpression &expression,
                             const llvm::Value *value) {
  auto it = expression.terms.find(value);
  return it != expression.terms.end() && it->second != 0;
}

inline LinearExpression equalityForValues(const llvm::Value *lhs,
                                          const llvm::Value *rhs) {
  LinearExpression expression;
  if (lhs)
    expression.terms[lhs] = expression.terms[lhs] + 1;
  if (rhs)
    expression.terms[rhs] = expression.terms[rhs] - 1;
  if (lhs && lhs == rhs)
    expression.terms.erase(lhs);
  return expression;
}

inline bool containsUndefOrPoison(const LinearExpression &expression) {
  for (const auto &term : expression.terms)
    if (isUndefOrPoison(term.first))
      return true;
  return false;
}

inline LinearExpression valueExpression(const llvm::Value *value) {
  LinearExpression expression;
  if (const auto *constant =
          llvm::dyn_cast_or_null<llvm::ConstantInt>(value)) {
    if (constant->getBitWidth() <= 64)
      expression.constant = constant->getBitWidth() == 1
                                ? Integer(constant->isZero() ? 0 : 1)
                                : Integer(constant->getSExtValue());
  } else if (const auto *nullPtr =
                 llvm::dyn_cast_or_null<llvm::ConstantPointerNull>(value)) {
    if (nullPtr->getType()->getPointerAddressSpace() == 0)
      expression.constant = 0;
    else
      expression.terms[value] = 1;
  } else if (value) {
    expression.terms[value] = 1;
  }
  return expression;
}

inline unsigned pointerBitWidth(const llvm::Value *value,
                                const llvm::DataLayout *dl = nullptr) {
  if (value && value->getType()->isIntegerTy())
    return value->getType()->getIntegerBitWidth();
  if (dl && value && value->getType()->isPointerTy()) {
    const unsigned bits =
        dl->getPointerSizeInBits(value->getType()->getPointerAddressSpace());
    if (bits >= 1 && bits <= 64)
      return bits;
  }
  return 64;
}

inline uint64_t typeAllocByteSize(llvm::Type *ty,
                                  const llvm::DataLayout *dl = nullptr) {
  if (!ty || !ty->isSized())
    return 0;
  if (dl)
    return dl->getTypeAllocSize(ty);
  if (ty->isIntegerTy())
    return (ty->getIntegerBitWidth() + 7) / 8;
  if (ty->isPointerTy())
    return 8;
  if (const auto *arr = llvm::dyn_cast<llvm::ArrayType>(ty))
    return arr->getNumElements() * typeAllocByteSize(arr->getElementType(), dl);
  return 0;
}

/// Extract an affine byte-address expression from an LLVM pointer value,
/// stripping pointer casts (`bitcast`, `addrspacecast`, `inttoptr`) and
/// unfolding `getelementptr` constant/affine offsets.
inline LinearExpression
extractAddressExpression(const llvm::Value *ptr,
                         const llvm::DataLayout *dl = nullptr,
                         unsigned depth = 0) {
  if (!ptr || depth >= 16)
    return valueExpression(ptr);
  const unsigned addrBits = pointerBitWidth(ptr, dl);
  if (const auto *gep = llvm::dyn_cast<llvm::GEPOperator>(ptr)) {
    LinearExpression result =
        extractAddressExpression(gep->getPointerOperand(), dl, depth + 1);
    if (dl) {
      llvm::APInt constOffset(dl->getIndexTypeSizeInBits(gep->getType()), 0);
      if (gep->accumulateConstantOffset(*dl, constOffset)) {
        if (constOffset.getMinSignedBits() <= 64)
          result.constant = result.constant + Integer(constOffset.getSExtValue());
        return result;
      }
    }
    // General affine GEP walk: base + sum(stride_i * idx_i).
    // Soundness: LLVM sign-extends narrow GEP indices to the pointer index
    // width; only unfold non-constant indices whose bit-width >= addrBits so
    // modular equality / Z3 zext never misinterprets negative narrow indices.
    auto canUnfoldIndex = [&](const llvm::Value *idxVal) -> bool {
      return idxVal && idxVal->getType()->isIntegerTy() &&
             idxVal->getType()->getIntegerBitWidth() >= addrBits;
    };
    llvm::Type *curTy = gep->getSourceElementType();
    for (unsigned idxPos = 1; idxPos < gep->getNumOperands(); ++idxPos) {
      const llvm::Value *idxVal = gep->getOperand(idxPos);
      if (idxPos == 1) {
        const uint64_t stride = typeAllocByteSize(curTy, dl);
        if (stride == 0)
          return valueExpression(ptr);
        if (const auto *ci = llvm::dyn_cast<llvm::ConstantInt>(idxVal)) {
          if (ci->getBitWidth() <= 64)
            result.constant = result.constant +
                              Integer(ci->getSExtValue()) *
                                  Integer::unsignedValue(stride);
          else
            return valueExpression(ptr);
        } else if (canUnfoldIndex(idxVal)) {
          result.add(valueExpression(idxVal), Integer::unsignedValue(stride));
        } else {
          return valueExpression(ptr);
        }
        continue;
      }
      if (auto *st = llvm::dyn_cast<llvm::StructType>(curTy)) {
        const auto *ci = llvm::dyn_cast<llvm::ConstantInt>(idxVal);
        if (!ci || !dl || ci->getBitWidth() > 64)
          return valueExpression(ptr);
        const unsigned fieldIdx = static_cast<unsigned>(ci->getZExtValue());
        if (fieldIdx >= st->getNumElements())
          return valueExpression(ptr);
        const uint64_t fieldOff =
            dl->getStructLayout(st)->getElementOffset(fieldIdx);
        result.constant = result.constant + Integer::unsignedValue(fieldOff);
        curTy = st->getElementType(fieldIdx);
      } else if (auto *arr = llvm::dyn_cast<llvm::ArrayType>(curTy)) {
        curTy = arr->getElementType();
        const uint64_t stride = typeAllocByteSize(curTy, dl);
        if (stride == 0)
          return valueExpression(ptr);
        if (const auto *ci = llvm::dyn_cast<llvm::ConstantInt>(idxVal)) {
          if (ci->getBitWidth() <= 64)
            result.constant = result.constant +
                              Integer(ci->getSExtValue()) *
                                  Integer::unsignedValue(stride);
          else
            return valueExpression(ptr);
        } else if (canUnfoldIndex(idxVal)) {
          result.add(valueExpression(idxVal), Integer::unsignedValue(stride));
        } else {
          return valueExpression(ptr);
        }
      } else {
        return valueExpression(ptr);
      }
    }
    return result;
  }
  if (const auto *op = llvm::dyn_cast<llvm::Operator>(ptr)) {
    const unsigned opc = op->getOpcode();
    const llvm::Value *src = op->getOperand(0);
    if (opc == llvm::Instruction::BitCast) {
      return extractAddressExpression(src, dl, depth + 1);
    }
    if (opc == llvm::Instruction::AddrSpaceCast) {
      if (ptr->getType()->isPointerTy() && src->getType()->isPointerTy() &&
          ptr->getType()->getPointerAddressSpace() ==
              src->getType()->getPointerAddressSpace())
        return extractAddressExpression(src, dl, depth + 1);
    }
    if (opc == llvm::Instruction::IntToPtr ||
        opc == llvm::Instruction::PtrToInt) {
      // Only strip width-preserving int<->ptr casts (avoid losing upper bits
      // on ptrtoint truncation or conflating zero-extension widths).
      if (pointerBitWidth(src, dl) == addrBits)
        return extractAddressExpression(src, dl, depth + 1);
    }
  }
  return valueExpression(ptr);
}

inline const llvm::DataLayout *
dataLayoutForBlock(const llvm::BasicBlock *bb) {
  if (!bb || !bb->getParent() || !bb->getParent()->getParent())
    return nullptr;
  return &bb->getParent()->getParent()->getDataLayout();
}

inline bool expressionOccursIn(const LinearConstraint &constraint,
                               const llvm::Value *value) {
  return containsVariable(constraint.expression, value);
}

inline void eraseEqualitiesContaining(std::vector<LinearConstraint> &values,
                                      const llvm::Value *value) {
  values.erase(std::remove_if(values.begin(), values.end(),
                              [&](const LinearConstraint &constraint) {
                                return expressionOccursIn(constraint, value);
                              }),
               values.end());
}

inline bool containsConstraint(const std::vector<LinearConstraint> &values,
                               const LinearConstraint &needle) {
  for (const auto &value : values)
    if (value.relation == needle.relation &&
        sameExpression(value.expression, needle.expression))
      return true;
  return false;
}

inline Interval intervalForType(const llvm::Value *value) {
  if (!value || !value->getType()->isIntegerTy())
    return Interval::top();
  // The interval base domain in TR-1789 ranges over Z_(2^w), i.e. the
  // unsigned bit-vector representatives.
  return machine_integer::unsignedRange(value->getType()->getIntegerBitWidth());
}

inline uint64_t bitMask(unsigned width) {
  return width >= 64 ? ~uint64_t{0}
                     : (width == 0 ? 0 : ((uint64_t{1} << width) - 1));
}

inline uint64_t modularInverseOdd(uint64_t value, unsigned width) {
  const uint64_t mask = bitMask(width);
  uint64_t inverse = 1;
  // Newton iteration doubles the number of correct low bits each round.
  for (unsigned i = 0; i < 7; ++i)
    inverse = (inverse * (uint64_t{2} - value * inverse)) & mask;
  return inverse & mask;
}

inline Integer normalizeCoefficient(const Integer &value, unsigned width) {
  if (!width || width > 64)
    return value;
  return Integer::unsignedValue(value.bits(width).getZExtValue());
}

inline unsigned trailingZeroBits(uint64_t value, unsigned width) {
  value &= bitMask(width);
  if (!value)
    return width;
  unsigned count = 0;
  while (count < width && (value & 1u) == 0) {
    value >>= 1;
    ++count;
  }
  return count;
}

inline llvm::ConstantRange toUnsignedRange(const Interval &value,
                                           unsigned width) {
  if (value.isBottom())
    return llvm::ConstantRange::getEmpty(width);
  if (!width || width > 64)
    return llvm::ConstantRange::getFull(width ? width : 1);
  const Interval bounded =
      value.intersect(machine_integer::unsignedRange(width));
  if (bounded.isBottom())
    return llvm::ConstantRange::getEmpty(width);
  if (!bounded.lo && !bounded.hi)
    return llvm::ConstantRange::getFull(width);
  if (bounded.lo && !bounded.hi) {
    if (*bounded.lo <= 0)
      return llvm::ConstantRange::getFull(width);
    return llvm::ConstantRange::getNonEmpty(
        llvm::APInt(width, static_cast<uint64_t>(*bounded.lo)),
        llvm::APInt::getNullValue(width));
  }
  if (!bounded.lo || !bounded.hi)
    return llvm::ConstantRange::getFull(width);
  llvm::APInt lo(width, static_cast<uint64_t>(*bounded.lo));
  llvm::APInt hi(width, static_cast<uint64_t>(*bounded.hi));
  if (hi.isAllOnes())
    return llvm::ConstantRange::getNonEmpty(lo,
                                            llvm::APInt::getNullValue(width));
  return llvm::ConstantRange::getNonEmpty(lo, hi + 1);
}

inline Interval fromUnsignedRange(const llvm::ConstantRange &range) {
  if (range.isEmptySet())
    return Interval::bottom();
  if (range.getBitWidth() > 64)
    return Interval::top();
  if (range.isSingleElement()) {
    const uint64_t value = range.getSingleElement()->getZExtValue();
    if (value <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max()))
      return Interval::point(static_cast<int64_t>(value));
    return Interval{std::numeric_limits<int64_t>::max(), std::nullopt, false};
  }
  const uint64_t lo = range.getUnsignedMin().getZExtValue();
  const uint64_t hi = range.getUnsignedMax().getZExtValue();
  constexpr uint64_t kMaxS64 =
      static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
  if (lo > kMaxS64)
    return Interval{std::numeric_limits<int64_t>::max(), std::nullopt, false};
  if (hi > kMaxS64)
    return Interval{static_cast<int64_t>(lo), std::nullopt, false};
  return Interval{static_cast<int64_t>(lo), static_cast<int64_t>(hi), false};
}

/// Exact modular scalar multiplication `coeff * range (mod 2^width)` over
/// `llvm::ConstantRange` (handling negative modular representatives such as
/// `2^w - 1 = -1` and wrapped ranges cleanly).
inline llvm::ConstantRange
multiplyConstantModular(const llvm::ConstantRange &range, uint64_t coeff,
                        unsigned width) {
  if (!width || width > 64)
    return llvm::ConstantRange::getFull(width ? width : 1);
  if (range.isEmptySet())
    return llvm::ConstantRange::getEmpty(width);
  const uint64_t mask = bitMask(width);
  coeff &= mask;
  if (coeff == 0)
    return llvm::ConstantRange(llvm::APInt(width, 0));
  if (coeff == 1)
    return range;
  if (coeff == mask)
    return llvm::ConstantRange(llvm::APInt(width, 0)).sub(range);
  if (range.isFullSet()) {
    const unsigned v = trailingZeroBits(coeff, width);
    if (v == 0)
      return llvm::ConstantRange::getFull(width);
    const uint64_t maxMultiple = mask & ~((uint64_t{1} << v) - 1);
    return llvm::ConstantRange::getNonEmpty(
        llvm::APInt(width, 0), llvm::APInt(width, (maxMultiple + 1) & mask));
  }

  // Use the smallest signed representative k_s in [-2^(w-1), 2^(w-1)-1].
  const int64_t signedCoeff = llvm::APInt(width, coeff).getSExtValue();
  llvm::ConstantRange base = range;
  uint64_t absK = 0;
  if (signedCoeff < 0) {
    base = llvm::ConstantRange(llvm::APInt(width, 0)).sub(range);
    absK = uint64_t{0} - static_cast<uint64_t>(signedCoeff);
  } else {
    absK = static_cast<uint64_t>(signedCoeff);
  }

  const uint64_t lo = base.getLower().getZExtValue();
  const uint64_t upper = base.getUpper().getZExtValue();
  const uint64_t span = (upper - lo) & mask;
  if (span == 0)
    return llvm::ConstantRange::getFull(width);
  const uint64_t maxOffset = span - 1;
  if (Integer::unsignedValue(absK) * Integer::unsignedValue(maxOffset) <
      Integer::powerOfTwo(width)) {
    const uint64_t newLo = (lo * absK) & mask;
    const uint64_t newHiIncl = (((lo + maxOffset) & mask) * absK) & mask;
    const uint64_t newUpper = (newHiIncl + 1) & mask;
    if (newLo == newUpper)
      return llvm::ConstantRange::getFull(width);
    return llvm::ConstantRange::getNonEmpty(llvm::APInt(width, newLo),
                                            llvm::APInt(width, newUpper));
  }
  return base.multiply(llvm::ConstantRange(llvm::APInt(width, absK)));
}

/// Evaluate a modular affine expression `constant + sum_j coeff_j * v_j` over
/// `Z/(2^width)` using exact `ConstantRange` modular arithmetic.
template <typename RangeQuery>
inline llvm::ConstantRange
evaluateModularRange(const LinearExpression &expression, unsigned width,
                     RangeQuery queryRange) {
  if (!width || width > 64)
    return llvm::ConstantRange::getFull(width ? width : 1);
  const uint64_t c = expression.constant.bits(width).getZExtValue();
  llvm::ConstantRange acc(llvm::APInt(width, c));
  for (const auto &term : expression.terms) {
    const uint64_t coeff = term.second.bits(width).getZExtValue();
    if (coeff == 0)
      continue;
    llvm::ConstantRange vRange = queryRange(term.first);
    if (vRange.isEmptySet())
      return llvm::ConstantRange::getEmpty(width);
    if (vRange.getBitWidth() != width)
      vRange = vRange.zextOrTrunc(width);
    acc = acc.add(multiplyConstantModular(vRange, coeff, width));
    if (acc.isFullSet())
      return acc;
  }
  return acc;
}

/// Transfer an LLVM integer instruction over exact `ConstantRange`s using
/// strict bit-vector wrap-around semantics (ignoring `nsw`/`nuw` so overflow
/// wrap-around is tracked soundly, as required by TR-1789 and VMCAI'17).
template <typename RangeQuery>
inline std::optional<llvm::ConstantRange>
transferUnsignedConstantRange(const llvm::Instruction &instruction,
                              RangeQuery queryRange,
                              bool assumeNoUBFlags = false) {
  if (!instruction.getType()->isIntegerTy())
    return std::nullopt;
  const unsigned width = instruction.getType()->getIntegerBitWidth();
  if (!width || width > 64)
    return llvm::ConstantRange::getFull(width ? width : 1);
  if (const auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(&instruction)) {
    const llvm::ConstantRange lhs = queryRange(binary->getOperand(0));
    const llvm::ConstantRange rhs = queryRange(binary->getOperand(1));
    if (lhs.isEmptySet() || rhs.isEmptySet())
      return llvm::ConstantRange::getEmpty(width);
    unsigned flags = 0;
    if (assumeNoUBFlags) {
      if (const auto *overflow =
              llvm::dyn_cast<llvm::OverflowingBinaryOperator>(binary)) {
        if (overflow->hasNoSignedWrap())
          flags |= llvm::OverflowingBinaryOperator::NoSignedWrap;
        if (overflow->hasNoUnsignedWrap())
          flags |= llvm::OverflowingBinaryOperator::NoUnsignedWrap;
      }
    }
    return flags ? lhs.overflowingBinaryOp(binary->getOpcode(), rhs, flags)
                 : lhs.binaryOp(binary->getOpcode(), rhs);
  }
  if (const auto *cast = llvm::dyn_cast<llvm::CastInst>(&instruction)) {
    if (!cast->getSrcTy()->isIntegerTy() ||
        cast->getSrcTy()->getIntegerBitWidth() == 0 ||
        cast->getSrcTy()->getIntegerBitWidth() > 64)
      return std::nullopt;
    const llvm::ConstantRange src = queryRange(cast->getOperand(0));
    if (src.isEmptySet())
      return llvm::ConstantRange::getEmpty(width);
    return src.castOp(cast->getOpcode(), width);
  }
  if (const auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(&instruction)) {
    if (!cmp->getOperand(0)->getType()->isIntegerTy() ||
        cmp->getOperand(0)->getType()->getIntegerBitWidth() > 64)
      return llvm::ConstantRange::getFull(1);
    const llvm::ConstantRange lhs = queryRange(cmp->getOperand(0));
    const llvm::ConstantRange rhs = queryRange(cmp->getOperand(1));
    if (lhs.isEmptySet() || rhs.isEmptySet())
      return llvm::ConstantRange::getEmpty(1);
    const auto pred = cmp->getPredicate();
    if (lhs.icmp(pred, rhs))
      return llvm::ConstantRange(llvm::APInt(1, 1));
    if (lhs.icmp(llvm::ICmpInst::getInversePredicate(pred), rhs))
      return llvm::ConstantRange(llvm::APInt(1, 0));
    return llvm::ConstantRange::getFull(1);
  }
  if (const auto *sel = llvm::dyn_cast<llvm::SelectInst>(&instruction)) {
    const llvm::ConstantRange cond = queryRange(sel->getCondition());
    const llvm::ConstantRange tv = queryRange(sel->getTrueValue());
    const llvm::ConstantRange fv = queryRange(sel->getFalseValue());
    if (cond.isEmptySet())
      return llvm::ConstantRange::getEmpty(width);
    if (cond.isSingleElement())
      return cond.getSingleElement()->isOne() ? tv : fv;
    return tv.unionWith(fv);
  }
  return std::nullopt;
}

template <typename Query>
inline std::optional<llvm::ConstantRange>
transferUnsignedRange(const llvm::Instruction &instruction, Query query) {
  return transferUnsignedConstantRange(
      instruction,
      [&](const llvm::Value *v) {
        const unsigned w = v && v->getType()->isIntegerTy()
                               ? v->getType()->getIntegerBitWidth()
                               : 1;
        return toUnsignedRange(query(v), w);
      },
      /*assumeNoUBFlags=*/false);
}

template <typename Query>
inline std::optional<Interval>
transferUnsigned(const llvm::Instruction &instruction, Query query) {
  auto result = transferUnsignedRange(instruction, query);
  if (!result)
    return std::nullopt;
  return result->isEmptySet() ? Interval::bottom() : fromUnsignedRange(*result);
}

template <typename Query>
inline Interval evaluateExpression(const LinearExpression &expression,
                                   Query query) {
  const auto bounds = evaluateLinearBounds(expression, query);
  if (bounds.bottom)
    return Interval::bottom();
  if (!bounds.lower || !bounds.upper || !bounds.lower->fitsInt64() ||
      !bounds.upper->fitsInt64())
    return Interval::top();
  return Interval{bounds.lower->int64(), bounds.upper->int64(), false};
}

struct BaseOffset {
  LinearExpression base;
  int64_t offset = 0;
};

inline std::optional<BaseOffset>
splitBaseOffset(const LinearExpression &address) {
  if (!address.constant.fitsInt64())
    return std::nullopt;
  BaseOffset result;
  result.base = address;
  result.offset = address.constant.int64();
  result.base.constant = 0;
  return result;
}

inline bool mayOverlap(const LinearExpression &lhs, unsigned lhsBits,
                       const LinearExpression &rhs, unsigned rhsBits,
                       unsigned addressBits = 64) {
  auto left = splitBaseOffset(lhs);
  auto right = splitBaseOffset(rhs);
  if (!left || !right || lhsBits == 0 || rhsBits == 0)
    return true;
  if (!bitvector_detail::sameExpression(left->base, right->base))
    return true;
  const uint64_t leftBytes = static_cast<uint64_t>((lhsBits + 7) / 8);
  const uint64_t rightBytes = static_cast<uint64_t>((rhsBits + 7) / 8);
  if (addressBits >= 1 && addressBits <= 64) {
    const uint64_t mask = bitMask(addressBits);
    const unsigned __int128 one = 1;
    const unsigned __int128 period =
        addressBits == 64 ? (one << 64) : (one << addressBits);
    const unsigned __int128 lLo = static_cast<uint64_t>(left->offset) & mask;
    const unsigned __int128 lHi = lLo + leftBytes;
    const unsigned __int128 rLo = static_cast<uint64_t>(right->offset) & mask;
    const unsigned __int128 rHi = rLo + rightBytes;
    // Detect wrap-around across 2^addressBits conservatively.
    if (lHi > period || rHi > period)
      return true;
    return !(lHi <= rLo || rHi <= lLo);
  }
  const __int128 leftEnd = static_cast<__int128>(left->offset) + leftBytes;
  const __int128 rightEnd = static_cast<__int128>(right->offset) + rightBytes;
  return !(leftEnd <= right->offset || rightEnd <= left->offset);
}

} // namespace bitvector_detail
} // namespace plasma
} // namespace lotus
