//===-- Verification/Plasma/Domain/Numeric/BitVector/BitVectorEqualityDomain.h ------===//
//
// Modular affine equality domain E from TR-1789, backed by canonical Howell
// Normal Form over Z/(2^w) (Elder et al., SAS 2011 / TOPLAS 2014).
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/IR/ConstantRange.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/Instructions.h"
#include "llvm/Support/raw_ostream.h"

#include "Verification/Plasma/Domain/Core/AbstractDomain.h"
#include "Verification/Plasma/Domain/Core/DomainTransform.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorDetail.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorSmithNormalForm.h"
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
#include <tuple>
#include <utility>
#include <vector>

namespace lotus {
namespace plasma {

/// Affine modular equality state E in canonical Howell Normal Form per width.
/// Each row represents `sum_j a_j * v_j + c = 0 (mod 2^w)` with `a_j, c in
/// [0, 2^w - 1]` and canonical Howell leading entries `2^v`.
class BitVectorEqualityState {
public:
  BitVectorEqualityState() = default;
  explicit BitVectorEqualityState(bool bottom) : bottom_(bottom) {}
  bool isBottom() const { return bottom_; }
  bool operator==(const BitVectorEqualityState &other) const {
    if (bottom_ != other.bottom_ ||
        equalities_.size() != other.equalities_.size())
      return false;
    for (std::size_t i = 0; i < equalities_.size(); ++i) {
      if (widthAt(i) != other.widthAt(i) ||
          !bitvector_detail::sameExpression(equalities_[i].expression,
                                            other.equalities_[i].expression))
        return false;
    }
    return true;
  }
  bool operator!=(const BitVectorEqualityState &other) const {
    return !(*this == other);
  }
  void setBottom(bool bottom) {
    bottom_ = bottom;
    if (bottom_) {
      equalities_.clear();
      widths_.clear();
    }
  }
  const std::vector<LinearConstraint> &equalities() const {
    return equalities_;
  }
  std::vector<LinearConstraint> &equalities() { return equalities_; }
  unsigned widthAt(std::size_t index) const {
    return index < widths_.size() ? widths_[index] : 0;
  }
  const std::vector<unsigned> &widths() const { return widths_; }
  void setWidths(std::vector<unsigned> widths) { widths_ = std::move(widths); }

  static unsigned inferWidth(const LinearExpression &expression,
                             const llvm::DataLayout *dl = nullptr) {
    unsigned width = 0;
    for (const auto &term : expression.terms) {
      if (!term.first)
        continue;
      if (term.first->getType()->isIntegerTy())
        width = std::max(width, term.first->getType()->getIntegerBitWidth());
      else if (term.first->getType()->isPointerTy())
        width = std::max(width, bitvector_detail::pointerBitWidth(term.first, dl));
    }
    return width;
  }

  void addEquality(LinearExpression expression, unsigned bitWidth = 0) {
    if (bottom_)
      return;
    if (!bitWidth)
      bitWidth = inferWidth(expression);
    if (bitWidth >= 1 && bitWidth <= 64) {
      const uint64_t mask = bitvector_detail::bitMask(bitWidth);
      expression.constant =
          Integer::unsignedValue(expression.constant.bits(bitWidth).getZExtValue() &
                                 mask);
      for (auto it = expression.terms.begin(); it != expression.terms.end();) {
        const uint64_t c = it->second.bits(bitWidth).getZExtValue() & mask;
        if (c == 0)
          it = expression.terms.erase(it);
        else {
          it->second = Integer::unsignedValue(c);
          ++it;
        }
      }
    }
    if (expression.terms.empty()) {
      if (expression.constant != 0)
        setBottom(true);
      return;
    }
    LinearConstraint constraint;
    constraint.expression = std::move(expression);
    constraint.relation = LinearRelation::Equal;
    equalities_.push_back(std::move(constraint));
    widths_.push_back(bitWidth);
    reduceEqualities();
  }

  /// Exact existential elimination of `value` via Howell prefix projection.
  void forget(const llvm::Value *value) {
    if (bottom_ || !value || equalities_.empty())
      return;
    projectOut({value});
  }

  /// Exact existential elimination of every variable in `dropVars`.
  void projectOut(const std::set<const llvm::Value *> &dropVars) {
    if (bottom_ || dropVars.empty() || equalities_.empty())
      return;
    std::vector<LinearConstraint> keptRows;
    std::vector<unsigned> keptWidths;
    std::set<unsigned> finiteWidths;
    for (std::size_t i = 0; i < equalities_.size(); ++i) {
      const unsigned w = widthAt(i);
      if (w >= 1 && w <= 64) {
        finiteWidths.insert(w);
      } else {
        bool mentionsDrop = false;
        for (const auto &term : equalities_[i].expression.terms)
          mentionsDrop |= (dropVars.count(term.first) != 0);
        if (!mentionsDrop) {
          keptRows.push_back(equalities_[i]);
          keptWidths.push_back(w);
        }
      }
    }

    if (finiteWidths.size() == 1) {
      const unsigned width = *finiteWidths.begin();
      std::vector<std::size_t> rowIndices;
      std::set<const llvm::Value *> eliminatedSet;
      std::set<const llvm::Value *> keptSet;
      for (std::size_t i = 0; i < equalities_.size(); ++i) {
        if (widthAt(i) != width)
          continue;
        rowIndices.push_back(i);
        for (const auto &term : equalities_[i].expression.terms) {
          if (dropVars.count(term.first))
            eliminatedSet.insert(term.first);
          else
            keptSet.insert(term.first);
        }
      }
      if (!rowIndices.empty()) {
        if (eliminatedSet.empty()) {
          for (std::size_t idx : rowIndices) {
            keptRows.push_back(equalities_[idx]);
            keptWidths.push_back(width);
          }
        } else {
          std::vector<const llvm::Value *> ordered;
          ordered.reserve(eliminatedSet.size() + keptSet.size());
          for (const llvm::Value *v : eliminatedSet)
            ordered.push_back(v);
          for (const llvm::Value *v : keptSet)
            ordered.push_back(v);

          ModularEquationSystem sys;
          sys.width = width;
          sys.coefficients.assign(rowIndices.size(),
                                  std::vector<uint64_t>(ordered.size(), 0));
          sys.constants.assign(rowIndices.size(), 0);
          for (std::size_t r = 0; r < rowIndices.size(); ++r) {
            const auto &expr = equalities_[rowIndices[r]].expression;
            sys.constants[r] = expr.constant.bits(width).getZExtValue();
            for (std::size_t c = 0; c < ordered.size(); ++c) {
              auto it = expr.terms.find(ordered[c]);
              if (it != expr.terms.end())
                sys.coefficients[r][c] = it->second.bits(width).getZExtValue();
            }
          }
          const ModularHowellResult projected =
              ModularHowellForm::projectPrefix(sys, eliminatedSet.size());
          if (!projected.consistent) {
            setBottom(true);
            return;
          }
          std::vector<const llvm::Value *> keptOrdered(keptSet.begin(),
                                                       keptSet.end());
          appendFromHowell(projected, keptOrdered, keptRows, keptWidths);
        }
      }
    } else if (finiteWidths.size() > 1) {
      // Exact cross-width projection: lift all finite rows bijectively to
      // W = max(finiteWidths), project via Howell prefix elimination, then
      // shift each surviving row down to its tightest ambient width in
      // `finiteWidths`.
      const unsigned W = *finiteWidths.rbegin();
      const uint64_t maskW = ModularSmithNormalForm::mask(W);
      std::set<const llvm::Value *> eliminatedSet;
      std::set<const llvm::Value *> keptSet;
      std::vector<std::size_t> rowIndices;
      for (std::size_t i = 0; i < equalities_.size(); ++i) {
        const unsigned w = widthAt(i);
        if (!w || w > 64)
          continue;
        rowIndices.push_back(i);
        for (const auto &term : equalities_[i].expression.terms) {
          if (dropVars.count(term.first))
            eliminatedSet.insert(term.first);
          else
            keptSet.insert(term.first);
        }
      }
      if (!rowIndices.empty()) {
        if (eliminatedSet.empty()) {
          for (std::size_t idx : rowIndices) {
            keptRows.push_back(equalities_[idx]);
            keptWidths.push_back(widthAt(idx));
          }
        } else {
          std::vector<const llvm::Value *> ordered;
          ordered.reserve(eliminatedSet.size() + keptSet.size());
          for (const llvm::Value *v : eliminatedSet)
            ordered.push_back(v);
          for (const llvm::Value *v : keptSet)
            ordered.push_back(v);
          std::map<const llvm::Value *, std::size_t> colIndex;
          for (std::size_t c = 0; c < ordered.size(); ++c)
            colIndex[ordered[c]] = c;

          ModularEquationSystem sys;
          sys.width = W;
          sys.coefficients.assign(rowIndices.size(),
                                  std::vector<uint64_t>(ordered.size(), 0));
          sys.constants.assign(rowIndices.size(), 0);
          for (std::size_t r = 0; r < rowIndices.size(); ++r) {
            const std::size_t idx = rowIndices[r];
            const unsigned rw = widthAt(idx);
            const uint64_t scale = rw < W ? (uint64_t{1} << (W - rw)) : 1u;
            const auto &expr = equalities_[idx].expression;
            sys.constants[r] = (expr.constant.bits(rw).getZExtValue() * scale) &
                               maskW;
            for (const auto &term : expr.terms) {
              sys.coefficients[r][colIndex[term.first]] =
                  (term.second.bits(rw).getZExtValue() * scale) & maskW;
            }
          }
          const ModularHowellResult projected =
              ModularHowellForm::projectPrefix(sys, eliminatedSet.size());
          if (!projected.consistent) {
            setBottom(true);
            return;
          }
          std::vector<const llvm::Value *> keptOrdered(keptSet.begin(),
                                                       keptSet.end());
          appendFromLiftedHowell(projected, keptOrdered, finiteWidths, keptRows,
                                 keptWidths);
        }
      }
    }

    equalities_ = std::move(keptRows);
    widths_ = std::move(keptWidths);
    if (finiteWidths.size() > 1)
      reduceEqualities();
  }

