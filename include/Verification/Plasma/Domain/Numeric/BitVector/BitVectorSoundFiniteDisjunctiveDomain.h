//===-- Verification/Plasma/Domain/Numeric/BitVector/BitVectorSoundFiniteDisjunctiveDomain.h -===//
//
// BVSFD_k[A] = BVS[FD_k[A]]: finite disjunction of bit-vector-sound base-domain
// states with lazy unwrapped arithmetic and quadrant-preserving LazyWrap
// (VMCAI'17 Sections 3-4).
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorDetail.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorReinterpretation.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/FiniteDisjunctiveDomain.h"
#include "Verification/Plasma/Support/Transition.h"

namespace lotus {
namespace plasma {

/// The complete BVSFD_k[A] constructor (VMCAI'17).
/// Executes lazy unwrapped linear arithmetic and splits overflow quadrants via
/// `LazyWrap` before branch comparisons, upcasts, and non-linear instructions,
/// retaining up to `K` disjuncts merged by closest box distance `D`.
template <typename BaseDomain, std::size_t K = 2>
class BitVectorSoundFiniteDisjunctiveDomain final
    : public FiniteDisjunctiveDomain<BaseDomain> {
  using Parent = FiniteDisjunctiveDomain<BaseDomain>;

public:
  using BaseState = typename Parent::BaseState;
  using State = typename Parent::State;
  using Parent::Parent;

  explicit BitVectorSoundFiniteDisjunctiveDomain(BaseDomain base = BaseDomain())
      : Parent(std::move(base), K) {}

  State wrap(const State &input, const llvm::Value *value,
             BitVectorWrapType type) const {
    State out;
    for (const BaseState &part : input.disjuncts) {
      auto branches = bitvector_detail::wrapDisjuncts(this->baseDomain(), part,
                                                      value, type);
      out.disjuncts.insert(out.disjuncts.end(), branches.begin(),
                           branches.end());
    }
    return this->reduce(std::move(out));
  }

  /// VMCAI'17 Rule 20: LazyWrap across all disjuncts, keeping up to K quadrants.
  State lazyWrap(const State &input, const llvm::Value *value,
                 BitVectorWrapType type) const {
    return bitvector_detail::lazyWrapDisjuncts(*this, input, value, type);
  }

  State wrap(const State &input, const llvm::Value *value,
             bool isUnsigned = false) const {
    const unsigned width = value && value->getType()->isIntegerTy()
                               ? value->getType()->getIntegerBitWidth()
                               : 0;
    return wrap(input, value, BitVectorWrapType{width, isUnsigned});
  }

  State wrap(const State &input, llvm::ArrayRef<const llvm::Value *> values,
             bool isUnsigned = false) const {
    State result = input;
    for (const llvm::Value *value : values)
      result = wrap(result, value, isUnsigned);
    return result;
  }

  State WRAP(const State &input, llvm::ArrayRef<const llvm::Value *> values,
             bool isUnsigned = false) const {
    return wrap(input, values, isUnsigned);
  }

  State WRAP(const State &input, const llvm::Value *value,
             BitVectorWrapType type) const {
    return wrap(input, value, type);
  }
  State wrap(const State &input, const llvm::Value *value, unsigned bitWidth,
             bool isUnsigned = false) const {
    return wrap(input, value, BitVectorWrapType{bitWidth, isUnsigned});
  }

  State assumeCondition(const State &input, const llvm::Value *condition,
                        bool truthy = true) const {
    return bitvector_detail::assumeBitVectorCondition(*this, input, condition,
                                                      truthy);
  }

  State post(const Transition &transition, const State &input) const override {
    return bitvector_detail::postBitVectorSound(*this, transition, input);
  }
  // Mathematical-integer backward transfer in BaseDomain is unsound on lazy
  // unwrapped bit-vector states; keep sound over-approximation.
  bool supportsBackwardPost() const override { return false; }
  State backwardPost(const Transition &, const State &pre,
                     const State &) const override {
    return pre;
  }
  State postCall(const Transition &transition,
                 const State &caller) const override {
    return bitvector_detail::postCallBitVectorSound(*this, transition, caller);
  }
  State postCall(const State &caller) const override {
    return Parent::postCall(caller);
  }
  State postReturn(const Transition &transition, const State &caller,
                   const State &summary) const override {
    return bitvector_detail::postReturnBitVectorSound(*this, transition, caller,
                                                      summary);
  }
  State postReturn(const State &caller, const State &summary) const override {
    return Parent::postReturn(caller, summary);
  }

  /// Sound wrapped interval query joining wrapped bounds across all disjuncts.
  static Interval queryInterval(const State &state, const llvm::Value *value) {
    BaseDomain base;
    Interval result = Interval::bottom();
    for (const BaseState &part : state.disjuncts) {
      const Interval wrapped = bitvector_detail::wrapQueryIntervalToSigned(
          bitvector_detail::queryInterval(base, part, value), value);
      result = result.isBottom() ? wrapped : result.join(wrapped);
    }
    return result;
  }

  static Interval queryUnwrappedInterval(const State &state,
                                         const llvm::Value *value) {
    return Parent::queryInterval(state, value);
  }

  static std::vector<const llvm::Value *> trackedVariables(const State &state) {
    return Parent::trackedVariables(state);
  }
};

template <typename BaseDomain, std::size_t K = 2>
using BVSFD = BitVectorSoundFiniteDisjunctiveDomain<BaseDomain, K>;
template <typename BaseDomain, std::size_t K = 2>
using BitVectorSoundFiniteDisjunctive =
    BitVectorSoundFiniteDisjunctiveDomain<BaseDomain, K>;

} // namespace plasma
} // namespace lotus
