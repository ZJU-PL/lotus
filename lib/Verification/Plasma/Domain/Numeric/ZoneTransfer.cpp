//===-- Verification/Plasma/Domain/Numeric/ZoneTransfer.cpp -----------------===//
//
// Shared LLVM IR transfer, condition refinement, PHI staging, memory/pointer
// effects, and linear constraint extraction for Zone and PackedZone domains.
//
//===----------------------------------------------------------------------===//

#include "Verification/Plasma/Domain/Numeric/ZoneTransfer.h"

#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/GlobalValue.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Operator.h"
#include "llvm/Support/Casting.h"

#include "Verification/Plasma/Domain/Numeric/IntervalDomain.h"
#include "Verification/Plasma/Domain/Primitives/MachineInteger.h"
#include "Verification/Plasma/Domain/Primitives/MemoryEffects.h"
#include "Verification/Plasma/Memory/RegionMemory.h"
#include "Verification/Plasma/Memory/ScalarFrame.h"
#include "Verification/Plasma/Memory/SingletonScalars.h"

#include <algorithm>
#include <limits>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace lotus {
namespace plasma {
namespace zone_detail {

namespace {

llvm::BasicBlock::const_iterator
segmentBegin(const llvm::BasicBlock *bb,
             const llvm::Instruction *segmentStart) {
  if (segmentStart)
    return segmentStart->getIterator();
  auto it = bb->begin();
  while (it != bb->end() && llvm::isa<llvm::PHINode>(&*it))
    ++it;
  return it;
}

const llvm::Value *incomingValueForPredecessor(const llvm::PHINode &phi,
                                               const llvm::BasicBlock *pred) {
  if (!pred)
    return nullptr;
  const int index =
      phi.getBasicBlockIndex(const_cast<llvm::BasicBlock *>(pred));
  if (index < 0)
    return nullptr;
  return phi.getIncomingValue(static_cast<unsigned>(index));
}

bool evaluatePredicate(llvm::CmpInst::Predicate predicate, int64_t lhs,
                       int64_t rhs) {
  switch (predicate) {
  case llvm::CmpInst::ICMP_EQ:
    return lhs == rhs;
  case llvm::CmpInst::ICMP_NE:
    return lhs != rhs;
  case llvm::CmpInst::ICMP_SLT:
    return lhs < rhs;
  case llvm::CmpInst::ICMP_SLE:
    return lhs <= rhs;
  case llvm::CmpInst::ICMP_SGT:
    return lhs > rhs;
  case llvm::CmpInst::ICMP_SGE:
    return lhs >= rhs;
  case llvm::CmpInst::ICMP_ULT:
    return static_cast<uint64_t>(lhs) < static_cast<uint64_t>(rhs);
  case llvm::CmpInst::ICMP_ULE:
    return static_cast<uint64_t>(lhs) <= static_cast<uint64_t>(rhs);
  case llvm::CmpInst::ICMP_UGT:
    return static_cast<uint64_t>(lhs) > static_cast<uint64_t>(rhs);
  case llvm::CmpInst::ICMP_UGE:
    return static_cast<uint64_t>(lhs) >= static_cast<uint64_t>(rhs);
  default:
    return false;
  }
}

struct ZoneLinearTerm {
  const llvm::Value *val = nullptr;
  Integer coeff = 0;
  Interval iv = Interval::top();
};

void extractZoneFromLinearLeq(ZoneTransferEnv &w,
                              const std::vector<ZoneLinearTerm> &rawTerms,
                              const Integer &constant) {
  if (w.isBottom)
    return;
  std::vector<ZoneLinearTerm> terms;
  terms.reserve(rawTerms.size());
  for (const auto &t : rawTerms) {
    if (t.coeff == 0)
      continue;
    if (t.iv.isBottom()) {
      w.isBottom = true;
      return;
    }
    terms.push_back(t);
  }
  if (terms.empty()) {
    if (constant > 0)
      w.isBottom = true;
    return;
  }

  const std::size_t m = terms.size();
  std::vector<bool> hasLb(m, false);
  std::vector<Integer> termLb(m, 0);
  int infCount = 0;
  Integer finiteSum = constant;
  for (std::size_t k = 0; k < m; ++k) {
    auto endpt = (terms[k].coeff > 0) ? terms[k].iv.lo : terms[k].iv.hi;
    if (endpt) {
      hasLb[k] = true;
      termLb[k] = terms[k].coeff * Integer(*endpt);
      finiteSum = finiteSum + termLb[k];
    } else {
      ++infCount;
    }
  }

  auto emitDiffPair = [&](std::size_t i, std::size_t j, int sI, int sJ,
                          const Integer &limit) {
    if (sI == sJ)
      return;
    if (limit > Integer(std::numeric_limits<int64_t>::max()))
      return;
    const int64_t bound =
        limit < Integer(std::numeric_limits<int64_t>::min())
            ? std::numeric_limits<int64_t>::min()
            : limit.int64();
    const llvm::Value *pos = (sI > 0) ? terms[i].val : terms[j].val;
    const llvm::Value *neg = (sI > 0) ? terms[j].val : terms[i].val;
    if (!pos || !neg)
      return;
    w.addDifferenceConstraint(pos, neg, bound);
  };

  for (std::size_t i = 0; i < m; ++i) {
    const int missing = hasLb[i] ? 0 : 1;
    if (missing != infCount)
      continue;
    const Integer remLb = finiteSum - (hasLb[i] ? termLb[i] : Integer(0));
    const Integer &a = terms[i].coeff;
    if (a > 0) {
      const Integer limit = floorDivide(-remLb, a);
      if (limit.fitsInt64()) {
        w.tightenInterval(terms[i].val,
                          Interval{std::nullopt, limit.int64(), false});
      } else if (terms[i].iv.lo && limit < Integer(*terms[i].iv.lo)) {
        w.isBottom = true;
        return;
      }
    } else {
      const Integer limit = ceilDivide(-remLb, a);
      if (limit.fitsInt64()) {
        w.tightenInterval(terms[i].val,
                          Interval{limit.int64(), std::nullopt, false});
      } else if (terms[i].iv.hi && limit > Integer(*terms[i].iv.hi)) {
        w.isBottom = true;
        return;
      }
    }
    if (w.isBottom)
      return;
  }

  if (m >= 2 && m <= 32) {
    for (std::size_t i = 0; i < m; ++i) {
      for (std::size_t j = i + 1; j < m; ++j) {
        const int sI = terms[i].coeff > 0 ? 1 : -1;
        const int sJ = terms[j].coeff > 0 ? 1 : -1;
        if (sI == sJ)
          continue;
        const int pairInf = (hasLb[i] ? 0 : 1) + (hasLb[j] ? 0 : 1);
        if (pairInf != infCount)
          continue;
        const Integer remLb = finiteSum - (hasLb[i] ? termLb[i] : Integer(0)) -
                              (hasLb[j] ? termLb[j] : Integer(0));
        const Integer absI = abs(terms[i].coeff);
        const Integer absJ = abs(terms[j].coeff);

        if (absI == absJ) {
          emitDiffPair(i, j, sI, sJ, floorDivide(-remLb, absI));
        } else {
          if (absI > absJ && hasLb[i]) {
            const Integer diff = absI - absJ;
            const Integer extraCoeff = (sI > 0) ? diff : -diff;
            const int64_t endpt = (sI > 0) ? *terms[i].iv.lo : *terms[i].iv.hi;
            emitDiffPair(
                i, j, sI, sJ,
                floorDivide(-(remLb + extraCoeff * Integer(endpt)), absJ));
          } else if (absJ > absI && hasLb[j]) {
            const Integer diff = absJ - absI;
            const Integer extraCoeff = (sJ > 0) ? diff : -diff;
            const int64_t endpt = (sJ > 0) ? *terms[j].iv.lo : *terms[j].iv.hi;
            emitDiffPair(
                i, j, sI, sJ,
                floorDivide(-(remLb + extraCoeff * Integer(endpt)), absI));
          }
          if (absI > absJ) {
            const Integer diff = absI - absJ;
            const Integer extraCoeff = (sJ > 0) ? -diff : diff;
            auto optEndpt = (extraCoeff > 0) ? terms[j].iv.lo : terms[j].iv.hi;
            if (optEndpt) {
              emitDiffPair(
                  i, j, sI, sJ,
                  floorDivide(-(remLb + extraCoeff * Integer(*optEndpt)),
                              absI));
            }
          } else {
            const Integer diff = absJ - absI;
            const Integer extraCoeff = (sI > 0) ? -diff : diff;
            auto optEndpt = (extraCoeff > 0) ? terms[i].iv.lo : terms[i].iv.hi;
            if (optEndpt) {
              emitDiffPair(
                  i, j, sI, sJ,
                  floorDivide(-(remLb + extraCoeff * Integer(*optEndpt)),
                              absJ));
            }
          }
        }
        if (w.isBottom)
          return;
      }
    }
  }
}

void addZoneFromExpression(ZoneTransferEnv &w,
                           const LinearExpression &expression) {
  std::vector<ZoneLinearTerm> terms;
  terms.reserve(expression.terms.size());
  for (const auto &kv : expression.terms) {
    if (kv.second == 0)
      continue;
    terms.push_back(
        ZoneLinearTerm{kv.first, kv.second, w.queryInterval(kv.first)});
  }
  extractZoneFromLinearLeq(w, terms, expression.constant);
}

void refineForPredicateInto(ZoneTransferEnv &w, const llvm::ICmpInst &cmp,
                            bool truthy, const HeapRegionOracle *oracle,
                            const llvm::DataLayout *dl) {
  const llvm::Value *lhsValue = cmp.getOperand(0);
  const llvm::Value *rhsValue = cmp.getOperand(1);
  const llvm::CmpInst::Predicate predicate =
      truthy ? cmp.getPredicate() : cmp.getInversePredicate();

  if (lhsValue->getType()->isPointerTy() &&
      rhsValue->getType()->isPointerTy()) {
    const llvm::Function *F = cmp.getFunction();
    PointerAbstractValue pL = w.resolvePointer(lhsValue, oracle, dl, F);
    PointerAbstractValue pR = w.resolvePointer(rhsValue, oracle, dl, F);
    if (pL.isBottom() || pR.isBottom() || w.isBottom) {
      w.isBottom = true;
      return;
    }
    const bool lIsNull = pL.isDefinitelyNull();
    const bool rIsNull = pR.isDefinitelyNull();
    if (predicate == llvm::CmpInst::ICMP_EQ) {
      if (lIsNull && rIsNull)
        return;
      if (lIsNull) {
        if (pR.isDefinitelyNonNull()) {
          w.isBottom = true;
          return;
        }
        w.setPointerValue(rhsValue, PointerAbstractValue::nullPtr());
        w.tightenInterval(rhsValue, Interval::point(0));
        return;
      }
      if (rIsNull) {
        if (pL.isDefinitelyNonNull()) {
          w.isBottom = true;
          return;
        }
        w.setPointerValue(lhsValue, PointerAbstractValue::nullPtr());
        w.tightenInterval(lhsValue, Interval::point(0));
        return;
      }
      auto baseL = pL.singleKnownRegionId();
      auto baseR = pR.singleKnownRegionId();
      if (baseL && baseR && *baseL == *baseR) {
        const Interval off = pL.offset.intersect(pR.offset);
        const Interval sz = pL.allocBytes.intersect(pR.allocBytes);
        const bool bothMayBeNull = pL.mayBeNull && pR.mayBeNull;
        if (off.isBottom() || sz.isBottom()) {
          if (bothMayBeNull) {
            w.setPointerValue(lhsValue, PointerAbstractValue::nullPtr());
            w.tightenInterval(lhsValue, Interval::point(0));
            w.setPointerValue(rhsValue, PointerAbstractValue::nullPtr());
            w.tightenInterval(rhsValue, Interval::point(0));
            return;
          }
          w.isBottom = true;
          return;
        }
        pL.mayBeNull = pR.mayBeNull = bothMayBeNull;
        pL.offset = pR.offset = off;
        pL.allocBytes = pR.allocBytes = sz;
        w.setPointerValue(lhsValue, pL);
        w.setPointerValue(rhsValue, pR);
      }
      return;
    }
    auto isSingleLiveBase = [&](uint32_t rid) {
      return !oracle || !oracle->getRegionMeta(rid) ||
             oracle->isSingleLiveObjectRegion(rid);
    };
    if (predicate == llvm::CmpInst::ICMP_NE) {
      if (lIsNull && rIsNull) {
        w.isBottom = true;
        return;
      }
      if (lIsNull) {
        pR.mayBeNull = false;
        w.setPointerValue(rhsValue, pR);
      } else if (rIsNull) {
        pL.mayBeNull = false;
        w.setPointerValue(lhsValue, pL);
      } else {
        auto baseL = pL.singleKnownRegionId();
        auto baseR = pR.singleKnownRegionId();
        if (baseL && baseR && *baseL == *baseR && isSingleLiveBase(*baseL) &&
            !pL.mayBeNull && !pR.mayBeNull && pL.offset.isPoint() &&
            pR.offset.isPoint() && *pL.offset.lo == *pR.offset.lo) {
          w.isBottom = true;
        }
      }
      return;
    }
    if (llvm::CmpInst::isUnsigned(predicate)) {
      auto baseL = pL.singleKnownRegionId();
      auto baseR = pR.singleKnownRegionId();
      if (baseL && baseR && *baseL == *baseR && isSingleLiveBase(*baseL) &&
          !pL.mayBeNull && !pR.mayBeNull && pL.offset.lo && *pL.offset.lo >= 0 &&
          pR.offset.lo && *pR.offset.lo >= 0) {
        if (predicate == llvm::CmpInst::ICMP_ULT) {
          if (pR.offset.hi && *pR.offset.hi <= *pL.offset.lo) {
            w.isBottom = true;
            return;
          }
          if (pR.offset.hi &&
              *pR.offset.hi > std::numeric_limits<int64_t>::min())
            pL.offset = pL.offset.intersect(
                Interval{std::nullopt, *pR.offset.hi - 1, false});
          if (pL.offset.lo &&
              *pL.offset.lo < std::numeric_limits<int64_t>::max())
            pR.offset = pR.offset.intersect(
                Interval{*pL.offset.lo + 1, std::nullopt, false});
        } else if (predicate == llvm::CmpInst::ICMP_ULE) {
          if (pR.offset.hi)
            pL.offset = pL.offset.intersect(
                Interval{std::nullopt, *pR.offset.hi, false});
          if (pL.offset.lo)
            pR.offset = pR.offset.intersect(
                Interval{*pL.offset.lo, std::nullopt, false});
        } else if (predicate == llvm::CmpInst::ICMP_UGT) {
          if (pL.offset.hi && *pL.offset.hi <= *pR.offset.lo) {
            w.isBottom = true;
            return;
          }
          if (pL.offset.hi &&
              *pL.offset.hi > std::numeric_limits<int64_t>::min())
            pR.offset = pR.offset.intersect(
                Interval{std::nullopt, *pL.offset.hi - 1, false});
          if (pR.offset.lo &&
              *pR.offset.lo < std::numeric_limits<int64_t>::max())
            pL.offset = pL.offset.intersect(
                Interval{*pR.offset.lo + 1, std::nullopt, false});
        } else if (predicate == llvm::CmpInst::ICMP_UGE) {
          if (pL.offset.hi)
            pR.offset = pR.offset.intersect(
                Interval{std::nullopt, *pL.offset.hi, false});
          if (pR.offset.lo)
            pL.offset = pL.offset.intersect(
                Interval{*pR.offset.lo, std::nullopt, false});
        }
        if (pL.offset.isBottom() || pR.offset.isBottom()) {
          w.isBottom = true;
          return;
        }
        w.setPointerValue(lhsValue, pL);
        w.setPointerValue(rhsValue, pR);
      }
    }
    return;
  }

  const Interval lhs = w.queryInterval(lhsValue);
  const Interval rhs = w.queryInterval(rhsValue);
  if (lhs.isBottom() || rhs.isBottom() || w.isBottom) {
    w.isBottom = true;
    return;
  }
  const unsigned opBw = lhsValue->getType()->isIntegerTy()
                            ? lhsValue->getType()->getIntegerBitWidth()
                            : 0;
  if (opBw == 1 && llvm::CmpInst::isSigned(predicate)) {
    if (lhs.isPoint() && rhs.isPoint()) {
      const int64_t lSigned = (*lhs.lo & 1) ? int64_t{-1} : int64_t{0};
      const int64_t rSigned = (*rhs.lo & 1) ? int64_t{-1} : int64_t{0};
      if (!evaluatePredicate(predicate, lSigned, rSigned))
        w.isBottom = true;
    }
    return;
  }
  if (lhs.isPoint() && rhs.isPoint()) {
    if (!evaluatePredicate(predicate, *lhs.lo, *rhs.lo))
      w.isBottom = true;
    return;
  }

  auto refineNotEqualConst = [&](const llvm::Value *v, const Interval &iv,
                                 int64_t c) {
    if (iv.isPoint() && iv.lo && *iv.lo == c) {
      w.isBottom = true;
      return;
    }
    if (iv.lo && *iv.lo == c) {
      if (c == std::numeric_limits<int64_t>::max())
        w.isBottom = true;
      else
        w.tightenInterval(v, Interval{c + 1, std::nullopt, false});
    } else if (iv.hi && *iv.hi == c) {
      if (c == std::numeric_limits<int64_t>::min())
        w.isBottom = true;
      else
        w.tightenInterval(v, Interval{std::nullopt, c - 1, false});
    }
  };

  if (llvm::CmpInst::isUnsigned(predicate)) {
    auto handleUnsignedConst = [&](const llvm::Value *varVal,
                                   const Interval &varIv, int64_t c,
                                   llvm::CmpInst::Predicate p) -> bool {
      switch (p) {
      case llvm::CmpInst::ICMP_ULT:
        if (c == 0) {
          w.isBottom = true;
          return true;
        }
        if (c > 0) {
          w.tightenInterval(varVal, Interval{0, c - 1, false});
          return true;
        }
        if (opBw > 1 && c == -1) {
          refineNotEqualConst(varVal, varIv, -1);
          return true;
        }
        return false;
      case llvm::CmpInst::ICMP_ULE:
        if (c >= 0) {
          w.tightenInterval(varVal, Interval{0, c, false});
          return true;
        }
        if (opBw > 1 && c == -1)
          return true;
        return false;
      case llvm::CmpInst::ICMP_UGT:
        if (c == 0) {
          refineNotEqualConst(varVal, varIv, 0);
          return true;
        }
        if (opBw > 1 && c == -1) {
          w.isBottom = true;
          return true;
        }
        if (opBw > 1 && c < 0) {
          w.tightenInterval(varVal, Interval{c + 1, -1, false});
          return true;
        }
        return false;
      case llvm::CmpInst::ICMP_UGE:
        if (c == 0)
          return true;
        if (opBw > 1 && c < 0) {
          w.tightenInterval(varVal, Interval{c, -1, false});
          return true;
        }
        return false;
      default:
        return false;
      }
    };

    if (const auto c = getConstant(rhsValue)) {
      if (handleUnsignedConst(lhsValue, lhs, *c, predicate))
        return;
    } else if (const auto c = getConstant(lhsValue)) {
      if (handleUnsignedConst(rhsValue, rhs, *c,
                              llvm::CmpInst::getSwappedPredicate(predicate)))
        return;
    }

    const bool bothNonNeg = lhs.lo && *lhs.lo >= 0 && rhs.lo && *rhs.lo >= 0;
    const bool bothNeg =
        (opBw != 1) && lhs.hi && *lhs.hi < 0 && rhs.hi && *rhs.hi < 0;
    const bool lhsNonNegRhsNeg =
        (opBw != 1) && lhs.lo && *lhs.lo >= 0 && rhs.hi && *rhs.hi < 0;
    const bool lhsNegRhsNonNeg =
        (opBw != 1) && lhs.hi && *lhs.hi < 0 && rhs.lo && *rhs.lo >= 0;
    if (lhsNonNegRhsNeg) {
      if (predicate == llvm::CmpInst::ICMP_UGT ||
          predicate == llvm::CmpInst::ICMP_UGE)
        w.isBottom = true;
      return;
    }
    if (lhsNegRhsNonNeg) {
      if (predicate == llvm::CmpInst::ICMP_ULT ||
          predicate == llvm::CmpInst::ICMP_ULE)
        w.isBottom = true;
      return;
    }
    if (!bothNonNeg && !bothNeg) {
      if (rhs.lo && *rhs.lo >= 0 &&
          (predicate == llvm::CmpInst::ICMP_ULT ||
           predicate == llvm::CmpInst::ICMP_ULE)) {
        w.tightenInterval(lhsValue, Interval{0, std::nullopt, false});
        if (w.isBottom)
          return;
      } else if (lhs.lo && *lhs.lo >= 0 &&
                 (predicate == llvm::CmpInst::ICMP_UGT ||
                  predicate == llvm::CmpInst::ICMP_UGE)) {
        w.tightenInterval(rhsValue, Interval{0, std::nullopt, false});
        if (w.isBottom)
          return;
      } else if (opBw != 1 && rhs.hi && *rhs.hi < 0 &&
                 (predicate == llvm::CmpInst::ICMP_UGT ||
                  predicate == llvm::CmpInst::ICMP_UGE)) {
        w.tightenInterval(lhsValue, Interval{std::nullopt, -1, false});
        if (w.isBottom)
          return;
      } else if (opBw != 1 && lhs.hi && *lhs.hi < 0 &&
                 (predicate == llvm::CmpInst::ICMP_ULT ||
                  predicate == llvm::CmpInst::ICMP_ULE)) {
        w.tightenInterval(rhsValue, Interval{std::nullopt, -1, false});
        if (w.isBottom)
          return;
      } else {
        return;
      }
    }
  }

  switch (predicate) {
  case llvm::CmpInst::ICMP_EQ:
    if (const auto c = getConstant(lhsValue)) {
      w.tightenInterval(rhsValue, Interval::point(*c));
      return;
    }
    if (const auto c = getConstant(rhsValue)) {
      w.tightenInterval(lhsValue, Interval::point(*c));
      return;
    }
    w.addDifferenceConstraint(lhsValue, rhsValue, 0);
    w.addDifferenceConstraint(rhsValue, lhsValue, 0);
    return;
  case llvm::CmpInst::ICMP_NE:
    if (lhsValue == rhsValue && !llvm::isa<llvm::UndefValue>(lhsValue) &&
        !llvm::isa<llvm::PoisonValue>(lhsValue)) {
      w.isBottom = true;
      return;
    }
    if (const auto c = getConstant(rhsValue)) {
      refineNotEqualConst(lhsValue, lhs, *c);
      return;
    }
    if (const auto c = getConstant(lhsValue)) {
      refineNotEqualConst(rhsValue, rhs, *c);
      return;
    }
    {
      auto upLMinusR = w.queryDiffBound(lhsValue, rhsValue);
      auto upRMinusL = w.queryDiffBound(rhsValue, lhsValue);
      const bool lLeR = upLMinusR && *upLMinusR <= 0;
      const bool rLeL = upRMinusL && *upRMinusL <= 0;
      if (lLeR && rLeL)
        w.isBottom = true;
      else if (lLeR)
        w.addDifferenceConstraint(lhsValue, rhsValue, -1);
      else if (rLeL)
        w.addDifferenceConstraint(rhsValue, lhsValue, -1);
      return;
    }
  case llvm::CmpInst::ICMP_SLT:
  case llvm::CmpInst::ICMP_ULT:
    if (const auto c = getConstant(rhsValue)) {
      if (*c == std::numeric_limits<int64_t>::min())
        w.isBottom = true;
      else
        w.tightenInterval(lhsValue, Interval{std::nullopt, *c - 1, false});
      return;
    }
    if (const auto c = getConstant(lhsValue)) {
      if (*c == std::numeric_limits<int64_t>::max())
        w.isBottom = true;
      else
        w.tightenInterval(rhsValue, Interval{*c + 1, std::nullopt, false});
      return;
    }
    w.addDifferenceConstraint(lhsValue, rhsValue, -1);
    return;
  case llvm::CmpInst::ICMP_SLE:
  case llvm::CmpInst::ICMP_ULE:
    if (const auto c = getConstant(rhsValue)) {
      w.tightenInterval(lhsValue, Interval{std::nullopt, *c, false});
      return;
    }
    if (const auto c = getConstant(lhsValue)) {
      w.tightenInterval(rhsValue, Interval{*c, std::nullopt, false});
      return;
    }
    w.addDifferenceConstraint(lhsValue, rhsValue, 0);
    return;
  case llvm::CmpInst::ICMP_SGT:
  case llvm::CmpInst::ICMP_UGT:
    if (const auto c = getConstant(rhsValue)) {
      if (*c == std::numeric_limits<int64_t>::max())
        w.isBottom = true;
      else
        w.tightenInterval(lhsValue, Interval{*c + 1, std::nullopt, false});
      return;
    }
    if (const auto c = getConstant(lhsValue)) {
      if (*c == std::numeric_limits<int64_t>::min())
        w.isBottom = true;
      else
        w.tightenInterval(rhsValue, Interval{std::nullopt, *c - 1, false});
      return;
    }
    w.addDifferenceConstraint(rhsValue, lhsValue, -1);
    return;
  case llvm::CmpInst::ICMP_SGE:
  case llvm::CmpInst::ICMP_UGE:
    if (const auto c = getConstant(rhsValue)) {
      w.tightenInterval(lhsValue, Interval{*c, std::nullopt, false});
      return;
    }
    if (const auto c = getConstant(lhsValue)) {
      w.tightenInterval(rhsValue, Interval{std::nullopt, *c, false});
      return;
    }
    w.addDifferenceConstraint(rhsValue, lhsValue, 0);
    return;
  default:
    return;
  }
}

void refineConditionRec(ZoneTransferEnv &w, const llvm::Value *condition,
                        bool truthy, const HeapRegionOracle *oracle,
                        const llvm::DataLayout *dl, unsigned depth) {
  if (w.isBottom || !condition)
    return;
  if (const auto *constant = llvm::dyn_cast<llvm::ConstantInt>(condition)) {
    if ((!constant->isZero()) != truthy)
      w.isBottom = true;
    return;
  }
  if (const auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(condition)) {
    refineForPredicateInto(w, *cmp, truthy, oracle, dl);
    if (!w.isBottom &&
        !propagateComparison(
            *cmp, truthy,
            [&](const llvm::Value *v) { return w.queryInterval(v); },
            [&](const llvm::Value *v, const Interval &iv) {
              w.tightenInterval(v, iv);
              w.ensureClosedForVar(v);
              return !w.isBottom;
            })) {
      w.isBottom = true;
    }
    if (w.isBottom)
      return;
  } else if (const auto *bo = llvm::dyn_cast<llvm::BinaryOperator>(condition)) {
    if (bo->getType()->isIntegerTy(1) && depth < 8) {
      if (bo->getOpcode() == llvm::Instruction::And && truthy) {
        refineConditionRec(w, bo->getOperand(0), true, oracle, dl, depth + 1);
        refineConditionRec(w, bo->getOperand(1), true, oracle, dl, depth + 1);
        if (w.isBottom)
          return;
      } else if (bo->getOpcode() == llvm::Instruction::Or && !truthy) {
        refineConditionRec(w, bo->getOperand(0), false, oracle, dl, depth + 1);
        refineConditionRec(w, bo->getOperand(1), false, oracle, dl, depth + 1);
        if (w.isBottom)
          return;
      } else if (bo->getOpcode() == llvm::Instruction::Xor) {
        if (const auto *c0 =
                llvm::dyn_cast<llvm::ConstantInt>(bo->getOperand(0))) {
          if (c0->getBitWidth() == 1) {
            refineConditionRec(w, bo->getOperand(1),
                               c0->isOne() ? !truthy : truthy, oracle, dl,
                               depth + 1);
            if (w.isBottom)
              return;
          }
        } else if (const auto *c1 =
                       llvm::dyn_cast<llvm::ConstantInt>(bo->getOperand(1))) {
          if (c1->getBitWidth() == 1) {
            refineConditionRec(w, bo->getOperand(0),
                               c1->isOne() ? !truthy : truthy, oracle, dl,
                               depth + 1);
            if (w.isBottom)
              return;
          }
        }
      }
    }
  } else if (const auto *zext = llvm::dyn_cast<llvm::ZExtInst>(condition)) {
    if (zext->getSrcTy()->isIntegerTy(1) && depth < 8) {
      refineConditionRec(w, zext->getOperand(0), truthy, oracle, dl, depth + 1);
      if (!w.isBottom)
        w.tightenInterval(condition, Interval::point(truthy ? 1 : 0));
      return;
    }
  } else if (const auto *sext = llvm::dyn_cast<llvm::SExtInst>(condition)) {
    if (sext->getSrcTy()->isIntegerTy(1) && depth < 8) {
      refineConditionRec(w, sext->getOperand(0), truthy, oracle, dl, depth + 1);
      if (!w.isBottom)
        w.tightenInterval(condition, Interval::point(truthy ? -1 : 0));
      return;
    }
  }

  if (!truthy || condition->getType()->isIntegerTy(1)) {
    w.tightenInterval(condition, Interval::point(truthy ? 1 : 0));
    return;
  }
  const Interval cur = w.queryInterval(condition);
  if (cur.isPoint() && cur.lo && *cur.lo == 0)
    w.isBottom = true;
}

void refineForSwitchInto(const Transition &t, ZoneTransferEnv &w,
                         const llvm::SwitchInst &switchInst) {
  const Interval condition = w.queryInterval(switchInst.getCondition());
  if (w.isBottom)
    return;
  const llvm::BasicBlock *target = t.target;
  if (!target)
    return;

  if (switchInst.getDefaultDest() == target) {
    if (condition.isPoint() && condition.lo) {
      for (const auto &caseHandle : switchInst.cases()) {
        if (caseHandle.getCaseSuccessor() == target)
          continue;
        if (const auto val = getConstant(caseHandle.getCaseValue())) {
          if (*condition.lo == *val) {
            w.isBottom = true;
            return;
          }
        }
      }
    } else if (condition.lo && condition.hi &&
               static_cast<uint64_t>(*condition.hi) -
                       static_cast<uint64_t>(*condition.lo) <=
                   256) {
      std::vector<int64_t> nonDefaultVals;
      for (const auto &caseHandle : switchInst.cases()) {
        if (caseHandle.getCaseSuccessor() == target)
          continue;
        if (const auto val = getConstant(caseHandle.getCaseValue()))
          nonDefaultVals.push_back(*val);
      }
      if (!nonDefaultVals.empty()) {
        std::sort(nonDefaultVals.begin(), nonDefaultVals.end());
        nonDefaultVals.erase(
            std::unique(nonDefaultVals.begin(), nonDefaultVals.end()),
            nonDefaultVals.end());
        std::optional<int64_t> minMiss, maxMiss;
        for (int64_t v = *condition.lo;; ++v) {
          if (!std::binary_search(nonDefaultVals.begin(), nonDefaultVals.end(),
                                  v)) {
            if (!minMiss)
              minMiss = v;
            maxMiss = v;
          }
          if (v == *condition.hi)
            break;
        }
        if (!minMiss) {
          w.isBottom = true;
          return;
        }
        if (*minMiss != *condition.lo || *maxMiss != *condition.hi) {
          w.tightenInterval(switchInst.getCondition(),
                            Interval{*minMiss, *maxMiss, false});
        }
      }
    }
    return;
  }

  Interval hull = Interval::bottom();
  bool targetIsCase = false;
  bool hasPointMatch = false;
  for (const auto &caseHandle : switchInst.cases()) {
    if (caseHandle.getCaseSuccessor() != target)
      continue;
    targetIsCase = true;
    const auto val = getConstant(caseHandle.getCaseValue());
    if (!val)
      return;
    hull = hull.join(Interval::point(*val));
    if (condition.isPoint() && condition.lo && *condition.lo == *val)
      hasPointMatch = true;
  }
  if (!targetIsCase)
    return;
  if (condition.isPoint() && condition.lo && !hasPointMatch) {
    w.isBottom = true;
    return;
  }
  const Interval refined = condition.intersect(hull);
  if (refined.isBottom()) {
    w.isBottom = true;
    return;
  }
  w.tightenInterval(switchInst.getCondition(), refined);
}

bool resolveMemoryTargets(ZoneTransferEnv &out, const llvm::Function &F,
                          const llvm::DataLayout &dl,
                          const HeapRegionOracle *O,
                          const llvm::Instruction *ctxInst,
                          const llvm::Value *ptr, uint64_t accessBytes,
                          llvm::Type *accessType,
                          std::vector<RegionKey> &targetsOut) {
  if (!O)
    return false;
  const PointerAbstractValue pv = out.resolvePointer(ptr, O, &dl, &F);
  ResolvedAccess ra =
      O->resolveAccess(F, ctxInst, ptr, accessBytes, accessType);
  if (ra.kind == AccessResolutionKind::NullOnly || pv.isDefinitelyNull()) {
    targetsOut.clear();
    return true;
  }
  if (ra.kind == AccessResolutionKind::ExactTargets && !ra.targets.empty()) {
    targetsOut.reserve(ra.targets.size() * 2);
    for (RegionKey rk : ra.targets) {
      if (pv.kind == PointerAbstractValue::BaseKind::KnownSet &&
          !pv.regionIds.empty()) {
        uint32_t matchedRecent = 0;
        bool hasSummaryItself = pv.regionIds.count(rk.regionId) > 0;
        bool hasMultipleMatching = false;
        for (uint32_t prid : pv.regionIds) {
          if (const RegionMeta *rm = O->getRegionMeta(prid)) {
            if (rm->isRecentInstance &&
                rm->pairedSummaryRegionId == rk.regionId) {
              if (matchedRecent == 0)
                matchedRecent = prid;
              else
                hasMultipleMatching = true;
            }
          }
        }
        if (!hasSummaryItself && matchedRecent != 0 && !hasMultipleMatching) {
          const bool singleLiveRecent =
              (pv.regionIds.size() == 1 && !pv.mayBeNull &&
               *pv.regionIds.begin() == matchedRecent);
          rk.regionId = matchedRecent;
          if (rk.offset < 0 && singleLiveRecent && pv.offset.isPoint() &&
              pv.offset.lo && *pv.offset.lo >= 0 && accessBytes > 0) {
            rk.offset = *pv.offset.lo;
            rk.size = accessBytes;
          }
          rk.isSummary = (!singleLiveRecent || rk.offset < 0 || rk.size == 0);
          targetsOut.push_back(rk);
        } else {
          if (hasSummaryItself && rk.offset < 0 && pv.regionIds.size() == 1 &&
              !pv.mayBeNull && *pv.regionIds.begin() == rk.regionId &&
              pv.offset.isPoint() && pv.offset.lo && *pv.offset.lo >= 0 &&
              accessBytes > 0) {
            rk.offset = *pv.offset.lo;
            rk.size = accessBytes;
          }
          if (hasSummaryItself || matchedRecent == 0)
            targetsOut.push_back(rk);
          for (uint32_t prid : pv.regionIds) {
            if (const RegionMeta *rm = O->getRegionMeta(prid)) {
              if (rm->isRecentInstance &&
                  rm->pairedSummaryRegionId == rk.regionId) {
                RegionKey rkRecent = rk;
                rkRecent.regionId = prid;
                rkRecent.isSummary = true;
                targetsOut.push_back(rkRecent);
              }
            }
          }
        }
      } else {
        targetsOut.push_back(rk);
        if (auto rId = O->findRecentRegion(rk.regionId)) {
          RegionKey rkRecent = rk;
          rkRecent.regionId = *rId;
          rkRecent.isSummary = true;
          targetsOut.push_back(rkRecent);
        }
      }
    }
    return true;
  }
  if (pv.kind == PointerAbstractValue::BaseKind::KnownSet &&
      !pv.regionIds.empty()) {
    const bool singleBase = pv.regionIds.size() == 1 && !pv.mayBeNull;
    const bool constOff = pv.offset.isPoint() && pv.offset.lo &&
                          *pv.offset.lo >= 0 && accessBytes > 0;
    for (uint32_t rid : pv.regionIds) {
      const RegionMeta *rm = O->getRegionMeta(rid);
      RegionKey rk;
      rk.regionId = rid;
      if (singleBase && constOff) {
        rk.offset = *pv.offset.lo;
        rk.size = accessBytes;
        rk.isSummary = rm && rm->isRecentInstance
                           ? false
                           : !O->isSingleLiveObjectRegion(rid);
      } else {
        rk.offset = -1;
        rk.size = 0;
        rk.isSummary = true;
      }
      targetsOut.push_back(rk);
    }
    return true;
  }
  return false;
}

} // namespace

std::optional<int64_t> getConstant(const llvm::Value *V) {
  if (!V)
    return std::nullopt;
  if (const auto *CPN = llvm::dyn_cast<llvm::ConstantPointerNull>(V)) {
    if (CPN->getType()->getPointerAddressSpace() == 0)
      return int64_t{0};
    return std::nullopt;
  }
  const auto *C = llvm::dyn_cast<llvm::ConstantInt>(V);
  if (!C || C->getBitWidth() > 64)
    return std::nullopt;
  if (C->getBitWidth() == 1)
    return C->isZero() ? int64_t{0} : int64_t{1};
  return C->getSExtValue();
}

bool isFunctionLocalValue(const llvm::Function *F, const llvm::Value *v) {
  if (!F || !v)
    return false;
  if (const auto *I = llvm::dyn_cast<llvm::Instruction>(v))
    return I->getFunction() == F;
  if (const auto *A = llvm::dyn_cast<llvm::Argument>(v))
    return A->getParent() == F;
  if (const auto *BB = llvm::dyn_cast<llvm::BasicBlock>(v))
    return BB->getParent() == F;
  return false;
}

PointerAbstractValue
narrowPointerWithThresholds(const PointerAbstractValue &a,
                            const PointerAbstractValue &b,
                            const std::vector<int64_t> &thresholds) {
  if (a.isBottom() || b.isBottom())
    return PointerAbstractValue::bottom();
  PointerAbstractValue res = a.narrow(b);
  if (res.isBottom() || res.isDefinitelyNull())
    return res;
  res.offset = a.offset.narrowWithThresholds(b.offset, thresholds);
  res.allocBytes = a.allocBytes.narrowWithThresholds(b.allocBytes, thresholds);
  if (res.offset.isBottom() || res.allocBytes.isBottom())
    return res.mayBeNull ? PointerAbstractValue::nullPtr()
                         : PointerAbstractValue::bottom();
  return res;
}

PointerAbstractValue narrowDescendingPointer(const PointerAbstractValue &a,
                                             const PointerAbstractValue &b) {
  if (a.isBottom() || b.isBottom())
    return PointerAbstractValue::bottom();
  PointerAbstractValue res = a.narrow(b);
  if (res.isBottom() || res.isDefinitelyNull())
    return res;
  res.offset = a.offset.narrowDescending(b.offset);
  res.allocBytes = a.allocBytes.narrowDescending(b.allocBytes);
  if (res.offset.isBottom() || res.allocBytes.isBottom())
    return res.mayBeNull ? PointerAbstractValue::nullPtr()
                         : PointerAbstractValue::bottom();
  return res;
}

PointerAbstractValue resolvePointerBase(
    const llvm::Value *V, const HeapRegionOracle *oracle,
    const llvm::DataLayout *dl, const llvm::Function *F,
    llvm::function_ref<std::optional<PointerAbstractValue>(const llvm::Value *)>
        ptrLookup,
    llvm::function_ref<Interval(const llvm::Value *)> intLookup,
    llvm::function_ref<void(const llvm::Value *, PointerAbstractValue &)>
        intersectMatrix) {
  if (!dl && oracle)
    dl = &oracle->getDataLayout();
  if (!V || !V->getType()->isPointerTy())
    return PointerAbstractValue::top();
  if (const auto *CPN = llvm::dyn_cast<llvm::ConstantPointerNull>(V)) {
    if (CPN->getType()->getPointerAddressSpace() == 0)
      return PointerAbstractValue::nullPtr();
    return PointerAbstractValue::top();
  }
  if (auto opt = ptrLookup(V)) {
    PointerAbstractValue p = *opt;
    intersectMatrix(V, p);
    return p;
  }
  if (const auto *GV = llvm::dyn_cast<llvm::GlobalVariable>(V)) {
    const bool nullable = GV->hasExternalWeakLinkage();
    if (oracle && !GV->isDeclaration()) {
      std::optional<uint32_t> rid;
      if (F) {
        ResolvedAccess ra = oracle->resolveAccess(*F, nullptr, GV, 0, nullptr);
        if (ra.kind == AccessResolutionKind::ExactTargets &&
            ra.targets.size() == 1 && ra.targets.front().isValid()) {
          rid = ra.targets.front().regionId;
        }
      }
      if (!rid)
        rid = oracle->getGlobalRegionId(GV);
      if (rid) {
        Interval allocIv = Interval::top();
        if (auto sz = oracle->getConstantObjectSizeBytes(*rid)) {
          if (*sz <=
              static_cast<uint64_t>(std::numeric_limits<int64_t>::max()))
            allocIv = Interval::point(static_cast<int64_t>(*sz));
        }
        return PointerAbstractValue::singleton(*rid, Interval::point(0),
                                               allocIv, nullable);
      }
    }
    PointerAbstractValue p = PointerAbstractValue::top();
    p.mayBeNull = nullable;
    return p;
  }
  if (const auto *Fn = llvm::dyn_cast<llvm::Function>(V)) {
    PointerAbstractValue p = PointerAbstractValue::top();
    p.mayBeNull = Fn->hasExternalWeakLinkage();
    return p;
  }
  if (const auto *Arg = llvm::dyn_cast<llvm::Argument>(V)) {
    PointerAbstractValue p = PointerAbstractValue::top();
    p.mayBeNull =
        !(Arg->hasNonNullAttr() || Arg->getDereferenceableBytes() > 0);
    const uint64_t deref = Arg->getDereferenceableBytes();
    if (deref > 0 &&
        deref <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
      p.offset = Interval::point(0);
      p.allocBytes =
          Interval{static_cast<int64_t>(deref), std::nullopt, false};
    }
    intersectMatrix(V, p);
    return p;
  }
  if (const auto *CE = llvm::dyn_cast<llvm::ConstantExpr>(V)) {
    if (CE->getOpcode() == llvm::Instruction::BitCast) {
      return resolvePointerBase(CE->getOperand(0), oracle, dl, F, ptrLookup,
                                intLookup, intersectMatrix);
    }
    if (CE->getOpcode() == llvm::Instruction::AddrSpaceCast) {
      const auto *srcPT =
          llvm::dyn_cast<llvm::PointerType>(CE->getOperand(0)->getType());
      const auto *dstPT = llvm::dyn_cast<llvm::PointerType>(CE->getType());
      if (srcPT && dstPT && srcPT->getAddressSpace() == 0 &&
          dstPT->getAddressSpace() == 0) {
        return resolvePointerBase(CE->getOperand(0), oracle, dl, F, ptrLookup,
                                  intLookup, intersectMatrix);
      }
    }
    if (CE->getOpcode() == llvm::Instruction::GetElementPtr && dl) {
      const auto *GEP = llvm::cast<llvm::GEPOperator>(CE);
      PointerAbstractValue base = resolvePointerBase(
          GEP->getPointerOperand(), oracle, dl, F, ptrLookup, intLookup,
          intersectMatrix);
      if (base.isBottom())
        return base;
      const Interval delta = computeGepByteDelta(*GEP, *dl, intLookup);
      return addPointerOffset(base, delta, GEP->isInBounds());
    }
    if (CE->getOpcode() == llvm::Instruction::IntToPtr) {
      if (const auto *CI =
              llvm::dyn_cast<llvm::ConstantInt>(CE->getOperand(0))) {
        if (CI->isZero())
          return PointerAbstractValue::nullPtr();
        PointerAbstractValue p = PointerAbstractValue::top();
        p.mayBeNull = false;
        return p;
      }
    }
  }
  PointerAbstractValue p = PointerAbstractValue::top();
  intersectMatrix(V, p);
  return p;
}

void refineForConditionInto(ZoneTransferEnv &w, const llvm::Value *condition,
                            bool truthy, const HeapRegionOracle *oracle,
                            const llvm::DataLayout *dl) {
  refineConditionRec(w, condition, truthy, oracle, dl, 0);
}

void refineForTakenEdgeInto(const Transition &t, ZoneTransferEnv &w,
                            const HeapRegionOracle *oracle,
                            const llvm::DataLayout *dl) {
  if (w.isBottom || !t.source || t.stopBefore != nullptr ||
      !t.landsAtBlockEntry())
    return;
  const llvm::Instruction *terminator = t.source->getTerminator();
  if (const auto *branch = llvm::dyn_cast<llvm::BranchInst>(terminator)) {
    if (!branch->isConditional())
      return;
    if (branch->getSuccessor(0) == branch->getSuccessor(1)) {
      if (branch->getSuccessor(0) != t.target)
        w.isBottom = true;
      return;
    }
    if (branch->getSuccessor(0) == t.target)
      refineConditionRec(w, branch->getCondition(), true, oracle, dl, 0);
    else if (branch->getSuccessor(1) == t.target)
      refineConditionRec(w, branch->getCondition(), false, oracle, dl, 0);
    else
      w.isBottom = true;
    return;
  }
  if (const auto *switchInst = llvm::dyn_cast<llvm::SwitchInst>(terminator))
    refineForSwitchInto(t, w, *switchInst);
}

void applyIncomingPhisInto(const Transition &t, ZoneTransferEnv &w,
                           const HeapRegionOracle *oracle,
                           const llvm::DataLayout *dl) {
  if (w.isBottom || !t.source)
    return;
  const llvm::Function *F = t.source->getParent();
  if (!t.target) {
    if (t.stopBefore == nullptr && t.targetOrdinal == 0 && F && !F->empty()) {
      if (const auto *ret = llvm::dyn_cast_or_null<llvm::ReturnInst>(
              t.source->getTerminator())) {
        if (ret->getNumOperands() > 0) {
          const llvm::Value *retSlot = &F->getEntryBlock();
          const llvm::Value *retVal = ret->getReturnValue();
          if (retVal->getType()->isPointerTy()) {
            const PointerAbstractValue rp =
                w.resolvePointer(retVal, oracle, dl, F);
            w.onPtrCopy(retSlot, retVal, rp);
            if (w.isBottom)
              return;
            if (rp.isDefinitelyNull())
              w.assignConstant(retSlot, 0);
            else
              w.forgetVar(retSlot);
          } else {
            const Interval retIv = w.queryInterval(retVal);
            if (retIv.isBottom() || w.isBottom) {
              w.isBottom = true;
              return;
            }
            if (retVal && !llvm::isa<llvm::Constant>(retVal)) {
              w.assignCopy(retSlot, retVal);
              if (!w.isBottom && !retIv.isTop())
                w.tightenInterval(retSlot, retIv);
            } else if (!retIv.isTop()) {
              w.assignInterval(retSlot, retIv);
            } else {
              w.forgetVar(retSlot);
            }
          }
        }
      }
    }
    return;
  }
  if (!t.landsAtBlockEntry())
    return;

  struct PhiUpdate {
    const llvm::PHINode *phi;
    const llvm::Value *incoming;
    Interval interval;
    bool isPtr;
    PointerAbstractValue ptrVal;
  };
  std::vector<PhiUpdate> updates;
  const llvm::Function *targetF = t.target->getParent();
  for (const llvm::Instruction &I : *t.target) {
    const auto *phi = llvm::dyn_cast<llvm::PHINode>(&I);
    if (!phi)
      break;
    const llvm::Value *incoming = incomingValueForPredecessor(*phi, t.source);
    if (phi->getType()->isPointerTy()) {
      const PointerAbstractValue pv =
          w.resolvePointer(incoming, oracle, dl, targetF);
      if (pv.isBottom() || w.isBottom) {
        w.isBottom = true;
        return;
      }
      updates.push_back(PhiUpdate{
          phi, incoming,
          pv.isDefinitelyNull() ? Interval::point(0) : Interval::top(), true,
          pv});
    } else {
      const Interval incomingInterval = w.queryInterval(incoming);
      if (incomingInterval.isBottom() || w.isBottom) {
        w.isBottom = true;
        return;
      }
      updates.push_back(PhiUpdate{phi, incoming, incomingInterval, false,
                                  PointerAbstractValue::top()});
    }
  }
  if (updates.empty())
    return;

  std::unordered_set<const llvm::Value *> writtenPhis;
  for (const auto &upd : updates) {
    if (upd.phi != upd.incoming)
      writtenPhis.insert(upd.phi);
  }
  std::vector<const llvm::Value *> toStage;
  for (const auto &upd : updates) {
    if (!upd.isPtr && upd.phi != upd.incoming && upd.incoming &&
        !llvm::isa<llvm::Constant>(upd.incoming) &&
        writtenPhis.count(upd.incoming) != 0) {
      toStage.push_back(upd.incoming);
    }
  }
  std::sort(toStage.begin(), toStage.end());
  toStage.erase(std::unique(toStage.begin(), toStage.end()), toStage.end());

  struct StageToken {
    alignas(16) char byte = 0;
  };
  std::vector<StageToken> stageTokens(toStage.size());
  std::unordered_map<const llvm::Value *, const llvm::Value *> stagedMap;
  std::vector<const llvm::Value *> tempKeys;
  if (!toStage.empty()) {
    stagedMap.reserve(toStage.size());
    tempKeys.reserve(toStage.size());
    for (std::size_t k = 0; k < toStage.size(); ++k) {
      const llvm::Value *src = toStage[k];
      const llvm::Value *tmpKey =
          reinterpret_cast<const llvm::Value *>(&stageTokens[k]);
      w.assignOpaqueTempFrom(tmpKey, src);
      if (w.isBottom)
        return;
      stagedMap[src] = tmpKey;
      tempKeys.push_back(tmpKey);
    }
    for (const llvm::Value *dst : writtenPhis) {
      w.forgetVar(dst);
      if (w.isBottom)
        return;
    }
  }

  for (const auto &upd : updates) {
    if (upd.phi == upd.incoming) {
      if (!upd.isPtr && !upd.interval.isTop())
        w.tightenInterval(upd.phi, upd.interval);
      if (w.isBottom)
        return;
      continue;
    }
    if (upd.isPtr) {
      w.onPtrCopy(upd.phi, upd.incoming, upd.ptrVal);
      if (w.isBottom)
        return;
      if (upd.ptrVal.isDefinitelyNull())
        w.assignConstant(upd.phi, 0);
      else
        w.forgetVar(upd.phi);
    } else if (upd.incoming && !llvm::isa<llvm::Constant>(upd.incoming)) {
      auto sit = stagedMap.find(upd.incoming);
      if (sit != stagedMap.end())
        w.assignFromOpaqueTemp(upd.phi, sit->second, upd.interval);
      else
        w.assignCopy(upd.phi, upd.incoming);
      if (!w.isBottom && !upd.interval.isTop())
        w.tightenInterval(upd.phi, upd.interval);
    } else if (!upd.interval.isTop()) {
      w.assignInterval(upd.phi, upd.interval);
    } else {
      w.forgetVar(upd.phi);
    }
    if (w.isBottom)
      return;
  }

  for (const llvm::Value *tmpKey : tempKeys) {
    w.forgetOpaqueTemp(tmpKey);
    if (w.isBottom)
      return;
  }

  std::vector<std::pair<const llvm::Value *, int64_t>> pointIntPhis;
  for (const auto &upd : updates) {
    if (!upd.isPtr && upd.interval.isPoint() && upd.interval.lo)
      pointIntPhis.emplace_back(upd.phi, *upd.interval.lo);
  }
  if (pointIntPhis.size() >= 2 && pointIntPhis.size() <= 8) {
    const auto [basePhi, baseVal] = pointIntPhis.front();
    for (std::size_t k = 1; k < pointIntPhis.size(); ++k) {
      const auto [otherPhi, otherVal] = pointIntPhis[k];
      int64_t diff = 0;
      int64_t negDiff = 0;
      if (__builtin_sub_overflow(otherVal, baseVal, &diff) ||
          __builtin_sub_overflow(baseVal, otherVal, &negDiff))
        continue;
      w.addDifferenceConstraint(otherPhi, basePhi, diff);
      w.addDifferenceConstraint(basePhi, otherPhi, negDiff);
    }
  }
}

void applyBlockTransferInto(ZoneTransferEnv &out, llvm::BasicBlock *bb,
                            const llvm::Instruction *segmentStart,
                            const llvm::Instruction *stopBefore,
                            const HeapRegionOracle *O) {
  if (out.isBottom || !bb || !bb->getParent() || !bb->getParent()->getParent())
    return;
  const llvm::Function &F = *bb->getParent();
  const llvm::DataLayout &dl = F.getParent()->getDataLayout();

  auto applyCallEffect = [&](const llvm::CallBase &CB) {
    if (!O) {
      if (CB.getType()->isPointerTy())
        out.havocPtrVars(&CB);
      else if (CB.getType()->isIntegerTy() &&
               CB.getType()->getIntegerBitWidth() <= 64)
        out.forgetVar(&CB);
      return;
    }
    const CallModRefEffect eff = O->resolveModRef(CB);
    if (eff.modifiesUnknownMemory) {
      out.havocNonConfinedRegions(F, O);
      if (out.isBottom)
        return;
    } else if (!eff.modifiedRegions.empty()) {
      std::vector<RegionKey> expanded = eff.modifiedRegions;
      for (const RegionKey &mk : eff.modifiedRegions) {
        if (auto rId = O->findRecentRegion(mk.regionId))
          expanded.push_back(RegionKey{*rId, mk.offset, mk.size, true});
      }
      out.regionMemoryMap().havocRegions(expanded);
      out.pointerRegionMemoryMap().havocRegions(expanded);
      for (const RegionKey &mk : expanded) {
        out.zeroInitRegionSet().erase(mk.regionId);
        out.onRelaxOverlappingRegion(mk);
        if (out.isBottom)
          return;
      }
    }
    if (eff.updatesOptind && eff.optindRegion) {
      const Interval optIv{1, std::nullopt, false};
      out.onUpdateOptind(*eff.optindRegion, optIv);
    }
    if (CB.getType()->isPointerTy()) {
      if (eff.returnsFreshAllocation) {
        const auto ra = O->resolveAccess(F, &CB, &CB, 0, nullptr);
        std::optional<uint32_t> summaryId =
            O->getCanonicalAllocationRegionId(F, CB);
        if (!summaryId && ra.kind == AccessResolutionKind::ExactTargets &&
            ra.targets.size() == 1 && ra.targets.front().isValid())
          summaryId = ra.targets.front().regionId;
        uint32_t effectiveRid = 0;
        if (summaryId) {
          const bool needRecency =
              ra.kind != AccessResolutionKind::ExactTargets ||
              ra.targets.empty() || ra.targets.front().isSummary;
          if (needRecency) {
            const uint32_t recentId = O->getOrCreateRecentRegion(*summaryId);
            if (recentId != 0) {
              out.foldRecencyRegion(*summaryId, recentId);
              if (out.isBottom)
                return;
              effectiveRid = recentId;
            } else {
              effectiveRid = *summaryId;
            }
          } else {
            effectiveRid = *summaryId;
          }
          out.havocRegionId(effectiveRid);
          if (out.isBottom)
            return;
          if (eff.returnsZeroInitialized) {
            out.zeroInitRegionSet().insert(effectiveRid);
            out.regionMemoryMap().setSmashed(effectiveRid, Interval::point(0),
                                             0);
            out.pointerRegionMemoryMap().setSmashed(
                effectiveRid, PointerAbstractValue::nullPtr(), 0);
          }
        }
        Interval allocIv = Interval::top();
        const llvm::Value *directSzVar = nullptr;
        if (eff.freshAllocSizeBytes.has_value() &&
            *eff.freshAllocSizeBytes <=
                static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
          allocIv =
              Interval::point(static_cast<int64_t>(*eff.freshAllocSizeBytes));
        } else {
          auto bindSizeArg = [&](unsigned idx) {
            if (idx >= CB.arg_size())
              return;
            const llvm::Value *v = CB.getArgOperand(idx);
            if (!v->getType()->isIntegerTy() ||
                v->getType()->getIntegerBitWidth() > 64)
              return;
            const Interval iv = out.queryInterval(v);
            if (!iv.isBottom() && iv.lo && *iv.lo >= 0) {
              allocIv = iv;
              if (!llvm::isa<llvm::Constant>(v))
                directSzVar = v;
            }
          };
          const DynamicAllocSizeArgs args = O->getDynamicAllocSizeArgs(CB);
          if (args.countArgIdx >= 0 && args.sizeArgIdx >= 0 &&
              static_cast<unsigned>(args.countArgIdx) < CB.arg_size() &&
              static_cast<unsigned>(args.sizeArgIdx) < CB.arg_size()) {
            const llvm::Value *v0 =
                CB.getArgOperand(static_cast<unsigned>(args.countArgIdx));
            const llvm::Value *v1 =
                CB.getArgOperand(static_cast<unsigned>(args.sizeArgIdx));
            const Interval a0 = out.queryInterval(v0);
            const Interval a1 = out.queryInterval(v1);
            if (!a0.isBottom() && a0.lo && *a0.lo >= 0 && !a1.isBottom() &&
                a1.lo && *a1.lo >= 0) {
              allocIv = a0.multiply(a1);
              if (a1.isPoint() && a1.lo && *a1.lo == 1 &&
                  !llvm::isa<llvm::Constant>(v0))
                directSzVar = v0;
              else if (a0.isPoint() && a0.lo && *a0.lo == 1 &&
                       !llvm::isa<llvm::Constant>(v1))
                directSzVar = v1;
            }
          } else if (args.sizeArgIdx >= 0) {
            bindSizeArg(static_cast<unsigned>(args.sizeArgIdx));
          }
        }
        const PointerObjectFacts pof = O->getPointerObjectFacts(F, &CB);
        const PointerAbstractValue pv = PointerAbstractValue::singleton(
            effectiveRid, Interval::point(0), allocIv, pof.mayBeNull);
        out.onFreshAllocResult(&CB, pv, allocIv, directSzVar);
      } else if (eff.returnsAliasToArg0 && CB.arg_size() >= 1) {
        const llvm::Value *arg0 = CB.getArgOperand(0);
        PointerAbstractValue pv = out.resolvePointer(arg0, O, &dl, &F);
        const PointerObjectFacts pof = O->getPointerObjectFacts(F, &CB);
        if (!pv.isBottom()) {
          if (eff.returnsAliasSubpointer && !pv.isDefinitelyNull())
            pv.offset = pv.offset.add(Interval{0, std::nullopt, false});
          if (eff.returnsArg0OrNull) {
            if (!pv.isDefinitelyNull())
              pv.mayBeNull = pof.mayBeNull;
          } else if (!pof.mayBeNull) {
            pv.mayBeNull = false;
          }
        }
        out.onPtrCopy(&CB, eff.returnsAliasSubpointer ? nullptr : arg0, pv);
      } else {
        const PointerObjectFacts pof = O->getPointerObjectFacts(F, &CB);
        PointerAbstractValue pv = PointerAbstractValue::top();
        pv.mayBeNull = pof.mayBeNull;
        out.onPtrCopy(&CB, nullptr, pv);
      }
    } else if (CB.getType()->isIntegerTy() &&
               CB.getType()->getIntegerBitWidth() <= 64) {
      Interval retIv = Interval::top();
      if (eff.returnIntMin.has_value())
        retIv.lo = *eff.returnIntMin;
      if (eff.returnIntMax.has_value())
        retIv.hi = *eff.returnIntMax;
      if (eff.returnIntMaxArgIdx >= 0 &&
          static_cast<unsigned>(eff.returnIntMaxArgIdx) < CB.arg_size()) {
        const Interval argIv = out.queryInterval(
            CB.getArgOperand(static_cast<unsigned>(eff.returnIntMaxArgIdx)));
        if (!argIv.isBottom() && argIv.lo && *argIv.lo >= 0 && argIv.hi)
          retIv.hi = retIv.hi ? std::min(*retIv.hi, *argIv.hi) : argIv.hi;
      }
      out.assignInterval(&CB, retIv);
    }
  };

  for (llvm::BasicBlock::const_iterator it = segmentBegin(bb, segmentStart),
                                        end = bb->end();
       it != end; ++it) {
    const llvm::Instruction &I = *it;
    if (&I == stopBefore || I.isTerminator())
      break;
    out.beforeInstruction();
    if (out.isBottom)
      return;
    if (needsConservativeMemoryHavoc(I, O != nullptr))
      out.havocAllMemory();
    if (out.isBottom)
      return;

    if (I.getType()->isVoidTy()) {
      if (O && llvm::isa<llvm::StoreInst>(&I)) {
        const auto *SI = llvm::cast<llvm::StoreInst>(&I);
        const llvm::Value *ptr = SI->getPointerOperand();
        const llvm::Value *valOp = SI->getValueOperand();
        llvm::Type *valTy = valOp->getType();
        const auto ts = dl.getTypeStoreSize(valTy);
        if (ts.isScalable()) {
          out.havocNonConfinedRegions(F, O);
          if (out.isBottom)
            return;
        } else {
          std::vector<RegionKey> targets;
          if (!resolveMemoryTargets(out, F, dl, O, &I, ptr, ts.getFixedSize(),
                                    valTy, targets)) {
            out.havocNonConfinedRegions(F, O);
            if (out.isBottom)
              return;
          } else {
            Interval valIv = Interval::top();
            PointerAbstractValue pvStore = PointerAbstractValue::top();
            bool storeNullPtr = false;
            if (!SI->isVolatile()) {
              if (valTy->isIntegerTy()) {
                valIv = out.queryInterval(valOp);
              } else if (valTy->isPointerTy()) {
                pvStore = out.resolvePointer(valOp, O, &dl, &F);
                if (pvStore.isDefinitelyNull()) {
                  valIv = Interval::point(0);
                  storeNullPtr = true;
                }
              }
            }
            if (out.isBottom || valIv.isBottom() || pvStore.isBottom()) {
              out.isBottom = true;
              return;
            }
            if (targets.size() == 1 && targets.front().isSingletonScalar()) {
              const RegionKey &k = targets.front();
              out.zeroInitRegionSet().erase(k.regionId);
              out.onRelaxOverlappingRegion(k);
              if (out.isBottom)
                return;
              if (!SI->isVolatile() && valTy->isPointerTy()) {
                out.pointerRegionMemoryMap().strongUpdate(k, pvStore);
                if (storeNullPtr)
                  out.onStoreNullPtr(k, valIv);
                else
                  out.regionMemoryMap().havocRegions(targets);
              } else if (!SI->isVolatile() && valTy->isIntegerTy()) {
                out.pointerRegionMemoryMap().havocRegions(targets);
                out.onStoreScalarSingleton(k, valOp, valIv);
              } else {
                out.regionMemoryMap().havocRegions(targets);
                out.pointerRegionMemoryMap().havocRegions(targets);
              }
            } else if (!targets.empty()) {
              if (!SI->isVolatile() && valTy->isPointerTy()) {
                for (const RegionKey &rk : targets) {
                  out.zeroInitRegionSet().erase(rk.regionId);
                  out.onRelaxOverlappingRegion(rk);
                  if (out.isBottom)
                    return;
                }
                out.pointerRegionMemoryMap().store(targets, pvStore);
                if (storeNullPtr)
                  out.regionMemoryMap().store(targets, valIv);
                else
                  out.regionMemoryMap().havocRegions(targets);
              } else if (!SI->isVolatile() && valTy->isIntegerTy()) {
                std::vector<Interval> oldVals;
                oldVals.reserve(targets.size());
                for (const RegionKey &rk : targets) {
                  oldVals.push_back(out.lookupRegionCell(rk));
                  if (out.isBottom)
                    return;
                }
                out.pointerRegionMemoryMap().havocRegions(targets);
                for (std::size_t ti = 0; ti < targets.size(); ++ti) {
                  const RegionKey &rk = targets[ti];
                  out.zeroInitRegionSet().erase(rk.regionId);
                  out.onRelaxOverlappingRegion(rk);
                  if (out.isBottom)
                    return;
                  const Interval &oldIv = oldVals[ti];
                  if (oldIv.isTop()) {
                    out.regionMemoryMap().weakUpdate(rk, valIv);
                  } else {
                    const Interval joined = oldIv.join(valIv);
                    out.regionMemoryMap().weakUpdate(rk, joined);
                    if (out.regionMemoryMap().lookup(rk).isTop() &&
                        !joined.isTop() && rk.isValid())
                      out.regionMemoryMap().strongUpdate(rk, joined);
                  }
                }
              } else {
                for (const RegionKey &rk : targets) {
                  out.zeroInitRegionSet().erase(rk.regionId);
                  out.onRelaxOverlappingRegion(rk);
                  if (out.isBottom)
                    return;
                }
                out.regionMemoryMap().havocRegions(targets);
                out.pointerRegionMemoryMap().havocRegions(targets);
              }
            }
          }
        }
      } else if (const auto *MSI = llvm::dyn_cast<llvm::MemSetInst>(&I)) {
        if (O) {
          const llvm::Value *dst = MSI->getRawDest();
          const PointerAbstractValue dstPtr =
              out.resolvePointer(dst, O, &dl, &F);
          std::vector<RegionKey> targets;
          if (!resolveMemoryTargets(out, F, dl, O, &I, dst, 0, nullptr,
                                    targets)) {
            out.havocNonConfinedRegions(F, O);
            if (out.isBottom)
              return;
          } else {
            for (const RegionKey &rk : targets) {
              out.havocRegionId(rk.regionId);
              if (out.isBottom)
                return;
            }
            std::optional<uint32_t> smashRid;
            if (targets.size() == 1 && targets.front().isValid() &&
                !dstPtr.mayBeNull)
              smashRid = targets.front().regionId;
            if (smashRid && O->isSingleLiveObjectRegion(*smashRid)) {
              std::optional<int64_t> maxObjBytes;
              if (auto sz = O->getConstantObjectSizeBytes(*smashRid)) {
                if (*sz <=
                    static_cast<uint64_t>(std::numeric_limits<int64_t>::max()))
                  maxObjBytes = static_cast<int64_t>(*sz);
              } else if (dstPtr.allocBytes.lo && dstPtr.allocBytes.hi &&
                         *dstPtr.allocBytes.lo >= 0) {
                maxObjBytes = *dstPtr.allocBytes.hi;
              }
              const bool offIsZero =
                  (dstPtr.offset.isPoint() && dstPtr.offset.lo &&
                   *dstPtr.offset.lo == 0);
              const Interval lenIv = out.queryInterval(MSI->getLength());
              if (offIsZero && maxObjBytes && lenIv.lo &&
                  *lenIv.lo >= *maxObjBytes) {
                Interval byteIv = out.queryInterval(MSI->getValue());
                if (!byteIv.isBottom() && !byteIv.isTop()) {
                  if (byteIv.isPoint() && byteIv.lo) {
                    const uint64_t u =
                        static_cast<uint64_t>(*byteIv.lo) & 0xffU;
                    const int64_t s8 = (u & 0x80U)
                                           ? static_cast<int64_t>(u | ~0xffULL)
                                           : static_cast<int64_t>(u);
                    byteIv = Interval::point(s8);
                  } else if (!byteIv.lo || !byteIv.hi || *byteIv.lo < -128 ||
                             *byteIv.hi > 127) {
                    byteIv = Interval{-128, 127, false};
                  }
                  if (byteIv.isPoint() && byteIv.lo && *byteIv.lo == 0) {
                    out.regionMemoryMap().setSmashed(*smashRid,
                                                     Interval::point(0), 0);
                    out.zeroInitRegionSet().insert(*smashRid);
                    out.pointerRegionMemoryMap().setSmashed(
                        *smashRid, PointerAbstractValue::nullPtr(), 0);
                  } else {
                    out.regionMemoryMap().setSmashed(*smashRid, byteIv, 1);
                  }
                }
              }
            }
          }
        }
      } else if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
        const llvm::Value *calleeOp =
            CB->getCalledOperand() ? CB->getCalledOperand()->stripPointerCasts()
                                   : nullptr;
        const auto *callee = llvm::dyn_cast_or_null<llvm::Function>(calleeOp);
        bool isAssume = false;
        if (callee) {
          llvm::StringRef cname = callee->getName();
          if ((cname == "llvm.assume" || cname == "__VERIFIER_assume" ||
               cname == "__CPROVER_assume") &&
              CB->arg_size() >= 1) {
            isAssume = true;
            refineConditionRec(out, CB->getArgOperand(0), true, O, &dl, 0);
            if (out.isBottom)
              return;
          }
        }
        if (!isAssume) {
          applyCallEffect(*CB);
          if (out.isBottom)
            return;
        }
      }
      continue;
    }

    if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
      applyCallEffect(*CB);
      if (out.isBottom)
        return;
      if (CB->getType()->isPointerTy()) {
        out.forgetVar(&I);
        continue;
      }
      if (CB->getType()->isIntegerTy() &&
          CB->getType()->getIntegerBitWidth() <= 64)
        continue;
    }
    if (!I.getType()->isIntegerTy() && !I.getType()->isPointerTy())
      continue;

