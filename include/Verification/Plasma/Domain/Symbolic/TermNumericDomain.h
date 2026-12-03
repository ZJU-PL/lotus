//===-- Verification/Plasma/Domain/Symbolic/TermNumericDomain.h -------------===//
//
// Generic Crab-style Herbrand-Numeric reduced product (`TermNumericDomain<Num>`)
// coupling EqDomain (Herbrand terms + congruence closure + stored disequalities)
// with any Plasma numeric abstract domain (IntervalDomain, WrappedIntervalDomain,
// SplitWrappedIntervalDomain, OctagonDomain, GaugeDomain, KnownBitsDomain).
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/ADT/APInt.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Value.h"
#include "llvm/Support/Casting.h"

#include "Verification/Plasma/Support/Transition.h"
#include "Verification/Plasma/Domain/Core/AbstractDomain.h"
#include "Verification/Plasma/Domain/Core/DomainTransform.h"
#include "Verification/Plasma/Domain/Primitives/IntervalValue.h"
#include "Verification/Plasma/Domain/Primitives/PointerAbstractValue.h"
#include "Verification/Plasma/Domain/Symbolic/EqDomain.h"
#include "Verification/Plasma/Memory/HeapRegionOracle.h"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace lotus {
namespace plasma {

namespace term_numeric_detail {

template <typename T, typename = void>
struct HasQueryPointer : std::false_type {};

template <typename T>
struct HasQueryPointer<
    T, std::void_t<decltype(T::queryPointer(
           std::declval<const typename T::State &>(),
           std::declval<const llvm::Value *>(),
           std::declval<const HeapRegionOracle *>()))>> : std::true_type {};

inline bool fitsSignedWidth(int64_t val, unsigned bw) {
  if (bw == 0)
    return false;
  if (bw == 1)
    return val == 0 || val == 1;
  if (bw >= 64)
    return true;
  const int64_t minVal = -(int64_t{1} << (bw - 1));
  const int64_t maxVal = (int64_t{1} << (bw - 1)) - 1;
  return val >= minVal && val <= maxVal;
}

inline Interval trimEndpoint(const Interval &iv, int64_t excluded) {
  if (iv.isBottom())
    return iv;
  if (iv.isPoint() && iv.lo && *iv.lo == excluded)
    return Interval::bottom();
  if (iv.lo && *iv.lo == excluded &&
      *iv.lo < std::numeric_limits<int64_t>::max()) {
    return Interval{*iv.lo + 1, iv.hi, false};
  }
  if (iv.hi && *iv.hi == excluded &&
      *iv.hi > std::numeric_limits<int64_t>::min()) {
    return Interval{iv.lo, *iv.hi - 1, false};
  }
  return iv;
}

inline std::optional<int64_t> constantIntToInt64(const llvm::ConstantInt *ci) {
  if (!ci || ci->getBitWidth() == 0 || ci->getBitWidth() > 64)
    return std::nullopt;
  if (ci->getBitWidth() == 1)
    return ci->isZero() ? int64_t{0} : int64_t{1};
  return ci->getSExtValue();
}

} // namespace term_numeric_detail

/// Generic Herbrand-Numeric reduced product domain: EqDomain x NumDomainT.
///
/// Bidirectional reduction exchanges:
/// - Eq -> Numeric:
///   * Equivalence classes meet numeric intervals across all members and
///     refine every member to the tightened interval.
///   * Stored disequalities v1 != v2 where one side is a singleton point c
///     trim endpoint c from the other side's interval (or set Bottom if both
///     are singleton c).
/// - Numeric -> Eq:
///   * Singleton numeric intervals [c, c] unite the variable with ConstantInt c
///     in EqState, triggering Herbrand congruence closure.
///   * Pairwise disjoint numeric intervals record disequalities in EqState.
///
/// Reduction is intentionally delayed on widen/widenWithThresholds to preserve
/// fixpoint termination.
template <typename NumDomainT>
class TermNumericDomain final
    : public AbstractDomain<Transition,
                            std::pair<EqState, typename NumDomainT::State>> {
public:
  using NumDomain = NumDomainT;
  using NumState = typename NumDomainT::State;
  using State = std::pair<EqState, NumState>;

  static constexpr std::size_t kMaxReductionRounds = 4;
  static constexpr std::size_t kMaxPairwiseDisjointVars = 64;

  TermNumericDomain(const EqDomain &eqDom, const NumDomainT &numDom)
      : eqDom_(eqDom), numDom_(numDom) {}

  const EqDomain &eqDomain() const { return eqDom_; }
  const NumDomainT &numericDomain() const { return numDom_; }

  State top() const override { return {eqDom_.top(), numDom_.top()}; }
  State bottom() const override { return {eqDom_.bottom(), numDom_.bottom()}; }

  bool isBottom(const State &s) const override {
    return eqDom_.isBottom(s.first) || numDom_.isBottom(s.second);
  }

  bool isTop(const State &s) const override {
    return eqDom_.isTop(s.first) && numDom_.isTop(s.second);
  }

  bool isEqBottom(const State &s) const override {
    return eqDom_.isEqBottom(s.first) || numDom_.isEqBottom(s.second);
  }

  State alpha(const State &s) const override {
    if (isBottom(s))
      return bottom();
    return {eqDom_.alpha(s.first), numDom_.alpha(s.second)};
  }

  bool leq(const State &a, const State &b) const override {
    if (isBottom(a))
      return true;
    if (isBottom(b))
      return false;
    return eqDom_.leq(a.first, b.first) && numDom_.leq(a.second, b.second);
  }

  State join(const State &a, const State &b) const override {
    if (isBottom(a))
      return isBottom(b) ? bottom() : reduce(b);
    if (isBottom(b))
      return reduce(a);
    return reduce(
        {eqDom_.join(a.first, b.first), numDom_.join(a.second, b.second)});
  }

  State meet(const State &a, const State &b) const override {
    if (isBottom(a) || isBottom(b))
      return bottom();
    return reduce(
        {eqDom_.meet(a.first, b.first), numDom_.meet(a.second, b.second)});
  }

  bool supportsMeet() const override {
    return eqDom_.supportsMeet() && numDom_.supportsMeet();
  }

  State widen(const State &prev, const State &next) const override {
    if (isBottom(prev))
      return next;
    if (isBottom(next))
      return prev;
    // Reduction is intentionally delayed during widening for termination.
    return {eqDom_.widen(prev.first, next.first),
            numDom_.widen(prev.second, next.second)};
  }

  State
  widenWithThresholds(const State &prev, const State &next,
                      const std::vector<int64_t> &thresholds) const override {
    if (isBottom(prev))
      return next;
    if (isBottom(next))
      return prev;
    return {eqDom_.widenWithThresholds(prev.first, next.first, thresholds),
            numDom_.widenWithThresholds(prev.second, next.second, thresholds)};
  }

  State narrow(const State &prev, const State &next) const override {
    if (isBottom(prev) || isBottom(next))
      return bottom();
    return reduce({eqDom_.narrow(prev.first, next.first),
                   numDom_.narrow(prev.second, next.second)});
  }

  State
  narrowWithThresholds(const State &prev, const State &next,
                       const std::vector<int64_t> &thresholds) const override {
    if (isBottom(prev) || isBottom(next))
      return bottom();
    return reduce(
        {eqDom_.narrowWithThresholds(prev.first, next.first, thresholds),
         numDom_.narrowWithThresholds(prev.second, next.second, thresholds)});
  }

  bool supportsNarrowing() const override {
    return eqDom_.supportsNarrowing() || numDom_.supportsNarrowing();
  }

  bool prefersImmediateInterpolationWidening() const override {
    return numDom_.prefersImmediateInterpolationWidening();
  }

  bool supportsSplitBlockTransfer() const override {
    return eqDom_.supportsSplitBlockTransfer() &&
           numDom_.supportsSplitBlockTransfer();
  }

  State post(const Transition &t, const State &in) const override {
    if (isBottom(in))
      return bottom();
    State res{eqDom_.post(t, in.first), numDom_.post(t, in.second)};
    if (isBottom(res))
      return bottom();
    return reduce(std::move(res));
  }

  bool supportsBackwardPost() const override {
    return eqDom_.supportsBackwardPost() || numDom_.supportsBackwardPost();
  }

  State backwardPost(const Transition &t, const State &preInvariant,
                     const State &postState) const override {
    if (isBottom(preInvariant) || isBottom(postState))
      return bottom();
    State res{eqDom_.backwardPost(t, preInvariant.first, postState.first),
              numDom_.backwardPost(t, preInvariant.second, postState.second)};
    if (isBottom(res))
      return bottom();
    return reduce(std::move(res));
  }

  State postCall(const Transition &t, const State &callerState) const override {
    if (isBottom(callerState))
      return bottom();
    State res{eqDom_.postCall(t, callerState.first),
              numDom_.postCall(t, callerState.second)};
    if (isBottom(res))
      return bottom();
    return reduce(std::move(res));
  }

  State postReturn(const Transition &t, const State &callerState,
                   const State &calleeSummary) const override {
    if (isBottom(callerState) || isBottom(calleeSummary))
      return bottom();
    State res{eqDom_.postReturn(t, callerState.first, calleeSummary.first),
              numDom_.postReturn(t, callerState.second, calleeSummary.second)};
    if (isBottom(res))
      return bottom();
    return reduce(std::move(res));
  }

  State assumeCondition(const State &in, const llvm::Value *condition,
                        bool truthy = true) const {
    if (isBottom(in))
      return bottom();
    State res{eqDom_.assumeCondition(in.first, condition, truthy),
              numDom_.assumeCondition(in.second, condition, truthy)};
    if (isBottom(res))
      return bottom();
    return reduce(std::move(res));
  }

  template <typename D = NumDomainT,
            std::enable_if_t<domain_transform::HasForgetVar<D>::value, int> = 0>
  State forget(State s, const llvm::Value *v) const {
    if (isBottom(s))
      return bottom();
    EqState eqOut = (v && !llvm::isa<llvm::Constant>(v))
                        ? eqDom_.forget(std::move(s.first), v)
                        : std::move(s.first);
    State r{std::move(eqOut), numDom_.forget(std::move(s.second), v)};
    return isBottom(r) ? bottom() : reduce(std::move(r));
  }
  template <typename D = NumDomainT,
            std::enable_if_t<domain_transform::HasForgetVars<D>::value, int> = 0>
  State forget(State s, const std::vector<const llvm::Value *> &vars) const {
    if (isBottom(s))
      return bottom();
    State r{eqDom_.forget(std::move(s.first), vars),
            numDom_.forget(std::move(s.second), vars)};
    return isBottom(r) ? bottom() : reduce(std::move(r));
  }
  template <typename D = NumDomainT,
            std::enable_if_t<domain_transform::HasProject<D>::value, int> = 0>
  State project(State s, const std::set<const llvm::Value *> &keep) const {
    if (isBottom(s))
      return bottom();
    State r{eqDom_.project(std::move(s.first), keep),
            numDom_.project(std::move(s.second), keep)};
    return isBottom(r) ? bottom() : reduce(std::move(r));
  }
  template <typename D = NumDomainT,
            std::enable_if_t<domain_transform::HasRename<D>::value, int> = 0>
  State rename(
      State s,
      const std::map<const llvm::Value *, const llvm::Value *> &names) const {
    domain_transform::validateVariableRenaming(names, true);
    if (isBottom(s))
      return bottom();
    State r{eqDom_.rename(std::move(s.first), names),
            numDom_.rename(std::move(s.second), names)};
    return isBottom(r) ? bottom() : reduce(std::move(r));
  }
  template <typename D = NumDomainT,
            std::enable_if_t<domain_transform::HasExpand<D>::value, int> = 0>
  State expand(State s, const llvm::Value *var,
               const llvm::Value *newVar) const {
    domain_transform::validateExpandPair(var, newVar, true);
    if (isBottom(s))
      return bottom();
    State r{eqDom_.expand(std::move(s.first), var, newVar),
            numDom_.expand(std::move(s.second), var, newVar)};
    return isBottom(r) ? bottom() : reduce(std::move(r));
  }
  template <typename D = NumDomainT,
            std::enable_if_t<domain_transform::HasMinimize<D>::value, int> = 0>
  State minimize(State s) const {
    if (isBottom(s))
      return bottom();
    s = reduce(std::move(s));
    if (isBottom(s))
      return bottom();
    State r{eqDom_.minimize(std::move(s.first)),
            numDom_.minimize(std::move(s.second))};
    return isBottom(r) ? bottom() : r;
  }

  bool supportsForget() const override { return true; }
  State forgetVars(State s,
                   const std::vector<const llvm::Value *> &vars) const override {
    if (isBottom(s))
      return bottom();
    State r{eqDom_.forget(std::move(s.first), vars),
            numDom_.supportsForget()
                ? numDom_.forgetVars(std::move(s.second), vars)
                : std::move(s.second)};
    return isBottom(r) ? bottom() : reduce(std::move(r));
  }
  bool supportsProject() const override { return true; }
  State projectVars(State s,
                    const std::set<const llvm::Value *> &keep) const override {
    if (isBottom(s))
      return bottom();
    State r{eqDom_.project(std::move(s.first), keep),
            numDom_.supportsProject()
                ? numDom_.projectVars(std::move(s.second), keep)
                : std::move(s.second)};
    return isBottom(r) ? bottom() : reduce(std::move(r));
  }
  bool supportsRename() const override { return true; }
  State renameVars(
      State s,
      const std::map<const llvm::Value *, const llvm::Value *> &names)
      const override {
    domain_transform::validateVariableRenaming(names, true);
    if (isBottom(s))
      return bottom();
    State r{eqDom_.rename(std::move(s.first), names),
            numDom_.supportsRename()
                ? numDom_.renameVars(std::move(s.second), names)
                : std::move(s.second)};
    return isBottom(r) ? bottom() : reduce(std::move(r));
  }
  bool supportsExpand() const override { return true; }
  State expandVar(State s, const llvm::Value *var,
                  const llvm::Value *newVar) const override {
    domain_transform::validateExpandPair(var, newVar, true);
    if (isBottom(s))
      return bottom();
    State r{eqDom_.expand(std::move(s.first), var, newVar),
            numDom_.supportsExpand()
                ? numDom_.expandVar(std::move(s.second), var, newVar)
                : std::move(s.second)};
    return isBottom(r) ? bottom() : reduce(std::move(r));
  }
  bool supportsMinimize() const override { return true; }
  State minimizeState(State s) const override {
    if (isBottom(s))
      return bottom();
    s = reduce(std::move(s));
    if (isBottom(s))
      return bottom();
    State r{eqDom_.minimize(std::move(s.first)),
            numDom_.supportsMinimize() ? numDom_.minimizeState(std::move(s.second))
                                       : std::move(s.second)};
    return isBottom(r) ? bottom() : r;
  }

  State reduce(State s) const {
    if (isBottom(s))
      return bottom();
    EqState &eq = s.first;
    NumState &num = s.second;

    auto memberInterval = [&](const llvm::Value *v) -> Interval {
      Interval iv = NumDomainT::queryInterval(num, v);
      if (const auto *ci = eq.knownInteger(v)) {
        if (auto cVal = term_numeric_detail::constantIntToInt64(ci))
          iv = iv.intersect(Interval::point(*cVal));
      }
      return iv;
    };

    for (std::size_t round = 0; round < kMaxReductionRounds; ++round) {
      bool changed = false;

      // 1. Eq -> Numeric: equivalence class interval intersection & refinement.
      std::unordered_map<const llvm::Value *, std::vector<const llvm::Value *>>
          classes;
      for (const llvm::Value *v : eq.keys()) {
        if (v)
          classes[eq.find(v)].push_back(v);
      }

      for (const auto &entry : classes) {
        const auto &members = entry.second;
        if (members.empty())
          continue;
        std::map<unsigned, std::vector<const llvm::Value *>> byWidth;
        for (const llvm::Value *m : members) {
          if (m->getType()->isIntegerTy() &&
              m->getType()->getIntegerBitWidth() > 0) {
            byWidth[m->getType()->getIntegerBitWidth()].push_back(m);
          }
        }
        for (const auto &wEntry : byWidth) {
          const auto &wMembers = wEntry.second;
          Interval combined = Interval::top();
          for (const llvm::Value *m : wMembers) {
            combined = combined.intersect(memberInterval(m));
            if (combined.isBottom())
              return bottom();
          }
          if (combined.isTop())
            continue;
          for (const llvm::Value *m : wMembers) {
            if (llvm::isa<llvm::Constant>(m))
              continue;
            const Interval before = NumDomainT::queryInterval(num, m);
            if (!(before == combined)) {
              NumDomainT::refineInterval(num, m, combined);
              if (numDom_.isBottom(num))
                return bottom();
              const Interval after = NumDomainT::queryInterval(num, m);
              if (!(after == before))
                changed = true;
            }
          }
        }
      }

      // 2. Eq -> Numeric: disequality endpoint trimming.
      if (!eq.disequalities().empty()) {
        auto classIntervalForRoot = [&](const llvm::Value *root,
                                        unsigned &outWidth) -> Interval {
          outWidth = 0;
          Interval iv = Interval::top();
          auto cit = classes.find(root);
          if (cit != classes.end()) {
            for (const llvm::Value *m : cit->second) {
              if (!m->getType()->isIntegerTy())
                continue;
              const unsigned bw = m->getType()->getIntegerBitWidth();
              if (outWidth == 0)
                outWidth = bw;
              if (bw == outWidth)
                iv = iv.intersect(memberInterval(m));
            }
          } else if (root && root->getType()->isIntegerTy()) {
            outWidth = root->getType()->getIntegerBitWidth();
            iv = memberInterval(root);
          }
          return iv;
        };

        auto refineClassExclude = [&](const llvm::Value *root, unsigned width,
                                      int64_t excluded) -> bool {
          auto cit = classes.find(root);
          if (cit == classes.end())
            return true;
          for (const llvm::Value *m : cit->second) {
            if (!m->getType()->isIntegerTy() ||
                m->getType()->getIntegerBitWidth() != width)
              continue;
            const Interval before = memberInterval(m);
            const Interval trimmed =
                term_numeric_detail::trimEndpoint(before, excluded);
            if (trimmed.isBottom())
              return false;
            if (!llvm::isa<llvm::Constant>(m) && !(trimmed == before)) {
              NumDomainT::refineInterval(num, m, trimmed);
              if (numDom_.isBottom(num))
                return false;
              const Interval after = NumDomainT::queryInterval(num, m);
              if (!(after == before))
                changed = true;
            }
          }
          return true;
        };

        for (const auto &dq : eq.disequalities()) {
          const llvm::Value *r1 = eq.find(dq.first);
          const llvm::Value *r2 = eq.find(dq.second);
          if (r1 == r2)
            return bottom();
          unsigned w1 = 0, w2 = 0;
          const Interval iv1 = classIntervalForRoot(r1, w1);
          const Interval iv2 = classIntervalForRoot(r2, w2);
          if (iv1.isBottom() || iv2.isBottom())
            return bottom();
          if (w1 == 0 || w1 != w2)
            continue;
          if (iv1.isPoint() && iv2.isPoint() &&
              iv1.getLower() == iv2.getLower())
            return bottom();
          if (iv1.isPoint() && iv1.lo) {
            if (!refineClassExclude(r2, w2, *iv1.lo))
              return bottom();
          }
          if (iv2.isPoint() && iv2.lo) {
            if (!refineClassExclude(r1, w1, *iv2.lo))
              return bottom();
          }
        }
      }

      // 3. Numeric -> Eq: singleton constants & pairwise disjoint intervals.
      std::vector<const llvm::Value *> trackedInts;
      std::unordered_set<const llvm::Value *> seen;
      auto addTracked = [&](const llvm::Value *v) {
        if (!v || llvm::isa<llvm::Constant>(v) || !v->getType()->isIntegerTy())
          return;
        if (seen.insert(v).second)
          trackedInts.push_back(v);
      };
      for (const llvm::Value *v : NumDomainT::trackedVariables(num))
        addTracked(v);
      for (const llvm::Value *v : eq.keys())
        addTracked(v);

      std::vector<std::pair<const llvm::Value *, Interval>> boundedVars;
      boundedVars.reserve(trackedInts.size());

      for (const llvm::Value *v : trackedInts) {
        const Interval iv = NumDomainT::queryInterval(num, v);
        if (iv.isBottom())
          return bottom();
        if (iv.isPoint() && iv.lo) {
          const unsigned bw = v->getType()->getIntegerBitWidth();
          if (term_numeric_detail::fitsSignedWidth(*iv.lo, bw)) {
            const llvm::ConstantInt *ci = llvm::ConstantInt::get(
                v->getContext(),
                llvm::APInt(bw, static_cast<uint64_t>(*iv.lo), bw > 1));
            if (eq.find(v) != eq.find(ci)) {
              eq.unite(v, ci);
              if (eq.isBottom())
                return bottom();
              changed = true;
            }
          }
        }
        if ((iv.hasLower() || iv.hasUpper()) &&
            boundedVars.size() < kMaxPairwiseDisjointVars) {
          boundedVars.emplace_back(v, iv);
        }
      }

      for (std::size_t i = 0; i < boundedVars.size(); ++i) {
        for (std::size_t j = i + 1; j < boundedVars.size(); ++j) {
          const llvm::Value *v1 = boundedVars[i].first;
          const llvm::Value *v2 = boundedVars[j].first;
          if (v1->getType() != v2->getType())
            continue;
          if (boundedVars[i].second.intersect(boundedVars[j].second)
                  .isBottom()) {
            if (!eq.areDefinitelyNotEqual(v1, v2)) {
              eq.addDisequality(v1, v2);
              if (eq.isBottom())
                return bottom();
              changed = true;
            }
          }
        }
      }

      if (!changed)
        break;
    }

    return isBottom(s) ? bottom() : s;
  }

  static std::vector<const llvm::Value *> trackedVariables(const State &state) {
    std::vector<const llvm::Value *> result;
    std::unordered_set<const llvm::Value *> seen;
    for (const llvm::Value *v : EqDomain::trackedVariables(state.first)) {
      if (seen.insert(v).second)
        result.push_back(v);
    }
    for (const llvm::Value *v : NumDomainT::trackedVariables(state.second)) {
      if (seen.insert(v).second)
        result.push_back(v);
    }
    return result;
  }

  static Interval queryInterval(const State &state, const llvm::Value *v) {
    if (state.first.isBottom() || state.second.isBottom())
      return Interval::bottom();
    if (!v)
      return Interval::top();
    Interval iv = NumDomainT::queryInterval(state.second, v);
    if (const auto c = EqDomain::queryConstant(state.first, v))
      iv = iv.intersect(Interval::point(*c));
    const llvm::Value *rep = state.first.find(v);
    if (rep && rep != v && rep->getType() == v->getType())
      iv = iv.intersect(NumDomainT::queryInterval(state.second, rep));
    return iv;
  }

  static PointerAbstractValue
  queryPointer(const State &state, const llvm::Value *v,
               const HeapRegionOracle *oracle = nullptr) {
    if (state.first.isBottom() || state.second.isBottom())
      return PointerAbstractValue::bottom();
    if constexpr (term_numeric_detail::HasQueryPointer<NumDomainT>::value) {
      return NumDomainT::queryPointer(state.second, v, oracle);
    } else {
      (void)v;
      (void)oracle;
      return PointerAbstractValue::top();
    }
  }

  static bool areEqual(const State &state, const llvm::Value *a,
                       const llvm::Value *b) {
    if (state.first.isBottom() || state.second.isBottom())
      return true;
    if (!a || !b)
      return false;
    if (state.first.find(a) == state.first.find(b))
      return true;
    if (a->getType()->isIntegerTy() && a->getType() == b->getType()) {
      const Interval ia = queryInterval(state, a);
      const Interval ib = queryInterval(state, b);
      if (ia.isPoint() && ib.isPoint() && ia.getLower() == ib.getLower())
        return true;
    }
    return false;
  }

  static bool areNotEqual(const State &state, const llvm::Value *a,
                          const llvm::Value *b) {
    if (state.first.isBottom() || state.second.isBottom())
      return true;
    if (!a || !b)
      return false;
    if (state.first.areDefinitelyNotEqual(a, b))
      return true;
    if (a->getType()->isIntegerTy() && a->getType() == b->getType()) {
      const Interval ia = queryInterval(state, a);
      const Interval ib = queryInterval(state, b);
      if (ia.intersect(ib).isBottom())
        return true;
    }
    return false;
  }

private:
  const EqDomain &eqDom_;
  const NumDomainT &numDom_;
};

} // namespace plasma
} // namespace lotus
