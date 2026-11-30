#pragma once

#include "llvm/IR/Constants.h"

#include "Verification/Sifa/Domain/Integer.h"
#include "Verification/Sifa/Domain/MachineInteger.h"

#include <map>
#include <vector>

namespace lotus {
namespace sifa {

// A common vocabulary for numerical assumptions and exported invariants.
// All arithmetic on coefficients is exact; only representable scalar bounds
// are written back to the native interval representation.
template <typename Variable> struct LinearExpressionT {
  Integer constant = 0;
  std::map<Variable, Integer> terms;
  void add(const LinearExpressionT &other, const Integer &scale = 1) {
    if (this == &other) {
      const LinearExpressionT copy = other;
      add(copy, scale);
      return;
    }
    constant = constant + scale * other.constant;
    for (const auto &entry : other.terms) {
      auto &coefficient = terms[entry.first];
      coefficient = coefficient + scale * entry.second;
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
inline Integer floorDivide(const Integer &a, const Integer &b) {
  Integer q = a / b, r = a % b;
  return r != 0 && ((r < 0) != (b < 0)) ? q - 1 : q;
}
inline Integer ceilDivide(const Integer &a, const Integer &b) {
  return -floorDivide(-a, b);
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

template <typename Query, typename Refine>
bool solveLinearConstraints(const std::vector<LinearConstraint> &constraints,
                            Query query, Refine refine, unsigned cycles = 8) {
  for (unsigned cycle = 0; cycle < cycles; ++cycle) {
    bool changed = false;
    auto update = [&](const llvm::Value *v, const Interval &bound) {
      Interval before = query(v), after = before.intersect(bound);
      if (after.isBottom())
        return false;
      if (!(before == after)) {
        changed = true;
        return refine(v, after);
      }
      return true;
    };
    for (const auto &constraint : constraints) {
      if (constraint.relation == LinearRelation::NotEqual) {
        Integer value = constraint.expression.constant;
        bool singleton = true;
        for (const auto &term : constraint.expression.terms) {
          if (term.second == 0)
            continue;
          Interval iv = query(term.first);
          if (!iv.isPoint()) {
            singleton = false;
            break;
          }
          value = value + term.second * Integer(*iv.lo);
        }
        if (singleton && value == 0)
          return false;
        continue;
      }
      if (!solveLinearInequality(constraint.expression, query, update))
        return false;
      if (constraint.relation == LinearRelation::Equal) {
        LinearExpression inverse;
        inverse.add(constraint.expression, -1);
        if (!solveLinearInequality(inverse, query, update))
          return false;
      }
    }
    if (!changed)
      break;
  }
  return true;
}

template <typename Query>
LinearExpression extractLinearExpression(const llvm::Value *value, Query query,
                                         unsigned depth = 0) {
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
  if (depth >= 16 || !value->getType()->isIntegerTy() ||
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
        return extractLinearExpression(operand, query, depth + 1);
    }
  }
  const auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(value);
  if (!binary)
    return leaf();
  unsigned op = binary->getOpcode();
  if (op != llvm::Instruction::Add && op != llvm::Instruction::Sub &&
      op != llvm::Instruction::Mul)
    return leaf();
  auto a = query(binary->getOperand(0)), b = query(binary->getOperand(1));
  Interval mathematical = op == llvm::Instruction::Add   ? a.add(b)
                          : op == llvm::Instruction::Sub ? a.subtract(b)
                                                         : a.multiply(b);
  auto limits = machine_integer::range(value->getType()->getIntegerBitWidth());
  bool noWrap =
      binary->hasNoSignedWrap() ||
      (mathematical.lo && mathematical.hi && *mathematical.lo >= *limits.lo &&
       *mathematical.hi <= *limits.hi);
  if (!noWrap)
    return leaf();
  if (op == llvm::Instruction::Mul) {
    if (a.isPoint()) {
      result.add(
          extractLinearExpression(binary->getOperand(1), query, depth + 1),
          *a.lo);
      return result;
    }
    if (b.isPoint()) {
      result.add(
          extractLinearExpression(binary->getOperand(0), query, depth + 1),
          *b.lo);
      return result;
    }
    return leaf();
  }
  result = extractLinearExpression(binary->getOperand(0), query, depth + 1);
  result.add(extractLinearExpression(binary->getOperand(1), query, depth + 1),
             op == llvm::Instruction::Add ? 1 : -1);
  return result;
}

template <typename Query>
std::optional<LinearConstraint> comparisonConstraint(const llvm::ICmpInst &cmp,
                                                     bool truthy, Query query) {
  auto *a = cmp.getOperand(0), *b = cmp.getOperand(1);
  if (!a->getType()->isIntegerTy() || a->getType()->getIntegerBitWidth() > 64)
    return std::nullopt;
  auto pred = truthy ? cmp.getPredicate() : cmp.getInversePredicate();
  if (llvm::CmpInst::isSigned(pred) && a->getType()->isIntegerTy(1))
    return std::nullopt;
  if (llvm::CmpInst::isUnsigned(pred)) {
    auto ia = query(a), ib = query(b);
    if (!ia.lo || !ib.lo || *ia.lo < 0 || *ib.lo < 0)
      return std::nullopt;
  }
  LinearConstraint c;
  c.expression = extractLinearExpression(a, query);
  c.expression.add(extractLinearExpression(b, query), -1);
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

template <typename Query, typename Refine>
bool propagateComparison(const llvm::ICmpInst &cmp, bool truthy, Query query,
                         Refine refine) {
  auto c = comparisonConstraint(cmp, truthy, query);
  return !c || solveLinearConstraints({*c}, query, refine);
}
} // namespace sifa
} // namespace lotus