  /// Exact existential projection keeping only variables in `keep`.
  void projectOnto(const std::set<const llvm::Value *> &keep) {
    if (bottom_ || equalities_.empty())
      return;
    std::set<const llvm::Value *> dropVars;
    for (const auto &constraint : equalities_)
      for (const auto &term : constraint.expression.terms)
        if (!keep.count(term.first))
          dropVars.insert(term.first);
    projectOut(dropVars);
  }

  void print(llvm::raw_ostream &out) const {
    if (bottom_) {
      out << "bottom\n";
      return;
    }
    out << "affine equalities: " << equalities_.size() << "\n";
  }

  /// Normalize each bit-width group into canonical Howell Normal Form over
  /// Z/(2^w) (Elder et al.), preserving ambient bit-width `w` on every row so
  /// zero-divisor congruences such as `2*x = 0 (mod 2^8)` remain exact and
  /// never collide with narrower widths.
  void reduceEqualities() {
    if (bottom_ || equalities_.empty())
      return;
    std::vector<LinearConstraint> normalized;
    std::vector<unsigned> normalizedWidths;
    std::set<unsigned> distinctWidths;
    for (std::size_t i = 0; i < equalities_.size(); ++i)
      distinctWidths.insert(widthAt(i));

    for (unsigned width : distinctWidths) {
      std::vector<std::size_t> rowIndices;
      std::set<const llvm::Value *> varSet;
      for (std::size_t i = 0; i < equalities_.size(); ++i) {
        if (widthAt(i) != width)
          continue;
        rowIndices.push_back(i);
        for (const auto &term : equalities_[i].expression.terms)
          varSet.insert(term.first);
      }
      if (rowIndices.empty())
        continue;
      if (!width || width > 64) {
        for (std::size_t idx : rowIndices) {
          normalized.push_back(equalities_[idx]);
          normalizedWidths.push_back(width);
        }
        continue;
      }
      std::vector<const llvm::Value *> ordered(varSet.begin(), varSet.end());
      ModularEquationSystem sys;
      sys.width = width;
      sys.coefficients.assign(rowIndices.size(),
                              std::vector<uint64_t>(ordered.size(), 0));
      sys.constants.assign(rowIndices.size(), 0);
      for (std::size_t r = 0; r < rowIndices.size(); ++r) {
        const auto &expr = equalities_[rowIndices[r]].expression;
        sys.constants[r] = expr.constant.bits(width).getZExtValue();
        for (std::size_t c = 0; c < ordered.size(); ++c) {
          auto it = expr.terms.find(ordered[c]);
          if (it != expr.terms.end())
            sys.coefficients[r][c] = it->second.bits(width).getZExtValue();
        }
      }
      const ModularHowellResult howell = ModularHowellForm::compute(sys);
      if (!howell.consistent) {
        setBottom(true);
        return;
      }
      appendFromHowell(howell, ordered, normalized, normalizedWidths);
    }
    equalities_ = std::move(normalized);
    widths_ = std::move(normalizedWidths);

    // Cross-width consistency check: when rows span multiple finite widths
    // (e.g., `x = 0 (mod 2^8)` and `x = 1 (mod 2^32)`), lift bijectively to
    // the maximum width and detect any cross-width contradiction.
    unsigned maxFiniteW = 0;
    unsigned finiteCount = 0;
    for (unsigned w : distinctWidths) {
      if (w >= 1 && w <= 64) {
        maxFiniteW = std::max(maxFiniteW, w);
        ++finiteCount;
      }
    }
    if (finiteCount > 1) {
      std::set<const llvm::Value *> allVars;
      for (std::size_t i = 0; i < equalities_.size(); ++i) {
        if (widthAt(i) >= 1 && widthAt(i) <= 64)
          for (const auto &term : equalities_[i].expression.terms)
            allVars.insert(term.first);
      }
      std::vector<const llvm::Value *> ordered(allVars.begin(), allVars.end());
      const ModularHowellResult lifted = toHowellAtWidth(maxFiniteW, ordered);
      if (!lifted.consistent) {
        setBottom(true);
        return;
      }
    }
  }

  unsigned maxFiniteWidth() const {
    unsigned maxW = 0;
    for (std::size_t i = 0; i < equalities_.size(); ++i) {
      const unsigned w = widthAt(i);
      if (w >= 1 && w <= 64)
        maxW = std::max(maxW, w);
    }
    return maxW;
  }

