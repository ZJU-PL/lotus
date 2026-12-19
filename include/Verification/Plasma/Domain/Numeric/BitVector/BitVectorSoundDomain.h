//===-- Verification/Plasma/Domain/Numeric/BitVector/BitVectorSoundDomain.h ---------===//
//
// BVS[A]: Bit-Vector-Sound abstract-domain constructor from VMCAI'17.
// Uses lazy unwrapped arithmetic and LazyWrap before branches, upcasts, and
// non-linear operations, joining wrapped quadrants in BaseDomain.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Verification/Plasma/Domain/Core/AbstractDomain.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorDetail.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorReinterpretation.h"
#include "Verification/Plasma/Support/Transition.h"

namespace lotus {
namespace plasma {

/// The BVS[A] constructor (VMCAI'17 Section 4.1).
/// Preserves bit-vector soundness over any numerical base domain `BaseDomain`
/// by applying lazy unwrapped linear arithmetic and `WRAP` / `LazyWrap`
/// (joining the wrapped quadrants when K = 1).
template <typename BaseDomain>
class BitVectorSoundDomain final
    : public AbstractDomain<Transition, typename BaseDomain::State> {
public:
  using Base = BaseDomain;
  using State = typename BaseDomain::State;

  BitVectorSoundDomain() = default;
  explicit BitVectorSoundDomain(BaseDomain base) : base_(std::move(base)) {}

  BaseDomain &baseDomain() { return base_; }
  const BaseDomain &baseDomain() const { return base_; }

  State top() const override { return base_.top(); }
  State bottom() const override { return base_.bottom(); }
  bool isBottom(const State &s) const override { return base_.isBottom(s); }
  bool isTop(const State &s) const override { return base_.isTop(s); }
  bool leq(const State &a, const State &b) const override {
    return base_.leq(a, b);
  }
  bool equal(const State &a, const State &b) const override {
    return base_.equal(a, b);
  }
  State join(const State &a, const State &b) const override {
    return base_.join(a, b);
  }
  State widen(const State &a, const State &b) const override {
    return base_.widen(a, b);
  }
  State
  widenWithThresholds(const State &a, const State &b,
                      const std::vector<int64_t> &thresholds) const override {
    return base_.widenWithThresholds(a, b, thresholds);
  }
  State narrow(const State &a, const State &b) const override {
    return base_.narrow(a, b);
  }
  State
  narrowWithThresholds(const State &a, const State &b,
                       const std::vector<int64_t> &thresholds) const override {
    return base_.narrowWithThresholds(a, b, thresholds);
  }
  bool supportsNarrowing() const override { return base_.supportsNarrowing(); }
  bool supportsSplitBlockTransfer() const override {
    return base_.supportsSplitBlockTransfer();
  }
  bool supportsMeet() const override { return base_.supportsMeet(); }
  State meet(const State &a, const State &b) const override {
    return base_.meet(a, b);
  }
  bool prefersImmediateInterpolationWidening() const override {
    return base_.prefersImmediateInterpolationWidening();
  }

  State alpha(const State &s) const override { return base_.alpha(s); }
  bool isEqBottom(const State &s) const override { return base_.isEqBottom(s); }

  State wrap(const State &input, const llvm::Value *value,
             BitVectorWrapType type) const {
    const auto branches = wrappedDisjuncts(input, value, type);
    if (branches.empty())
      return bottom();
    State result = branches.front();
    for (std::size_t i = 1; i < branches.size(); ++i)
      result = base_.join(result, branches[i]);
    return result;
  }

  /// Expose the paper's set-valued WRAP result (VMCAI'17 Alg. 1).
  std::vector<State> wrappedDisjuncts(const State &input,
                                      const llvm::Value *value,
                                      BitVectorWrapType type) const {
    return bitvector_detail::wrapDisjuncts(base_, input, value, type,
                                           kMaxWrapQuadrants);
  }

  /// VMCAI'17 Rule 20: LazyWrap with backward dependency bounding.
  State lazyWrap(const State &input, const llvm::Value *value,
                 BitVectorWrapType type) const {
    const auto branches = bitvector_detail::lazyWrapStateValue(
        base_, input, value, type, kMaxWrapQuadrants);
    if (branches.empty())
      return bottom();
    State result = branches.front();
    for (std::size_t i = 1; i < branches.size(); ++i)
      result = base_.join(result, branches[i]);
    return result;
  }

  State wrap(const State &input, const llvm::Value *value,
             bool isUnsigned = false) const {
    const unsigned width = value && value->getType()->isIntegerTy()
                               ? value->getType()->getIntegerBitWidth()
                               : 0;
    return wrap(input, value, BitVectorWrapType{width, isUnsigned});
  }

  /// Paper spelling for the wrap-around operation.
  State WRAP(const State &input, const llvm::Value *value,
             BitVectorWrapType type) const {
    return wrap(input, value, type);
  }
  State wrap(const State &input, const llvm::Value *value, unsigned bitWidth,
             bool isUnsigned = false) const {
    return wrap(input, value, BitVectorWrapType{bitWidth, isUnsigned});
  }

  State wrap(const State &input, llvm::ArrayRef<const llvm::Value *> values,
             bool isUnsigned = false) const {
    State result = input;
    for (const llvm::Value *value : values)
      result = wrap(result, value, isUnsigned);
    return result;
  }

  State assumeCondition(const State &input, const llvm::Value *condition,
                        bool truthy = true) const {
    if (base_.isBottom(input) || !condition)
      return input;
    FiniteDisjunctiveDomain<BaseDomain> fd(base_, /*maxDisjuncts=*/1);
    auto res = bitvector_detail::assumeBitVectorCondition(
        fd, FiniteDisjunctiveState<State>{{input}}, condition, truthy);
    return res.disjuncts.empty() ? bottom() : res.disjuncts.front();
  }

  State post(const Transition &transition, const State &input) const override {
    if (base_.isBottom(input))
      return input;
    FiniteDisjunctiveDomain<BaseDomain> fd(base_, /*maxDisjuncts=*/1);
    auto res = bitvector_detail::postBitVectorSound(
        fd, transition, FiniteDisjunctiveState<State>{{input}});
    return res.disjuncts.empty() ? bottom() : res.disjuncts.front();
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
    if (base_.isBottom(caller))
      return caller;
    FiniteDisjunctiveDomain<BaseDomain> fd(base_, /*maxDisjuncts=*/1);
    auto res = bitvector_detail::postCallBitVectorSound(
        fd, transition, FiniteDisjunctiveState<State>{{caller}});
    return res.disjuncts.empty() ? bottom() : res.disjuncts.front();
  }
  State postCall(const State &caller) const override {
    const AbstractDomain<Transition, State> &baseRef = base_;
    return baseRef.postCall(caller);
  }
  State postReturn(const Transition &transition, const State &caller,
                   const State &summary) const override {
    if (base_.isBottom(caller) || base_.isBottom(summary))
      return bottom();
    FiniteDisjunctiveDomain<BaseDomain> fd(base_, /*maxDisjuncts=*/1);
    auto res = bitvector_detail::postReturnBitVectorSound(
        fd, transition, FiniteDisjunctiveState<State>{{caller}},
        FiniteDisjunctiveState<State>{{summary}});
    return res.disjuncts.empty() ? bottom() : res.disjuncts.front();
  }
  State postReturn(const State &caller, const State &summary) const override {
    const AbstractDomain<Transition, State> &baseRef = base_;
    return baseRef.postReturn(caller, summary);
  }

  bool supportsForget() const override { return base_.supportsForget(); }
  State
  forgetVars(State s,
             const std::vector<const llvm::Value *> &vars) const override {
    return base_.forgetVars(std::move(s), vars);
  }
  bool supportsProject() const override { return base_.supportsProject(); }
  State projectVars(State s,
                    const std::set<const llvm::Value *> &keep) const override {
    return base_.projectVars(std::move(s), keep);
  }
  bool supportsRename() const override { return base_.supportsRename(); }
  State renameVars(State s,
                   const std::map<const llvm::Value *, const llvm::Value *>
                       &names) const override {
    return base_.renameVars(std::move(s), names);
  }
  bool supportsExpand() const override { return base_.supportsExpand(); }
  State expandVar(State s, const llvm::Value *v,
                  const llvm::Value *newV) const override {
    return base_.expandVar(std::move(s), v, newV);
  }
  bool supportsMinimize() const override { return base_.supportsMinimize(); }
  State minimizeState(State s) const override {
    return base_.minimizeState(std::move(s));
  }

  /// Sound wrapped interval query (wrapping any lazy out-of-range value to its
  /// finite machine-integer range before returning to property checkers).
  static Interval queryInterval(const State &state, const llvm::Value *value) {
    BaseDomain base;
    return bitvector_detail::wrapQueryIntervalToSigned(
        bitvector_detail::queryInterval(base, state, value), value);
  }

  static Interval queryUnwrappedInterval(const State &state,
                                         const llvm::Value *value) {
    BaseDomain base;
    return bitvector_detail::queryInterval(base, state, value);
  }

  static std::vector<const llvm::Value *> trackedVariables(const State &state) {
    return bitvector_detail::trackedVariables<BaseDomain>(state);
  }

  static constexpr std::size_t kMaxWrapQuadrants = 16;

private:
  BaseDomain base_;
};

template <typename BaseDomain> using BVS = BitVectorSoundDomain<BaseDomain>;
template <typename BaseDomain>
using BitVectorSound = BitVectorSoundDomain<BaseDomain>;

} // namespace plasma
} // namespace lotus