    const llvm::Value *res = &I;
    if (const auto *AI = llvm::dyn_cast<llvm::AllocaInst>(&I)) {
      out.forgetVar(res);
      Interval allocIv = Interval::top();
      const llvm::Value *dynByteVar = nullptr;
      if (AI->getAllocatedType() && AI->getAllocatedType()->isSized()) {
        const auto ts = dl.getTypeAllocSize(AI->getAllocatedType());
        if (!ts.isScalable() &&
            ts.getFixedSize() <=
                static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
          const uint64_t elemSz = ts.getFixedSize();
          if (!AI->isArrayAllocation()) {
            allocIv = Interval::point(static_cast<int64_t>(elemSz));
          } else {
            const Interval cnt = out.queryInterval(AI->getArraySize());
            if (!cnt.isBottom() && cnt.lo && *cnt.lo >= 0) {
              allocIv =
                  cnt.multiply(Interval::point(static_cast<int64_t>(elemSz)));
              if (elemSz == 1 &&
                  !llvm::isa<llvm::Constant>(AI->getArraySize()))
                dynByteVar = AI->getArraySize();
            }
          }
        }
      }
      uint32_t effectiveRid = 0;
      if (O) {
        ResolvedAccess ra = O->resolveAccess(F, &I, &I, 0, nullptr);
        std::optional<uint32_t> summaryId =
            O->getCanonicalAllocationRegionId(F, *AI);
        if (!summaryId && ra.kind == AccessResolutionKind::ExactTargets &&
            !ra.targets.empty())
          summaryId = ra.targets.front().regionId;
        if (summaryId) {
          const bool needRecency =
              !AI->isStaticAlloca() &&
              (ra.targets.empty() || ra.targets.front().isSummary);
          if (needRecency) {
            const uint32_t recentId = O->getOrCreateRecentRegion(*summaryId);
            if (recentId != 0) {
              out.foldRecencyRegion(*summaryId, recentId);
              if (out.isBottom)
                return;
              effectiveRid = recentId;
            } else {
              effectiveRid = *summaryId;
            }
          } else {
            effectiveRid = *summaryId;
          }
          out.havocRegionId(effectiveRid);
          if (out.isBottom)
            return;
        }
      }
      const PointerAbstractValue pv = PointerAbstractValue::singleton(
          effectiveRid, Interval::point(0), allocIv, /*nullable=*/false);
      out.onAllocaResult(res, pv, allocIv, dynByteVar);
      continue;
    }

