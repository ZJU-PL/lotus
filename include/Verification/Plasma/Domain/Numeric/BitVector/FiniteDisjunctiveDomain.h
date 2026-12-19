//===-- Verification/Plasma/Domain/Numeric/BitVector/FiniteDisjunctiveDomain.h ------===//
//
// FD_k[A]: bounded finite-disjunctive constructor with omega-reduction
// (subsumption elimination), box-distance merging D(a1, a2), and terminating
// distance-matched powerset widening (VMCAI'17 Section 4.1).
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Verification/Plasma/Domain/Core/AbstractDomain.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorDetail.h"
#include "Verification/Plasma/Support/Transition.h"

#include <limits>
#include <tuple>
#include <utility>
#include <vector>

namespace lotus {
namespace plasma {

/// State for the finite-disjunctive constructor.  The empty vector is bottom;
/// every other state is a finite union of base-domain values.
template <typename BaseState> struct FiniteDisjunctiveState {
  std::vector<BaseState> disjuncts;

  FiniteDisjunctiveState() = default;
  explicit FiniteDisjunctiveState(bool bottom) {
    if (!bottom)
      disjuncts.emplace_back();
  }
  explicit FiniteDisjunctiveState(std::vector<BaseState> values)
      : disjuncts(std::move(values)) {}
  bool isBottom() const { return disjuncts.empty(); }
  bool operator==(const FiniteDisjunctiveState &other) const {
    return disjuncts == other.disjuncts;
  }
  bool operator!=(const FiniteDisjunctiveState &other) const {
    return !(*this == other);
  }
  const std::vector<BaseState> &values() const { return disjuncts; }
  std::vector<BaseState> &values() { return disjuncts; }
  void print(llvm::raw_ostream &out) const {
    if (disjuncts.empty()) {
      out << "bottom\n";
      return;
    }
    out << "disjuncts: " << disjuncts.size() << "\n";
    for (std::size_t i = 0; i < disjuncts.size(); ++i) {
      out << "  [" << i << "] ";
      bitvector_detail::printState(disjuncts[i], out);
    }
  }
};

/// FD_k[A] constructor with the box-distance heuristic from VMCAI'17 Section 4.1.
template <typename BaseDomain>
class FiniteDisjunctiveDomain
    : public AbstractDomain<
          Transition, FiniteDisjunctiveState<typename BaseDomain::State>> {
public:
  using Base = BaseDomain;
  using BaseState = typename BaseDomain::State;
  using State = FiniteDisjunctiveState<BaseState>;

  static constexpr std::size_t kDefaultDisjuncts = 2;

  explicit FiniteDisjunctiveDomain(BaseDomain base = BaseDomain(),
                                   std::size_t maxDisjuncts = kDefaultDisjuncts)
      : base_(std::move(base)),
        maxDisjuncts_(std::max<std::size_t>(1, maxDisjuncts)) {}

  BaseDomain &baseDomain() { return base_; }
  const BaseDomain &baseDomain() const { return base_; }
  std::size_t maxDisjuncts() const { return maxDisjuncts_; }
  void setMaxDisjuncts(std::size_t value) {
    maxDisjuncts_ = std::max<std::size_t>(1, value);
  }
  std::tuple<unsigned, uint64_t> distance(const BaseState &a,
                                          const BaseState &b) const {
    return bitvector_detail::distance(base_, a, b);
  }

  State top() const override { return State{{base_.top()}}; }
  State bottom() const override { return State{}; }
  bool isBottom(const State &s) const override {
    if (s.disjuncts.empty())
      return true;
    for (const BaseState &d : s.disjuncts)
      if (!base_.isBottom(d))
        return false;
    return true;
  }
  bool isTop(const State &s) const override {
    for (const BaseState &d : s.disjuncts)
      if (base_.isTop(d))
        return true;
    return false;
  }
  bool leq(const State &a, const State &b) const override {
    if (isBottom(a))
      return true;
    if (isBottom(b))
      return false;
    for (const BaseState &left : a.disjuncts) {
      if (base_.isBottom(left))
        continue;
      bool covered = false;
      for (const BaseState &right : b.disjuncts)
        if (!base_.isBottom(right) && base_.leq(left, right)) {
          covered = true;
          break;
        }
      if (!covered)
        return false;
    }
    return true;
  }
  State join(const State &a, const State &b) const override {
    if (isBottom(a))
      return b;
    if (isBottom(b))
      return a;
    State result;
    result.disjuncts.reserve(a.disjuncts.size() + b.disjuncts.size());
    result.disjuncts.insert(result.disjuncts.end(), a.disjuncts.begin(),
                            a.disjuncts.end());
    result.disjuncts.insert(result.disjuncts.end(), b.disjuncts.begin(),
                            b.disjuncts.end());
    return reduce(std::move(result));
  }

  /// Terminating distance-matched powerset widening (Bagnara-Hill-Zaffanella
  /// style extrapolation over up to K disjuncts):
  /// 1. Short-circuits when `next ⊑ previous`.
  /// 2. Matches each `n in next` to its closest unmatched predecessor `p in
  ///    previous` using `D(p, n)` and computes `widenOp(p, p ⊔ n)` so every
  ///    widened slot strictly overapproximates both `p` and `n`.
  /// 3. If the resulting cardinality exceeds `maxDisjuncts_`, merges closest
  ///    pairs via `widenOp(left, left ⊔ right)` (not plain join) to preserve
  ///    the ascending chain termination property.
  State widen(const State &previous, const State &next) const override {
    return widenImpl(previous, next,
                     [&](const BaseState &p, const BaseState &q) {
                       return base_.widen(p, q);
                     });
  }
  State
  widenWithThresholds(const State &previous, const State &next,
                      const std::vector<int64_t> &thresholds) const override {
    return widenImpl(previous, next,
                     [&](const BaseState &p, const BaseState &q) {
                       return base_.widenWithThresholds(p, q, thresholds);
                     });
  }

  State narrow(const State &a, const State &b) const override {
    return pairwiseMeet(a, b, [&](const BaseState &x, const BaseState &y) {
      return base_.narrow(x, y);
    });
  }
  State
  narrowWithThresholds(const State &a, const State &b,
                       const std::vector<int64_t> &thresholds) const override {
    return pairwiseMeet(a, b, [&](const BaseState &x, const BaseState &y) {
      return base_.narrowWithThresholds(x, y, thresholds);
    });
  }
  bool supportsNarrowing() const override { return base_.supportsNarrowing(); }
  bool supportsMeet() const override { return base_.supportsMeet(); }
  State meet(const State &a, const State &b) const override {
    return pairwiseMeet(a, b, [&](const BaseState &x, const BaseState &y) {
      return base_.meet(x, y);
    });
  }
  bool supportsSplitBlockTransfer() const override {
    return base_.supportsSplitBlockTransfer();
  }
  bool prefersImmediateInterpolationWidening() const override {
    return base_.prefersImmediateInterpolationWidening();
  }
  State alpha(const State &s) const override {
    State out;
    for (const BaseState &value : s.disjuncts)
      out.disjuncts.push_back(base_.alpha(value));
    return reduce(std::move(out));
  }
  bool isEqBottom(const State &s) const override { return isBottom(s); }

  /// Refine each disjunct by `condition == truthy`, splitting `!=` into
  /// `(lhs < rhs) ⊔ (lhs > rhs)` per VMCAI'17 Fig. 5 Rule 19 when `BaseDomain`
  /// supports linear constraints.
  State assumeCondition(const State &input, const llvm::Value *condition,
                        bool truthy = true) const {
    if (isBottom(input) || !condition)
      return input;
    if (const auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(condition)) {
      const auto pred =
          truthy ? cmp->getPredicate()
                 : llvm::ICmpInst::getInversePredicate(cmp->getPredicate());
      if (pred == llvm::CmpInst::ICMP_NE &&
          cmp->getOperand(0)->getType()->isIntegerTy() &&
          cmp->getOperand(0)->getType()->getIntegerBitWidth() <= 64 &&
          bitvector_detail::CanAddConstraints<BaseDomain>::value) {
        const llvm::Value *lhs = cmp->getOperand(0);
        const llvm::Value *rhs = cmp->getOperand(1);
        const bool opaqueConst =
            (llvm::isa<llvm::Constant>(lhs) &&
             !llvm::isa<llvm::ConstantInt>(lhs)) ||
            (llvm::isa<llvm::Constant>(rhs) &&
             !llvm::isa<llvm::ConstantInt>(rhs));
        if (bitvector_detail::isUndefOrPoison(lhs) ||
            bitvector_detail::isUndefOrPoison(rhs))
          return input;
        if (!opaqueConst) {
          LinearExpression ltExpr = bitvector_detail::valueExpression(lhs);
          ltExpr.add(bitvector_detail::valueExpression(rhs), -1);
          ltExpr.constant = ltExpr.constant + 1; // lhs - rhs + 1 <= 0  (lhs < rhs)
          LinearExpression gtExpr = bitvector_detail::valueExpression(rhs);
          gtExpr.add(bitvector_detail::valueExpression(lhs), -1);
          gtExpr.constant = gtExpr.constant + 1; // rhs - lhs + 1 <= 0  (lhs > rhs)
          LinearConstraint ltC{ltExpr, LinearRelation::LessEqual};
          LinearConstraint gtC{gtExpr, LinearRelation::LessEqual};
          State out;
          for (const BaseState &part : input.disjuncts) {
            BaseState lo = part;
            bitvector_detail::addConstraints(base_, lo, {ltC});
            if (!base_.isBottom(lo))
              out.disjuncts.push_back(std::move(lo));
            BaseState hi = part;
            bitvector_detail::addConstraints(base_, hi, {gtC});
            if (!base_.isBottom(hi))
              out.disjuncts.push_back(std::move(hi));
          }
          return reduce(std::move(out));
        }
      }
    }
    State out;
    for (const BaseState &part : input.disjuncts) {
      BaseState refined = bitvector_detail::assumeConditionIfSupported(
          base_, part, condition, truthy);
      if (!base_.isBottom(refined))
        out.disjuncts.push_back(std::move(refined));
    }
    return reduce(std::move(out));
  }

  State post(const Transition &transition, const State &input) const override {
    State out;
    for (const BaseState &value : input.disjuncts) {
      BaseState next = base_.post(transition, value);
      if (!base_.isBottom(next))
        out.disjuncts.push_back(std::move(next));
    }
    return reduce(std::move(out));
  }
  bool supportsBackwardPost() const override {
    return base_.supportsBackwardPost();
  }
  State backwardPost(const Transition &transition, const State &pre,
                     const State &postState) const override {
    State out;
    for (const BaseState &p : pre.disjuncts)
      for (const BaseState &q : postState.disjuncts) {
        BaseState value = base_.backwardPost(transition, p, q);
        if (!base_.isBottom(value))
          out.disjuncts.push_back(std::move(value));
      }
    return reduce(std::move(out));
  }
  State postCall(const Transition &transition,
                 const State &caller) const override {
    State out;
    for (const BaseState &value : caller.disjuncts) {
      BaseState next = base_.postCall(transition, value);
      if (!base_.isBottom(next))
        out.disjuncts.push_back(std::move(next));
    }
    return reduce(std::move(out));
  }
  State postCall(const State &caller) const override {
    const AbstractDomain<Transition, BaseState> &baseRef = base_;
    State out;
    for (const BaseState &value : caller.disjuncts) {
      BaseState next = baseRef.postCall(value);
      if (!base_.isBottom(next))
        out.disjuncts.push_back(std::move(next));
    }
    return reduce(std::move(out));
  }
  State postReturn(const Transition &transition, const State &caller,
                   const State &summary) const override {
    State out;
    for (const BaseState &c : caller.disjuncts)
      for (const BaseState &s : summary.disjuncts) {
        BaseState next = base_.postReturn(transition, c, s);
        if (!base_.isBottom(next))
          out.disjuncts.push_back(std::move(next));
      }
    return reduce(std::move(out));
  }
  State postReturn(const State &caller, const State &summary) const override {
    const AbstractDomain<Transition, BaseState> &baseRef = base_;
    State out;
    for (const BaseState &c : caller.disjuncts)
      for (const BaseState &s : summary.disjuncts) {
        BaseState next = baseRef.postReturn(c, s);
        if (!base_.isBottom(next))
          out.disjuncts.push_back(std::move(next));
      }
    return reduce(std::move(out));
  }

  bool supportsForget() const override { return base_.supportsForget(); }
  State
  forgetVars(State s,
             const std::vector<const llvm::Value *> &vars) const override {
    for (BaseState &value : s.disjuncts)
      value = base_.forgetVars(std::move(value), vars);
    return reduce(std::move(s));
  }
  bool supportsProject() const override { return base_.supportsProject(); }
  State projectVars(State s,
                    const std::set<const llvm::Value *> &keep) const override {
    for (BaseState &value : s.disjuncts)
      value = base_.projectVars(std::move(value), keep);
    return reduce(std::move(s));
  }
  bool supportsRename() const override { return base_.supportsRename(); }
  State renameVars(State s,
                   const std::map<const llvm::Value *, const llvm::Value *>
                       &names) const override {
    for (BaseState &value : s.disjuncts)
      value = base_.renameVars(std::move(value), names);
    return reduce(std::move(s));
  }
  bool supportsExpand() const override { return base_.supportsExpand(); }
  State expandVar(State s, const llvm::Value *v,
                  const llvm::Value *newV) const override {
    for (BaseState &value : s.disjuncts)
      value = base_.expandVar(std::move(value), v, newV);
    return reduce(std::move(s));
  }
  bool supportsMinimize() const override { return base_.supportsMinimize(); }
  State minimizeState(State s) const override {
    for (BaseState &value : s.disjuncts)
      value = base_.minimizeState(std::move(value));
    return reduce(std::move(s));
  }

  static Interval queryInterval(const State &state, const llvm::Value *value) {
    BaseDomain base;
    Interval result = Interval::bottom();
    for (const BaseState &part : state.disjuncts)
      result =
          result.isBottom()
              ? bitvector_detail::queryInterval(base, part, value)
              : result.join(bitvector_detail::queryInterval(base, part, value));
    return result.isBottom() ? Interval::bottom() : result;
  }
  static std::vector<const llvm::Value *> trackedVariables(const State &state) {
    std::vector<const llvm::Value *> out;
    for (const BaseState &part : state.disjuncts) {
      auto vars = bitvector_detail::trackedVariables<BaseDomain>(part);
      out.insert(out.end(), vars.begin(), vars.end());
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
  }

  /// Remove bottom and subsumed disjuncts (omega-reduction), then merge closest
  /// disjuncts under box distance D until the K budget is satisfied.
  State reduce(State state) const {
    omegaReduceInPlace(state);
    while (state.disjuncts.size() > maxDisjuncts_) {
      auto [left, right] = closestPair(state.disjuncts);
      state.disjuncts[left] =
          base_.join(state.disjuncts[left], state.disjuncts[right]);
      state.disjuncts.erase(state.disjuncts.begin() + right);
      omegaReduceInPlace(state);
    }
    return state;
  }

protected:
  void omegaReduceInPlace(State &state) const {
    state.disjuncts.erase(
        std::remove_if(state.disjuncts.begin(), state.disjuncts.end(),
                       [&](const BaseState &s) { return base_.isBottom(s); }),
        state.disjuncts.end());
    if (state.disjuncts.size() <= 1)
      return;
    // If any disjunct is top, collapse directly to {top}.
    for (const BaseState &d : state.disjuncts) {
      if (base_.isTop(d)) {
        state.disjuncts.assign(1, d);
        return;
      }
    }
    std::vector<bool> drop(state.disjuncts.size(), false);
    for (std::size_t i = 0; i < state.disjuncts.size(); ++i) {
      if (drop[i])
        continue;
      for (std::size_t j = 0; j < state.disjuncts.size(); ++j) {
        if (i == j || drop[j])
          continue;
        if (base_.leq(state.disjuncts[i], state.disjuncts[j])) {
          // Break mutual-equality ties by keeping the lower index.
          if (!base_.leq(state.disjuncts[j], state.disjuncts[i]) || i > j) {
            drop[i] = true;
            break;
          }
        }
      }
    }
    std::vector<BaseState> kept;
    kept.reserve(state.disjuncts.size());
    for (std::size_t i = 0; i < state.disjuncts.size(); ++i)
      if (!drop[i])
        kept.push_back(std::move(state.disjuncts[i]));
    state.disjuncts = std::move(kept);
  }

  std::pair<std::size_t, std::size_t>
  closestPair(const std::vector<BaseState> &items) const {
    std::size_t left = 0, right = 1;
    auto best = bitvector_detail::distance(base_, items[0], items[1]);
    for (std::size_t i = 0; i < items.size(); ++i)
      for (std::size_t j = i + 1; j < items.size(); ++j) {
        auto d = bitvector_detail::distance(base_, items[i], items[j]);
        if (d < best) {
          best = d;
          left = i;
          right = j;
        }
      }
    return {left, right};
  }

  template <typename WidenOp>
  State widenImpl(const State &previous, const State &next,
                  WidenOp &&widenOp) const {
    if (isBottom(previous))
      return next;
    if (isBottom(next))
      return previous;
    if (leq(next, previous))
      return previous;

    State result;
    std::vector<bool> usedPrev(previous.disjuncts.size(), false);
    for (const BaseState &n : next.disjuncts) {
      if (base_.isBottom(n))
        continue;
      // If an existing predecessor already covers `n`, preserve it without
      // spuriously widening an unrelated disjunct.
      bool alreadyCovered = false;
      for (std::size_t i = 0; i < previous.disjuncts.size(); ++i) {
        if (base_.leq(n, previous.disjuncts[i])) {
          if (!usedPrev[i]) {
            usedPrev[i] = true;
            result.disjuncts.push_back(previous.disjuncts[i]);
          }
          alreadyCovered = true;
          break;
        }
      }
      if (alreadyCovered)
        continue;

      std::size_t best = previous.disjuncts.size();
      auto bestDistance =
          std::tuple<unsigned, uint64_t>{std::numeric_limits<unsigned>::max(),
                                         std::numeric_limits<uint64_t>::max()};
      for (std::size_t i = 0; i < previous.disjuncts.size(); ++i) {
        if (usedPrev[i])
          continue;
        auto d = bitvector_detail::distance(base_, previous.disjuncts[i], n);
        if (d < bestDistance) {
          bestDistance = d;
          best = i;
        }
      }
      if (best == previous.disjuncts.size()) {
        // When already at budget K, widen against the closest predecessor
        // instead of adding an unwidened disjunct (ensures termination).
        if (previous.disjuncts.size() >= maxDisjuncts_) {
          std::size_t closest = 0;
          auto closestDist = bitvector_detail::distance(
              base_, previous.disjuncts[0], n);
          for (std::size_t i = 1; i < previous.disjuncts.size(); ++i) {
            auto d =
                bitvector_detail::distance(base_, previous.disjuncts[i], n);
            if (d < closestDist) {
              closestDist = d;
              closest = i;
            }
          }
          BaseState hull = base_.join(previous.disjuncts[closest], n);
          result.disjuncts.push_back(widenOp(previous.disjuncts[closest], hull));
        } else {
          result.disjuncts.push_back(n);
        }
      } else {
        usedPrev[best] = true;
        BaseState hull = base_.join(previous.disjuncts[best], n);
        result.disjuncts.push_back(widenOp(previous.disjuncts[best], hull));
      }
    }
    for (std::size_t i = 0; i < previous.disjuncts.size(); ++i)
      if (!usedPrev[i] && !base_.isBottom(previous.disjuncts[i]))
        result.disjuncts.push_back(previous.disjuncts[i]);

    omegaReduceInPlace(result);
    while (result.disjuncts.size() > maxDisjuncts_) {
      auto [left, right] = closestPair(result.disjuncts);
      BaseState hull = base_.join(result.disjuncts[left], result.disjuncts[right]);
      result.disjuncts[left] = widenOp(result.disjuncts[left], hull);
      result.disjuncts.erase(result.disjuncts.begin() + right);
      omegaReduceInPlace(result);
    }
    return result;
  }

  template <typename Op>
  State pairwiseMeet(const State &a, const State &b, Op &&op) const {
    if (isBottom(a) || isBottom(b))
      return bottom();
    State out;
    for (const BaseState &x : a.disjuncts)
      for (const BaseState &y : b.disjuncts) {
        BaseState value = op(x, y);
        if (!base_.isBottom(value))
          out.disjuncts.push_back(std::move(value));
      }
    return reduce(std::move(out));
  }

  BaseDomain base_;
  std::size_t maxDisjuncts_ = kDefaultDisjuncts;
};

template <typename BaseDomain> using FD = FiniteDisjunctiveDomain<BaseDomain>;
template <typename BaseDomain>
using BitVectorFiniteDisjunctive = FiniteDisjunctiveDomain<BaseDomain>;

} // namespace plasma
} // namespace lotus
