#pragma once

#include "Verification/Plasma/Domain/Core/BackwardTransfer.h"
#include "Verification/Plasma/Domain/Core/DomainTransform.h"
#include "Verification/Plasma/Domain/Numeric/CongruenceDomain.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorDomains.h"
#include "Verification/Plasma/Domain/Numeric/GaugeDomain.h"
#include "Verification/Plasma/Domain/Numeric/KnownBitsDomain.h"
#include "Verification/Plasma/Domain/Numeric/OctagonDomain.h"
#include "Verification/Plasma/Domain/Numeric/PackedOctagonDomain.h"
#include "Verification/Plasma/Domain/Numeric/PackedZoneDomain.h"
#include "Verification/Plasma/Domain/Numeric/SplitWrappedIntervalDomain.h"
#include "Verification/Plasma/Domain/Numeric/WrappedIntervalDomain.h"
#include "Verification/Plasma/Domain/Numeric/ZoneDomain.h"
#include "Verification/Plasma/Domain/Primitives/LinearConstraints.h"

#include <set>
#include <stdexcept>
#include <type_traits>

namespace lotus {
namespace plasma {
using VariableRenaming = std::map<const llvm::Value *, const llvm::Value *>;

inline void forgetScalar(IntervalState &s, const llvm::Value *v) {
  s.set(v, Interval::top());
}
inline void forgetScalar(CongruenceState &s, const llvm::Value *v) {
  s.set(v, Congruence::top());
}
inline void forgetScalar(GaugeState &s, const llvm::Value *v) {
  s.set(v, GaugeValue::top());
}
inline void forgetScalar(WrappedIntervalState &s, const llvm::Value *v) {
  s.set(v, WrappedInterval::top());
  s.forgetOriginRelations(v);
}
inline void forgetScalar(SplitWrappedIntervalState &s, const llvm::Value *v) {
  s.set(v, SplitWrappedInterval::top());
}
inline void forgetScalar(KnownBitsState &s, const llvm::Value *v) {
  s.set(v, KnownBitsValue::top());
}
inline OctagonState copyOctagonMetadata(OctagonState result,
                                        const OctagonState &source,
                                        bool copyOverflow = true) {
  for (const auto &entry : source.memory())
    result.setMemory(entry.first, entry.second);
  result.regionMemory() = source.regionMemory();
  result.pointerRegionMemory() = source.pointerRegionMemory();
  result.pointers() = source.pointers();
  result.zeroInitRegions() = source.zeroInitRegions();
  if (copyOverflow) {
    for (const auto &entry : source.overflowIntervals()) {
      if (!result.varToIndex().count(entry.first))
        result.setOverflowInterval(entry.first, entry.second);
    }
  }
  return result;
}
inline void renameScalars(OctagonState &state,
                          const VariableRenaming &renaming) {
  if (state.isBottom() || state.hasNegativeSelfLoop())
    return;
  auto variables = state.varToIndex();
  auto matrix = state.closedMatrix();
  auto overflow = state.overflowIntervals();
  for (const auto &entry : renaming) {
    if (!renaming.count(entry.second)) {
      auto target = variables.find(entry.second);
      if (target != variables.end()) {
        matrix.relaxVarInPlace(target->second);
        variables.erase(target);
      }
      overflow.erase(entry.second);
    }
    variables.erase(entry.first);
    overflow.erase(entry.first);
  }
  for (const auto &entry : renaming) {
    auto source = state.varToIndex().find(entry.first);
    if (source != state.varToIndex().end()) {
      variables[entry.second] = source->second;
      overflow.erase(entry.second);
    } else if (auto ov = state.getOverflowInterval(entry.first)) {
      overflow[entry.second] = *ov;
    }
  }
  auto result = OctagonState(std::move(variables), state.regionToIndex(),
                             state.ptrOffsetToIndex(), state.allocSizeToIndex(),
                             std::move(matrix));
  result.compactUnconstrainedVars();
  result = copyOctagonMetadata(std::move(result), state, false);
  for (const auto &entry : overflow) {
    if (!result.varToIndex().count(entry.first))
      result.setOverflowInterval(entry.first, entry.second);
  }
  state = std::move(result);
}
inline void forgetScalar(OctagonState &state, const llvm::Value *v) {
  if (state.isBottom())
    return;
  if (state.getOverflowInterval(v).has_value())
    state.setOverflowInterval(v, Interval::top());
  auto variables = state.varToIndex();
  auto found = variables.find(v);
  if (found == variables.end())
    return;
  auto matrix = state.closedMatrix();
  matrix.relaxVarInPlace(found->second);
  variables.erase(found);
  auto result = OctagonState(std::move(variables), state.regionToIndex(),
                             state.ptrOffsetToIndex(), state.allocSizeToIndex(),
                             std::move(matrix));
  result.compactUnconstrainedVars();
  state = copyOctagonMetadata(std::move(result), state);
}
inline void forgetScalar(ZoneState &state, const llvm::Value *v) {
  state.forgetScalar(v);
}
inline void renameScalars(ZoneState &state, const VariableRenaming &renaming) {
  state.renameScalars(renaming);
}
inline void forgetScalar(PackedZoneState &state, const llvm::Value *v) {
  PackedZoneDomain::forgetScalar(state, v);
}
inline void renameScalars(PackedZoneState &state,
                          const VariableRenaming &renaming) {
  PackedZoneDomain::renameScalars(state, renaming);
}
inline void forgetScalar(PackedOctagonState &state, const llvm::Value *v) {
  PackedOctagonDomain::forgetScalar(state, v);
}
inline void renameScalars(PackedOctagonState &state,
                          const VariableRenaming &renaming) {
  PackedOctagonDomain::renameScalars(state, renaming);
}
inline Interval scalarValue(const IntervalState &s, const llvm::Value *v) {
  return IntervalDomain::queryInterval(s, v);
}
inline Congruence scalarValue(const CongruenceState &s, const llvm::Value *v) {
  return CongruenceDomain::queryCongruence(s, v);
}
inline GaugeValue scalarValue(const GaugeState &s, const llvm::Value *v) {
  return s.get(v);
}
inline WrappedInterval scalarValue(const WrappedIntervalState &s,
                                   const llvm::Value *v) {
  return WrappedIntervalDomain::queryWrapped(s, v);
}
inline SplitWrappedInterval scalarValue(const SplitWrappedIntervalState &s,
                                        const llvm::Value *v) {
  return SplitWrappedIntervalDomain::querySplitWrapped(s, v);
}
inline KnownBitsValue scalarValue(const KnownBitsState &s,
                                  const llvm::Value *v) {
  return KnownBitsDomain::queryKnownBits(s, v);
}
template <typename State>
void renameScalars(State &state, const VariableRenaming &renaming) {
  State before = state;
  for (const auto &entry : renaming)
    forgetScalar(state, entry.first);
  for (const auto &entry : renaming)
    state.set(entry.second, scalarValue(before, entry.first));
}
inline void renameScalars(WrappedIntervalState &state,
                          const VariableRenaming &renaming) {
  auto before = state;
  for (const auto &entry : renaming) {
    forgetScalar(state, entry.first);
    forgetScalar(state, entry.second);
  }
  for (const auto &entry : renaming)
    state.set(entry.second, scalarValue(before, entry.first));
  for (const auto &entry : before.origins()) {
    auto key = renaming.find(entry.first),
         base = renaming.find(entry.second.base);
    if (key == renaming.end()) {
      bool overwritten = false;
      for (const auto &r : renaming)
        overwritten |= r.second == entry.first;
      if (overwritten)
        continue;
    }
    auto origin = entry.second;
    if (base != renaming.end())
      origin.base = base->second;
    else {
      bool overwritten = false;
      for (const auto &r : renaming)
        overwritten |= r.second == origin.base;
      if (overwritten)
        continue;
    }
    if (origin.other) {
      auto other = renaming.find(origin.other);
      if (other != renaming.end())
        origin.other = other->second;
      else {
        bool overwritten = false;
        for (const auto &r : renaming)
          overwritten |= r.second == origin.other;
        if (overwritten)
          continue;
      }
    }
    // The graph relation survives renaming, but the original LLVM definition
    // still refers to its old operands and cannot justify static expansion.
    origin.fromInstruction = false;
    state.setOrigin(key == renaming.end() ? entry.first : key->second, origin);
  }
}

// Common numerical operations, separate from the path interpreter interface.
// Scalar names are integer LLVM values. Forget/project/rename retain memory.
// Assignment uses machine arithmetic; constraints describe signed scalar
// values.
template <typename Domain> class NumericDomain {
  const Domain &domain_;

  static void requireInteger(const llvm::Value *value,
                             bool destination = false) {
    if (!value || !value->getType()->isIntegerTy() ||
        (destination && llvm::isa<llvm::Constant>(value)))
      throw std::invalid_argument("Expected an integer variable");
  }
  static void validateExpression(const LinearExpression &expression) {
    for (const auto &term : expression.terms)
      if (term.second != 0)
        requireInteger(term.first);
  }

public:
  using State = typename Domain::State;
  explicit NumericDomain(const Domain &domain) : domain_(domain) {}
  Interval query(const State &state, const llvm::Value *v) const {
    return Domain::queryInterval(state, v);
  }
  Interval querySigned(const State &state, const llvm::Value *v) const {
    return query(state, v);
  }
  Interval queryUnsigned(const State &state, const llvm::Value *v) const {
    if (!v || !v->getType()->isIntegerTy())
      return Interval::top();
    return machine_integer::toUnsignedInterval(
        query(state, v), v->getType()->getIntegerBitWidth());
  }
  /// Project an affine expression through the domain's interval view.
  /// Machine-width wrapping is handled by the same evaluator used by
  /// assignment and backward assignment; relational cancellation is preserved
  /// for OctagonDomain and GaugeDomain when representable.
  Interval query(const State &state, const LinearExpression &expression) const {
    if (domain_.isBottom(state))
      return Interval::bottom();
    const auto baseBounds = evaluateLinearBounds(
        expression,
        [&](const llvm::Value *v) { return query(state, v); }, true);
    auto bounds = baseBounds;
    unsigned width = 64;
    for (const auto &term : expression.terms)
      if (term.first && term.first->getType()->isIntegerTy())
        width = std::max(width,
                         term.first->getType()->getIntegerBitWidth());
    if constexpr (std::is_same<Domain, OctagonDomain>::value ||
                  std::is_same<Domain, PackedOctagonDomain>::value ||
                  std::is_same<Domain, ZoneDomain>::value ||
                  std::is_same<Domain, PackedZoneDomain>::value) {
      std::vector<std::pair<const llvm::Value *, int>> unitTerms;
      bool allUnit = true;
      for (const auto &term : expression.terms) {
        if (term.second == 0)
          continue;
        if (term.second == 1)
          unitTerms.emplace_back(term.first, 1);
        else if (term.second == -1)
          unitTerms.emplace_back(term.first, -1);
        else {
          allUnit = false;
          break;
        }
      }
      if (allUnit && unitTerms.size() == 2 && expression.constant.fitsInt64()) {
        if constexpr (std::is_same<Domain, ZoneDomain>::value ||
                      std::is_same<Domain, PackedZoneDomain>::value) {
          if (unitTerms[0].second != unitTerms[1].second &&
              unitTerms[0].first != unitTerms[1].first) {
            const llvm::Value *pos =
                unitTerms[0].second > 0 ? unitTerms[0].first : unitTerms[1].first;
            const llvm::Value *neg =
                unitTerms[0].second > 0 ? unitTerms[1].first : unitTerms[0].first;
            if (auto hiEdge = Domain::queryDiffBound(state, pos, neg)) {
              Integer hi = Integer(*hiEdge) + expression.constant;
              if (!bounds.upper || hi < *bounds.upper)
                bounds.upper = hi;
            }
            if (auto loEdge = Domain::queryDiffBound(state, neg, pos)) {
              Integer lo = -Integer(*loEdge) + expression.constant;
              if (!bounds.lower || lo > *bounds.lower)
                bounds.lower = lo;
            }
            if (bounds.lower && bounds.upper && *bounds.lower > *bounds.upper)
              bounds.bottom = true;
          }
        } else {
          auto applyOctMatrix = [&](const OctagonMatrix &m, std::size_t idx0,
                                    std::size_t idx1) {
            const int s0 = unitTerms[0].second;
            const int s1 = unitTerms[1].second;
            const std::size_t dstPos = 2 * idx0 + (s0 > 0 ? 0 : 1);
            const std::size_t srcPos = 2 * idx1 + (s1 > 0 ? 1 : 0);
            const std::size_t dstNeg = 2 * idx0 + (s0 > 0 ? 1 : 0);
            const std::size_t srcNeg = 2 * idx1 + (s1 > 0 ? 0 : 1);
            if (auto hiEdge = m.get(srcPos, dstPos)) {
              Integer hi = Integer(*hiEdge) + expression.constant;
              if (!bounds.upper || hi < *bounds.upper)
                bounds.upper = hi;
            }
            if (auto loEdge = m.get(srcNeg, dstNeg)) {
              Integer lo = -Integer(*loEdge) + expression.constant;
              if (!bounds.lower || lo > *bounds.lower)
                bounds.lower = lo;
            }
            if (bounds.lower && bounds.upper && *bounds.lower > *bounds.upper)
              bounds.bottom = true;
          };
          if constexpr (std::is_same<Domain, OctagonDomain>::value) {
            auto it0 = state.varToIndex().find(unitTerms[0].first);
            auto it1 = state.varToIndex().find(unitTerms[1].first);
            if (it0 != state.varToIndex().end() &&
                it1 != state.varToIndex().end() && it0->second != it1->second) {
              applyOctMatrix(state.closedMatrix(), it0->second, it1->second);
            }
          } else {
            auto id0 = state.packs().findPackId(unitTerms[0].first);
            auto id1 = state.packs().findPackId(unitTerms[1].first);
            if (id0 && id1 && *id0 == *id1) {
              if (auto pack = state.packs().getPack(*id0)) {
                auto i0 = pack->findIndex(unitTerms[0].first);
                auto i1 = pack->findIndex(unitTerms[1].first);
                if (i0 && i1 && *i0 != *i1)
                  applyOctMatrix(pack->closedMatrix(), *i0, *i1);
              }
            }
          }
        }
      }
    }
    Interval result = bounds.wrapped(width);
    if constexpr (std::is_same<Domain, GaugeDomain>::value) {
      if (expression.constant.fitsInt64()) {
        bool ok = true;
        GaugeValue acc = GaugeValue::point(expression.constant.int64());
        for (const auto &term : expression.terms) {
          if (term.second == 0)
            continue;
          if (!term.second.fitsInt64()) {
            ok = false;
            break;
          }
          GaugeValue operand = llvm::isa<llvm::Constant>(term.first)
                                   ? GaugeValue::fromInterval(query(state, term.first))
                                   : state.get(term.first);
          acc = acc.add(operand.scale(term.second.int64()));
        }
        if (ok) {
          Interval gIv = acc.toInterval(state.counterBounds());
          if (!gIv.isBottom() && gIv.lo && gIv.hi &&
              IntervalDomain::intervalLeq(gIv, machine_integer::range(width))) {
            result = result.intersect(gIv);
          }
        }
      }
    }
    return result;
  }
  bool isBottom(const State &state) const { return domain_.isBottom(state); }
  bool leq(const State &lhs, const State &rhs) const {
    return domain_.leq(lhs, rhs);
  }
  bool equal(const State &lhs, const State &rhs) const {
    return domain_.equal(lhs, rhs);
  }
  State join(const State &lhs, const State &rhs) const {
    return domain_.join(lhs, rhs);
  }
  State widen(const State &lhs, const State &rhs) const {
    return domain_.widen(lhs, rhs);
  }
  State widenWithThresholds(const State &lhs, const State &rhs,
                            const std::vector<int64_t> &thresholds) const {
    return domain_.widenWithThresholds(lhs, rhs, thresholds);
  }
  State narrow(const State &lhs, const State &rhs) const {
    return domain_.narrow(lhs, rhs);
  }
  State narrowWithThresholds(const State &lhs, const State &rhs,
                             const std::vector<int64_t> &thresholds) const {
    return domain_.narrowWithThresholds(lhs, rhs, thresholds);
  }
  /// Classical terminating descending narrowing (tightens only unbounded/top
  /// endpoints on IntervalDomain; delegates to domain_.narrow() on domains
  /// whose narrow() is already terminating such as CongruenceDomain,
  /// SplitWrappedIntervalDomain, KnownBitsDomain, WrappedIntervalDomain).
  State narrowDescending(const State &lhs, const State &rhs) const {
    if constexpr (std::is_same<Domain, IntervalDomain>::value) {
      if (lhs.isBottom() || rhs.isBottom())
        return domain_.bottom();
      State r(false);
      for (const auto &kv : lhs.intervals()) {
        auto on = rhs.get(kv.first);
        Interval iv = on ? kv.second.narrowDescending(*on) : kv.second;
        if (iv.isBottom())
          return domain_.bottom();
        r.set(kv.first, iv);
      }
      for (const auto &kv : rhs.intervals()) {
        if (!lhs.get(kv.first).has_value())
          r.set(kv.first, kv.second);
      }
      for (const auto &kv : lhs.memory()) {
        auto on = rhs.getMemory(kv.first);
        Interval iv = on ? kv.second.narrowDescending(*on) : kv.second;
        if (iv.isBottom())
          return domain_.bottom();
        r.setMemory(kv.first, iv);
      }
      for (const auto &kv : rhs.memory()) {
        if (!lhs.getMemory(kv.first).has_value())
          r.setMemory(kv.first, kv.second);
      }
      bool hitBottom = false;
      r.regionMemory() = lhs.regionMemory();
      r.regionMemory().narrowWithFn(
          rhs.regionMemory(), [&](const Interval &a, const Interval &b) {
            Interval n = a.narrowDescending(b);
            if (n.isBottom())
              hitBottom = true;
            return n;
          });
      if (hitBottom)
        return domain_.bottom();
      r.pointerRegionMemory() = lhs.pointerRegionMemory();
      r.pointerRegionMemory().narrowWithFn(
          rhs.pointerRegionMemory(),
          [&](const PointerAbstractValue &a, const PointerAbstractValue &b) {
            PointerAbstractValue n = a.narrow(b);
            if (n.isBottom())
              hitBottom = true;
            return n;
          });
      if (hitBottom)
        return domain_.bottom();
      for (const auto &kv : lhs.pointers()) {
        auto on = rhs.getPointer(kv.first);
        PointerAbstractValue pv = on ? kv.second.narrow(*on) : kv.second;
        if (pv.isBottom())
          return domain_.bottom();
        r.setPointer(kv.first, pv);
      }
      for (const auto &kv : rhs.pointers()) {
        if (!lhs.getPointer(kv.first).has_value())
          r.setPointer(kv.first, kv.second);
      }
      r.zeroInitRegions() = lhs.zeroInitRegions();
      r.zeroInitRegions().insert(rhs.zeroInitRegions().begin(),
                                 rhs.zeroInitRegions().end());
      return r;
    } else {
      return domain_.narrow(lhs, rhs);
    }
  }
  State meet(const State &lhs, const State &rhs) const {
    return domain_.meet(lhs, rhs);
  }
  bool supportsMeet() const { return domain_.supportsMeet(); }
  bool supportsNarrowing() const { return domain_.supportsNarrowing(); }
  State assume(State state, const llvm::Value *condition,
               bool truthy = true) const {
    return domain_.assumeCondition(state, condition, truthy);
  }
  State post(const Transition &transition, const State &state) const {
    return domain_.post(transition, state);
  }
  State backwardApply(const llvm::BinaryOperator &bo, State pre,
                      const State &post) const {
    return BackwardTransfer<Domain>(domain_).backwardApply(bo, std::move(pre),
                                                           post);
  }
  State backwardCast(const llvm::CastInst &ci, State pre,
                     const State &post) const {
    return BackwardTransfer<Domain>(domain_).backwardCast(ci, std::move(pre),
                                                          post);
  }
  State backwardSelect(const llvm::SelectInst &si, State pre,
                       const State &post) const {
    return BackwardTransfer<Domain>(domain_).backwardSelect(si, std::move(pre),
                                                            post);
  }
  State backwardAssume(const llvm::Value *cond, bool truthy, State pre,
                       const State &post) const {
    return BackwardTransfer<Domain>(domain_).backwardAssume(
        cond, truthy, std::move(pre), post);
  }
  State backwardPost(const Transition &t, State preInvariant,
                     const State &postState) const {
    return BackwardTransfer<Domain>(domain_).backwardPost(
        t, std::move(preInvariant), postState);
  }
  State refine(State state, const llvm::Value *v, const Interval &value) const {
    requireInteger(v);
    Domain::refineInterval(state, v, value);
    return state;
  }
  State forget(State state, const llvm::Value *v) const {
    forgetScalar(state, v);
    return state;
  }
  State forget(State state,
               const std::vector<const llvm::Value *> &vars) const {
    if constexpr (domain_transform::HasForgetVars<Domain>::value) {
      bool allIntOrNull = true;
      for (const llvm::Value *v : vars) {
        if (v && !v->getType()->isIntegerTy()) {
          allIntOrNull = false;
          break;
        }
      }
      if (allIntOrNull)
        return domain_.forget(std::move(state), vars);
    }
    for (const llvm::Value *v : vars)
      forgetScalar(state, v);
    return state;
  }
  State project(State state, const std::set<const llvm::Value *> &keep) const {
    std::vector<const llvm::Value *> drop;
    for (auto *v : Domain::trackedVariables(state)) {
      if (!keep.count(v))
        drop.push_back(v);
    }
    return forget(std::move(state), drop);
  }
  State expand(State state, const llvm::Value *var,
               const llvm::Value *newVar) const {
    requireInteger(var, false);
    requireInteger(newVar, true);
    if (domain_.isBottom(state) || var == newVar)
      return state;
    if (llvm::isa<llvm::Constant>(var)) {
      const Interval iv = query(state, var);
      state = forget(std::move(state), newVar);
      if (!iv.isTop())
        Domain::refineInterval(state, newVar, iv);
      return state;
    }
    if constexpr (domain_transform::HasExpand<Domain>::value) {
      return domain_.expand(std::move(state), var, newVar);
    } else {
      state = forget(std::move(state), newVar);
      if constexpr (std::is_same<Domain, GaugeDomain>::value) {
        const GaugeValue gv = state.get(var);
        if (!gv.isTop())
          state.set(newVar, gv);
      } else {
        const Interval iv = query(state, var);
        if (!iv.isTop())
          Domain::refineInterval(state, newVar, iv);
      }
      return state;
    }
  }
  State minimize(State state) const {
    if constexpr (domain_transform::HasMinimize<Domain>::value)
      return domain_.minimize(std::move(state));
    else
      return state;
  }
  State rename(State state, const VariableRenaming &renaming) const {
    std::set<const llvm::Value *> targets;
    for (const auto &entry : renaming) {
      if (!entry.first || !entry.second ||
          llvm::isa<llvm::Constant>(entry.second) ||
          !entry.first->getType()->isIntegerTy() ||
          entry.first->getType() != entry.second->getType() ||
          !targets.insert(entry.second).second)
        throw std::invalid_argument(
            "Numerical renaming must be injective and preserve integer types");
    }
    renameScalars(state, renaming);
    return state;
  }
  State add(State state,
            const std::vector<LinearConstraint> &constraints) const {
    for (const auto &constraint : constraints)
      validateExpression(constraint.expression);
    if constexpr (std::is_same<Domain, OctagonDomain>::value ||
                  std::is_same<Domain, ZoneDomain>::value) {
      Domain::addConstraints(state, constraints, domain_.getMaxRelationalVars());
      return state;
    }
    if constexpr (std::is_same<Domain, PackedOctagonDomain>::value ||
                  std::is_same<Domain, PackedZoneDomain>::value) {
      Domain::addConstraints(state, constraints, domain_.getMaxPackSize());
      return state;
    }
    if constexpr (std::is_same<Domain, CongruenceDomain>::value ||
                  std::is_same<Domain, GaugeDomain>::value) {
      Domain::addConstraints(state, constraints);
      return state;
    }
    if (!solveLinearConstraints(
            constraints, [&](const llvm::Value *v) { return query(state, v); },
            [&](const llvm::Value *v, const Interval &iv) {
              Domain::refineInterval(state, v, iv);
              return !domain_.isBottom(state);
            },
            8, std::is_same<Domain, IntervalDomain>::value))
      return domain_.bottom();
    return state;
  }
  bool entails(const State &state, const LinearConstraint &constraint) const {
    LinearConstraint negation = constraint;
    if (constraint.relation == LinearRelation::Equal) {
      LinearExpression inverse;
      inverse.add(constraint.expression, -1);
      return entails(state,
                     {constraint.expression, LinearRelation::LessEqual}) &&
             entails(state, {inverse, LinearRelation::LessEqual});
    } else if (constraint.relation == LinearRelation::NotEqual)
      negation.relation = LinearRelation::Equal;
    else {
      negation.expression = {};
      negation.expression.add(constraint.expression, -1);
      negation.expression.constant = negation.expression.constant + 1;
    }
    return domain_.isBottom(add(state, {negation}));
  }
  State assign(State state, const llvm::Value *v,
               const LinearExpression &inputExpression) const {
    requireInteger(v, true);
    validateExpression(inputExpression);
    if (domain_.isBottom(state))
      return state;
    const unsigned width = v->getType()->getIntegerBitWidth();
    const auto expression = normalizeMachineExpression(inputExpression, width);
    if constexpr (std::is_same<Domain, OctagonDomain>::value) {
      Domain::assignLinear(state, v, expression);
      return state;
    }
    if constexpr (std::is_same<Domain, ZoneDomain>::value) {
      Domain::assignLinear(state, v, expression, domain_.getMaxRelationalVars());
      return state;
    }
    if constexpr (std::is_same<Domain, PackedOctagonDomain>::value ||
                  std::is_same<Domain, PackedZoneDomain>::value) {
      Domain::assignLinear(state, v, expression, domain_.getMaxPackSize());
      return state;
    }
    const auto bounds = evaluateLinearBounds(
        expression,
        [&](const llvm::Value *source) { return query(state, source); }, true);
    if (bounds.bottom)
      return domain_.bottom();
    if (width > 64)
      return forget(std::move(state), v);
    if constexpr (std::is_same<Domain, CongruenceDomain>::value) {
      Congruence result = Congruence::constant(1).scale(expression.constant);
      for (const auto &term : expression.terms)
        if (term.second != 0)
          result = result.add(
              Domain::queryCongruence(state, term.first).scale(term.second));
      state.set(v, result.wrapToBitWidth(
                       width, bounds.fits(machine_integer::range(width))));
      return state;
    } else if constexpr (std::is_same<Domain, GaugeDomain>::value) {
      auto machineCoefficient = [width](const Integer &coefficient) {
        auto bits = coefficient.bits(width);
        return width == 1 ? static_cast<int64_t>(bits.getZExtValue())
                          : bits.getSExtValue();
      };
      LinearExpression normalized;
      normalized.constant = machineCoefficient(expression.constant);
      GaugeValue result = GaugeValue::point(normalized.constant.int64());
      for (const auto &term : expression.terms) {
        const int64_t coefficient = machineCoefficient(term.second);
        if (coefficient == 0)
          continue;
        normalized.terms[term.first] = coefficient;
        GaugeValue operand =
            llvm::isa<llvm::Constant>(term.first)
                ? GaugeValue::fromInterval(query(state, term.first))
                : state.get(term.first);
        result = result.add(operand.scale(coefficient));
      }
      const auto normalizedBounds = evaluateLinearBounds(
          normalized,
          [&](const llvm::Value *source) { return query(state, source); },
          true);
      // Counter cancellation can establish non-wrapping even when interval
      // evaluation of the separate operands cannot.
      const Interval gaugeBounds = result.toInterval(state.counterBounds());
      const bool safe = normalizedBounds.fits(machine_integer::range(width)) ||
                        (gaugeBounds.lo && gaugeBounds.hi &&
                         IntervalDomain::intervalLeq(
                             gaugeBounds, machine_integer::range(width)));
      state.set(v, safe ? result
                        : GaugeValue::fromInterval(bounds.wrapped(width)));
      return state;
    } else if constexpr (std::is_same<Domain, WrappedIntervalDomain>::value) {
      WrappedInterval result = WrappedInterval::point(
          expression.constant.bits(width).getZExtValue(), width);
      const llvm::Value *origin = nullptr;
      bool affineOrigin = true;
      int originSign = 1;
      for (const auto &term : expression.terms) {
        if (term.second == 0)
          continue;
        auto operand = Domain::queryWrapped(state, term.first);
        const unsigned sourceWidth =
            term.first->getType()->getIntegerBitWidth();
        if (sourceWidth > 64) {
          result = WrappedInterval::top(width);
          affineOrigin = false;
          break;
        }
        if (sourceWidth < width)
          operand =
              sourceWidth == 1 ? operand.zextTo(width) : operand.sextTo(width);
        else if (sourceWidth > width)
          operand = operand.truncTo(width);
        result = result.add(operand.mul(WrappedInterval::point(
            term.second.bits(width).getZExtValue(), width)));
        if (origin || abs(term.second) != 1 || sourceWidth != width)
          affineOrigin = false;
        originSign = term.second < 0 ? -1 : 1;
        origin = term.first;
      }
      forgetScalar(state, v);
      state.set(v, result);
      if (affineOrigin && origin && origin != v &&
          !llvm::isa<llvm::Constant>(origin)) {
        auto offsetBits = expression.constant.bits(width);
        const int64_t offset =
            width == 1 ? static_cast<int64_t>(offsetBits.getZExtValue())
                       : offsetBits.getSExtValue();
        state.setOrigin(v, {origin, offset, originSign});
      }
      return state;
    } else {
      forgetScalar(state, v);
      Domain::refineInterval(state, v, bounds.wrapped(width));
      return state;
    }
  }

  State backwardAssign(State invariant, const State &post, const llvm::Value *v,
                       const LinearExpression &inputExpression) const {
    requireInteger(v, true);
    validateExpression(inputExpression);
    if (domain_.isBottom(invariant) || domain_.isBottom(post))
      return domain_.bottom();
    const unsigned width = v->getType()->getIntegerBitWidth();
    auto desired = query(post, v);
    // Output bounds must be read before forgetting the assigned variable;
    // the same LLVM name can denote its old value in a self assignment.
    if (desired.isBottom())
      return domain_.bottom();
    auto intersectUnchanged = [&](State before, const State &after) {
      if (domain_.supportsMeet())
        return domain_.meet(before, forget(after, v));
      for (auto *unchanged : Domain::trackedVariables(after))
        if (unchanged != v)
          Domain::refineInterval(before, unchanged, query(after, unchanged));
      if constexpr (std::is_same<Domain, WrappedIntervalDomain>::value) {
        for (const auto &entry : after.origins()) {
          if (entry.first == v || entry.second.base == v ||
              entry.second.other == v)
            continue;
          const auto old = before.getOrigin(entry.first);
          if (!old)
            before.setOrigin(entry.first, entry.second);
          else if (old->sameRelation(entry.second)) {
            auto combined = *old;
            combined.fromInstruction =
                combined.fromInstruction || entry.second.fromInstruction;
            before.setOrigin(entry.first, combined);
          }
          Domain::refineInterval(before, entry.first,
                                 query(before, entry.first));
        }
      }
      return before;
    };
    invariant = intersectUnchanged(std::move(invariant), post);
    if (domain_.isBottom(invariant))
      return domain_.bottom();
    if (width > 64)
      return invariant;
    desired = desired.intersect(machine_integer::range(width));
    if (desired.isBottom())
      return domain_.bottom();
    const auto expression = normalizeMachineExpression(inputExpression, width);
    const auto bounds = evaluateLinearBounds(
        expression,
        [&](const llvm::Value *source) { return query(invariant, source); },
        true);
    if (bounds.bottom || bounds.wrapped(width).intersect(desired).isBottom())
      return domain_.bottom();
    const Interval image = bounds.wrapped(width);
    if (image.isPoint()) {
      State compatiblePost = post;
      Domain::refineInterval(compatiblePost, v, image);
      if (domain_.isBottom(compatiblePost))
        return domain_.bottom();
      return intersectUnchanged(std::move(invariant), compatiblePost);
    }
    const bool noWrap = bounds.fits(machine_integer::range(width));

    if constexpr (std::is_same<Domain, CongruenceDomain>::value) {
      Congruence target = Domain::queryCongruence(post, v);
      if (!noWrap) {
        const auto period =
            Congruence::constant(1).scale(Integer::powerOfTwo(width));
        target = target.join(target.add(period));
      }
      for (unsigned cycle = 0; cycle < 8; ++cycle) {
        bool changed = false;
        for (const auto &pivot : expression.terms) {
          if (pivot.second == 0)
            continue;
          Congruence residual =
              Congruence::constant(1).scale(expression.constant);
          for (const auto &term : expression.terms)
            if (term.first != pivot.first && term.second != 0)
              residual =
                  residual.add(Domain::queryCongruence(invariant, term.first)
                                   .scale(term.second));
          const auto before = Domain::queryCongruence(invariant, pivot.first);
          auto refined =
              before.meet(target.sub(residual).preimageMultiply(pivot.second));
          const unsigned sourceWidth =
              pivot.first->getType()->getIntegerBitWidth();
          if (sourceWidth <= 64) {
            const auto native =
                refined.refineInterval(machine_integer::range(sourceWidth));
            if (native.isBottom())
              return domain_.bottom();
            if (native.isPoint())
              refined = Congruence::constant(*native.lo);
          }
          if (refined.isBottom())
            return domain_.bottom();
          if (refined != before && !llvm::isa<llvm::Constant>(pivot.first)) {
            invariant.set(pivot.first, refined);
            changed = true;
          }
        }
        if (!changed)
          break;
      }
      return invariant;
    }

    // Substitute known operands before inverting a modular affine operation.
    LinearExpression folded;
    folded.constant = expression.constant;
    for (const auto &term : expression.terms) {
      const auto value = query(invariant, term.first);
      if (value.isPoint())
        folded.constant = folded.constant + term.second * Integer(*value.lo);
      else
        folded.terms.emplace(term.first, term.second);
    }
    if (folded.terms.size() == 1) {
      const auto &term = *folded.terms.begin();
      const auto *source = term.first;
      const unsigned sourceWidth = source->getType()->getIntegerBitWidth();
      if (desired.isPoint()) {
        // This also supports truncating assignments and non-unit coefficients:
        // coefficient*source+offset == output (mod 2^width).
        auto target = Congruence::constant(*desired.lo);
        const auto period =
            Congruence::constant(1).scale(Integer::powerOfTwo(width));
        target = target.join(target.add(period));
        auto solution =
            target.sub(Congruence::constant(1).scale(folded.constant))
                .preimageMultiply(term.second);
        auto prior = query(invariant, source);
        if (sourceWidth <= 64)
          prior = prior.intersect(machine_integer::range(sourceWidth));
        const auto refined = solution.refineInterval(prior);
        if (refined.isBottom())
          return domain_.bottom();
        Domain::refineInterval(invariant, source, refined);
      } else if (abs(term.second) == 1 && sourceWidth <= width) {
        WrappedInterval output =
            WrappedInterval::makeRange(*desired.lo, *desired.hi, width);
        if constexpr (std::is_same<Domain, WrappedIntervalDomain>::value)
          output = Domain::queryWrapped(post, v);
        const auto offset = WrappedInterval::point(
            folded.constant.bits(width).getZExtValue(), width);
        auto solution =
            term.second > 0 ? output.sub(offset) : output.negate().add(offset);
        if constexpr (std::is_same<Domain, WrappedIntervalDomain>::value) {
          if (sourceWidth < width)
            solution = solution.truncTo(sourceWidth);
          auto refined = Domain::queryWrapped(invariant, source).meet(solution);
          if (refined.isBottom())
            return domain_.bottom();
          invariant.set(source, refined);
        } else {
          Domain::refineInterval(invariant, source,
                                 solution.toSignedInterval().intersect(
                                     machine_integer::range(sourceWidth)));
        }
      }
    }
    if (domain_.isBottom(invariant))
      return domain_.bottom();
    const auto refinedBounds = evaluateLinearBounds(
        expression,
        [&](const llvm::Value *source) { return query(invariant, source); },
        true);
    const auto adjustment = uniformWrapAdjustment(refinedBounds, width);
    if (!adjustment)
      return invariant;
    auto effectiveExpression = expression;
    effectiveExpression.constant = effectiveExpression.constant + *adjustment;
    if constexpr (std::is_same<Domain, OctagonDomain>::value ||
                  std::is_same<Domain, ZoneDomain>::value ||
                  std::is_same<Domain, PackedOctagonDomain>::value ||
                  std::is_same<Domain, PackedZoneDomain>::value) {
      if (effectiveExpression.terms.size() == 1 &&
          effectiveExpression.constant.fitsInt64()) {
        const auto &term = *effectiveExpression.terms.begin();
        if (abs(term.second) == 1 && !llvm::isa<llvm::Constant>(term.first)) {
          State preimage = post;
          if constexpr (std::is_same<Domain, PackedOctagonDomain>::value ||
                        std::is_same<Domain, PackedZoneDomain>::value) {
            Domain::preimageAffine(preimage, v, term.first,
                                   term.second < 0 ? -1 : 1,
                                   effectiveExpression.constant.int64(),
                                   domain_.getMaxPackSize());
          } else {
            Domain::preimageAffine(preimage, v, term.first,
                                   term.second < 0 ? -1 : 1,
                                   effectiveExpression.constant.int64());
          }
          return domain_.meet(invariant, preimage);
        }
      }
    }
    std::vector<LinearConstraint> constraints;
    if (desired.hi) {
      auto e = effectiveExpression;
      e.constant = e.constant - Integer(*desired.hi);
      constraints.push_back({e, LinearRelation::LessEqual});
    }
    if (desired.lo) {
      LinearExpression e;
      e.add(effectiveExpression, -1);
      e.constant = e.constant + Integer(*desired.lo);
      constraints.push_back({e, LinearRelation::LessEqual});
    }
    return add(std::move(invariant), constraints);
  }
  std::vector<LinearConstraint> toConstraints(const State &state) const {
    std::vector<LinearConstraint> result;
    if (domain_.isBottom(state)) {
      LinearExpression e;
      e.constant = 1;
      return {{e, LinearRelation::LessEqual}};
    }
    if constexpr (std::is_same<Domain, OctagonDomain>::value) {
      const auto &matrix = state.closedMatrix();
      for (const auto &a : state.varToIndex())
        for (const auto &b : state.varToIndex()) {
          if (a.first == b.first)
            continue;
          for (unsigned sa = 0; sa < 2; ++sa)
            for (unsigned sb = 0; sb < 2; ++sb) {
              auto bound = matrix.get(2 * a.second + sa, 2 * b.second + sb);
              if (!bound)
                continue;
              LinearExpression e;
              e.constant = -Integer(*bound);
              e.terms[a.first] = sa == 0 ? -1 : 1;
              e.terms[b.first] = sb == 0 ? 1 : -1;
              result.push_back({e, LinearRelation::LessEqual});
            }
        }
    } else if constexpr (std::is_same<Domain, ZoneDomain>::value) {
      const auto &matrix = state.closedMatrix();
      std::vector<const llvm::Value *> idxToVar(matrix.numVars(), nullptr);
      for (const auto &kv : state.varToIndex()) {
        if (kv.second < idxToVar.size())
          idxToVar[kv.second] = kv.first;
      }
      matrix.forEachExplicitEdge(
          [&](std::size_t row, std::size_t col, int64_t bound) {
            if (row == col || row >= idxToVar.size() || col >= idxToVar.size())
              return;
            const llvm::Value *vRow = idxToVar[row];
            const llvm::Value *vCol = idxToVar[col];
            if (!vRow || !vCol)
              return;
            LinearExpression e;
            e.constant = -Integer(bound);
            e.terms[vCol] = 1;
            e.terms[vRow] = -1;
            result.push_back({e, LinearRelation::LessEqual});
          });
    } else if constexpr (std::is_same<Domain, PackedZoneDomain>::value) {
      state.packs().forEachPack(
          [&](PackedZoneState::PackId,
              const PackedZoneState::PackMap::PackEntry &entry) {
            if (!entry.domain)
              return;
            const ZonePack &pack = *entry.domain;
            const ZoneMatrix &matrix = pack.closedMatrix();
            matrix.forEachExplicitEdge(
                [&](std::size_t row, std::size_t col, int64_t bound) {
                  if (row == col || row >= pack.indexToVar.size() ||
                      col >= pack.indexToVar.size())
                    return;
                  const llvm::Value *vRow = pack.indexToVar[row];
                  const llvm::Value *vCol = pack.indexToVar[col];
                  if (!vRow || !vCol)
                    return;
                  LinearExpression e;
                  e.constant = -Integer(bound);
                  e.terms[vCol] = 1;
                  e.terms[vRow] = -1;
                  result.push_back({e, LinearRelation::LessEqual});
                });
          });
    } else if constexpr (std::is_same<Domain, PackedOctagonDomain>::value) {
      state.packs().forEachPack(
          [&](PackedOctagonState::PackId,
              const PackedOctagonState::PackMap::PackEntry &entry) {
            if (!entry.domain)
              return;
            const OctagonPack &pack = *entry.domain;
            const OctagonMatrix &matrix = pack.closedMatrix();
            matrix.forEachExplicitEntry(
                [&](std::size_t row, std::size_t col, int64_t bound) {
                  if (row >= (col ^ 1))
                    return;
                  const std::size_t varA = row / 2;
                  const std::size_t varB = col / 2;
                  if (varA == varB || varA >= pack.indexToVar.size() ||
                      varB >= pack.indexToVar.size())
                    return;
                  const llvm::Value *vA = pack.indexToVar[varA];
                  const llvm::Value *vB = pack.indexToVar[varB];
                  if (!vA || !vB)
                    return;
                  const unsigned sa = static_cast<unsigned>(row & 1);
                  const unsigned sb = static_cast<unsigned>(col & 1);
                  LinearExpression e;
                  e.constant = -Integer(bound);
                  e.terms[vA] = sa == 0 ? -1 : 1;
                  e.terms[vB] = sb == 0 ? 1 : -1;
                  result.push_back({e, LinearRelation::LessEqual});
                });
          });
    }
    for (auto *v : Domain::trackedVariables(state)) {
      auto iv = query(state, v);
      if (iv.hi) {
        LinearExpression e;
        e.terms[v] = 1;
        e.constant = -Integer(*iv.hi);
        result.push_back({e, LinearRelation::LessEqual});
      }
      if (iv.lo) {
        LinearExpression e;
        e.terms[v] = -1;
        e.constant = Integer(*iv.lo);
        result.push_back({e, LinearRelation::LessEqual});
      }
    }
    return result;
  }
  std::vector<LinearConstraint>
  toLinearConstraintSystem(const State &state) const {
    return toConstraints(state);
  }
};
} // namespace plasma
} // namespace lotus
