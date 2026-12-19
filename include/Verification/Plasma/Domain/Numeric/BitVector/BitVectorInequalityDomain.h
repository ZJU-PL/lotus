//===-- Verification/Plasma/Domain/Numeric/BitVector/BitVectorInequalityDomain.h ----===//
//
// BVI = V[E, S, C_s, C_I]: equality/interval view-product domain (TR-1789
// Defn. 7) implementing Algorithm 2 (projected modular interval reduction) and
// Section 7's signedness view-selection heuristic.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/IR/ConstantRange.h"
#include "llvm/IR/Instructions.h"
#include "llvm/Support/raw_ostream.h"

#include "Verification/Plasma/Domain/Core/AbstractDomain.h"
#include "Verification/Plasma/Domain/Core/DomainTransform.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorDetail.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorEqualityDomain.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorIntervalDomain.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/ViewProductDomain.h"
#include "Verification/Plasma/Domain/Primitives/Integer.h"
#include "Verification/Plasma/Domain/Primitives/IntervalValue.h"
#include "Verification/Plasma/Domain/Primitives/LinearConstraints.h"
#include "Verification/Plasma/Domain/Primitives/MachineInteger.h"
#include "Verification/Plasma/Support/Transition.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace lotus {
namespace plasma {

/// TR-1789 Algorithm 2: Weak semantic reduction `Reduce_{E ★ I}(<E; I>)`.
///
/// 1. Projects `E` onto the view/bounded vocabulary `S` via exact Howell
///    projection (`E' <- E ↓_S`), uncovering indirect affine relations among
///    variables in `S` (e.g., TR-1789 Example 7: `s1 = 2x + 2y, s2 = x + y`
///    projects to `s1 = 2*s2`).
/// 2. Evaluates each solved equation `s = c + sum_{t != s} a_t * t (mod 2^w)`
///    using exact modular `ConstantRange` arithmetic over `Z/(2^w)`, respecting
///    the row's ambient width `w` (never tightening a wider variable from a
///    narrower congruence width).
inline void reduceBitVectorEqualityInterval(
    BitVectorEqualityState &equalities, BitVectorIntervalState &intervals,
    const std::set<const llvm::Value *> &explicitViews = {},
    bool restrictToViews = false) {
  if (equalities.isBottom() || intervals.isBottom()) {
    equalities.setBottom(true);
    intervals.setBottom(true);
    return;
  }

  auto tightenByCongruence = [&](const llvm::Value *v, unsigned rowW,
                                 unsigned modBits, uint64_t rem,
                                 bool &changed) -> bool {
    if (!v || !v->getType()->isIntegerTy() ||
        v->getType()->getIntegerBitWidth() != rowW || !modBits ||
        modBits > rowW)
      return true;
    const uint64_t mask = bitvector_detail::bitMask(rowW);
    const uint64_t modMask = bitvector_detail::bitMask(modBits);
    rem &= modMask;
    const llvm::ConstantRange cur = intervals.getRange(v);
    if (cur.isSingleElement()) {
      const uint64_t val = cur.getSingleElement()->getZExtValue() & mask;
      if ((val & modMask) != rem) {
        equalities.setBottom(true);
        intervals.setBottom(true);
        return false;
      }
      return true;
    }
    if (cur.isWrappedSet() || cur.isFullSet())
      return true;
    const uint64_t lo = cur.getUnsignedMin().getZExtValue();
    const uint64_t hi = cur.getUnsignedMax().getZExtValue();
    const uint64_t addLo = (rem - lo) & modMask;
    const uint64_t subHi = (hi - rem) & modMask;
    if (addLo > hi - lo || subHi > hi - lo) {
      equalities.setBottom(true);
      intervals.setBottom(true);
      return false;
    }
    const uint64_t newLo = lo + addLo;
    const uint64_t newHi = hi - subHi;
    if (newLo > newHi) {
      equalities.setBottom(true);
      intervals.setBottom(true);
      return false;
    }
    if (newLo != lo || newHi != hi) {
      const llvm::ConstantRange tightened =
          llvm::ConstantRange::getNonEmpty(
              llvm::APInt(rowW, newLo),
              newHi == mask ? llvm::APInt::getNullValue(rowW)
                            : llvm::APInt(rowW, newHi + 1));
      intervals.setRange(v, tightened);
      changed = true;
    }
    return true;
  };

  auto applyRows = [&](const BitVectorEqualityState &eqs, bool &changed) -> bool {
    for (std::size_t rowIdx = 0; rowIdx < eqs.equalities().size(); ++rowIdx) {
      const auto &constraint = eqs.equalities()[rowIdx];
      if (constraint.relation != LinearRelation::Equal)
        continue;
      const unsigned rowW = eqs.widthAt(rowIdx);
      if (!rowW || rowW > 64)
        continue;
      const uint64_t mask = bitvector_detail::bitMask(rowW);

      // Single-variable congruence tightening: a*v + c = 0 (mod 2^rowW).
      if (constraint.expression.terms.size() == 1) {
        const auto &term = *constraint.expression.terms.begin();
        const llvm::Value *v = term.first;
        if (v && v->getType()->isIntegerTy() &&
            v->getType()->getIntegerBitWidth() == rowW) {
          const uint64_t coeff = term.second.bits(rowW).getZExtValue() & mask;
          const uint64_t c =
              constraint.expression.constant.bits(rowW).getZExtValue() & mask;
          const llvm::ConstantRange cur = intervals.getRange(v);
          if (cur.isSingleElement()) {
            const uint64_t val = cur.getSingleElement()->getZExtValue() & mask;
            if (((coeff * val + c) & mask) != 0) {
              equalities.setBottom(true);
              intervals.setBottom(true);
              return false;
            }
          } else if (coeff != 0 && (coeff & 1u) == 0) {
            // Zero-divisor congruence: 2^k * odd * v + c = 0 (mod 2^rowW)
            // <=> v == r (mod 2^(rowW - k)) when 2^k | c.
            const unsigned k =
                ModularSmithNormalForm::valuation(coeff, rowW);
            if (k < rowW) {
              const uint64_t divMask = (uint64_t{1} << k) - 1;
              if ((c & divMask) != 0) {
                equalities.setBottom(true);
                intervals.setBottom(true);
                return false;
              }
              const unsigned effW = rowW - k;
              const uint64_t effMask = bitvector_detail::bitMask(effW);
              const uint64_t oddPart = (coeff >> k) & effMask;
              const uint64_t inv =
                  bitvector_detail::modularInverseOdd(oddPart, effW);
              const uint64_t rem =
                  ((uint64_t{0} - ((c >> k) & effMask)) * inv) & effMask;
              if (!tightenByCongruence(v, rowW, effW, rem, changed))
                return false;
            }
          }
        }
      }

      for (const auto &pivot : constraint.expression.terms) {
        const llvm::Value *pivotVar = pivot.first;
        if (!pivotVar || !pivotVar->getType()->isIntegerTy())
          continue;
        if (restrictToViews && !explicitViews.empty() &&
            !explicitViews.count(pivotVar))
          continue;
        // Soundness: a row modulo 2^rowW determines `pivotVar` completely only
        // when `pivotVar`'s own bit-width equals `rowW`.
        if (pivotVar->getType()->getIntegerBitWidth() != rowW)
          continue;
        const uint64_t coefficient =
            pivot.second.bits(rowW).getZExtValue() & mask;
        if ((coefficient & 1u) == 0)
          continue;

        const uint64_t inverse =
            bitvector_detail::modularInverseOdd(coefficient, rowW);
        LinearExpression solved;
        const uint64_t solvedConst =
            ((uint64_t{0} -
              constraint.expression.constant.bits(rowW).getZExtValue()) *
             inverse) &
            mask;
        solved.constant = Integer::unsignedValue(solvedConst);
        unsigned minVal = rowW;
        for (const auto &term : constraint.expression.terms) {
          if (term.first == pivotVar)
            continue;
          const uint64_t coeff = term.second.bits(rowW).getZExtValue() & mask;
          const uint64_t rhsCoeff = ((uint64_t{0} - coeff) * inverse) & mask;
          if (rhsCoeff != 0) {
            solved.terms[term.first] = Integer::unsignedValue(rhsCoeff);
            minVal = std::min(minVal,
                              ModularSmithNormalForm::valuation(rhsCoeff, rowW));
          }
        }

        const llvm::ConstantRange rhsRange =
            bitvector_detail::evaluateModularRange(
                solved, rowW,
                [&](const llvm::Value *v) { return intervals.getRange(v); });
        if (rhsRange.isEmptySet()) {
          equalities.setBottom(true);
          intervals.setBottom(true);
          return false;
        }
        const llvm::ConstantRange before = intervals.getRange(pivotVar);
        const llvm::ConstantRange after = before.intersectWith(rhsRange);
        if (after.isEmptySet()) {
          equalities.setBottom(true);
          intervals.setBottom(true);
          return false;
        }
        if (after != before) {
          intervals.setRange(pivotVar, after);
          changed = true;
        }
        // Order-independent congruence tightening: if every RHS coefficient is
        // divisible by 2^minVal, then `pivotVar == solvedConst (mod 2^minVal)`
        // regardless of Howell column ordering.
        if (minVal > 0 && minVal < rowW) {
          if (!tightenByCongruence(pivotVar, rowW, minVal, solvedConst, changed))
            return false;
        }
      }
    }
    return true;
  };

  for (unsigned iteration = 0; iteration < 8; ++iteration) {
    bool changed = false;

    // Reverse propagation (I -> E): singleton intervals `v in [c, c]` become
    // exact modular equalities `v - c = 0 (mod 2^w)` in E so Howell reduction
    // and nested products (e.g. BVMI's M <-> E) learn all derived constants.
    for (const auto &entry : intervals.ranges()) {
      const llvm::Value *v = entry.first;
      const llvm::ConstantRange &r = entry.second;
      if (!v || !r.isSingleElement())
        continue;
      const unsigned w = r.getBitWidth();
      if (!w || w > 64)
        continue;
      LinearExpression eq = bitvector_detail::valueExpression(v);
      eq.constant =
          eq.constant - Integer::unsignedValue(r.getSingleElement()->getZExtValue());
      if (!BitVectorEqualityDomain::implies(equalities, eq, w)) {
        equalities.addEquality(std::move(eq), w);
        if (equalities.isBottom()) {
          intervals.setBottom(true);
          return;
        }
        changed = true;
      }
    }

    // Step 1 of Algorithm 2: E' <- E ↓_S.
    std::set<const llvm::Value *> projVars = explicitViews;
    if (projVars.empty() || !restrictToViews) {
      for (const auto &entry : intervals.ranges())
        projVars.insert(entry.first);
    }
    if (!projVars.empty()) {
      BitVectorEqualityState projected = equalities;
      projected.projectOnto(projVars);
      if (projected.isBottom()) {
        equalities.setBottom(true);
        intervals.setBottom(true);
        return;
      }
      if (!applyRows(projected, changed))
        return;
      // Extract exact 1-variable congruences `E ↓_{v}` for every bounded
      // variable in small view sets so reduction is invariant to pointer order.
      if (projVars.size() <= 16) {
        for (const llvm::Value *v : projVars) {
          const llvm::ConstantRange cur = intervals.getRange(v);
          if (cur.isFullSet() || cur.isWrappedSet())
            continue;
          BitVectorEqualityState singleVar = projected;
          singleVar.projectOnto({v});
          if (singleVar.isBottom()) {
            equalities.setBottom(true);
            intervals.setBottom(true);
            return;
          }
          if (!applyRows(singleVar, changed))
            return;
        }
      }
    }

    // Also propagate directly along rows of E to tighten newly bounded/derived
    // variables (when not restricted strictly to explicitViews).
    if (!restrictToViews || explicitViews.empty()) {
      if (!applyRows(equalities, changed))
        return;
    }

    if (!changed)
      break;
  }
}

/// BVI = V[E, S, C_s, C_I] (TR-1789 Defn. 7).
class BitVectorInequalityDomain final
    : public ViewProductDomain<BitVectorEqualityDomain,
                               BitVectorIntervalDomain> {
  using Parent =
      ViewProductDomain<BitVectorEqualityDomain, BitVectorIntervalDomain>;

public:
  using State = typename Parent::State;
  using LeftState = typename Parent::LeftState;
  using RightState = typename Parent::RightState;
  using Reducer = typename Parent::Reducer;

  BitVectorInequalityDomain()
      : Parent(BitVectorEqualityDomain(), BitVectorIntervalDomain()) {
    installReducer();
  }

  BitVectorInequalityDomain(const BitVectorInequalityDomain &other)
      : Parent(other) {
    installReducer();
  }
  BitVectorInequalityDomain(BitVectorInequalityDomain &&other) noexcept
      : Parent(std::move(other)) {
    installReducer();
  }
  BitVectorInequalityDomain &operator=(const BitVectorInequalityDomain &other) {
    if (this != &other) {
      Parent::operator=(other);
      installReducer();
    }
    return *this;
  }
  BitVectorInequalityDomain &
  operator=(BitVectorInequalityDomain &&other) noexcept {
    if (this != &other) {
      Parent::operator=(std::move(other));
      installReducer();
    }
    return *this;
  }

  /// Introduce a fresh slack/view variable `s in S` with affine view-constraint
  /// `s = expr (mod 2^width)` enforced in `E|_Cs`.
  const llvm::Value *addAffineView(const std::string &name, llvm::Type *ty,
                                   const LinearExpression &expr) {
    if (!ty || !ty->isIntegerTy())
      return nullptr;
    const unsigned width = ty->getIntegerBitWidth();
    if (!width || width > 64)
      return nullptr;
    const llvm::Value *s = this->viewPool()->createFresh(name, ty);
    addAffineViewForVar(s, expr, width);
    return s;
  }

  /// Register an existing variable `s in S` with view-constraint `s = expr` in
  /// `E|_Cs`.
  void addAffineViewForVar(const llvm::Value *viewVar,
                           const LinearExpression &expr, unsigned width) {
    if (!viewVar || !width || width > 64)
      return;
    BitVectorEqualityState cs;
    LinearExpression eq = bitvector_detail::valueExpression(viewVar);
    eq.add(expr, -1);
    cs.addEquality(std::move(eq), width);
    this->addViewConstraint(cs, viewVar);
  }

  /// TR-1789 Section 7 view-selection heuristic: for a w-bit register `reg`,
  /// add view-variables `s1 = reg` and `s2 = reg + 2^(w-1)` (mod 2^w) so
  /// unsigned interval bounds on `s2` track signed comparisons (in particular,
  /// `reg <=_s 0` iff `0 <=_u s2 <=_u 2^(w-1)`).
  std::pair<const llvm::Value *, const llvm::Value *>
  addSignednessViews(const llvm::Value *reg) {
    if (!reg || !reg->getType()->isIntegerTy())
      return {nullptr, nullptr};
    const unsigned w = reg->getType()->getIntegerBitWidth();
    if (!w || w > 64)
      return {nullptr, nullptr};
    llvm::Type *ty = reg->getType();
    const llvm::Value *s1 =
        this->viewPool()->getOrCreateForOrigin("view_u", reg, ty);
    const llvm::Value *s2 =
        this->viewPool()->getOrCreateForOrigin("view_s", reg, ty);
    LinearExpression e1 = bitvector_detail::valueExpression(reg);
    addAffineViewForVar(s1, e1, w);
    LinearExpression e2 = bitvector_detail::valueExpression(reg);
    e2.constant = e2.constant + Integer::powerOfTwo(w - 1);
    addAffineViewForVar(s2, e2, w);
    return {s1, s2};
  }

  static Reducer reducer() {
    return [](LeftState &equalities, RightState &intervals) {
      reduceBitVectorEqualityInterval(equalities, intervals);
    };
  }

private:
  void installReducer() {
    this->setReducer([this](LeftState &equalities, RightState &intervals) {
      reduceBitVectorEqualityInterval(equalities, intervals, this->viewVars(),
                                      this->restrictRightToViewVars());
    });
  }
};

using BVI = BitVectorInequalityDomain;

} // namespace plasma
} // namespace lotus