  /// Build the canonical Howell form at `targetWidth` over `orderedVars`,
  /// lifting all compatible rows from `this`:
  ///   - rows with `w == targetWidth` are copied directly,
  ///   - rows with `w > targetWidth` reduce modulo `2^targetWidth`,
  ///   - rows with `w < targetWidth` lift via `2^(targetWidth - w) * row = 0`.
  ModularHowellResult
  toHowellAtWidth(unsigned targetWidth,
                  const std::vector<const llvm::Value *> &orderedVars) const {
    ModularHowellResult res;
    res.width = targetWidth;
    res.numVars = orderedVars.size();
    res.normalForm.width = targetWidth;
    if (bottom_) {
      res.consistent = false;
      return res;
    }
    if (!targetWidth || targetWidth > 64)
      return res;

    std::map<const llvm::Value *, std::size_t> colIndex;
    for (std::size_t i = 0; i < orderedVars.size(); ++i)
      colIndex[orderedVars[i]] = i;

    const uint64_t m = ModularSmithNormalForm::mask(targetWidth);
    ModularEquationSystem sys;
    sys.width = targetWidth;
    for (std::size_t i = 0; i < equalities_.size(); ++i) {
      const unsigned rowW = widthAt(i);
      if (!rowW || rowW > 64)
        continue;
      const auto &expr = equalities_[i].expression;
      bool allPresent = true;
      for (const auto &term : expr.terms) {
        if (!colIndex.count(term.first)) {
          allPresent = false;
          break;
        }
      }
      if (!allPresent)
        continue;
      const uint64_t scale =
          rowW < targetWidth ? (uint64_t{1} << (targetWidth - rowW)) : 1u;
      std::vector<uint64_t> row(orderedVars.size(), 0);
      bool anyNonZero = false;
      for (const auto &term : expr.terms) {
        const uint64_t raw = term.second.bits(rowW).getZExtValue();
        const uint64_t v = (raw * scale) & m;
        row[colIndex[term.first]] = v;
        anyNonZero |= (v != 0);
      }
      const uint64_t c = (expr.constant.bits(rowW).getZExtValue() * scale) & m;
      if (anyNonZero || c != 0) {
        sys.coefficients.push_back(std::move(row));
        sys.constants.push_back(c);
      }
    }
    return ModularHowellForm::compute(sys);
  }

  /// Build the canonical Howell form at `targetWidth` over `orderedVars` while
  /// existentially eliminating any extra variables present in `this` but not
  /// in `orderedVars`.
  ModularHowellResult
  projectedHowellAtWidth(unsigned targetWidth,
                         const std::vector<const llvm::Value *> &orderedVars) const {
    ModularHowellResult res;
    res.width = targetWidth;
    res.numVars = orderedVars.size();
    res.normalForm.width = targetWidth;
    if (bottom_) {
      res.consistent = false;
      return res;
    }
    if (!targetWidth || targetWidth > 64)
      return res;

    std::set<const llvm::Value *> keepSet(orderedVars.begin(),
                                          orderedVars.end());
    std::set<const llvm::Value *> extraSet;
    for (std::size_t i = 0; i < equalities_.size(); ++i) {
      const unsigned rowW = widthAt(i);
      if (!rowW || rowW > 64)
        continue;
      for (const auto &term : equalities_[i].expression.terms)
        if (!keepSet.count(term.first))
          extraSet.insert(term.first);
    }
    if (extraSet.empty())
      return toHowellAtWidth(targetWidth, orderedVars);

    std::vector<const llvm::Value *> fullVars;
    fullVars.reserve(extraSet.size() + orderedVars.size());
    for (const llvm::Value *v : extraSet)
      fullVars.push_back(v);
    for (const llvm::Value *v : orderedVars)
      fullVars.push_back(v);

    std::map<const llvm::Value *, std::size_t> colIndex;
    for (std::size_t i = 0; i < fullVars.size(); ++i)
      colIndex[fullVars[i]] = i;

    const uint64_t m = ModularSmithNormalForm::mask(targetWidth);
    ModularEquationSystem sys;
    sys.width = targetWidth;
    for (std::size_t i = 0; i < equalities_.size(); ++i) {
      const unsigned rowW = widthAt(i);
      if (!rowW || rowW > 64)
        continue;
      const auto &expr = equalities_[i].expression;
      const uint64_t scale =
          rowW < targetWidth ? (uint64_t{1} << (targetWidth - rowW)) : 1u;
      std::vector<uint64_t> row(fullVars.size(), 0);
      bool anyNonZero = false;
      for (const auto &term : expr.terms) {
        const uint64_t raw = term.second.bits(rowW).getZExtValue();
        const uint64_t v = (raw * scale) & m;
        row[colIndex[term.first]] = v;
        anyNonZero |= (v != 0);
      }
      const uint64_t c = (expr.constant.bits(rowW).getZExtValue() * scale) & m;
      if (anyNonZero || c != 0) {
        sys.coefficients.push_back(std::move(row));
        sys.constants.push_back(c);
      }
    }
    return ModularHowellForm::projectPrefix(sys, extraSet.size());
  }

  /// Legacy helper retained for API compatibility: runs canonical Howell
  /// normalization on all rows.
  void smithNormalizeRows() { reduceEqualities(); }

private:
  static void
  appendFromHowell(const ModularHowellResult &howell,
                   const std::vector<const llvm::Value *> &orderedVars,
                   std::vector<LinearConstraint> &outRows,
                   std::vector<unsigned> &outWidths) {
    const std::size_t numRows = howell.normalForm.coefficients.size();
    for (std::size_t r = 0; r < numRows; ++r) {
      LinearExpression expr;
      expr.constant = Integer::unsignedValue(howell.normalForm.constants[r]);
      for (std::size_t c = 0; c < orderedVars.size(); ++c) {
        const uint64_t coeff = howell.normalForm.coefficients[r][c];
        if (coeff != 0)
          expr.terms[orderedVars[c]] = Integer::unsignedValue(coeff);
      }
      if (!expr.terms.empty() || expr.constant != 0) {
        LinearConstraint constraint;
        constraint.expression = std::move(expr);
        constraint.relation = LinearRelation::Equal;
        outRows.push_back(std::move(constraint));
        outWidths.push_back(howell.width);
      }
    }
  }

