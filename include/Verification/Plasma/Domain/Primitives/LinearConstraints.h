#pragma once

#include "llvm/IR/Constants.h"

#include "Verification/Plasma/Domain/Primitives/Integer.h"
#include "Verification/Plasma/Domain/Primitives/MachineInteger.h"

#include <deque>
#include <limits>
#include <map>
#include <set>
#include <vector>

namespace lotus {
namespace plasma {

// A common vocabulary for numerical assumptions and exported invariants.
// All arithmetic on coefficients is exact; only representable scalar bounds
// are written back to the native interval representation.
template <typename Variable> struct LinearExpressionT {
  Integer constant = 0;
  std::map<Variable, Integer> terms;
  void add(const LinearExpressionT &other, const Integer &scale = 1) {
    const Integer factor = scale;
    if (this == &other) {
      const LinearExpressionT copy = other;
      add(copy, factor);
      return;
    }
    constant = constant + factor * other.constant;
    for (const auto &entry : other.terms) {
      auto &coefficient = terms[entry.first];
      coefficient = coefficient + factor * entry.second;
      if (coefficient == 0)
        terms.erase(entry.first);
    }
  }
};
using LinearExpression = LinearExpressionT<const llvm::Value *>;
enum class LinearRelation { LessEqual, Equal, NotEqual };
struct LinearConstraint {
  LinearExpression expression; // expression relation 0
  LinearRelation relation = LinearRelation::LessEqual;
};
// Affine arithmetic modulo the destination width permits reducing coefficients
// before range evaluation. Preserve -1 for i1 so Boolean negation plus one
// can still be recognized as a non-wrapping affine map.
inline LinearExpression
normalizeMachineExpression(const LinearExpression &input, unsigned width) {
  if (!width || width > 64)
    return input;
  auto normalize = [width](const Integer &value, bool coefficient) {
    if (width == 1 && coefficient && value == -1)
      return Integer(-1);
    auto bits = value.bits(width);
    return Integer(width == 1 ? static_cast<int64_t>(bits.getZExtValue())
                              : bits.getSExtValue());
  };
  LinearExpression result;
  result.constant = normalize(input.constant, false);
  for (const auto &term : input.terms) {
    auto coefficient = normalize(term.second, true);
    if (coefficient != 0)
      result.terms.emplace(term.first, coefficient);
  }
  return result;
}

// Exact finite endpoints for evaluating affine expressions before a machine
// cast. Keeping these as Integers avoids losing precision when an intermediate
// exceeds int64_t but wraps back into a small, representable result.
struct LinearExpressionBounds {
  std::optional<Integer> lower;
  std::optional<Integer> upper;
  bool bottom = false;
  bool fits(const Interval &range) const {
    return !bottom && lower && upper && range.lo && range.hi &&
           *lower >= Integer(*range.lo) && *upper <= Integer(*range.hi);
  }
  Interval wrapped(unsigned width) const {
    if (bottom)
      return Interval::bottom();
    if (!width || width > 64)
      return Interval::top();
    if (!lower || !upper || *upper - *lower + 1 >= Integer::powerOfTwo(width))
      return machine_integer::range(width);
    return machine_integer::fromRange(llvm::ConstantRange::getNonEmpty(
        lower->bits(width), upper->bits(width) + 1));
  }
};

template <typename Query>
LinearExpressionBounds evaluateLinearBounds(const LinearExpression &expression,
                                            Query query,
                                            bool useTypeBounds = false) {
  LinearExpressionBounds bounds{expression.constant, expression.constant,
                                false};
  for (const auto &term : expression.terms) {
    if (term.second == 0)
      continue;
    Interval value = query(term.first);
    if (useTypeBounds && term.first->getType()->isIntegerTy()) {
      const unsigned width = term.first->getType()->getIntegerBitWidth();
      if (width <= 64)
        value = value.intersect(machine_integer::range(width));
    }
    if (value.isBottom()) {
      bounds.bottom = true;
      return bounds;
    }
    auto low = term.second > 0 ? value.lo : value.hi;
    auto high = term.second > 0 ? value.hi : value.lo;
    if (bounds.lower && low)
      *bounds.lower = *bounds.lower + term.second * Integer(*low);
    else
      bounds.lower.reset();
    if (bounds.upper && high)
      *bounds.upper = *bounds.upper + term.second * Integer(*high);
    else
      bounds.upper.reset();
  }
  return bounds;
}

inline Integer floorDivide(const Integer &a, const Integer &b) {
  Integer q = a / b, r = a % b;
  return r != 0 && ((r < 0) != (b < 0)) ? q - 1 : q;
}
inline Integer ceilDivide(const Integer &a, const Integer &b) {
  return -floorDivide(-a, b);
}

// If every possible mathematical result wraps by the same multiple of 2^w,
// the wrapped assignment is still affine. Return the additive correction.
inline std::optional<Integer>
uniformWrapAdjustment(const LinearExpressionBounds &bounds, unsigned width) {
  if (bounds.bottom || !bounds.lower || !bounds.upper || !width || width > 64)
    return std::nullopt;
  const Integer minimum =
      width == 1 ? Integer(0) : -Integer::powerOfTwo(width - 1);
  const Integer period = Integer::powerOfTwo(width);
  const Integer lowerBucket = floorDivide(*bounds.lower - minimum, period);
  const Integer upperBucket = floorDivide(*bounds.upper - minimum, period);
  if (lowerBucket != upperBucket)
    return std::nullopt;
  return -lowerBucket * period;
}

template <typename Variable, typename Query, typename Refine>
bool solveLinearInequality(const LinearExpressionT<Variable> &expression,
                           Query query, Refine refine) {
  const bool hasVariable =
      std::any_of(expression.terms.begin(), expression.terms.end(),
                  [](const auto &term) { return term.second != 0; });
  if (!hasVariable)
    return expression.constant <= 0;
  for (const auto &pivot : expression.terms) {
    if (pivot.second == 0)
      continue;
    Integer residual = expression.constant;
    bool finite = true;
    for (const auto &term : expression.terms) {
      if (term.first == pivot.first || term.second == 0)
        continue;
      Interval value = query(term.first);
      if (value.isBottom())
        return false;
      auto bound = term.second > 0 ? value.lo : value.hi;
      if (!bound) {
        finite = false;
        break;
      }
      residual = residual + term.second * Integer(*bound);
    }
    if (!finite)
      continue;
    Integer bound = pivot.second > 0 ? floorDivide(-residual, pivot.second)
                                     : ceilDivide(-residual, pivot.second);
    Interval limit = Interval::top();
    if (bound.fitsInt64()) {
      if (pivot.second > 0)
        limit.hi = bound.int64();
      else
        limit.lo = bound.int64();
    } else {
      // An unrepresentable finite bound may still establish inconsistency.
      Interval value = query(pivot.first);
      if ((pivot.second > 0 && value.lo && bound < Integer(*value.lo)) ||
          (pivot.second < 0 && value.hi && bound > Integer(*value.hi)))
        return false;
      continue;
    }
    if (!refine(pivot.first, limit))
      return false;
  }
  return true;
}

// Dependency-driven propagation. The budget is measured in constraint visits;
// cycles * number-of-constraints preserves a predictable finite resource bound.
// A local refiner changes only the named variable. Relational refiners default
// to scanning watched values so closure/counter-induced changes are not missed.
template <typename Query, typename Refine>
bool solveLinearConstraints(const std::vector<LinearConstraint> &constraints,
                            Query query, Refine refine, unsigned cycles = 8,
                            bool localRefinement = false) {
  if (constraints.empty() || cycles == 0)
    return true;
  std::map<const llvm::Value *, std::vector<std::size_t>> dependencies;
  for (std::size_t i = 0; i < constraints.size(); ++i)
    for (const auto &term : constraints[i].expression.terms)
      if (term.second != 0)
        dependencies[term.first].push_back(i);
  std::map<const llvm::Value *, Interval> observed;
  for (const auto &entry : dependencies) {
    auto value = query(entry.first);
    if (value.isBottom())
      return false;
    observed.emplace(entry.first, value);
  }
  std::deque<std::size_t> pending;
  std::vector<bool> queued(constraints.size(), true);
  for (std::size_t i = 0; i < constraints.size(); ++i)
    pending.push_back(i);
  const std::size_t budget =
      constraints.size() > std::numeric_limits<std::size_t>::max() / cycles
          ? std::numeric_limits<std::size_t>::max()
          : constraints.size() * cycles;
  auto schedule = [&](const llvm::Value *variable) {
    for (auto index : dependencies.at(variable)) {
      if (!queued[index]) {
        queued[index] = true;
        pending.push_back(index);
      }
    }
  };
  for (std::size_t steps = 0; steps < budget && !pending.empty(); ++steps) {
    const std::size_t index = pending.front();
    pending.pop_front();
    queued[index] = false;
    const auto &constraint = constraints[index];
    std::set<const llvm::Value *> touched;
    auto update = [&](const llvm::Value *variable, const Interval &bound) {
      const Interval before = query(variable), after = before.intersect(bound);
      if (after.isBottom())
        return false;
      if (!(before == after)) {
        if (!refine(variable, after))
          return false;
        touched.insert(variable);
      }
      return true;
    };
    if (constraint.relation == LinearRelation::NotEqual) {
      const LinearExpressionBounds bounds =
          evaluateLinearBounds(constraint.expression, query);
      if (bounds.bottom)
        return false;
      if (bounds.lower && bounds.upper && *bounds.lower == 0 &&
          *bounds.upper == 0)
        return false;
      if (bounds.upper && *bounds.upper == 0) {
        // e <= 0 and e != 0  ==>  e <= -1  (e + 1 <= 0)
        LinearExpression lowered = constraint.expression;
        lowered.constant = lowered.constant + 1;
        if (!solveLinearInequality(lowered, query, update))
          return false;
      } else if (bounds.lower && *bounds.lower == 0) {
        // e >= 0 and e != 0  ==>  e >= 1  (-e + 1 <= 0)
        LinearExpression lowered;
        lowered.add(constraint.expression, -1);
        lowered.constant = lowered.constant + 1;
        if (!solveLinearInequality(lowered, query, update))
          return false;
      }
    } else {
      if (!solveLinearInequality(constraint.expression, query, update))
        return false;
      if (constraint.relation == LinearRelation::Equal) {
        LinearExpression inverse;
        inverse.add(constraint.expression, -1);
        if (!solveLinearInequality(inverse, query, update))
          return false;
      }
    }
    if (localRefinement) {
      for (auto *variable : touched) {
        auto after = query(variable);
        if (after.isBottom())
          return false;
        if (!(observed.at(variable) == after)) {
          observed.at(variable) = after;
          schedule(variable);
        }
      }
    } else {
      for (auto &entry : observed) {
        auto after = query(entry.first);
        if (after.isBottom())
          return false;
        if (!(entry.second == after)) {
          entry.second = after;
          schedule(entry.first);
        }
      }
    }
  }
  return true;
}

struct AllowAllLinearDefinitions {
  bool operator()(const llvm::Value *) const { return true; }
};

template <typename Query, typename Allow = AllowAllLinearDefinitions>
LinearExpression extractLinearExpression(const llvm::Value *value, Query query,
                                         unsigned depth = 0, Allow allow = {}) {
  LinearExpression result;
  if (const auto *c = llvm::dyn_cast<llvm::ConstantInt>(value)) {
    if (c->getBitWidth() <= 64) {
      result.constant =
          c->getBitWidth() == 1 ? (c->isZero() ? 0 : 1) : c->getSExtValue();
      return result;
    }
  }
  auto leaf = [&]() {
    LinearExpression e;
    e.terms[value] = 1;
    return e;
  };
  if (depth >= 16 || !allow(value) || !value->getType()->isIntegerTy() ||
      value->getType()->getIntegerBitWidth() <= 1 ||
      value->getType()->getIntegerBitWidth() > 64)
    return leaf();
  if (const auto *cast = llvm::dyn_cast<llvm::CastInst>(value)) {
    auto *operand = cast->getOperand(0);
    if (operand->getType()->isIntegerTy()) {
      auto iv = query(operand);
      if ((cast->getOpcode() == llvm::Instruction::SExt &&
           !operand->getType()->isIntegerTy(1)) ||
          (cast->getOpcode() == llvm::Instruction::ZExt && iv.lo &&
           *iv.lo >= 0))
        return extractLinearExpression(operand, query, depth + 1, allow);
    }
  }
  const auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(value);
  if (!binary)
    return leaf();
  const unsigned bw = value->getType()->getIntegerBitWidth();
  unsigned op = binary->getOpcode();
  if (op == llvm::Instruction::Shl) {
    auto a = query(binary->getOperand(0)), b = query(binary->getOperand(1));
    if (a.isBottom() || !b.isPoint() || !b.lo || *b.lo < 0 ||
        static_cast<uint64_t>(*b.lo) >= bw)
      return leaf();
    const unsigned shift = static_cast<unsigned>(*b.lo);
    const Integer factor = Integer::powerOfTwo(shift);
    const auto limits = machine_integer::range(bw);
    bool noWrap = binary->hasNoSignedWrap();
    if (!noWrap && a.lo && a.hi && limits.lo && limits.hi) {
      const Integer loProd = Integer(*a.lo) * factor;
      const Integer hiProd = Integer(*a.hi) * factor;
      noWrap = loProd >= Integer(*limits.lo) && hiProd <= Integer(*limits.hi);
    }
    if (!noWrap)
      return leaf();
    result.add(extractLinearExpression(binary->getOperand(0), query, depth + 1,
                                       allow),
               factor);
    return result;
  }
  if (op != llvm::Instruction::Add && op != llvm::Instruction::Sub &&
      op != llvm::Instruction::Mul)
    return leaf();
  auto a = query(binary->getOperand(0)), b = query(binary->getOperand(1));
  Interval mathematical = op == llvm::Instruction::Add   ? a.add(b)
                          : op == llvm::Instruction::Sub ? a.subtract(b)
                                                         : a.multiply(b);
  auto limits = machine_integer::range(bw);
  bool noWrap =
      binary->hasNoSignedWrap() ||
      (mathematical.lo && mathematical.hi && *mathematical.lo >= *limits.lo &&
       *mathematical.hi <= *limits.hi);
  if (!noWrap)
    return leaf();
  if (op == llvm::Instruction::Mul) {
    if (a.isPoint()) {
      result.add(extractLinearExpression(binary->getOperand(1), query,
                                         depth + 1, allow),
                 *a.lo);
      return result;
    }
    if (b.isPoint()) {
      result.add(extractLinearExpression(binary->getOperand(0), query,
                                         depth + 1, allow),
                 *b.lo);
      return result;
    }
    return leaf();
  }
  result =
      extractLinearExpression(binary->getOperand(0), query, depth + 1, allow);
  result.add(
      extractLinearExpression(binary->getOperand(1), query, depth + 1, allow),
      op == llvm::Instruction::Add ? 1 : -1);
  return result;
}

template <typename Query, typename Allow = AllowAllLinearDefinitions>
std::optional<LinearConstraint> comparisonConstraint(const llvm::ICmpInst &cmp,
                                                     bool truthy, Query query,
                                                     Allow allow = {}) {
  auto *a = cmp.getOperand(0), *b = cmp.getOperand(1);
  if (!a->getType()->isIntegerTy() || a->getType()->getIntegerBitWidth() > 64)
    return std::nullopt;
  auto pred = truthy ? cmp.getPredicate() : cmp.getInversePredicate();
  if (llvm::CmpInst::isSigned(pred) && a->getType()->isIntegerTy(1))
    return std::nullopt;
  if (llvm::CmpInst::isUnsigned(pred)) {
    auto ia = query(a), ib = query(b);
    if (ia.isBottom() || ib.isBottom())
      return std::nullopt;
    const bool bothNonNeg = ia.lo && ib.lo && *ia.lo >= 0 && *ib.lo >= 0;
    const bool bothNeg = !a->getType()->isIntegerTy(1) && ia.hi && ib.hi &&
                         *ia.hi < 0 && *ib.hi < 0;
    if (!bothNonNeg && !bothNeg)
      return std::nullopt;
  }
  LinearConstraint c;
  c.expression = extractLinearExpression(a, query, 0, allow);
  c.expression.add(extractLinearExpression(b, query, 0, allow), -1);
  if (pred == llvm::CmpInst::ICMP_EQ)
    c.relation = LinearRelation::Equal;
  else if (pred == llvm::CmpInst::ICMP_NE)
    c.relation = LinearRelation::NotEqual;
  else {
    if (pred == llvm::CmpInst::ICMP_SGT || pred == llvm::CmpInst::ICMP_SGE ||
        pred == llvm::CmpInst::ICMP_UGT || pred == llvm::CmpInst::ICMP_UGE) {
      LinearExpression inverse;
      inverse.add(c.expression, -1);
      c.expression = inverse;
    }
    if (pred == llvm::CmpInst::ICMP_SGT || pred == llvm::CmpInst::ICMP_SLT ||
        pred == llvm::CmpInst::ICMP_UGT || pred == llvm::CmpInst::ICMP_ULT)
      c.expression.constant = c.expression.constant + 1;
  }
  return c;
}

template <typename Query, typename Refine,
          typename Allow = AllowAllLinearDefinitions>
bool propagateComparison(const llvm::ICmpInst &cmp, bool truthy, Query query,
                         Refine refine, Allow allow = {}) {
  auto c = comparisonConstraint(cmp, truthy, query, allow);
  return !c || solveLinearConstraints({*c}, query, refine);
}
} // namespace plasma
} // namespace lotus