    if (const auto *LI = llvm::dyn_cast<llvm::LoadInst>(&I)) {
      const auto ts = dl.getTypeStoreSize(LI->getType());
      if (LI->getType()->isPointerTy()) {
        PointerAbstractValue ptrLoaded = PointerAbstractValue::top();
        if (O && !LI->isVolatile() && !ts.isScalable()) {
          std::vector<RegionKey> targets;
          if (resolveMemoryTargets(out, F, dl, O, &I, LI->getPointerOperand(),
                                   ts.getFixedSize(), LI->getType(),
                                   targets) &&
              !targets.empty()) {
            bool hasFirst = false;
            for (const RegionKey &k : targets) {
              if (!k.isValid()) {
                ptrLoaded = PointerAbstractValue::top();
                break;
              }
              PointerAbstractValue pv = out.pointerRegionMemoryMap().lookup(k);
              if (pv.isTop()) {
                if (out.zeroInitRegionSet().count(k.regionId) != 0) {
                  pv = PointerAbstractValue::nullPtr();
                } else if (k.offset >= 0 && k.size > 0) {
                  if (auto init = O->lookupGlobalInitForRegion(
                          k, /*atProgramEntry=*/false, LI->getType())) {
                    if (init->kind == ConstantScalarInit::Kind::NullPointer) {
                      pv = PointerAbstractValue::nullPtr();
                    } else if (init->kind ==
                                   ConstantScalarInit::Kind::Pointer &&
                               init->ptrTarget) {
                      pv = out.resolvePointer(init->ptrTarget, O, &dl, &F);
                    }
                  }
                }
              }
              ptrLoaded = hasFirst ? ptrLoaded.join(pv) : pv;
              hasFirst = true;
              if (ptrLoaded.isTop())
                break;
            }
          }
        }
        out.onPtrCopy(res, nullptr, ptrLoaded);
        if (out.isBottom)
          return;
        if (ptrLoaded.isDefinitelyNull())
          out.assignConstant(res, 0);
        else
          out.forgetVar(res);
        continue;
      }
      if (auto value = invariantScalar(O, *LI)) {
        out.assignInterval(res, Interval::point(*value));
        continue;
      }
      if (!O || LI->isVolatile() || ts.isScalable()) {
        out.forgetVar(res);
        continue;
      }
      std::vector<RegionKey> targets;
      if (!resolveMemoryTargets(out, F, dl, O, &I, LI->getPointerOperand(),
                                ts.getFixedSize(), LI->getType(), targets) ||
          targets.empty()) {
        out.forgetVar(res);
        continue;
      }
      auto lookupKeyWithFallback = [&](const RegionKey &k) -> Interval {
        if (!k.isValid())
          return Interval::top();
        Interval v = out.lookupRegionCell(k);
        if (out.isBottom || v.isBottom())
          return v;
        if (v.isTop()) {
          if (out.zeroInitRegionSet().count(k.regionId) != 0) {
            v = Interval::point(0);
          } else if (k.offset >= 0 && k.size > 0) {
            if (auto init = O->lookupGlobalInitForRegion(
                    k, /*atProgramEntry=*/false, LI->getType())) {
              if (init->kind == ConstantScalarInit::Kind::NullPointer) {
                v = Interval::point(0);
              } else if (init->kind == ConstantScalarInit::Kind::Integer &&
                         init->intVal.getBitWidth() <= 64) {
                v = Interval::point(
                    init->intVal.getBitWidth() == 1
                        ? (init->intVal.isZero() ? int64_t{0} : int64_t{1})
                        : init->intVal.getSExtValue());
              }
            }
          }
          if (v.isTop() && I.getType()->isIntegerTy()) {
            if (auto arrRange = O->lookupConstantGlobalArrayRange(
                    k.regionId, LI->getType()))
              v = Interval{arrRange->first, arrRange->second, false};
          }
        }
        return v;
      };
      if (targets.size() == 1 && targets.front().isSingletonScalar() &&
          I.getType()->isIntegerTy()) {
        const RegionKey &k = targets.front();
        const Interval lv = lookupKeyWithFallback(k);
        if (out.isBottom)
          return;
        out.onLoadScalarSingleton(res, k, lv);
        if (const auto *name = singletonLoadSource(O, *LI)) {
          if (auto value = getConstant(name))
            out.tightenInterval(res, Interval::point(*value));
          else {
            out.addDifferenceConstraint(res, name, 0);
            out.addDifferenceConstraint(name, res, 0);
          }
        }
      } else {
        Interval loadVal = Interval::bottom();
        bool hasFirst = false;
        for (const RegionKey &k : targets) {
          Interval v = lookupKeyWithFallback(k);
          if (out.isBottom)
            return;
          loadVal = hasFirst ? loadVal.join(v) : v;
          hasFirst = true;
          if (loadVal.isTop())
            break;
        }
        out.assignInterval(res, hasFirst ? loadVal : Interval::top());
      }
      continue;
    }

