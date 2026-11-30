#pragma once

#include "Verification/Sifa/Domain/CongruenceDomain.h"
#include "Verification/Sifa/Domain/GaugeDomain.h"
#include "Verification/Sifa/Domain/LinearConstraints.h"
#include "Verification/Sifa/Domain/OctagonDomain.h"
#include "Verification/Sifa/Domain/WrappedIntervalDomain.h"

#include <set>
#include <stdexcept>
#include <type_traits>

namespace lotus {
namespace sifa {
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
  auto origins = s.origins();
  for (const auto &entry : origins)
    if (entry.first == v || entry.second.base == v)
      s.clearOrigin(entry.first);
}
inline OctagonState copyOctagonMetadata(OctagonState result,
                                        const OctagonState &source) {
  for (const auto &entry : source.memory())
    result.setMemory(entry.first, entry.second);
  result.regionMemory() = source.regionMemory();
  result.pointerRegionMemory() = source.pointerRegionMemory();
  result.pointers() = source.pointers();
  result.zeroInitRegions() = source.zeroInitRegions();
  return result;
}
inline void renameScalars(OctagonState &state,
                          const VariableRenaming &renaming) {
  if (state.isBottom() || state.hasNegativeSelfLoop())
    return;
  auto variables = state.varToIndex();
  auto matrix = state.closedMatrix();
  for (const auto &entry : renaming) {
    if (!renaming.count(entry.second)) {
      auto target = variables.find(entry.second);
      if (target != variables.end()) {
        matrix.relaxVarInPlace(target->second);
        variables.erase(target);
      }
    }
    variables.erase(entry.first);
  }
  for (const auto &entry : renaming) {
    auto source = state.varToIndex().find(entry.first);
    if (source != state.varToIndex().end())
      variables[entry.second] = source->second;
  }
  auto result = OctagonState(std::move(variables), state.regionToIndex(),
                             state.ptrOffsetToIndex(), state.allocSizeToIndex(),
                             std::move(matrix));
  result.compactUnconstrainedVars();
  state = copyOctagonMetadata(std::move(result), state);
}
inline void forgetScalar(OctagonState &state, const llvm::Value *v) {
  if (state.isBottom())
    return;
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
  State refine(State state, const llvm::Value *v, const Interval &value) const {
    requireInteger(v);
    Domain::refineInterval(state, v, value);
    return state;
  }
  State forget(State state, const llvm::Value *v) const {
    forgetScalar(state, v);
    return state;
  }
  State project(State state, const std::set<const llvm::Value *> &keep) const {
    for (auto *v : Domain::trackedVariables(state))
      if (!keep.count(v))
        forgetScalar(state, v);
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
                  std::is_same<Domain, CongruenceDomain>::value) {
      Domain::addConstraints(state, constraints);
      return state;
    }
    if (!solveLinearConstraints(
            constraints, [&](const llvm::Value *v) { return query(state, v); },
            [&](const llvm::Value *v, const Interval &iv) {
              Domain::refineInterval(state, v, iv);
              return !domain_.isBottom(state);
            }))
      return domain_.bottom();
    return state;
  }
  bool entails(const State &state, const LinearConstraint &constraint) const {
    LinearConstraint negation = constraint;
    if (constraint.relation == LinearRelation::Equal)
      negation.relation = LinearRelation::NotEqual;
    else if (constraint.relation == LinearRelation::NotEqual)
      negation.relation = LinearRelation::Equal;
    else {
      negation.expression = {};
      negation.expression.add(constraint.expression, -1);
      negation.expression.constant = negation.expression.constant + 1;
    }
    return domain_.isBottom(add(state, {negation}));
  }
  State assign(State state, const llvm::Value *v,
               const LinearExpression &expression) const {
    requireInteger(v, true);
    validateExpression(expression);
    Integer lower = expression.constant, upper = expression.constant;
    bool finite = true;
    for (const auto &term : expression.terms) {
      if (term.second == 0)
        continue;
      auto value = query(state, term.first);
      if (value.isBottom())
        return domain_.bottom();
      if (!value.lo || !value.hi) {
        finite = false;
        break;
      }
      lower = lower +
              term.second * Integer(term.second >= 0 ? *value.lo : *value.hi);
      upper = upper +
              term.second * Integer(term.second >= 0 ? *value.hi : *value.lo);
    }
    forgetScalar(state, v);
    unsigned width = v->getType()->getIntegerBitWidth();
    if (width > 64 || !finite ||
        upper - lower + 1 >= Integer::powerOfTwo(width))
      return state;
    auto result = llvm::ConstantRange::getNonEmpty(lower.bits(width),
                                                   upper.bits(width) + 1);
    Domain::refineInterval(state, v, machine_integer::fromRange(result));
    return state;
  }
  State backwardAssign(State invariant, const State &post, const llvm::Value *v,
                       const LinearExpression &expression) const {
    requireInteger(v, true);
    validateExpression(expression);
    // Safe for self assignments: the output bound is read before constraints
    // are applied to the invariant representing the old values.
    auto desired = query(post, v);
    if (domain_.isBottom(post) || desired.isBottom())
      return domain_.bottom();
    if (domain_.supportsMeet())
      invariant = domain_.meet(invariant, forget(post, v));
    // Linear inversion is valid only when the expression cannot wrap.
    Integer lo = expression.constant, hi = expression.constant;
    for (const auto &term : expression.terms) {
      if (term.second == 0)
        continue;
      auto value = query(invariant, term.first);
      if (!value.lo || !value.hi)
        return invariant;
      lo = lo + term.second * Integer(term.second >= 0 ? *value.lo : *value.hi);
      hi = hi + term.second * Integer(term.second >= 0 ? *value.hi : *value.lo);
    }
    auto limits = machine_integer::range(v->getType()->getIntegerBitWidth());
    if (!limits.lo || !limits.hi || lo < Integer(*limits.lo) ||
        hi > Integer(*limits.hi))
      return invariant;
    std::vector<LinearConstraint> constraints;
    if (desired.hi) {
      auto e = expression;
      e.constant = e.constant - Integer(*desired.hi);
      constraints.push_back({e, LinearRelation::LessEqual});
    }
    if (desired.lo) {
      LinearExpression e;
      e.add(expression, -1);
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
};
} // namespace sifa
} // namespace lotus
