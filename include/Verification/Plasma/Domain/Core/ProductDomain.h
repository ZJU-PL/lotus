//===-- Verification/Plasma/Domain/ProductDomain.h --------------------------===//
//
// Generalized variadic ProductDomain<LabelT, Domains...> and Reduced Numeric +
// Congruence Product Domain (`ReducedNumericCongruenceDomain`) for Plasma.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/IR/Instructions.h"

#include "Verification/Plasma/Domain/Core/AbstractDomain.h"
#include "Verification/Plasma/Domain/Core/DomainTransform.h"
#include "Verification/Plasma/Domain/Numeric/CongruenceDomain.h"
#include "Verification/Plasma/Domain/Numeric/GaugeDomain.h"
#include "Verification/Plasma/Domain/Numeric/IntervalDomain.h"
#include "Verification/Plasma/Domain/Numeric/OctagonDomain.h"
#include "Verification/Plasma/Domain/Numeric/WrappedIntervalDomain.h"
#include "Verification/Plasma/Domain/Numeric/ZoneDomain.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <set>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace lotus {
namespace plasma {

/// Generalized variadic Cartesian product over any number of domains.
template <typename LabelT, typename... DomainTs>
class ProductDomain final
    : public AbstractDomain<LabelT, std::tuple<typename DomainTs::State...>> {
public:
  using Label = LabelT;
  using State = std::tuple<typename DomainTs::State...>;

  explicit ProductDomain(const DomainTs &...domains) : domains_(domains...) {}

  State top() const override {
    return topImpl(std::index_sequence_for<DomainTs...>{});
  }
  State bottom() const override {
    return bottomImpl(std::index_sequence_for<DomainTs...>{});
  }
  bool isBottom(const State &s) const override {
    return isBottomImpl(s, std::index_sequence_for<DomainTs...>{});
  }
  bool isTop(const State &s) const override {
    return isTopImpl(s, std::index_sequence_for<DomainTs...>{});
  }
  bool isEqBottom(const State &s) const override {
    return isEqBottomImpl(s, std::index_sequence_for<DomainTs...>{});
  }
  bool leq(const State &a, const State &b) const override {
    if (isBottom(a))
      return true;
    if (isBottom(b))
      return false;
    return leqImpl(a, b, std::index_sequence_for<DomainTs...>{});
  }
  State join(const State &a, const State &b) const override {
    if (isBottom(a))
      return b;
    if (isBottom(b))
      return a;
    return joinImpl(a, b, std::index_sequence_for<DomainTs...>{});
  }
  State meet(const State &a, const State &b) const override {
    if (isBottom(a) || isBottom(b))
      return bottom();
    return meetImpl(a, b, std::index_sequence_for<DomainTs...>{});
  }
  bool supportsMeet() const override {
    return std::apply(
        [](const auto &...d) { return (d.supportsMeet() && ...); }, domains_);
  }
  State alpha(const State &s) const override {
    if (isBottom(s))
      return bottom();
    return alphaImpl(s, std::index_sequence_for<DomainTs...>{});
  }
  State widen(const State &prev, const State &next) const override {
    if (isBottom(prev))
      return next;
    if (isBottom(next))
      return prev;
    return widenImpl(prev, next, std::index_sequence_for<DomainTs...>{});
  }
  State
  widenWithThresholds(const State &prev, const State &next,
                      const std::vector<int64_t> &thresholds) const override {
    if (isBottom(prev))
      return next;
    if (isBottom(next))
      return prev;
    return widenThresholdsImpl(prev, next, thresholds,
                               std::index_sequence_for<DomainTs...>{});
  }
  State narrow(const State &prev, const State &next) const override {
    if (isBottom(prev) || isBottom(next))
      return bottom();
    return narrowImpl(prev, next, std::index_sequence_for<DomainTs...>{});
  }
  State
  narrowWithThresholds(const State &prev, const State &next,
                       const std::vector<int64_t> &thresholds) const override {
    if (isBottom(prev) || isBottom(next))
      return bottom();
    return narrowThresholdsImpl(prev, next, thresholds,
                                std::index_sequence_for<DomainTs...>{});
  }
  bool supportsNarrowing() const override {
    return supportsNarrowingImpl(std::index_sequence_for<DomainTs...>{});
  }
  bool prefersImmediateInterpolationWidening() const override {
    return prefersImmediateImpl(std::index_sequence_for<DomainTs...>{});
  }
  bool supportsSplitBlockTransfer() const override {
    return supportsSplitImpl(std::index_sequence_for<DomainTs...>{});
  }
  State post(const Label &t, const State &in) const override {
    if (isBottom(in))
      return bottom();
    return postImpl(t, in, std::index_sequence_for<DomainTs...>{});
  }
  bool supportsBackwardPost() const override {
    return std::apply(
        [](const auto &...d) { return (d.supportsBackwardPost() || ...); },
        domains_);
  }
  State backwardPost(const Label &t, const State &preInvariant,
                     const State &postState) const override {
    if (isBottom(preInvariant) || isBottom(postState))
      return bottom();
    return backwardPostImpl(t, preInvariant, postState,
                            std::index_sequence_for<DomainTs...>{});
  }
  State postCall(const Label &t, const State &callerState) const override {
    if (isBottom(callerState))
      return bottom();
    return postCallImpl(t, callerState, std::index_sequence_for<DomainTs...>{});
  }
  State postCall(const State &callerState) const override {
    if (isBottom(callerState))
      return bottom();
    return postCallNoLabelImpl(callerState,
                               std::index_sequence_for<DomainTs...>{});
  }
  State postReturn(const Label &t, const State &callerState,
                   const State &calleeSummary) const override {
    if (isBottom(callerState) || isBottom(calleeSummary))
      return bottom();
    return postReturnImpl(t, callerState, calleeSummary,
                          std::index_sequence_for<DomainTs...>{});
  }
  State postReturn(const State &callerState,
                   const State &calleeSummary) const override {
    if (isBottom(callerState) || isBottom(calleeSummary))
      return bottom();
    return postReturnNoLabelImpl(callerState, calleeSummary,
                                 std::index_sequence_for<DomainTs...>{});
  }

  template <bool Enable = (domain_transform::HasForgetVar<DomainTs>::value && ...),
            std::enable_if_t<Enable, int> = 0>
  State forget(State s, const llvm::Value *v) const {
    if (isBottom(s))
      return bottom();
    State r = forgetVarImpl(std::move(s), v,
                            std::index_sequence_for<DomainTs...>{});
    return isBottom(r) ? bottom() : r;
  }
  template <bool Enable = (domain_transform::HasForgetVars<DomainTs>::value && ...),
            std::enable_if_t<Enable, int> = 0>
  State forget(State s, const std::vector<const llvm::Value *> &vars) const {
    if (isBottom(s))
      return bottom();
    State r = forgetVarsImpl(std::move(s), vars,
                             std::index_sequence_for<DomainTs...>{});
    return isBottom(r) ? bottom() : r;
  }
  template <bool Enable = (domain_transform::HasProject<DomainTs>::value && ...),
            std::enable_if_t<Enable, int> = 0>
  State project(State s, const std::set<const llvm::Value *> &keep) const {
    if (isBottom(s))
      return bottom();
    State r = projectImpl(std::move(s), keep,
                          std::index_sequence_for<DomainTs...>{});
    return isBottom(r) ? bottom() : r;
  }
  template <bool Enable = (domain_transform::HasRename<DomainTs>::value && ...),
            std::enable_if_t<Enable, int> = 0>
  State rename(
      State s,
      const std::map<const llvm::Value *, const llvm::Value *> &names) const {
    domain_transform::validateVariableRenaming(names, true);
    if (isBottom(s))
      return bottom();
    State r = renameImpl(std::move(s), names,
                         std::index_sequence_for<DomainTs...>{});
    return isBottom(r) ? bottom() : r;
  }
  template <bool Enable = (domain_transform::HasExpand<DomainTs>::value && ...),
            std::enable_if_t<Enable, int> = 0>
  State expand(State s, const llvm::Value *var,
               const llvm::Value *newVar) const {
    domain_transform::validateExpandPair(var, newVar, true);
    if (isBottom(s))
      return bottom();
    State r = expandImpl(std::move(s), var, newVar,
                         std::index_sequence_for<DomainTs...>{});
    return isBottom(r) ? bottom() : r;
  }
  template <bool Enable = (domain_transform::HasMinimize<DomainTs>::value && ...),
            std::enable_if_t<Enable, int> = 0>
  State minimize(State s) const {
    if (isBottom(s))
      return bottom();
    State r = minimizeImpl(std::move(s),
                           std::index_sequence_for<DomainTs...>{});
    return isBottom(r) ? bottom() : r;
  }

  bool supportsForget() const override {
    return std::apply(
        [](const auto &...d) { return (d.supportsForget() || ...); },
        domains_);
  }
  State forgetVars(State s,
                   const std::vector<const llvm::Value *> &vars) const override {
    if (isBottom(s))
      return bottom();
    State r = forgetVarsPolyImpl(std::move(s), vars,
                                 std::index_sequence_for<DomainTs...>{});
    return isBottom(r) ? bottom() : r;
  }
  bool supportsProject() const override {
    return std::apply(
        [](const auto &...d) { return (d.supportsProject() || ...); },
        domains_);
  }
  State projectVars(State s,
                    const std::set<const llvm::Value *> &keep) const override {
    if (isBottom(s))
      return bottom();
    State r = projectPolyImpl(std::move(s), keep,
                              std::index_sequence_for<DomainTs...>{});
    return isBottom(r) ? bottom() : r;
  }
  bool supportsRename() const override {
    return std::apply(
        [](const auto &...d) { return (d.supportsRename() || ...); },
        domains_);
  }
  State renameVars(
      State s,
      const std::map<const llvm::Value *, const llvm::Value *> &names)
      const override {
    if (isBottom(s))
      return bottom();
    State r = renamePolyImpl(std::move(s), names,
                             std::index_sequence_for<DomainTs...>{});
    return isBottom(r) ? bottom() : r;
  }
  bool supportsExpand() const override {
    return std::apply(
        [](const auto &...d) { return (d.supportsExpand() || ...); },
        domains_);
  }
  State expandVar(State s, const llvm::Value *var,
                  const llvm::Value *newVar) const override {
    if (isBottom(s))
      return bottom();
    State r = expandPolyImpl(std::move(s), var, newVar,
                             std::index_sequence_for<DomainTs...>{});
    return isBottom(r) ? bottom() : r;
  }
  bool supportsMinimize() const override {
    return std::apply(
        [](const auto &...d) { return (d.supportsMinimize() || ...); },
        domains_);
  }
  State minimizeState(State s) const override {
    if (isBottom(s))
      return bottom();
    State r = minimizePolyImpl(std::move(s),
                               std::index_sequence_for<DomainTs...>{});
    return isBottom(r) ? bottom() : r;
  }

private:
  template <std::size_t... Is>
  State meetImpl(const State &a, const State &b,
                 std::index_sequence<Is...>) const {
    return std::make_tuple(
        std::get<Is>(domains_).meet(std::get<Is>(a), std::get<Is>(b))...);
  }
  template <std::size_t... Is>
  State alphaImpl(const State &s, std::index_sequence<Is...>) const {
    return std::make_tuple(std::get<Is>(domains_).alpha(std::get<Is>(s))...);
  }
  template <std::size_t... Is> State topImpl(std::index_sequence<Is...>) const {
    return std::make_tuple(std::get<Is>(domains_).top()...);
  }
  template <std::size_t... Is>
  State bottomImpl(std::index_sequence<Is...>) const {
    return std::make_tuple(std::get<Is>(domains_).bottom()...);
  }
  template <std::size_t... Is>
  bool isBottomImpl(const State &s, std::index_sequence<Is...>) const {
    bool res = false;
    ((res = res || std::get<Is>(domains_).isBottom(std::get<Is>(s))), ...);
    return res;
  }
  template <std::size_t... Is>
  bool isTopImpl(const State &s, std::index_sequence<Is...>) const {
    bool res = true;
    ((res = res && std::get<Is>(domains_).isTop(std::get<Is>(s))), ...);
    return res;
  }
  template <std::size_t... Is>
  bool isEqBottomImpl(const State &s, std::index_sequence<Is...>) const {
    bool res = false;
    ((res = res || std::get<Is>(domains_).isEqBottom(std::get<Is>(s))), ...);
    return res;
  }
  template <std::size_t... Is>
  bool leqImpl(const State &a, const State &b,
               std::index_sequence<Is...>) const {
    bool res = true;
    ((res =
          res && std::get<Is>(domains_).leq(std::get<Is>(a), std::get<Is>(b))),
     ...);
    return res;
  }
  template <std::size_t... Is>
  State joinImpl(const State &a, const State &b,
                 std::index_sequence<Is...>) const {
    return std::make_tuple(
        std::get<Is>(domains_).join(std::get<Is>(a), std::get<Is>(b))...);
  }
  template <std::size_t... Is>
  State widenImpl(const State &a, const State &b,
                  std::index_sequence<Is...>) const {
    return std::make_tuple(
        std::get<Is>(domains_).widen(std::get<Is>(a), std::get<Is>(b))...);
  }
  template <std::size_t... Is>
  State widenThresholdsImpl(const State &a, const State &b,
                            const std::vector<int64_t> &thresholds,
                            std::index_sequence<Is...>) const {
    return std::make_tuple(std::get<Is>(domains_).widenWithThresholds(
        std::get<Is>(a), std::get<Is>(b), thresholds)...);
  }
  template <std::size_t... Is>
  State narrowImpl(const State &a, const State &b,
                   std::index_sequence<Is...>) const {
    return std::make_tuple(
        std::get<Is>(domains_).narrow(std::get<Is>(a), std::get<Is>(b))...);
  }
  template <std::size_t... Is>
  State narrowThresholdsImpl(const State &a, const State &b,
                             const std::vector<int64_t> &thresholds,
                             std::index_sequence<Is...>) const {
    return std::make_tuple(std::get<Is>(domains_).narrowWithThresholds(
        std::get<Is>(a), std::get<Is>(b), thresholds)...);
  }
  template <std::size_t... Is>
  bool supportsNarrowingImpl(std::index_sequence<Is...>) const {
    bool res = false;
    ((res = res || std::get<Is>(domains_).supportsNarrowing()), ...);
    return res;
  }
  template <std::size_t... Is>
  bool prefersImmediateImpl(std::index_sequence<Is...>) const {
    bool res = false;
    ((res = res ||
            std::get<Is>(domains_).prefersImmediateInterpolationWidening()),
     ...);
    return res;
  }
  template <std::size_t... Is>
  bool supportsSplitImpl(std::index_sequence<Is...>) const {
    bool res = true;
    ((res = res && std::get<Is>(domains_).supportsSplitBlockTransfer()), ...);
    return res;
  }
  template <std::size_t... Is>
  State postImpl(const Label &t, const State &in,
                 std::index_sequence<Is...>) const {
    return std::make_tuple(std::get<Is>(domains_).post(t, std::get<Is>(in))...);
  }
  template <std::size_t... Is>
  State backwardPostImpl(const Label &t, const State &preInvariant,
                         const State &postState,
                         std::index_sequence<Is...>) const {
    return std::make_tuple(std::get<Is>(domains_).backwardPost(
        t, std::get<Is>(preInvariant), std::get<Is>(postState))...);
  }
  template <std::size_t... Is>
  State postCallImpl(const Label &t, const State &callerState,
                     std::index_sequence<Is...>) const {
    return std::make_tuple(
        std::get<Is>(domains_).postCall(t, std::get<Is>(callerState))...);
  }
  template <std::size_t... Is>
  State postCallNoLabelImpl(const State &callerState,
                            std::index_sequence<Is...>) const {
    return std::make_tuple(
        static_cast<const AbstractDomain<
            Label, typename std::tuple_element_t<Is, std::tuple<DomainTs...>>::State> &>(
            std::get<Is>(domains_))
            .postCall(std::get<Is>(callerState))...);
  }
  template <std::size_t... Is>
  State postReturnImpl(const Label &t, const State &callerState,
                       const State &calleeSummary,
                       std::index_sequence<Is...>) const {
    return std::make_tuple(std::get<Is>(domains_).postReturn(
        t, std::get<Is>(callerState), std::get<Is>(calleeSummary))...);
  }
  template <std::size_t... Is>
  State postReturnNoLabelImpl(const State &callerState,
                              const State &calleeSummary,
                              std::index_sequence<Is...>) const {
    return std::make_tuple(
        static_cast<const AbstractDomain<
            Label, typename std::tuple_element_t<Is, std::tuple<DomainTs...>>::State> &>(
            std::get<Is>(domains_))
            .postReturn(std::get<Is>(callerState),
                        std::get<Is>(calleeSummary))...);
  }
  template <std::size_t... Is>
  State forgetVarImpl(State s, const llvm::Value *v,
                      std::index_sequence<Is...>) const {
    return std::make_tuple(
        std::get<Is>(domains_).forget(std::move(std::get<Is>(s)), v)...);
  }
  template <std::size_t... Is>
  State forgetVarsImpl(State s, const std::vector<const llvm::Value *> &vars,
                       std::index_sequence<Is...>) const {
    return std::make_tuple(
        std::get<Is>(domains_).forget(std::move(std::get<Is>(s)), vars)...);
  }
  template <std::size_t... Is>
  State projectImpl(State s, const std::set<const llvm::Value *> &keep,
                    std::index_sequence<Is...>) const {
    return std::make_tuple(
        std::get<Is>(domains_).project(std::move(std::get<Is>(s)), keep)...);
  }
  template <std::size_t... Is>
  State renameImpl(
      State s,
      const std::map<const llvm::Value *, const llvm::Value *> &names,
      std::index_sequence<Is...>) const {
    return std::make_tuple(
        std::get<Is>(domains_).rename(std::move(std::get<Is>(s)), names)...);
  }
  template <std::size_t... Is>
  State expandImpl(State s, const llvm::Value *var, const llvm::Value *newVar,
                   std::index_sequence<Is...>) const {
    return std::make_tuple(std::get<Is>(domains_).expand(
        std::move(std::get<Is>(s)), var, newVar)...);
  }
  template <std::size_t... Is>
  State minimizeImpl(State s, std::index_sequence<Is...>) const {
    return std::make_tuple(
        std::get<Is>(domains_).minimize(std::move(std::get<Is>(s)))...);
  }
  template <std::size_t... Is>
  State forgetVarsPolyImpl(State s,
                           const std::vector<const llvm::Value *> &vars,
                           std::index_sequence<Is...>) const {
    return std::make_tuple(
        (std::get<Is>(domains_).supportsForget()
             ? std::get<Is>(domains_).forgetVars(std::move(std::get<Is>(s)),
                                                  vars)
             : std::move(std::get<Is>(s)))...);
  }
  template <std::size_t... Is>
  State projectPolyImpl(State s, const std::set<const llvm::Value *> &keep,
                        std::index_sequence<Is...>) const {
    return std::make_tuple(
        (std::get<Is>(domains_).supportsProject()
             ? std::get<Is>(domains_).projectVars(std::move(std::get<Is>(s)),
                                                   keep)
             : std::move(std::get<Is>(s)))...);
  }
  template <std::size_t... Is>
  State renamePolyImpl(
      State s,
      const std::map<const llvm::Value *, const llvm::Value *> &names,
      std::index_sequence<Is...>) const {
    return std::make_tuple(
        (std::get<Is>(domains_).supportsRename()
             ? std::get<Is>(domains_).renameVars(std::move(std::get<Is>(s)),
                                                  names)
             : std::move(std::get<Is>(s)))...);
  }
  template <std::size_t... Is>
  State expandPolyImpl(State s, const llvm::Value *var,
                       const llvm::Value *newVar,
                       std::index_sequence<Is...>) const {
    return std::make_tuple(
        (std::get<Is>(domains_).supportsExpand()
             ? std::get<Is>(domains_).expandVar(std::move(std::get<Is>(s)), var,
                                                 newVar)
             : std::move(std::get<Is>(s)))...);
  }
  template <std::size_t... Is>
  State minimizePolyImpl(State s, std::index_sequence<Is...>) const {
    return std::make_tuple(
        (std::get<Is>(domains_).supportsMinimize()
             ? std::get<Is>(domains_).minimizeState(std::move(std::get<Is>(s)))
             : std::move(std::get<Is>(s)))...);
  }

  std::tuple<const DomainTs &...> domains_;
};

/// Reduced product of a numerical Plasma domain (Interval / WrappedInterval /
/// Octagon / Gauge) with CongruenceDomain, exchanging numerical and modular
/// constraints through a bounded worklist.
template <typename NumDomainT>
class ReducedNumericCongruenceDomain final
    : public AbstractDomain<
          Transition, std::pair<typename NumDomainT::State, CongruenceState>> {
public:
  using NumState = typename NumDomainT::State;
  using State = std::pair<NumState, CongruenceState>;

  ReducedNumericCongruenceDomain(const NumDomainT &numDom,
                                 const CongruenceDomain &congDom)
      : numDom_(numDom), congDom_(congDom) {}

  State top() const override { return {numDom_.top(), congDom_.top()}; }
  State bottom() const override {
    return {numDom_.bottom(), congDom_.bottom()};
  }
  bool isBottom(const State &s) const override {
    return numDom_.isBottom(s.first) || congDom_.isBottom(s.second);
  }
  bool isTop(const State &s) const override {
    return numDom_.isTop(s.first) && congDom_.isTop(s.second);
  }
  bool isEqBottom(const State &s) const override {
    return numDom_.isEqBottom(s.first) || congDom_.isEqBottom(s.second);
  }
  State alpha(const State &s) const override {
    if (isBottom(s))
      return bottom();
    return {numDom_.alpha(s.first), congDom_.alpha(s.second)};
  }

  bool leq(const State &a, const State &b) const override {
    if (isBottom(a))
      return true;
    if (isBottom(b))
      return false;
    return numDom_.leq(a.first, b.first) && congDom_.leq(a.second, b.second);
  }

  State join(const State &a, const State &b) const override {
    if (isBottom(a))
      return reduce(b);
    if (isBottom(b))
      return reduce(a);
    return reduce(
        {numDom_.join(a.first, b.first), congDom_.join(a.second, b.second)});
  }

  State meet(const State &a, const State &b) const override {
    if (isBottom(a) || isBottom(b))
      return bottom();
    return reduce(
        {numDom_.meet(a.first, b.first), congDom_.meet(a.second, b.second)});
  }
  bool supportsMeet() const override {
    return numDom_.supportsMeet() && congDom_.supportsMeet();
  }
  State widen(const State &prev, const State &next) const override {
    if (isBottom(prev))
      return next;
    if (isBottom(next))
      return prev;
    // Reduction is delayed until transfer so component widening terminates.
    return {numDom_.widen(prev.first, next.first),
            congDom_.widen(prev.second, next.second)};
  }

  State
  widenWithThresholds(const State &prev, const State &next,
                      const std::vector<int64_t> &thresholds) const override {
    if (isBottom(prev))
      return next;
    if (isBottom(next))
      return prev;
    return {numDom_.widenWithThresholds(prev.first, next.first, thresholds),
            congDom_.widenWithThresholds(prev.second, next.second, thresholds)};
  }

  State narrow(const State &prev, const State &next) const override {
    if (isBottom(prev) || isBottom(next))
      return bottom();
    return reduce({numDom_.narrow(prev.first, next.first),
                   congDom_.narrow(prev.second, next.second)});
  }

  State
  narrowWithThresholds(const State &prev, const State &next,
                       const std::vector<int64_t> &thresholds) const override {
    if (isBottom(prev) || isBottom(next))
      return bottom();
    return reduce(
        {numDom_.narrowWithThresholds(prev.first, next.first, thresholds),
         congDom_.narrowWithThresholds(prev.second, next.second, thresholds)});
  }

  bool supportsNarrowing() const override {
    return numDom_.supportsNarrowing() || congDom_.supportsNarrowing();
  }
  bool prefersImmediateInterpolationWidening() const override {
    return numDom_.prefersImmediateInterpolationWidening();
  }
  bool supportsSplitBlockTransfer() const override {
    return numDom_.supportsSplitBlockTransfer() &&
           congDom_.supportsSplitBlockTransfer();
  }

  State post(const Transition &t, const State &in) const override;
  bool supportsBackwardPost() const override {
    return numDom_.supportsBackwardPost() || congDom_.supportsBackwardPost();
  }
  State backwardPost(const Transition &t, const State &preInvariant,
                     const State &postState) const override {
    if (isBottom(preInvariant) || isBottom(postState))
      return bottom();
    return reduce(
        {numDom_.backwardPost(t, preInvariant.first, postState.first),
         congDom_.backwardPost(t, preInvariant.second, postState.second)});
  }

  State postCall(const Transition &t, const State &caller) const override {
    if (isBottom(caller))
      return bottom();
    return reduce({numDom_.postCall(t, caller.first),
                   congDom_.postCall(t, caller.second)});
  }

  State postReturn(const Transition &t, const State &caller,
                   const State &summary) const override {
    if (isBottom(caller) || isBottom(summary))
      return bottom();
    return reduce({numDom_.postReturn(t, caller.first, summary.first),
                   congDom_.postReturn(t, caller.second, summary.second)});
  }

  State assumeCondition(const State &in, const llvm::Value *condition,
                        bool truthy = true) const {
    if (isBottom(in))
      return bottom();
    return reduce({numDom_.assumeCondition(in.first, condition, truthy),
                   congDom_.assumeCondition(in.second, condition, truthy)});
  }

  template <typename D = NumDomainT,
            std::enable_if_t<domain_transform::HasForgetVar<D>::value, int> = 0>
  State forget(State s, const llvm::Value *v) const {
    if (isBottom(s))
      return bottom();
    State r{numDom_.forget(std::move(s.first), v),
            congDom_.forget(std::move(s.second), v)};
    return isBottom(r) ? bottom() : reduce(std::move(r));
  }
  template <typename D = NumDomainT,
            std::enable_if_t<domain_transform::HasForgetVars<D>::value, int> = 0>
  State forget(State s, const std::vector<const llvm::Value *> &vars) const {
    if (isBottom(s))
      return bottom();
    State r{numDom_.forget(std::move(s.first), vars),
            congDom_.forget(std::move(s.second), vars)};
    return isBottom(r) ? bottom() : reduce(std::move(r));
  }
  template <typename D = NumDomainT,
            std::enable_if_t<domain_transform::HasProject<D>::value, int> = 0>
  State project(State s, const std::set<const llvm::Value *> &keep) const {
    if (isBottom(s))
      return bottom();
    State r{numDom_.project(std::move(s.first), keep),
            congDom_.project(std::move(s.second), keep)};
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
    State r{numDom_.rename(std::move(s.first), names),
            congDom_.rename(std::move(s.second), names)};
    return isBottom(r) ? bottom() : reduce(std::move(r));
  }
  template <typename D = NumDomainT,
            std::enable_if_t<domain_transform::HasExpand<D>::value, int> = 0>
  State expand(State s, const llvm::Value *var,
               const llvm::Value *newVar) const {
    domain_transform::validateExpandPair(var, newVar, true);
    if (isBottom(s))
      return bottom();
    State r{numDom_.expand(std::move(s.first), var, newVar),
            congDom_.expand(std::move(s.second), var, newVar)};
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
    State r{numDom_.minimize(std::move(s.first)),
            congDom_.minimize(std::move(s.second))};
    return isBottom(r) ? bottom() : r;
  }

  bool supportsForget() const override {
    return numDom_.supportsForget() || congDom_.supportsForget();
  }
  State forgetVars(State s,
                   const std::vector<const llvm::Value *> &vars) const override {
    if (isBottom(s))
      return bottom();
    State r{numDom_.supportsForget()
                ? numDom_.forgetVars(std::move(s.first), vars)
                : std::move(s.first),
            congDom_.supportsForget()
                ? congDom_.forgetVars(std::move(s.second), vars)
                : std::move(s.second)};
    return isBottom(r) ? bottom() : reduce(std::move(r));
  }
  bool supportsProject() const override {
    return numDom_.supportsProject() || congDom_.supportsProject();
  }
  State projectVars(State s,
                    const std::set<const llvm::Value *> &keep) const override {
    if (isBottom(s))
      return bottom();
    State r{numDom_.supportsProject()
                ? numDom_.projectVars(std::move(s.first), keep)
                : std::move(s.first),
            congDom_.supportsProject()
                ? congDom_.projectVars(std::move(s.second), keep)
                : std::move(s.second)};
    return isBottom(r) ? bottom() : reduce(std::move(r));
  }
  bool supportsRename() const override {
    return numDom_.supportsRename() || congDom_.supportsRename();
  }
  State renameVars(
      State s,
      const std::map<const llvm::Value *, const llvm::Value *> &names)
      const override {
    if (isBottom(s))
      return bottom();
    State r{numDom_.supportsRename()
                ? numDom_.renameVars(std::move(s.first), names)
                : std::move(s.first),
            congDom_.supportsRename()
                ? congDom_.renameVars(std::move(s.second), names)
                : std::move(s.second)};
    return isBottom(r) ? bottom() : reduce(std::move(r));
  }
  bool supportsExpand() const override {
    return numDom_.supportsExpand() || congDom_.supportsExpand();
  }
  State expandVar(State s, const llvm::Value *var,
                  const llvm::Value *newVar) const override {
    if (isBottom(s))
      return bottom();
    State r{numDom_.supportsExpand()
                ? numDom_.expandVar(std::move(s.first), var, newVar)
                : std::move(s.first),
            congDom_.supportsExpand()
                ? congDom_.expandVar(std::move(s.second), var, newVar)
                : std::move(s.second)};
    return isBottom(r) ? bottom() : reduce(std::move(r));
  }
  bool supportsMinimize() const override {
    return numDom_.supportsMinimize() || congDom_.supportsMinimize();
  }
  State minimizeState(State s) const override {
    if (isBottom(s))
      return bottom();
    s = reduce(std::move(s));
    if (isBottom(s))
      return bottom();
    State r{numDom_.supportsMinimize()
                ? numDom_.minimizeState(std::move(s.first))
                : std::move(s.first),
            congDom_.supportsMinimize()
                ? congDom_.minimizeState(std::move(s.second))
                : std::move(s.second)};
    return isBottom(r) ? bottom() : r;
  }

  static Interval queryInterval(const State &state, const llvm::Value *v) {
    Interval nIv = NumDomainT::queryInterval(state.first, v);
    Congruence c = queryCongruence(state, v);
    return c.refineInterval(nIv);
  }

  static PointerAbstractValue
  queryPointer(const State &state, const llvm::Value *v,
               const HeapRegionOracle *oracle = nullptr) {
    return NumDomainT::queryPointer(state.first, v, oracle);
  }

  static Congruence queryCongruence(const State &state, const llvm::Value *v) {
    Congruence c = CongruenceDomain::queryCongruence(state.second, v);
    if constexpr (std::is_same<NumState, GaugeState>::value)
      c = c.meet(gaugeCongruence(state.first, state.first.get(v)));
    if constexpr (std::is_same<NumState, WrappedIntervalState>::value) {
      const WrappedInterval wi =
          WrappedIntervalDomain::queryWrapped(state.first, v);
      if (wi.isBottom())
        return Congruence::bottom();
      if (wi.isPoint() && v && v->getType()->isIntegerTy() &&
          v->getType()->getIntegerBitWidth() <= 64) {
        const unsigned w = v->getType()->getIntegerBitWidth();
        const int64_t val =
            (w == 1) ? static_cast<int64_t>(wi.lo() & 1)
                     : WrappedInterval::signExtend(wi.lo(), w);
        return c.meet(Congruence::constant(val));
      }
    }
    Interval nIv = NumDomainT::queryInterval(state.first, v);
    if (nIv.isBottom())
      return Congruence::bottom();
    if (nIv.isPoint() && nIv.lo)
      return c.meet(Congruence::constant(*nIv.lo));
    return c;
  }

  static Congruence
  queryPointerAlignment(const State &state, const llvm::Value *v,
                        const HeapRegionOracle *oracle = nullptr) {
    return CongruenceDomain::queryPointerAlignment(state.second, v, oracle);
  }

  struct ReductionItem {
    enum Kind { Scalar, Cell, Summary } kind = Scalar;
    const llvm::Value *variable = nullptr;
    RegionKey key;
    static ReductionItem scalar(const llvm::Value *v) {
      return {Scalar, v, {}};
    }
    static ReductionItem cell(const RegionKey &key) {
      return {Cell, nullptr, key};
    }
    static ReductionItem summary(uint32_t region, uint64_t width) {
      return {Summary, nullptr, {region, -1, width, true}};
    }
    bool operator<(const ReductionItem &other) const {
      if (kind != other.kind)
        return kind < other.kind;
      if (kind == Scalar)
        return std::less<const llvm::Value *>()(variable, other.variable);
      return key < other.key;
    }
    bool operator==(const ReductionItem &other) const {
      if (kind != other.kind)
        return false;
      if (kind == Scalar)
        return variable == other.variable;
      return key == other.key;
    }
  };

  enum class ReductionStatus { FixedPoint, Bottom, BudgetExhausted };
  struct ReductionResult {
    State state;
    ReductionStatus status;
    std::size_t steps;
  };
  static constexpr std::size_t kDefaultReductionBudget = 4096;

  /// A work item exchanges one scalar, exact cell, or access-width summary,
  /// plus inter-variable equality/difference/sum and counter-congruence
  /// propagation scheduled along domain-specific dependency graphs.
  /// FixedPoint means that every supported exchange has stabilized, including
  /// newly discovered variables and indirect numerical-domain changes. A
  /// budget-limited result remains sound, but need not be fully reduced.
  /// When \p seeds is non-null, only the seeded items and their transitive
  /// dependency closure are processed (used for incremental per-instruction
  /// transfers).
  ReductionResult reduceWithStatus(
      State s, std::size_t maxSteps = kDefaultReductionBudget,
      const std::vector<ReductionItem> *seeds = nullptr) const;

private:

  static Congruence gaugeCongruence(
      const GaugeState &state, const GaugeValue &value,
      const std::map<uintptr_t, Congruence> *counterCongs = nullptr);

  static void collectChangedCounters(const std::map<uintptr_t, Interval> &before,
                                     const std::map<uintptr_t, Interval> &after,
                                     std::set<uintptr_t> &changed);

  static bool propagateGaugeCounterCongruence(
      GaugeState &state, const GaugeValue &value, const Congruence &itemCong,
      std::map<uintptr_t, Congruence> &counterCongs,
      std::set<uintptr_t> &changedCounters);

  static std::optional<std::size_t>
  octagonVarIndex(const OctagonState &state, const ReductionItem &item);
  static std::optional<std::size_t>
  zoneVarIndex(const ZoneState &state, const ReductionItem &item);

  static Congruence itemCongruence(const CongruenceState &congState,
                                   const ReductionItem &item);

  static bool setItemCongruence(CongruenceState &congState,
                                const ReductionItem &item,
                                const Congruence &c);

  /// Bidirectional propagation between Octagon difference/sum relations and
  /// modular congruences (both scalars and relational memory cells):
  /// - Equalities `v - u == k` or `u + v == k` propagate congruences.
  /// - Modular bounds on `v - u` or `u + v` tighten Octagon DBM edges.
  static void propagateOctagonRelations(State &s, const ReductionItem &item,
                                        bool &numericalChanged,
                                        bool &congruenceChanged,
                                        std::vector<ReductionItem> &extraQueue);

  /// Bidirectional propagation between Zone difference relations and modular
  /// congruences (`v - u == k` and `v - u <= c`).
  static void propagateZoneRelations(State &s, const ReductionItem &item,
                                     bool &numericalChanged,
                                     bool &congruenceChanged,
                                     std::vector<ReductionItem> &extraQueue);

  template <typename ValueT>
  static Interval memoryInterval(const NumState &state, const ValueT &value) {
    if constexpr (std::is_same<NumState, GaugeState>::value)
      return value.toInterval(state.counterBounds());
    else
      return value;
  }

  template <typename ValueT>
  static Congruence memoryCongruence(
      const NumState &state, const ValueT &value,
      const std::map<uintptr_t, Congruence> *counterCongs = nullptr) {
    auto c = Congruence::top();
    if constexpr (std::is_same<NumState, GaugeState>::value)
      c = gaugeCongruence(state, value, counterCongs);
    const auto iv = memoryInterval(state, value);
    if (iv.isBottom())
      return Congruence::bottom();
    return iv.isPoint() ? c.meet(Congruence::constant(*iv.lo)) : c;
  }

  static void reduceMemory(State &s, const ReductionItem &item,
                           std::map<uintptr_t, Congruence> *counterCongs,
                           std::set<uintptr_t> *changedCounters);

  // Existing domain operations intentionally accept partial reductions when
  // the work budget is exhausted. Call reduceWithStatus when completeness of
  // the supported exchanges must be inspected; raw widenings stay unreduced.
  State reduce(State s) const {
    return reduceWithStatus(std::move(s)).state;
  }

  const NumDomainT &numDom_;
  const CongruenceDomain &congDom_;
};

extern template class ReducedNumericCongruenceDomain<IntervalDomain>;
extern template class ReducedNumericCongruenceDomain<WrappedIntervalDomain>;
extern template class ReducedNumericCongruenceDomain<OctagonDomain>;
extern template class ReducedNumericCongruenceDomain<ZoneDomain>;
extern template class ReducedNumericCongruenceDomain<GaugeDomain>;

} // namespace plasma
} // namespace lotus