    if (const auto *GEP = llvm::dyn_cast<llvm::GetElementPtrInst>(&I)) {
      const PointerAbstractValue basePtr =
          out.resolvePointer(GEP->getPointerOperand(), O, &dl, &F);
      const Interval delta = computeGepByteDelta(
          *llvm::cast<llvm::GEPOperator>(GEP), dl,
          [&](const llvm::Value *idx) { return out.queryInterval(idx); });
      if (out.isBottom || basePtr.isBottom() || delta.isBottom()) {
        out.isBottom = true;
        return;
      }
      const PointerAbstractValue gepPtr =
          addPointerOffset(basePtr, delta, GEP->isInBounds());
      out.onGepResult(res, *GEP, basePtr, delta, gepPtr, dl);
      continue;
    }

    switch (I.getOpcode()) {
    case llvm::Instruction::PHI:
      out.forgetVar(res);
      if (I.getType()->isPointerTy()) {
        const auto *Phi = llvm::cast<llvm::PHINode>(&I);
        PointerAbstractValue acc = PointerAbstractValue::bottom();
        for (unsigned pi = 0, pe = Phi->getNumIncomingValues(); pi < pe; ++pi) {
          PointerAbstractValue pv =
              out.resolvePointer(Phi->getIncomingValue(pi), O, &dl, &F);
          acc = acc.isBottom() ? pv : acc.join(pv);
        }
        out.onPtrCopy(res, nullptr,
                      acc.isBottom() ? PointerAbstractValue::top() : acc);
      }
      break;

    case llvm::Instruction::Select: {
      const Interval cond = out.queryInterval(I.getOperand(0));
      if (I.getType()->isPointerTy()) {
        const PointerAbstractValue tp =
            out.resolvePointer(I.getOperand(1), O, &dl, &F);
        const PointerAbstractValue fp =
            out.resolvePointer(I.getOperand(2), O, &dl, &F);
        if (out.isBottom || (tp.isBottom() && fp.isBottom())) {
          out.isBottom = true;
          return;
        }
        PointerAbstractValue chosen = PointerAbstractValue::top();
        const llvm::Value *srcCopy = nullptr;
        if (!cond.isBottom() && !cond.containsZero()) {
          chosen = tp;
          srcCopy = I.getOperand(1);
        } else if (cond.isPoint() && cond.lo && *cond.lo == 0) {
          chosen = fp;
          srcCopy = I.getOperand(2);
        } else {
          chosen = tp.join(fp);
        }
        out.onPtrCopy(res, srcCopy, chosen);
        if (out.isBottom)
          return;
        if (chosen.isDefinitelyNull())
          out.assignConstant(res, 0);
        else
          out.forgetVar(res);
        break;
      }
      const Interval trueVal = out.queryInterval(I.getOperand(1));
      const Interval falseVal = out.queryInterval(I.getOperand(2));
      if (out.isBottom || (trueVal.isBottom() && falseVal.isBottom())) {
        out.isBottom = true;
        return;
      }
      if (!cond.isBottom() && !cond.containsZero()) {
        out.assignCopy(res, I.getOperand(1));
        if (!out.isBottom && !trueVal.isTop())
          out.tightenInterval(res, trueVal);
      } else if (cond.isPoint() && cond.lo && *cond.lo == 0) {
        out.assignCopy(res, I.getOperand(2));
        if (!out.isBottom && !falseVal.isTop())
          out.tightenInterval(res, falseVal);
      } else if (I.getOperand(1) == I.getOperand(2) &&
                 !llvm::isa<llvm::UndefValue>(I.getOperand(1)) &&
                 !llvm::isa<llvm::PoisonValue>(I.getOperand(1))) {
        out.assignCopy(res, I.getOperand(1));
        if (!out.isBottom && !trueVal.isTop())
          out.tightenInterval(res, trueVal);
      } else {
        out.assignInterval(res, trueVal.join(falseVal));
      }
      break;
    }

    case llvm::Instruction::ICmp: {
      const auto *Cmp = llvm::cast<llvm::ICmpInst>(&I);
      const llvm::Value *lhsOp = Cmp->getOperand(0);
      const llvm::Value *rhsOp = Cmp->getOperand(1);
      Interval L = out.queryInterval(lhsOp);
      Interval R = out.queryInterval(rhsOp);
      if (out.isBottom || L.isBottom() || R.isBottom()) {
        out.isBottom = true;
        return;
      }
      const unsigned opBw = lhsOp->getType()->isIntegerTy()
                                ? lhsOp->getType()->getIntegerBitWidth()
                                : 0;
      const auto pred = Cmp->getPredicate();
      Interval cmpRes{0, 1, false};

      std::optional<int64_t> upperLMinusR;
      std::optional<int64_t> upperRMinusL;
      if (lhsOp == rhsOp && !llvm::isa<llvm::UndefValue>(lhsOp) &&
          !llvm::isa<llvm::PoisonValue>(lhsOp)) {
        upperLMinusR = 0;
        upperRMinusL = 0;
      } else {
        upperLMinusR = out.queryDiffBound(lhsOp, rhsOp);
        upperRMinusL = out.queryDiffBound(rhsOp, lhsOp);
      }
      const bool relLt = upperLMinusR && *upperLMinusR <= -1;
      const bool relLe = upperLMinusR && *upperLMinusR <= 0;
      const bool relGt = upperRMinusL && *upperRMinusL <= -1;
      const bool relGe = upperRMinusL && *upperRMinusL <= 0;

      switch (pred) {
      case llvm::CmpInst::ICMP_EQ:
        if ((L.isPoint() && R.isPoint() && *L.lo == *R.lo) || (relLe && relGe))
          cmpRes = Interval::point(1);
        else if (L.intersect(R).isBottom() || relLt || relGt)
          cmpRes = Interval::point(0);
        break;
      case llvm::CmpInst::ICMP_NE:
        if ((L.isPoint() && R.isPoint() && *L.lo == *R.lo) || (relLe && relGe))
          cmpRes = Interval::point(0);
        else if (L.intersect(R).isBottom() || relLt || relGt)
          cmpRes = Interval::point(1);
        break;
      case llvm::CmpInst::ICMP_SLT:
      case llvm::CmpInst::ICMP_SLE:
      case llvm::CmpInst::ICMP_SGT:
      case llvm::CmpInst::ICMP_SGE: {
        if (opBw == 1) {
          auto normI1 = [](const Interval &iv) -> Interval {
            if (iv.isPoint() && iv.lo)
              return Interval::point((*iv.lo & 1) ? -1 : 0);
            return Interval{-1, 0, false};
          };
          L = normI1(L);
          R = normI1(R);
        }
        if (L.hi && R.lo) {
          if (pred == llvm::CmpInst::ICMP_SLT && *L.hi < *R.lo)
            cmpRes = Interval::point(1);
          else if (pred == llvm::CmpInst::ICMP_SLE && *L.hi <= *R.lo)
            cmpRes = Interval::point(1);
          else if (pred == llvm::CmpInst::ICMP_SGT && *L.hi <= *R.lo)
            cmpRes = Interval::point(0);
          else if (pred == llvm::CmpInst::ICMP_SGE && *L.hi < *R.lo)
            cmpRes = Interval::point(0);
        }
        if (!cmpRes.isPoint() && L.lo && R.hi) {
          if (pred == llvm::CmpInst::ICMP_SGT && *L.lo > *R.hi)
            cmpRes = Interval::point(1);
          else if (pred == llvm::CmpInst::ICMP_SGE && *L.lo >= *R.hi)
            cmpRes = Interval::point(1);
          else if (pred == llvm::CmpInst::ICMP_SLT && *L.lo >= *R.hi)
            cmpRes = Interval::point(0);
          else if (pred == llvm::CmpInst::ICMP_SLE && *L.lo > *R.hi)
            cmpRes = Interval::point(0);
        }
        if (!cmpRes.isPoint() && opBw != 1) {
          if (pred == llvm::CmpInst::ICMP_SLT)
            cmpRes = relLt ? Interval::point(1)
                           : (relGe ? Interval::point(0) : cmpRes);
          else if (pred == llvm::CmpInst::ICMP_SLE)
            cmpRes = relLe ? Interval::point(1)
                           : (relGt ? Interval::point(0) : cmpRes);
          else if (pred == llvm::CmpInst::ICMP_SGT)
            cmpRes = relGt ? Interval::point(1)
                           : (relLe ? Interval::point(0) : cmpRes);
          else if (pred == llvm::CmpInst::ICMP_SGE)
            cmpRes = relGe ? Interval::point(1)
                           : (relLt ? Interval::point(0) : cmpRes);
        }
        break;
      }
      case llvm::CmpInst::ICMP_ULT:
      case llvm::CmpInst::ICMP_ULE:
      case llvm::CmpInst::ICMP_UGT:
      case llvm::CmpInst::ICMP_UGE: {
        const bool bothNonNeg = L.lo && *L.lo >= 0 && R.lo && *R.lo >= 0;
        const bool bothNeg =
            (opBw != 1) && L.hi && *L.hi < 0 && R.hi && *R.hi < 0;
        const bool lhsNonNegRhsNeg =
            (opBw != 1) && L.lo && *L.lo >= 0 && R.hi && *R.hi < 0;
        const bool lhsNegRhsNonNeg =
            (opBw != 1) && L.hi && *L.hi < 0 && R.lo && *R.lo >= 0;
        if (lhsNonNegRhsNeg) {
          cmpRes = Interval::point((pred == llvm::CmpInst::ICMP_ULT ||
                                    pred == llvm::CmpInst::ICMP_ULE)
                                       ? 1
                                       : 0);
        } else if (lhsNegRhsNonNeg) {
          cmpRes = Interval::point((pred == llvm::CmpInst::ICMP_UGT ||
                                    pred == llvm::CmpInst::ICMP_UGE)
                                       ? 1
                                       : 0);
        } else if (bothNonNeg || bothNeg) {
          if (L.hi && R.lo) {
            if (pred == llvm::CmpInst::ICMP_ULT && *L.hi < *R.lo)
              cmpRes = Interval::point(1);
            else if (pred == llvm::CmpInst::ICMP_ULE && *L.hi <= *R.lo)
              cmpRes = Interval::point(1);
            else if (pred == llvm::CmpInst::ICMP_UGT && *L.hi <= *R.lo)
              cmpRes = Interval::point(0);
            else if (pred == llvm::CmpInst::ICMP_UGE && *L.hi < *R.lo)
              cmpRes = Interval::point(0);
          }
          if (!cmpRes.isPoint() && L.lo && R.hi) {
            if (pred == llvm::CmpInst::ICMP_UGT && *L.lo > *R.hi)
              cmpRes = Interval::point(1);
            else if (pred == llvm::CmpInst::ICMP_UGE && *L.lo >= *R.hi)
              cmpRes = Interval::point(1);
            else if (pred == llvm::CmpInst::ICMP_ULT && *L.lo >= *R.hi)
              cmpRes = Interval::point(0);
            else if (pred == llvm::CmpInst::ICMP_ULE && *L.lo > *R.hi)
              cmpRes = Interval::point(0);
          }
          if (!cmpRes.isPoint()) {
            if (pred == llvm::CmpInst::ICMP_ULT)
              cmpRes = relLt ? Interval::point(1)
                             : (relGe ? Interval::point(0) : cmpRes);
            else if (pred == llvm::CmpInst::ICMP_ULE)
              cmpRes = relLe ? Interval::point(1)
                             : (relGt ? Interval::point(0) : cmpRes);
            else if (pred == llvm::CmpInst::ICMP_UGT)
              cmpRes = relGt ? Interval::point(1)
                             : (relLe ? Interval::point(0) : cmpRes);
            else if (pred == llvm::CmpInst::ICMP_UGE)
              cmpRes = relGe ? Interval::point(1)
                             : (relLt ? Interval::point(0) : cmpRes);
          }
        } else if (relLe && relGe) {
          cmpRes = Interval::point((pred == llvm::CmpInst::ICMP_ULE ||
                                    pred == llvm::CmpInst::ICMP_UGE)
                                       ? 1
                                       : 0);
        }
        break;
      }
      default:
        cmpRes = Interval::top();
        break;
      }
      out.assignInterval(res, cmpRes);
      break;
    }

    case llvm::Instruction::Add: {
      const unsigned bw = I.getType()->getIntegerBitWidth();
      if (bw == 0 || bw > 64) {
        out.forgetVar(res);
        break;
      }
      auto restrictValue = [&](const Interval &iv,
                               bool noSignedWrap) -> Interval {
        if (iv.isBottom())
          return iv;
        const Interval limits = machine_integer::range(bw);
        if (iv.lo && iv.hi && IntervalDomain::intervalLeq(iv, limits))
          return iv;
        if (noSignedWrap && bw > 1) {
          auto bounded = iv.intersect(limits);
          if (!bounded.isBottom())
            return bounded;
        }
        return machine_integer::transfer(
                   I, [&](const llvm::Value *v) { return out.queryInterval(v); })
            .value_or(limits);
      };
      auto fitsSignedExact = [&](const Interval &iv) -> bool {
        if (!iv.lo || !iv.hi)
          return false;
        if (bw >= 64)
          return true;
        const int64_t minVal = -static_cast<int64_t>(uint64_t{1} << (bw - 1));
        const int64_t maxVal =
            static_cast<int64_t>((uint64_t{1} << (bw - 1)) - 1);
        return *iv.lo >= minVal && *iv.hi <= maxVal;
      };

      const auto c0 = getConstant(I.getOperand(0));
      const auto c1 = getConstant(I.getOperand(1));
      if (c0 && c1) {
        int64_t sum;
        if (__builtin_add_overflow(*c0, *c1, &sum)) {
          out.forgetVar(res);
        } else {
          if (bw == 1) {
            sum = static_cast<int64_t>(static_cast<uint64_t>(sum) & 1);
          } else if (bw < 64 && bw > 1) {
            const uint64_t mask = (uint64_t{1} << bw) - 1;
            uint64_t u = static_cast<uint64_t>(sum) & mask;
            if (u & (uint64_t{1} << (bw - 1)))
              u |= ~mask;
            sum = static_cast<int64_t>(u);
          }
          out.assignConstant(res, sum);
        }
        break;
      }

      const Interval L = out.queryInterval(I.getOperand(0));
      const Interval R = out.queryInterval(I.getOperand(1));
      if (out.isBottom || L.isBottom() || R.isBottom()) {
        out.isBottom = true;
        return;
      }
      const Interval mathSum = L.add(R);
      const Interval ivRes = restrictValue(mathSum, I.hasNoSignedWrap());
      const bool noWrap =
          (bw > 1) && (I.hasNoSignedWrap() || fitsSignedExact(mathSum));

      if (c1 && *c1 == 0) {
        out.assignCopy(res, I.getOperand(0));
      } else if (c0 && *c0 == 0) {
        out.assignCopy(res, I.getOperand(1));
      } else if (noWrap && c1) {
        out.assignOffset(res, I.getOperand(0), *c1);
        if (!out.isBottom && !ivRes.isTop())
          out.tightenInterval(res, ivRes);
      } else if (noWrap && c0) {
        out.assignOffset(res, I.getOperand(1), *c0);
        if (!out.isBottom && !ivRes.isTop())
          out.tightenInterval(res, ivRes);
      } else {
        out.assignInterval(res, ivRes);
        if (noWrap && !c0 && !c1 && !out.isBottom && !ivRes.isPoint()) {
          const llvm::Value *op0 = I.getOperand(0);
          const llvm::Value *op1 = I.getOperand(1);
          if (op0 != res) {
            if (R.hi)
              out.addDifferenceConstraint(res, op0, *R.hi);
            if (R.lo) {
              int64_t negLo;
              if (!__builtin_sub_overflow(int64_t{0}, *R.lo, &negLo))
                out.addDifferenceConstraint(op0, res, negLo);
            }
          }
          if (op1 != res && op1 != op0) {
            if (L.hi)
              out.addDifferenceConstraint(res, op1, *L.hi);
            if (L.lo) {
              int64_t negLo;
              if (!__builtin_sub_overflow(int64_t{0}, *L.lo, &negLo))
                out.addDifferenceConstraint(op1, res, negLo);
            }
          }
        }
      }
      break;
    }

    case llvm::Instruction::Sub: {
      if (I.getOperand(0) == I.getOperand(1) &&
          !llvm::isa<llvm::UndefValue>(I.getOperand(0)) &&
          !llvm::isa<llvm::PoisonValue>(I.getOperand(0))) {
        out.assignConstant(res, 0);
        break;
      }
      const unsigned bw = I.getType()->getIntegerBitWidth();
      if (bw == 0 || bw > 64) {
        out.forgetVar(res);
        break;
      }
      auto restrictValue = [&](const Interval &iv,
                               bool noSignedWrap) -> Interval {
        if (iv.isBottom())
          return iv;
        const Interval limits = machine_integer::range(bw);
        if (iv.lo && iv.hi && IntervalDomain::intervalLeq(iv, limits))
          return iv;
        if (noSignedWrap && bw > 1) {
          auto bounded = iv.intersect(limits);
          if (!bounded.isBottom())
            return bounded;
        }
        return machine_integer::transfer(
                   I, [&](const llvm::Value *v) { return out.queryInterval(v); })
            .value_or(limits);
      };
      auto fitsSignedExact = [&](const Interval &iv) -> bool {
        if (!iv.lo || !iv.hi)
          return false;
        if (bw >= 64)
          return true;
        const int64_t minVal = -static_cast<int64_t>(uint64_t{1} << (bw - 1));
        const int64_t maxVal =
            static_cast<int64_t>((uint64_t{1} << (bw - 1)) - 1);
        return *iv.lo >= minVal && *iv.hi <= maxVal;
      };

      const auto c0 = getConstant(I.getOperand(0));
      const auto c1 = getConstant(I.getOperand(1));
      if (c0 && c1) {
        int64_t diff;
        if (__builtin_sub_overflow(*c0, *c1, &diff)) {
          out.forgetVar(res);
        } else {
          if (bw == 1) {
            diff = static_cast<int64_t>(static_cast<uint64_t>(diff) & 1);
          } else if (bw < 64 && bw > 1) {
            const uint64_t mask = (uint64_t{1} << bw) - 1;
            uint64_t u = static_cast<uint64_t>(diff) & mask;
            if (u & (uint64_t{1} << (bw - 1)))
              u |= ~mask;
            diff = static_cast<int64_t>(u);
          }
          out.assignConstant(res, diff);
        }
        break;
      }

      const Interval L = out.queryInterval(I.getOperand(0));
      const Interval R = out.queryInterval(I.getOperand(1));
      if (out.isBottom || L.isBottom() || R.isBottom()) {
        out.isBottom = true;
        return;
      }
      Interval mathDiff = L.subtract(R);
      if (!c0 && !c1) {
        auto relHi = out.queryDiffBound(I.getOperand(0), I.getOperand(1));
        std::optional<int64_t> relLo;
        if (auto negHi = out.queryDiffBound(I.getOperand(1), I.getOperand(0))) {
          int64_t lb;
          if (!__builtin_sub_overflow(int64_t{0}, *negHi, &lb))
            relLo = lb;
        }
        if (relLo || relHi) {
          mathDiff = mathDiff.intersect(Interval{relLo, relHi, false});
          if (mathDiff.isBottom()) {
            out.isBottom = true;
            return;
          }
        }
      }
      const Interval ivRes = restrictValue(mathDiff, I.hasNoSignedWrap());
      const bool noWrap =
          (bw > 1) && (I.hasNoSignedWrap() || fitsSignedExact(mathDiff));

      if (c1 && *c1 == 0) {
        out.assignCopy(res, I.getOperand(0));
      } else if (noWrap && c1) {
        int64_t negC1;
        if (!__builtin_sub_overflow(int64_t{0}, *c1, &negC1)) {
          out.assignOffset(res, I.getOperand(0), negC1);
          if (!out.isBottom && !ivRes.isTop())
            out.tightenInterval(res, ivRes);
        } else {
          out.assignInterval(res, ivRes);
        }
      } else {
        out.assignInterval(res, ivRes);
        if (noWrap && !c0 && !c1 && !out.isBottom && !ivRes.isPoint()) {
          const llvm::Value *op0 = I.getOperand(0);
          if (op0 != res) {
            if (R.lo) {
              int64_t negRLo;
              if (!__builtin_sub_overflow(int64_t{0}, *R.lo, &negRLo))
                out.addDifferenceConstraint(res, op0, negRLo);
            }
            if (R.hi)
              out.addDifferenceConstraint(op0, res, *R.hi);
          }
        }
      }
      break;
    }

    case llvm::Instruction::Trunc: {
      const llvm::Value *op0 = I.getOperand(0);
      const unsigned w = I.getType()->getIntegerBitWidth();
      if (w == 0 || w > 64) {
        out.forgetVar(res);
        break;
      }
      auto truncateToValueDomain = [&](int64_t val) -> int64_t {
        if (w == 1)
          return static_cast<int64_t>(static_cast<uint64_t>(val) & 1);
        if (w >= 64)
          return val;
        const uint64_t mask = (uint64_t{1} << w) - 1;
        uint64_t u = static_cast<uint64_t>(val) & mask;
        if (u & (uint64_t{1} << (w - 1)))
          u |= ~mask;
        return static_cast<int64_t>(u);
      };
      if (auto c = getConstant(op0)) {
        out.assignConstant(res, truncateToValueDomain(*c));
        break;
      }
      const Interval iv = out.queryInterval(op0);
      if (iv.isBottom() || out.isBottom) {
        out.isBottom = true;
        return;
      }
      if (w == 1) {
        if (iv.lo && iv.hi && *iv.lo >= 0 && *iv.hi <= 1)
          out.assignCopy(res, op0);
        else if (iv.isPoint() && iv.lo)
          out.assignConstant(res, truncateToValueDomain(*iv.lo));
        else
          out.assignInterval(res, Interval{0, 1, false});
      } else if (w < 64) {
        const int64_t minSigned = -static_cast<int64_t>(uint64_t{1} << (w - 1));
        const int64_t maxSigned =
            static_cast<int64_t>((uint64_t{1} << (w - 1)) - 1);
        if (iv.lo && iv.hi && *iv.lo >= minSigned && *iv.hi <= maxSigned)
          out.assignCopy(res, op0);
        else if (iv.isPoint() && iv.lo)
          out.assignConstant(res, truncateToValueDomain(*iv.lo));
        else
          out.assignInterval(res, Interval{minSigned, maxSigned, false});
      } else {
        out.assignCopy(res, op0);
      }
      break;
    }

    case llvm::Instruction::ZExt: {
      const llvm::Value *op0 = I.getOperand(0);
      if (!op0->getType()->isIntegerTy() ||
          op0->getType()->getIntegerBitWidth() > 64 ||
          I.getType()->getIntegerBitWidth() > 64) {
        out.forgetVar(res);
        break;
      }
      const unsigned wIn = op0->getType()->getIntegerBitWidth();
      if (auto c = getConstant(op0)) {
        if (wIn < 64) {
          const uint64_t mask = (uint64_t{1} << wIn) - 1;
          out.assignConstant(
              res, static_cast<int64_t>(static_cast<uint64_t>(*c) & mask));
        } else {
          out.assignConstant(res, *c);
        }
        break;
      }
      if (wIn < 64) {
        const int64_t maxIn = static_cast<int64_t>((uint64_t{1} << wIn) - 1);
        const Interval iv = out.queryInterval(op0);
        if (iv.isBottom() || out.isBottom) {
          out.isBottom = true;
          return;
        }
        if (iv.lo && iv.hi && *iv.lo >= 0 && *iv.hi <= maxIn) {
          out.assignCopy(res, op0);
        } else if (iv.isPoint() && iv.lo) {
          const uint64_t mask = (uint64_t{1} << wIn) - 1;
          out.assignConstant(
              res, static_cast<int64_t>(static_cast<uint64_t>(*iv.lo) & mask));
        } else {
          out.assignInterval(res, Interval{0, maxIn, false});
        }
      } else {
        out.forgetVar(res);
      }
      break;
    }

    case llvm::Instruction::SExt: {
      const llvm::Value *op0 = I.getOperand(0);
      if (!op0->getType()->isIntegerTy() || !I.getType()->isIntegerTy() ||
          op0->getType()->getIntegerBitWidth() > 64 ||
          I.getType()->getIntegerBitWidth() > 64) {
        out.forgetVar(res);
        break;
      }
      const unsigned wIn = op0->getType()->getIntegerBitWidth();
      auto signExtendFrom = [&](int64_t val) -> int64_t {
        if (wIn >= 64)
          return val;
        const uint64_t mask = (uint64_t{1} << wIn) - 1;
        uint64_t u = static_cast<uint64_t>(val) & mask;
        if (u & (uint64_t{1} << (wIn - 1)))
          u |= ~mask;
        return static_cast<int64_t>(u);
      };
      if (auto c = getConstant(op0)) {
        out.assignConstant(res, signExtendFrom(*c));
        break;
      }
      const Interval iv = out.queryInterval(op0);
      if (iv.isBottom() || out.isBottom) {
        out.isBottom = true;
        return;
      }
      if (wIn == 1) {
        if (iv.isPoint() && iv.lo)
          out.assignConstant(res, signExtendFrom(*iv.lo));
        else
          out.assignInterval(res, Interval{-1, 0, false});
      } else if (wIn < 64) {
        const int64_t minSigned =
            -static_cast<int64_t>(uint64_t{1} << (wIn - 1));
        const int64_t maxSigned =
            static_cast<int64_t>((uint64_t{1} << (wIn - 1)) - 1);
        if (iv.isPoint() && iv.lo)
          out.assignConstant(res, signExtendFrom(*iv.lo));
        else if (iv.lo && iv.hi && *iv.lo >= minSigned && *iv.hi <= maxSigned)
          out.assignCopy(res, op0);
        else
          out.assignInterval(res, Interval{minSigned, maxSigned, false});
      } else {
        out.assignCopy(res, op0);
      }
      break;
    }

    case llvm::Instruction::BitCast:
    case llvm::Instruction::AddrSpaceCast: {
      const llvm::Value *op0 = I.getOperand(0);
      if (I.getType()->isPointerTy()) {
        const bool okCast =
            llvm::isa<llvm::BitCastInst>(&I) ||
            (llvm::cast<llvm::AddrSpaceCastInst>(&I)->getSrcAddressSpace() ==
                 0 &&
             llvm::cast<llvm::AddrSpaceCastInst>(&I)->getDestAddressSpace() ==
                 0);
        if (okCast && op0->getType()->isPointerTy()) {
          const PointerAbstractValue pv = out.resolvePointer(op0, O, &dl, &F);
          out.onPtrCopy(res, op0, pv);
          if (out.isBottom)
            return;
          if (pv.isDefinitelyNull())
            out.assignConstant(res, 0);
          else
            out.forgetVar(res);
        } else {
          out.havocPtrVars(res);
          out.forgetVar(res);
        }
        break;
      }
      if (auto c = getConstant(op0))
        out.assignConstant(res, *c);
      else if (op0->getType()->isIntegerTy() && I.getType()->isIntegerTy() &&
               op0->getType()->getIntegerBitWidth() <= 64 &&
               I.getType()->getIntegerBitWidth() <= 64)
        out.assignCopy(res, op0);
      else
        out.forgetVar(res);
      break;
    }

    case llvm::Instruction::Mul:
    case llvm::Instruction::SDiv:
    case llvm::Instruction::UDiv:
    case llvm::Instruction::SRem:
    case llvm::Instruction::URem:
    case llvm::Instruction::Shl:
    case llvm::Instruction::LShr:
    case llvm::Instruction::AShr:
    case llvm::Instruction::And:
    case llvm::Instruction::Or:
    case llvm::Instruction::Xor: {
      const llvm::Value *op0 = I.getOperand(0);
      const llvm::Value *op1 = I.getOperand(1);
      const unsigned bw = I.getType()->getIntegerBitWidth();
      const auto c0 = getConstant(op0);
      const auto c1 = getConstant(op1);
      const Interval ivRes =
          machine_integer::transfer(
              I, [&](const llvm::Value *v) { return out.queryInterval(v); })
              .value_or(Interval::top());
      if (out.isBottom)
        return;

      auto isAllOnesConst = [](const llvm::Value *v) {
        const auto *ci = llvm::dyn_cast_or_null<llvm::ConstantInt>(v);
        return ci && ci->isAllOnesValue();
      };
      auto isNonPoisonSameOp = [&]() {
        return op0 == op1 && !llvm::isa<llvm::UndefValue>(op0) &&
               !llvm::isa<llvm::PoisonValue>(op0);
      };
      auto copyWithTighten = [&](const llvm::Value *src) {
        out.assignCopy(res, src);
        if (!out.isBottom && !ivRes.isTop())
          out.tightenInterval(res, ivRes);
      };
      auto assignNonWrappingDouble = [&](const llvm::Value *src) {
        if (bw <= 1 || bw > 64 || src == res) {
          out.assignInterval(res, ivRes);
          return;
        }
        const Interval srcIv = out.queryInterval(src);
        if (out.isBottom)
          return;
        const Interval doubled = srcIv.add(srcIv);
        const Interval limits = machine_integer::range(bw);
        const bool noWrap =
            I.hasNoSignedWrap() ||
            (doubled.lo && doubled.hi && limits.lo && limits.hi &&
             *doubled.lo >= *limits.lo && *doubled.hi <= *limits.hi);
        out.assignInterval(res, ivRes);
        if (noWrap && !out.isBottom && !ivRes.isPoint()) {
          if (srcIv.hi)
            out.addDifferenceConstraint(res, src, *srcIv.hi);
          if (srcIv.lo) {
            int64_t negLo;
            if (!__builtin_sub_overflow(int64_t{0}, *srcIv.lo, &negLo))
              out.addDifferenceConstraint(src, res, negLo);
          }
        }
      };

      bool handled = false;
      switch (I.getOpcode()) {
      case llvm::Instruction::Mul:
        if (c1 && *c1 == 1) {
          copyWithTighten(op0);
          handled = true;
        } else if (c0 && *c0 == 1) {
          copyWithTighten(op1);
          handled = true;
        } else if (bw > 1 && c1 && *c1 == 2) {
          assignNonWrappingDouble(op0);
          handled = true;
        } else if (bw > 1 && c0 && *c0 == 2) {
          assignNonWrappingDouble(op1);
          handled = true;
        }
        break;
      case llvm::Instruction::SDiv:
      case llvm::Instruction::UDiv:
        if (c1 && *c1 == 1) {
          copyWithTighten(op0);
          handled = true;
        }
        break;
      case llvm::Instruction::Shl:
        if (c1 && *c1 == 0) {
          copyWithTighten(op0);
          handled = true;
        } else if (bw > 1 && c1 && *c1 == 1) {
          assignNonWrappingDouble(op0);
          handled = true;
        }
        break;
      case llvm::Instruction::LShr:
      case llvm::Instruction::AShr:
        if (c1 && *c1 == 0) {
          copyWithTighten(op0);
          handled = true;
        }
        break;
      case llvm::Instruction::Or:
        if ((c1 && *c1 == 0) || isNonPoisonSameOp()) {
          copyWithTighten(op0);
          handled = true;
        } else if (c0 && *c0 == 0) {
          copyWithTighten(op1);
          handled = true;
        }
        break;
      case llvm::Instruction::Xor:
        if (c1 && *c1 == 0) {
          copyWithTighten(op0);
          handled = true;
        } else if (c0 && *c0 == 0) {
          copyWithTighten(op1);
          handled = true;
        } else if (isNonPoisonSameOp()) {
          out.assignConstant(res, 0);
          handled = true;
        }
        break;
      case llvm::Instruction::And:
        if (isAllOnesConst(op1) || isNonPoisonSameOp()) {
          copyWithTighten(op0);
          handled = true;
        } else if (isAllOnesConst(op0)) {
          copyWithTighten(op1);
          handled = true;
        }
        break;
      default:
        break;
      }
      if (!handled)
        out.assignInterval(res, ivRes);
      break;
    }

    case llvm::Instruction::PtrToInt:
      out.forgetVar(res);
      break;

    case llvm::Instruction::IntToPtr: {
      const Interval iv = out.queryInterval(I.getOperand(0));
      if (iv.isPoint() && iv.lo && *iv.lo == 0) {
        out.havocPtrVars(res);
        out.setPointerValue(res, PointerAbstractValue::nullPtr());
        out.assignConstant(res, 0);
      } else {
        PointerAbstractValue pv = PointerAbstractValue::top();
        if (!iv.isBottom() && !iv.containsZero())
          pv.mayBeNull = false;
        out.onPtrCopy(res, nullptr, pv);
        if (!out.isBottom)
          out.forgetVar(res);
      }
      break;
    }

    default:
      out.forgetVar(res);
      if (I.getType()->isPointerTy())
        out.havocPtrVars(res);
      break;
    }
  }
}