  static void
  appendFromLiftedHowell(const ModularHowellResult &howell,
                         const std::vector<const llvm::Value *> &orderedVars,
                         const std::set<unsigned> &candidateWidths,
                         std::vector<LinearConstraint> &outRows,
                         std::vector<unsigned> &outWidths) {
    const unsigned W = howell.width;
    const std::size_t numRows = howell.normalForm.coefficients.size();
    for (std::size_t r = 0; r < numRows; ++r) {
      unsigned minVal = W;
      const uint64_t rawConst = howell.normalForm.constants[r];
      if (rawConst != 0)
        minVal = std::min(minVal, ModularSmithNormalForm::valuation(rawConst, W));
      for (std::size_t c = 0; c < orderedVars.size(); ++c) {
        const uint64_t coeff = howell.normalForm.coefficients[r][c];
        if (coeff != 0)
          minVal = std::min(minVal, ModularSmithNormalForm::valuation(coeff, W));
      }
      if (minVal >= W)
        continue;
      const unsigned minNeededW = W - minVal;
      unsigned chosenW = W;
      for (unsigned cw : candidateWidths) {
        if (cw >= minNeededW && cw <= W) {
          chosenW = cw;
          break;
        }
      }
      const unsigned shift = W - chosenW;
      const uint64_t maskC = ModularSmithNormalForm::mask(chosenW);
      LinearExpression expr;
      expr.constant = Integer::unsignedValue((rawConst >> shift) & maskC);
      for (std::size_t c = 0; c < orderedVars.size(); ++c) {
        const uint64_t coeff = (howell.normalForm.coefficients[r][c] >> shift) &
                               maskC;
        if (coeff != 0)
          expr.terms[orderedVars[c]] = Integer::unsignedValue(coeff);
      }
      if (!expr.terms.empty() || expr.constant != 0) {
        LinearConstraint constraint;
        constraint.expression = std::move(expr);
        constraint.relation = LinearRelation::Equal;
        outRows.push_back(std::move(constraint));
        outWidths.push_back(chosenW);
      }
    }
  }