void applyBlockWiseHavocInto(ZoneTransferEnv &out, llvm::BasicBlock *bb,
                             const llvm::Instruction *segmentStart,
                             const llvm::Instruction *stopBefore,
                             const HeapRegionOracle *O) {
  if (out.isBottom || !bb || !bb->getParent() || !bb->getParent()->getParent())
    return;
  const llvm::Function &F = *bb->getParent();
  const llvm::DataLayout &dl = F.getParent()->getDataLayout();
  auto havocWithRecent = [&](const std::vector<RegionKey> &keys) {
    std::vector<RegionKey> expanded = keys;
    for (const RegionKey &rk : keys) {
      if (auto rId = O->findRecentRegion(rk.regionId))
        expanded.push_back(RegionKey{*rId, rk.offset, rk.size, true});
    }
    out.regionMemoryMap().havocRegions(expanded);
    out.pointerRegionMemoryMap().havocRegions(expanded);
    for (const RegionKey &rk : expanded) {
      out.zeroInitRegionSet().erase(rk.regionId);
      out.onRelaxOverlappingRegion(rk);
      if (out.isBottom)
        return;
    }
  };
  for (llvm::BasicBlock::const_iterator it = segmentBegin(bb, segmentStart),
                                        end = bb->end();
       it != end; ++it) {
    const llvm::Instruction &I = *it;
    if (&I == stopBefore || I.isTerminator())
      break;
    out.beforeInstruction();
    if (out.isBottom)
      return;
    if (needsConservativeMemoryHavoc(I, O != nullptr))
      out.havocAllMemory();
    if (out.isBottom)
      return;
    if (O) {
      if (const auto *SI = llvm::dyn_cast<llvm::StoreInst>(&I)) {
        const auto ts = dl.getTypeStoreSize(SI->getValueOperand()->getType());
        if (ts.isScalable()) {
          out.havocNonConfinedRegions(F, O);
        } else {
          ResolvedAccess ra = O->resolveAccess(
              F, &I, SI->getPointerOperand(), ts.getFixedSize(),
              SI->getValueOperand()->getType());
          if (ra.kind == AccessResolutionKind::ExactTargets)
            havocWithRecent(ra.targets);
          else if (ra.kind == AccessResolutionKind::Unknown)
            out.havocNonConfinedRegions(F, O);
        }
      } else if (llvm::isa<llvm::AllocaInst>(&I)) {
        ResolvedAccess ra = O->resolveAccess(F, &I, &I, 0, nullptr);
        if (ra.kind == AccessResolutionKind::ExactTargets &&
            !ra.targets.empty()) {
          const uint32_t rid = ra.targets.front().regionId;
          out.havocRegionId(rid);
          if (!out.isBottom) {
            if (auto rId = O->findRecentRegion(rid))
              out.havocRegionId(*rId);
          }
        }
      } else if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
        const CallModRefEffect eff = O->resolveModRef(*CB);
        if (eff.modifiesUnknownMemory)
          out.havocNonConfinedRegions(F, O);
        else if (!eff.modifiedRegions.empty())
          havocWithRecent(eff.modifiedRegions);
      }
      if (out.isBottom)
        return;
    }
    if (I.getType()->isVoidTy())
      continue;
    if (I.getType()->isIntegerTy() || I.getType()->isPointerTy()) {
      out.forgetVar(&I);
      if (I.getType()->isPointerTy())
        out.havocPtrVars(&I);
    }
  }
}

void addConstraintsInto(ZoneTransferEnv &work,
                        const std::vector<LinearConstraint> &constraints) {
  if (work.isBottom)
    return;
  for (const auto &constraint : constraints) {
    if (constraint.relation == LinearRelation::NotEqual) {
      if (constraint.expression.terms.size() == 2) {
        auto a = constraint.expression.terms.begin();
        auto b = std::next(a);
        const bool isDiff = (a->second == 1 && b->second == -1) ||
                            (a->second == -1 && b->second == 1);
        if (isDiff && constraint.expression.constant.fitsInt64()) {
          const llvm::Value *pos = (a->second > 0) ? a->first : b->first;
          const llvm::Value *neg = (a->second > 0) ? b->first : a->first;
          const int64_t c = constraint.expression.constant.int64();
          int64_t negC = 0;
          if (!__builtin_sub_overflow(int64_t{0}, c, &negC)) {
            auto upPosMinusNeg = work.queryDiffBound(pos, neg);
            auto upNegMinusPos = work.queryDiffBound(neg, pos);
            const bool leZero = upPosMinusNeg && *upPosMinusNeg <= negC;
            const bool geZero = upNegMinusPos && *upNegMinusPos <= c;
            if (leZero && geZero) {
              work.isBottom = true;
              break;
            }
            if (leZero && negC > std::numeric_limits<int64_t>::min())
              work.addDifferenceConstraint(pos, neg, negC - 1);
            else if (geZero && c > std::numeric_limits<int64_t>::min())
              work.addDifferenceConstraint(neg, pos, c - 1);
          }
        }
      }
      continue;
    }
    addZoneFromExpression(work, constraint.expression);
    if (work.isBottom)
      break;
    if (constraint.relation == LinearRelation::Equal) {
      LinearExpression inverse;
      inverse.add(constraint.expression, -1);
      addZoneFromExpression(work, inverse);
      if (work.isBottom)
        break;
    }
  }
  if (!work.isBottom) {
    const bool feasible = solveLinearConstraints(
        constraints, [&](const llvm::Value *v) { return work.queryInterval(v); },
        [&](const llvm::Value *v, const Interval &iv) {
          work.tightenInterval(v, iv);
          work.ensureClosedForVar(v);
          return !work.isBottom;
        });
    if (!feasible)
      work.isBottom = true;
  }
}