  bool bottom_ = false;
  std::vector<LinearConstraint> equalities_;
  std::vector<unsigned> widths_;
};

class BitVectorEqualityDomain final
    : public AbstractDomain<Transition, BitVectorEqualityState> {
public:
  using State = BitVectorEqualityState;

  State top() const override { return State(false); }
  State bottom() const override { return State(true); }
  bool isBottom(const State &state) const override { return state.isBottom(); }
  bool isTop(const State &state) const override {
    return !state.isBottom() && state.equalities().empty();
  }
  static bool contains(const State &state, const LinearConstraint &constraint,
                       unsigned width) {
    for (std::size_t i = 0; i < state.equalities().size(); ++i)
      if (state.widthAt(i) == width &&
          bitvector_detail::sameExpression(state.equalities()[i].expression,
                                           constraint.expression))
        return true;
    return false;
  }

  /// Exact modular entailment: returns true iff every assignment satisfying
  /// `state` satisfies `expression = 0 (mod 2^width)`.
  /// Lifts both `state` and `expression` bijectively to
  /// `W = max(width, maxRowWidth)` so zero-divisor rows at wider ambient widths
  /// (e.g. `2^24 * x = 0 (mod 2^32) ==> x = 0 (mod 2^8)`) are never lost.
  static bool implies(const State &state, LinearExpression expression,
                      unsigned width) {
    if (state.isBottom())
      return true;
    if (!width || width > 64)
      return false;
    const uint64_t mask = bitvector_detail::bitMask(width);
    const uint64_t constant = expression.constant.bits(width).getZExtValue() & mask;
    std::map<const llvm::Value *, uint64_t> normTerms;
    for (const auto &term : expression.terms) {
      const uint64_t c = term.second.bits(width).getZExtValue() & mask;
      if (c != 0)
        normTerms[term.first] = c;
    }
    if (normTerms.empty())
      return constant == 0;

    std::set<const llvm::Value *> allVars;
    for (const auto &kv : normTerms)
      allVars.insert(kv.first);
    for (const auto &constraint : state.equalities())
      for (const auto &term : constraint.expression.terms)
        allVars.insert(term.first);
    std::vector<const llvm::Value *> ordered(allVars.begin(), allVars.end());

    const unsigned W = std::max(width, state.maxFiniteWidth());
    const uint64_t maskW = bitvector_detail::bitMask(W);
    const uint64_t queryScale = width < W ? (uint64_t{1} << (W - width)) : 1u;

    ModularHowellResult howell = state.toHowellAtWidth(W, ordered);
    if (!howell.consistent)
      return true;

    std::vector<uint64_t> coeffs(ordered.size(), 0);
    for (std::size_t i = 0; i < ordered.size(); ++i) {
      auto it = normTerms.find(ordered[i]);
      if (it != normTerms.end())
        coeffs[i] = (it->second * queryScale) & maskW;
    }
    return ModularHowellForm::implies(howell, coeffs,
                                      (constant * queryScale) & maskW);
  }

  bool leq(const State &a, const State &b) const override {
    if (a.isBottom())
      return true;
    if (b.isBottom())
      return false;
    for (std::size_t i = 0; i < b.equalities().size(); ++i)
      if (!implies(a, b.equalities()[i].expression, b.widthAt(i)))
        return false;
    return true;
  }

  /// Exact modular affine hull join over Z/(2^w) (Elder et al.), lifting
  /// bijectively to `W = max(allWidths)` when states span multiple widths.
  State join(const State &a, const State &b) const override {
    if (a.isBottom())
      return b;
    if (b.isBottom())
      return a;
    if (isTop(a) || isTop(b))
      return top();

    std::set<unsigned> allWidths;
    for (std::size_t i = 0; i < a.equalities().size(); ++i)
      if (a.widthAt(i) >= 1 && a.widthAt(i) <= 64)
        allWidths.insert(a.widthAt(i));
    for (std::size_t i = 0; i < b.equalities().size(); ++i)
      if (b.widthAt(i) >= 1 && b.widthAt(i) <= 64)
        allWidths.insert(b.widthAt(i));
    if (allWidths.empty())
      return top();

    std::set<const llvm::Value *> allVars;
    for (const auto &c : a.equalities())
      for (const auto &t : c.expression.terms)
        allVars.insert(t.first);
    for (const auto &c : b.equalities())
      for (const auto &t : c.expression.terms)
        allVars.insert(t.first);
    std::vector<const llvm::Value *> ordered(allVars.begin(), allVars.end());

    const unsigned W = *allWidths.rbegin();
    ModularHowellResult ha = a.projectedHowellAtWidth(W, ordered);
    ModularHowellResult hb = b.projectedHowellAtWidth(W, ordered);
    ModularHowellResult joined = ModularHowellForm::join(ha, hb);

    State out;
    for (std::size_t r = 0; r < joined.normalForm.coefficients.size(); ++r) {
      unsigned minVal = W;
      const uint64_t rawConst = joined.normalForm.constants[r];
      if (rawConst != 0)
        minVal = std::min(minVal, ModularSmithNormalForm::valuation(rawConst, W));
      for (std::size_t c = 0; c < ordered.size(); ++c) {
        const uint64_t coeff = joined.normalForm.coefficients[r][c];
        if (coeff != 0)
          minVal = std::min(minVal, ModularSmithNormalForm::valuation(coeff, W));
      }
      if (minVal >= W)
        continue;
      const unsigned minNeededW = W - minVal;
      unsigned chosenW = W;
      for (unsigned cw : allWidths) {
        if (cw >= minNeededW && cw <= W) {
          chosenW = cw;
          break;
        }
      }
      const unsigned shift = W - chosenW;
      const uint64_t maskC = ModularSmithNormalForm::mask(chosenW);
      LinearExpression expr;
      expr.constant = Integer::unsignedValue((rawConst >> shift) & maskC);
      for (std::size_t c = 0; c < ordered.size(); ++c) {
        const uint64_t coeff =
            (joined.normalForm.coefficients[r][c] >> shift) & maskC;
        if (coeff != 0)
          expr.terms[ordered[c]] = Integer::unsignedValue(coeff);
      }
      if (!expr.terms.empty() || expr.constant != 0)
        out.addEquality(std::move(expr), chosenW);
    }
    return out;
  }

  State meet(const State &a, const State &b) const override {
    if (a.isBottom() || b.isBottom())
      return bottom();
    State out = a;
    for (std::size_t i = 0; i < b.equalities().size(); ++i)
      out.addEquality(b.equalities()[i].expression, b.widthAt(i));
    return out;
  }
  bool supportsMeet() const override { return true; }
  State widen(const State &a, const State &b) const override {
    // E[V] has finite ascending chain height <= w * (|V| + 1), so join itself
    // is a terminating widening operator.
    return join(a, b);
  }
  State narrow(const State &a, const State &b) const override {
    return meet(a, b);
  }
  bool supportsNarrowing() const override { return true; }

  State assumeCondition(const State &input, const llvm::Value *condition,
                        bool truthy = true) const {
    if (input.isBottom() || !condition)
      return input;
    if (const auto *ci = llvm::dyn_cast<llvm::ConstantInt>(condition)) {
      const bool holds = !ci->isZero();
      return holds == truthy ? input : bottom();
    }
    const auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(condition);
    if (!cmp) {
      if (condition->getType()->isIntegerTy(1) &&
          !bitvector_detail::isUndefOrPoison(condition)) {
        State out = input;
        LinearExpression eq = bitvector_detail::valueExpression(condition);
        if (truthy)
          eq.constant = eq.constant - 1;
        out.addEquality(std::move(eq), 1);
        return out;
      }
      return input;
    }
    const auto pred =
        truthy ? cmp->getPredicate()
               : llvm::ICmpInst::getInversePredicate(cmp->getPredicate());
    if (pred != llvm::CmpInst::ICMP_EQ)
      return input;
    const llvm::Value *lhs = cmp->getOperand(0);
    const llvm::Value *rhs = cmp->getOperand(1);
    if (bitvector_detail::isUndefOrPoison(lhs) ||
        bitvector_detail::isUndefOrPoison(rhs))
      return input;
    unsigned width = 0;
    if (lhs->getType()->isIntegerTy())
      width = lhs->getType()->getIntegerBitWidth();
    else if (lhs->getType()->isPointerTy())
      width = bitvector_detail::pointerBitWidth(
          lhs, bitvector_detail::dataLayoutForBlock(cmp->getParent()));
    if (!width || width > 64)
      return input;
    State out = input;
    LinearExpression eq = bitvector_detail::valueExpression(lhs);
    eq.add(bitvector_detail::valueExpression(rhs), -1);
    out.addEquality(std::move(eq), width);
    return out;
  }

  State post(const Transition &transition, const State &input) const override {
    if (input.isBottom() || transition.kind != TransitionKind::Edge ||
        !transition.source)
      return input;
    State out = input;
    const llvm::DataLayout *dl =
        bitvector_detail::dataLayoutForBlock(transition.source);
    bool active = transition.segmentStart == nullptr;
    for (const llvm::Instruction &instruction : *transition.source) {
      if (!active && &instruction == transition.segmentStart)
        active = true;
      if (!active)
        continue;
      if (transition.stopBefore && &instruction == transition.stopBefore)
        break;
      if (llvm::isa<llvm::PHINode>(instruction))
        continue;

      const llvm::Value *result = &instruction;
      const bool isInt = instruction.getType()->isIntegerTy();
      const bool isPtr = instruction.getType()->isPointerTy();
      if (!isInt && !isPtr)
        continue;

      out.forget(result);
      if (isPtr) {
        if (llvm::isa<llvm::GetElementPtrInst>(instruction) ||
            llvm::isa<llvm::BitCastInst>(instruction) ||
            llvm::isa<llvm::AddrSpaceCastInst>(instruction) ||
            llvm::isa<llvm::IntToPtrInst>(instruction)) {
          LinearExpression addr =
              bitvector_detail::extractAddressExpression(result, dl);
          if (!bitvector_detail::containsUndefOrPoison(addr)) {
            const unsigned addrWidth =
                bitvector_detail::pointerBitWidth(result, dl);
            LinearExpression expr = bitvector_detail::valueExpression(result);
            expr.add(addr, -1);
            out.addEquality(std::move(expr), addrWidth);
          }
        }
        continue;
      }

      const unsigned width = instruction.getType()->getIntegerBitWidth();
      if (!width || width > 64)
        continue;

      LinearExpression expression = bitvector_detail::valueExpression(result);
      if (const auto *binary =
              llvm::dyn_cast<llvm::BinaryOperator>(&instruction)) {
        const unsigned opc = binary->getOpcode();
        const llvm::Value *op0 = binary->getOperand(0);
        const llvm::Value *op1 = binary->getOperand(1);
        if (bitvector_detail::isUndefOrPoison(op0) ||
            bitvector_detail::isUndefOrPoison(op1)) {
          // Undef/poison operands are non-deterministic; keep result top.
        } else if (opc == llvm::Instruction::Add ||
                   opc == llvm::Instruction::Sub) {
          expression.add(bitvector_detail::valueExpression(op0), -1);
          const int sign = opc == llvm::Instruction::Sub ? 1 : -1;
          expression.add(bitvector_detail::valueExpression(op1), sign);
          out.addEquality(std::move(expression), width);
        } else if (opc == llvm::Instruction::Mul) {
          auto c0 = constantForOperand(out, op0, width);
          auto c1 = constantForOperand(out, op1, width);
          if (c0 && c1) {
            const uint64_t prod =
                (*c0 * *c1) & bitvector_detail::bitMask(width);
            expression.constant =
                expression.constant - Integer::unsignedValue(prod);
            out.addEquality(std::move(expression), width);
          } else if (c0) {
            expression.add(bitvector_detail::valueExpression(op1),
                           -Integer::unsignedValue(*c0));
            out.addEquality(std::move(expression), width);
          } else if (c1) {
            expression.add(bitvector_detail::valueExpression(op0),
                           -Integer::unsignedValue(*c1));
            out.addEquality(std::move(expression), width);
          }
        } else if (opc == llvm::Instruction::Shl) {
          if (auto shift = constantForOperand(out, op1, width)) {
            if (*shift < width) {
              const uint64_t factor = uint64_t{1} << *shift;
              expression.add(bitvector_detail::valueExpression(op0),
                             -Integer::unsignedValue(factor));
              out.addEquality(std::move(expression), width);
            } else {
              // Shift by >= bitwidth produces 0/poison; keep top (sound).
            }
          }
        } else if (opc == llvm::Instruction::Xor) {
          if (op0 == op1) {
            out.addEquality(std::move(expression), width); // result = 0
          } else {
            const uint64_t allOnes = bitvector_detail::bitMask(width);
            auto c0 = constantForOperand(out, op0, width);
            auto c1 = constantForOperand(out, op1, width);
            if (c0 && *c0 == allOnes) {
              // ~x = -x - 1  ==>  result + x + 1 = 0 (mod 2^w)
              expression.add(bitvector_detail::valueExpression(op1), 1);
              expression.constant = expression.constant + 1;
              out.addEquality(std::move(expression), width);
            } else if (c1 && *c1 == allOnes) {
              expression.add(bitvector_detail::valueExpression(op0), 1);
              expression.constant = expression.constant + 1;
              out.addEquality(std::move(expression), width);
            }
          }
        }
      } else if (const auto *cast =
                     llvm::dyn_cast<llvm::CastInst>(&instruction)) {
        const llvm::Value *srcOp = cast->getOperand(0);
        if (bitvector_detail::isUndefOrPoison(srcOp)) {
          // Keep result unconstrained (sound).
        } else if (cast->getSrcTy()->isIntegerTy() &&
                   cast->getType()->isIntegerTy()) {
          const unsigned srcWidth = cast->getSrcTy()->getIntegerBitWidth();
          const unsigned dstWidth = cast->getType()->getIntegerBitWidth();
          const unsigned relationWidth =
              cast->getOpcode() == llvm::Instruction::Trunc
                  ? dstWidth
                  : std::min(srcWidth, dstWidth);
          if (srcWidth >= 1 && srcWidth <= 64 &&
              (cast->getOpcode() == llvm::Instruction::ZExt ||
               cast->getOpcode() == llvm::Instruction::SExt)) {
            if (auto c = constantForOperand(out, srcOp, srcWidth)) {
              const uint64_t extVal =
                  cast->getOpcode() == llvm::Instruction::ZExt
                      ? *c
                      : static_cast<uint64_t>(
                            llvm::APInt(srcWidth, *c).getSExtValue());
              expression.constant =
                  expression.constant -
                  Integer::unsignedValue(extVal &
                                         bitvector_detail::bitMask(dstWidth));
              out.addEquality(std::move(expression), dstWidth);
            } else {
              expression.add(bitvector_detail::valueExpression(srcOp), -1);
              out.addEquality(std::move(expression), relationWidth);
            }
          } else {
            expression.add(bitvector_detail::valueExpression(srcOp), -1);
            out.addEquality(std::move(expression), relationWidth);
          }
        } else if (cast->getOpcode() == llvm::Instruction::PtrToInt) {
          LinearExpression addr =
              bitvector_detail::extractAddressExpression(srcOp, dl);
          if (!bitvector_detail::containsUndefOrPoison(addr)) {
            const unsigned srcBits =
                bitvector_detail::pointerBitWidth(srcOp, dl);
            expression.add(addr, -1);
            out.addEquality(std::move(expression), std::min(srcBits, width));
          }
        }
      }
      if (out.isBottom())
        return out;
    }

    // Function-exit ReturnInst slot binding (`&F->getEntryBlock()`).
    if (!transition.target && !transition.stopBefore &&
        transition.targetOrdinal == 0) {
      if (const auto *ret = llvm::dyn_cast_or_null<llvm::ReturnInst>(
              transition.source->getTerminator())) {
        if (ret->getNumOperands() > 0 && transition.source->getParent()) {
          const llvm::Value *rv = ret->getReturnValue();
          const llvm::Value *retSlot =
              &transition.source->getParent()->getEntryBlock();
          out.forget(retSlot);
          if (rv && !bitvector_detail::isUndefOrPoison(rv)) {
            if (rv->getType()->isIntegerTy()) {
              const unsigned rw = rv->getType()->getIntegerBitWidth();
              if (rw >= 1 && rw <= 64) {
                LinearExpression eq = bitvector_detail::valueExpression(retSlot);
                eq.add(bitvector_detail::valueExpression(rv), -1);
                out.addEquality(std::move(eq), rw);
              }
            } else if (rv->getType()->isPointerTy()) {
              LinearExpression addr =
                  bitvector_detail::extractAddressExpression(rv, dl);
              if (!bitvector_detail::containsUndefOrPoison(addr)) {
                const unsigned aw = bitvector_detail::pointerBitWidth(rv, dl);
                LinearExpression eq = bitvector_detail::valueExpression(retSlot);
                eq.add(addr, -1);
                out.addEquality(std::move(eq), aw);
              }
            }
          }
        }
      }
    }

    // Refine on taken branch/switch edge when transition leaves `source`.
    if (transition.target && !transition.stopBefore) {
      const llvm::Instruction *term = transition.source->getTerminator();
      if (const auto *br = llvm::dyn_cast_or_null<llvm::BranchInst>(term)) {
        if (br->isUnconditional()) {
          if (br->getSuccessor(0) != transition.target)
            return bottom();
        } else {
          const bool takesTrue = br->getSuccessor(0) == transition.target;
          const bool takesFalse = br->getSuccessor(1) == transition.target;
          if (!takesTrue && !takesFalse)
            return bottom();
          if (takesTrue != takesFalse)
            out = assumeCondition(out, br->getCondition(), takesTrue);
        }
      } else if (const auto *sw =
                     llvm::dyn_cast_or_null<llvm::SwitchInst>(term)) {
        const llvm::Value *cond = sw->getCondition();
        if (cond && cond->getType()->isIntegerTy()) {
          const unsigned cw = cond->getType()->getIntegerBitWidth();
          if (cw >= 1 && cw <= 64) {
            std::vector<uint64_t> matchedCases;
            bool hitsDefault = (sw->getDefaultDest() == transition.target);
            for (const auto &c : sw->cases()) {
              if (c.getCaseSuccessor() == transition.target)
                matchedCases.push_back(c.getCaseValue()->getZExtValue());
            }
            if (!hitsDefault && matchedCases.empty())
              return bottom();
            if (!hitsDefault && matchedCases.size() == 1 &&
                !bitvector_detail::isUndefOrPoison(cond)) {
              LinearExpression eq = bitvector_detail::valueExpression(cond);
              eq.constant =
                  eq.constant - Integer::unsignedValue(matchedCases.front());
              out.addEquality(std::move(eq), cw);
            }
          }
        }
      }
      if (out.isBottom())
        return out;

      // Apply simultaneous incoming PHIs in `transition.target`.
      if (transition.landsAtBlockEntry())
        applyIncomingPhis(transition.source, transition.target, out, dl);
    }
    return out;
  }

  /// Interprocedural call transfer: bind callee formal parameters to caller
  /// actuals (renaming any colliding caller formals for recursion safety) and
  /// existentially project onto callee formals via exact Howell projection.
  State postCall(const Transition &transition,
                 const State &caller) const override {
    if (caller.isBottom())
      return bottom();
    if (!transition.call || !transition.callee)
      return top();
    const llvm::DataLayout *dl =
        transition.callee->getParent()
            ? &transition.callee->getParent()->getDataLayout()
            : nullptr;

    bitvector_detail::SyntheticBitVectorVarPool tempPool;
    std::map<const llvm::Value *, const llvm::Value *> formalToOld;
    std::set<const llvm::Value *> formalSet;
    for (const llvm::Argument &arg : transition.callee->args()) {
      if (arg.getType()->isIntegerTy() || arg.getType()->isPointerTy()) {
        formalToOld[&arg] = tempPool.createFresh("call_old", arg.getType());
        formalSet.insert(&arg);
      }
    }
    State work = renameVars(caller, formalToOld);

    unsigned idx = 0;
    for (const llvm::Argument &arg : transition.callee->args()) {
      if (idx >= transition.call->arg_size())
        break;
      const llvm::Value *actual = transition.call->getArgOperand(idx++);
      if (!actual || bitvector_detail::isUndefOrPoison(actual) ||
          !formalSet.count(&arg))
        continue;
      if (arg.getType()->isIntegerTy()) {
        if (actual->getType() != arg.getType())
          continue;
      } else if (arg.getType()->isPointerTy()) {
        if (!actual->getType()->isPointerTy() ||
            actual->getType()->getPointerAddressSpace() !=
                arg.getType()->getPointerAddressSpace())
          continue;
      }
      const unsigned w =
          arg.getType()->isIntegerTy()
              ? arg.getType()->getIntegerBitWidth()
              : bitvector_detail::pointerBitWidth(&arg, dl);
      if (!w || w > 64)
        continue;
      LinearExpression rhs =
          arg.getType()->isPointerTy()
              ? bitvector_detail::extractAddressExpression(actual, dl)
              : bitvector_detail::valueExpression(actual);
      if (bitvector_detail::containsUndefOrPoison(rhs))
        continue;
      LinearExpression mappedRhs;
      mappedRhs.constant = rhs.constant;
      for (const auto &term : rhs.terms) {
        auto it = formalToOld.find(term.first);
        const llvm::Value *v =
            it == formalToOld.end() ? term.first : it->second;
        mappedRhs.terms[v] = mappedRhs.terms[v] + term.second;
      }
      LinearExpression eq = bitvector_detail::valueExpression(&arg);
      eq.add(mappedRhs, -1);
      work.addEquality(std::move(eq), w);
      if (work.isBottom())
        return work;
    }
    work.projectOnto(formalSet);
    return work;
  }

  /// Interprocedural return transfer: project callee summary onto
  /// `{formals, returnSlot}`, rename to fresh temps, match caller actuals and
  /// call result, then project out temps via exact Howell elimination.
  State postReturn(const Transition &transition, const State &caller,
                   const State &summary) const override {
    if (caller.isBottom() || summary.isBottom())
      return bottom();
    if (!transition.call || !transition.callee)
      return caller;
    const llvm::DataLayout *dl =
        transition.callee->getParent()
            ? &transition.callee->getParent()->getDataLayout()
            : nullptr;

    bitvector_detail::SyntheticBitVectorVarPool tempPool;
    const llvm::Value *retSlot = &transition.callee->getEntryBlock();
    std::set<const llvm::Value *> keepSummary;
    std::map<const llvm::Value *, const llvm::Value *> sumRename;
    std::set<const llvm::Value *> allTemps;
    std::vector<std::pair<const llvm::Value *, const llvm::Value *>>
        tmpArgToActual;

    unsigned idx = 0;
    for (const llvm::Argument &arg : transition.callee->args()) {
      const llvm::Value *actual =
          idx < transition.call->arg_size() ? transition.call->getArgOperand(idx)
                                            : nullptr;
      ++idx;
      if (arg.getType()->isIntegerTy() || arg.getType()->isPointerTy()) {
        const llvm::Value *tmp =
            tempPool.createFresh("ret_arg", arg.getType());
        keepSummary.insert(&arg);
        sumRename[&arg] = tmp;
        allTemps.insert(tmp);
        if (actual && !bitvector_detail::isUndefOrPoison(actual)) {
          const bool typeMatch =
              arg.getType()->isIntegerTy()
                  ? (actual->getType() == arg.getType())
                  : (actual->getType()->isPointerTy() &&
                     actual->getType()->getPointerAddressSpace() ==
                         arg.getType()->getPointerAddressSpace());
          if (typeMatch)
            tmpArgToActual.emplace_back(tmp, actual);
        }
      }
    }

    const llvm::Value *tmpRet = nullptr;
    unsigned retWidth = 0;
    const bool retTypeMatch =
        transition.call->getType()->isIntegerTy()
            ? (transition.callee->getReturnType() == transition.call->getType())
            : (transition.call->getType()->isPointerTy() &&
               transition.callee->getReturnType()->isPointerTy() &&
               transition.callee->getReturnType()->getPointerAddressSpace() ==
                   transition.call->getType()->getPointerAddressSpace());
    if (!transition.call->getType()->isVoidTy() && retTypeMatch &&
        (transition.call->getType()->isIntegerTy() ||
         transition.call->getType()->isPointerTy())) {
      retWidth =
          transition.call->getType()->isIntegerTy()
              ? transition.call->getType()->getIntegerBitWidth()
              : bitvector_detail::pointerBitWidth(transition.call, dl);
      if (retWidth >= 1 && retWidth <= 64) {
        tmpRet = tempPool.createFresh("ret_val", transition.call->getType());
        keepSummary.insert(retSlot);
        sumRename[retSlot] = tmpRet;
        allTemps.insert(tmpRet);
      }
    }

    State out = caller;
    // Bind pre-call actuals BEFORE forgetting `transition.call` (handles
    // loop-carried calls passing `%r = call @f(%r)`).
    for (const auto &binding : tmpArgToActual) {
      const llvm::Value *tmp = binding.first;
      const llvm::Value *actual = binding.second;
      const unsigned w =
          tmp->getType()->isIntegerTy()
              ? tmp->getType()->getIntegerBitWidth()
              : bitvector_detail::pointerBitWidth(tmp, dl);
      if (!w || w > 64)
        continue;
      LinearExpression rhs =
          tmp->getType()->isPointerTy()
              ? bitvector_detail::extractAddressExpression(actual, dl)
              : bitvector_detail::valueExpression(actual);
      if (bitvector_detail::containsUndefOrPoison(rhs))
        continue;
      LinearExpression eq = bitvector_detail::valueExpression(tmp);
      eq.add(rhs, -1);
      out.addEquality(std::move(eq), w);
      if (out.isBottom())
        return out;
    }

    if (!transition.call->getType()->isVoidTy())
      out.forget(transition.call);

    State sumProj = summary;
    sumProj.projectOnto(keepSummary);
    sumProj = renameVars(std::move(sumProj), sumRename);
    out = meet(out, sumProj);
    if (out.isBottom())
      return out;

    if (tmpRet && retWidth >= 1 && retWidth <= 64) {
      LinearExpression eq = bitvector_detail::valueExpression(transition.call);
      eq.add(bitvector_detail::valueExpression(tmpRet), -1);
      out.addEquality(std::move(eq), retWidth);
      if (out.isBottom())
        return out;
    }
    out.projectOut(allTemps);
    return out;
  }

  bool supportsForget() const override { return true; }
  State
  forgetVars(State state,
             const std::vector<const llvm::Value *> &values) const override {
    std::set<const llvm::Value *> drop(values.begin(), values.end());
    state.projectOut(drop);
    return state;
  }
  bool supportsProject() const override { return true; }
  State projectVars(State state,
                    const std::set<const llvm::Value *> &keep) const override {
    state.projectOnto(keep);
    return state;
  }
  bool supportsRename() const override { return true; }
  State renameVars(State state,
                   const std::map<const llvm::Value *, const llvm::Value *>
                       &names) const override {
    if (state.isBottom() || names.empty())
      return state;
    for (auto &constraint : state.equalities()) {
      std::map<const llvm::Value *, Integer> renamed;
      for (const auto &term : constraint.expression.terms) {
        auto it = names.find(term.first);
        const llvm::Value *value = it == names.end() ? term.first : it->second;
        renamed[value] = renamed[value] + term.second;
      }
      for (auto it = renamed.begin(); it != renamed.end();) {
        if (it->second == 0)
          it = renamed.erase(it);
        else
          ++it;
      }
      constraint.expression.terms = std::move(renamed);
    }
    state.reduceEqualities();
    return state;
  }
  State expandVar(State state, const llvm::Value *value,
                  const llvm::Value *newValue) const override {
    if (state.isBottom() || !value || !newValue || value == newValue)
      return state;
    state.forget(newValue);
    const std::size_t original = state.equalities().size();
    std::vector<std::pair<LinearExpression, unsigned>> additions;
    for (std::size_t i = 0; i < original; ++i) {
      const auto &constraint = state.equalities()[i];
      auto it = constraint.expression.terms.find(value);
      if (it != constraint.expression.terms.end() && it->second != 0) {
        LinearExpression copy = constraint.expression;
        const Integer coeff = it->second;
        copy.terms.erase(value);
        copy.terms[newValue] = copy.terms[newValue] + coeff;
        additions.emplace_back(std::move(copy), state.widthAt(i));
      }
    }
    for (auto &item : additions)
      state.addEquality(std::move(item.first), item.second);
    return state;
  }
  bool supportsExpand() const override { return true; }

  bool impliesEqual(const State &state, const LinearExpression &lhs,
                    const LinearExpression &rhs, unsigned widthHint = 0) const {
    if (state.isBottom())
      return true;
    LinearExpression difference;
    difference.add(lhs);
    difference.add(rhs, -1);
    if (difference.terms.empty() && difference.constant == 0)
      return true;
    unsigned width = widthHint;
    if (!width)
      width = State::inferWidth(difference);
    if (!width) {
      for (std::size_t i = 0; i < state.equalities().size(); ++i)
        width = std::max(width, state.widthAt(i));
    }
    if (!width)
      return false;
    return implies(state, difference, width);
  }

  /// Return the unique constant `c in [0, 2^width - 1]` implied for `value`
  /// modulo `2^width`, if any.
  static std::optional<uint64_t>
  constantValue(const State &state, const llvm::Value *value, unsigned width) {
    if (!value || !width || width > 64 || state.isBottom())
      return std::nullopt;
    if (const auto *ci = llvm::dyn_cast<llvm::ConstantInt>(value)) {
      if (ci->getBitWidth() <= 64)
        return ci->getZExtValue() & bitvector_detail::bitMask(width);
    }
    // Project all variables except `value` at W = max(width, maxFiniteWidth):
    // `2^v * value + c = 0 (mod 2^W)` uniquely determines `value (mod 2^width)`
    // iff `W - v >= width`, with value `-(c >> v) (mod 2^width)`.
    const unsigned W = std::max(width, state.maxFiniteWidth());
    const ModularHowellResult projected =
        state.projectedHowellAtWidth(W, {value});
    if (!projected.consistent ||
        projected.normalForm.coefficients.size() != 1)
      return std::nullopt;
    const unsigned v = projected.leadingValuations[0];
    if (v > W - width)
      return std::nullopt;
    const uint64_t mask = bitvector_detail::bitMask(width);
    const uint64_t shiftedConst = projected.normalForm.constants[0] >> v;
    return (uint64_t{0} - shiftedConst) & mask;
  }

  /// Evaluate an affine expression `expr` to a constant modulo `2^width` using
  /// `state` (e.g. for constant-valued store expressions `store.value`).
  static std::optional<uint64_t>
  evaluateConstant(const State &state, const LinearExpression &expr,
                   unsigned width) {
    if (!width || width > 64 || state.isBottom())
      return std::nullopt;
    const uint64_t mask = bitvector_detail::bitMask(width);
    uint64_t acc = expr.constant.bits(width).getZExtValue() & mask;
    for (const auto &term : expr.terms) {
      const uint64_t coeff = term.second.bits(width).getZExtValue() & mask;
      if (coeff == 0)
        continue;
      auto val = constantValue(state, term.first, width);
      if (!val)
        return std::nullopt;
      acc = (acc + coeff * *val) & mask;
    }
    return acc;
  }

  static std::vector<const llvm::Value *> trackedVariables(const State &state) {
    std::vector<const llvm::Value *> result;
    for (const auto &constraint : state.equalities())
      for (const auto &term : constraint.expression.terms)
        result.push_back(term.first);
    std::sort(result.begin(), result.end());
    result.erase(std::unique(result.begin(), result.end()), result.end());
    return result;
  }

private:
  static std::optional<uint64_t>
  constantForOperand(const State &state, const llvm::Value *op, unsigned width) {
    if (!op)
      return std::nullopt;
    if (const auto *ci = llvm::dyn_cast<llvm::ConstantInt>(op)) {
      if (ci->getBitWidth() <= 64)
        return ci->getZExtValue() & bitvector_detail::bitMask(width);
    }
    return constantValue(state, op, width);
  }

  void applyIncomingPhis(const llvm::BasicBlock *pred,
                         const llvm::BasicBlock *succ, State &state,
                         const llvm::DataLayout *dl) const {
    std::vector<const llvm::PHINode *> phis;
    for (const llvm::PHINode &phi : succ->phis()) {
      if (phi.getType()->isIntegerTy() || phi.getType()->isPointerTy())
        phis.push_back(&phi);
    }
    if (phis.empty())
      return;

    bitvector_detail::SyntheticBitVectorVarPool tempPool;
    std::map<const llvm::Value *, const llvm::Value *> oldToTmp;
    std::set<const llvm::Value *> tmpVars;
    for (const llvm::PHINode *phi : phis) {
      const llvm::Value *tmp = tempPool.createFresh("phi_old", phi->getType());
      oldToTmp[phi] = tmp;
      tmpVars.insert(tmp);
    }
    // Rename old PHI targets to temporary snapshots so simultaneous updates
    // read pre-edge PHI values cleanly.
    state = renameVars(std::move(state), oldToTmp);

    for (const llvm::PHINode *phi : phis) {
      const llvm::Value *incoming = phi->getIncomingValueForBlock(pred);
      if (!incoming || llvm::isa<llvm::UndefValue>(incoming) ||
          llvm::isa<llvm::PoisonValue>(incoming))
        continue;
      const unsigned width = phi->getType()->isIntegerTy()
                                 ? phi->getType()->getIntegerBitWidth()
                                 : bitvector_detail::pointerBitWidth(phi, dl);
      if (!width || width > 64)
        continue;
      LinearExpression rhs =
          phi->getType()->isPointerTy()
              ? bitvector_detail::extractAddressExpression(incoming, dl)
              : bitvector_detail::valueExpression(incoming);
      if (bitvector_detail::containsUndefOrPoison(rhs))
        continue;
      // Substitute any old PHI variable appearing in `rhs` with its snapshot.
      LinearExpression mappedRhs;
      mappedRhs.constant = rhs.constant;
      for (const auto &term : rhs.terms) {
        auto it = oldToTmp.find(term.first);
        const llvm::Value *v = it == oldToTmp.end() ? term.first : it->second;
        mappedRhs.terms[v] = mappedRhs.terms[v] + term.second;
      }
      LinearExpression eq = bitvector_detail::valueExpression(phi);
      eq.add(mappedRhs, -1);
      state.addEquality(std::move(eq), width);
    }
    state.projectOut(tmpVars);
  }
};

using E = BitVectorEqualityDomain;

} // namespace plasma
} // namespace lotus