void assignLinearInto(ZoneTransferEnv &work, const llvm::Value *destination,
                      const LinearExpression &inputExpression) {
  if (work.isBottom || !destination || !destination->getType()->isIntegerTy())
    return;
  const unsigned width = destination->getType()->getIntegerBitWidth();
  const auto expression = normalizeMachineExpression(inputExpression, width);
  auto query = [&](const llvm::Value *v) { return work.queryInterval(v); };
  const auto bounds = evaluateLinearBounds(expression, query, true);
  if (bounds.bottom) {
    work.isBottom = true;
    return;
  }
  const Interval image = bounds.wrapped(width);
  const llvm::Value *source = nullptr;
  int sign = 1;
  bool unitAffine = true;
  for (const auto &term : expression.terms) {
    if (term.second == 0)
      continue;
    if (source || abs(term.second) != 1) {
      unitAffine = false;
      break;
    }
    source = term.first;
    sign = term.second < 0 ? -1 : 1;
  }
  if (unitAffine && source && sign == 1 && width <= 64) {
    auto offsetBits = expression.constant.bits(width);
    const int64_t offset = width == 1
                               ? static_cast<int64_t>(offsetBits.getZExtValue())
                               : offsetBits.getSExtValue();
    LinearExpression normalized;
    normalized.constant = offset;
    normalized.terms[source] = 1;
    const auto affineBounds = evaluateLinearBounds(normalized, query, true);
    const auto adjustment = uniformWrapAdjustment(affineBounds, width);
    const Integer affineOffset =
        Integer(offset) + adjustment.value_or(Integer(0));
    if (adjustment && affineOffset.fitsInt64()) {
      work.assignOffset(destination, source, affineOffset.int64());
      if (!work.isBottom && !image.isTop())
        work.tightenInterval(destination, image);
      return;
    }
  }

  if (width > 1 && width <= 64 && !expression.terms.empty() &&
      !image.isPoint()) {
    if (const auto adjustment = uniformWrapAdjustment(bounds, width)) {
      const Integer effConst = expression.constant + *adjustment;
      const bool selfRef = expression.terms.count(destination) != 0 &&
                           expression.terms.at(destination) != 0;
      if (!selfRef) {
        work.assignInterval(destination, image);
        if (!work.isBottom) {
          LinearExpression eq = expression;
          eq.constant = effConst;
          eq.terms[destination] = -1;
          addZoneFromExpression(work, eq);
          if (!work.isBottom) {
            LinearExpression negEq;
            negEq.add(eq, -1);
            addZoneFromExpression(work, negEq);
          }
        }
        return;
      }
      struct StageToken {
        alignas(16) char byte = 0;
      };
      StageToken oldDstToken;
      const llvm::Value *oldDstKey =
          reinterpret_cast<const llvm::Value *>(&oldDstToken);
      const Interval oldDstIv = work.queryInterval(destination);
      work.assignOpaqueTempFrom(oldDstKey, destination);
      work.assignInterval(destination, image);
      if (!work.isBottom) {
        std::vector<ZoneLinearTerm> fwdTerms;
        fwdTerms.reserve(expression.terms.size() + 1);
        for (const auto &kv : expression.terms) {
          if (kv.second == 0)
            continue;
          fwdTerms.push_back(ZoneLinearTerm{
              (kv.first == destination) ? oldDstKey : kv.first, kv.second,
              (kv.first == destination) ? oldDstIv : work.queryInterval(kv.first)});
        }
        fwdTerms.push_back(ZoneLinearTerm{destination, -1, image});
        extractZoneFromLinearLeq(work, fwdTerms, effConst);
        if (!work.isBottom) {
          std::vector<ZoneLinearTerm> revTerms = fwdTerms;
          for (auto &t : revTerms)
            t.coeff = -t.coeff;
          extractZoneFromLinearLeq(work, revTerms, -effConst);
        }
      }
      work.forgetOpaqueTemp(oldDstKey);
      return;
    }
  }

  work.assignInterval(destination, image);
}

} // namespace zone_detail
} // namespace plasma
} // namespace lotus
