//===-- Verification/Sifa/Domain/WrappedIntervalDomain.cpp ----------------===//
//
// Modular wrapped interval abstract domain (Navas et al. VMCAI 2012) with
// region memory, first-class pointer tracking, affine origin backward
// refinement for unsigned range checks, threshold widening, and narrowing.
//
//===----------------------------------------------------------------------===//

#include "Verification/Sifa/Domain/WrappedIntervalDomain.h"

#include "llvm/IR/Constants.h"
#include "llvm/IR/GlobalValue.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Operator.h"
#include "llvm/Support/Casting.h"
#include "llvm/Support/raw_ostream.h"

#include "Alias/Infrastructure/AliasAnalysisWrapper/AliasAnalysisWrapper.h"
#include "Verification/Sifa/Domain/IntervalDomain.h"
#include "Verification/Sifa/HeapRegionOracle.h"

#include <algorithm>
#include <limits>

using namespace lotus::sifa;

//===----------------------------------------------------------------------===//
// WrappedInterval circle lattice operations
//===----------------------------------------------------------------------===//

WrappedInterval WrappedInterval::join(const WrappedInterval &other) const {
  if (isBottom())
    return other;
  if (other.isBottom())
    return *this;
  const unsigned w = std::max(width_, other.width_);
  const WrappedInterval a = coerceWidth(w);
  const WrappedInterval b = other.coerceWidth(w);
  if (a.isTop() || b.isTop())
    return top(w);
  if (b.leq(a))
    return a;
  if (a.leq(b))
    return b;

  const uint64_t m = maskForWidth(w);
  const bool bLoInA = a.contains(b.lo_);
  const bool aLoInB = b.contains(a.lo_);
  if (bLoInA && aLoInB)
    return top(w);
  if (bLoInA)
    return makeRange(a.lo_, b.hi_, w);
  if (aLoInB)
    return makeRange(b.lo_, a.hi_, w);

  const uint64_t gapAB = (b.lo_ - a.hi_) & m;
  const uint64_t gapBA = (a.lo_ - b.hi_) & m;
  if (gapAB < gapBA)
    return makeRange(a.lo_, b.hi_, w);
  if (gapBA < gapAB)
    return makeRange(b.lo_, a.hi_, w);
  return (a.lo_ <= b.lo_) ? makeRange(a.lo_, b.hi_, w)
                          : makeRange(b.lo_, a.hi_, w);
}

WrappedInterval WrappedInterval::meet(const WrappedInterval &other) const {
  if (isBottom() || other.isBottom())
    return bottom(std::max(width_, other.width_));
  const unsigned w = std::max(width_, other.width_);
  const WrappedInterval a = coerceWidth(w);
  const WrappedInterval b = other.coerceWidth(w);
  if (a.isTop())
    return b;
  if (b.isTop())
    return a;
  if (a.leq(b))
    return a;
  if (b.leq(a))
    return b;

  const bool aLoInB = b.contains(a.lo_);
  const bool aHiInB = b.contains(a.hi_);
  const bool bLoInA = a.contains(b.lo_);
  const bool bHiInA = a.contains(b.hi_);
  if (!aLoInB && !aHiInB && !bLoInA && !bHiInA)
    return bottom(w);
  if (aLoInB && aHiInB && bLoInA && bHiInA) {
    WrappedInterval p1 = makeRange(a.lo_, b.hi_, w);
    WrappedInterval p2 = makeRange(b.lo_, a.hi_, w);
    return p1.join(p2);
  }
  if (aLoInB && bHiInA)
    return makeRange(a.lo_, b.hi_, w);
  if (bLoInA && aHiInB)
    return makeRange(b.lo_, a.hi_, w);
  return (a.cardinality() <= b.cardinality()) ? a : b;
}

WrappedInterval WrappedInterval::widen(const WrappedInterval &next) const {
  if (isBottom())
    return next;
  if (next.isBottom())
    return *this;
  const unsigned w = std::max(width_, next.width_);
  const WrappedInterval a = coerceWidth(w);
  const WrappedInterval b = next.coerceWidth(w);
  if (a.isTop() || b.isTop())
    return top(w);
  if (b.leq(a))
    return a;

  const WrappedInterval u = a.join(b);
  if (u.isTop())
    return top(w);

  const __uint128_t maxCard =
      (w >= 64) ? (__uint128_t{1} << 64) : (__uint128_t{1} << w);
  const __uint128_t cA = a.cardinality();
  const __uint128_t cU = u.cardinality();
  __uint128_t nextCard = std::max(cA * 2, cU);
  if (nextCard * 2 >= maxCard || cU >= (maxCard >> 1))
    return top(w);

  const uint64_t m = maskForWidth(w);
  const uint64_t step = static_cast<uint64_t>(nextCard - 1);
  if (u.lo_ == a.lo_) {
    WrappedInterval candidate = makeRange(a.lo_, (a.lo_ + step) & m, w);
    if (u.leq(candidate))
      return candidate;
  }
  if (u.hi_ == a.hi_) {
    WrappedInterval candidate = makeRange((a.hi_ - step) & m, a.hi_, w);
    if (u.leq(candidate))
      return candidate;
  }
  return makeRange(u.lo_, (u.lo_ + step) & m, w);
}

WrappedInterval WrappedInterval::widenWithThresholds(
    const WrappedInterval &next, const std::vector<int64_t> &thresholds) const {
  if (thresholds.empty())
    return widen(next);
  if (isBottom())
    return next;
  if (next.isBottom())
    return *this;
  const unsigned w = std::max(width_, next.width_);
  const WrappedInterval a = coerceWidth(w);
  const WrappedInterval b = next.coerceWidth(w);
  if (a.isTop() || b.isTop())
    return top(w);
  if (b.leq(a))
    return a;

  // If neither crosses south pole (clean signed interval), apply signed
  // threshold widening first.
  if (!a.crossesSouthPole() && !b.crossesSouthPole()) {
    Interval ia = a.toSignedInterval();
    Interval ib = b.toSignedInterval();
    Interval iw = ia.widenWithThresholds(ib, thresholds);
    if (iw.lo && iw.hi && *iw.lo >= minSigned(w) && *iw.hi <= maxSigned(w)) {
      return makeRange(static_cast<uint64_t>(*iw.lo),
                       static_cast<uint64_t>(*iw.hi), w);
    }
  }
  // Also try unsigned threshold jump if neither crosses north pole.
  if (!a.crossesNorthPole() && !b.crossesNorthPole() &&
      a.hi_ <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) &&
      b.hi_ <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
    Interval ia{static_cast<int64_t>(a.lo_), static_cast<int64_t>(a.hi_), false};
    Interval ib{static_cast<int64_t>(b.lo_), static_cast<int64_t>(b.hi_), false};
    Interval iw = ia.widenWithThresholds(ib, thresholds);
    if (iw.lo && iw.hi && *iw.lo >= 0 &&
        static_cast<uint64_t>(*iw.hi) <= maskForWidth(w)) {
      return makeRange(static_cast<uint64_t>(*iw.lo),
                       static_cast<uint64_t>(*iw.hi), w);
    }
  }
  return a.widen(b);
}

WrappedInterval WrappedInterval::narrow(const WrappedInterval &next) const {
  return meet(next);
}

WrappedInterval WrappedInterval::negate() const {
  if (isBottom() || isTop())
    return *this;
  const uint64_t m = maskForWidth(width_);
  return makeRange((uint64_t{0} - hi_) & m, (uint64_t{0} - lo_) & m, width_);
}

WrappedInterval WrappedInterval::bitNot() const {
  if (isBottom() || isTop())
    return *this;
  const uint64_t m = maskForWidth(width_);
  return makeRange((~hi_) & m, (~lo_) & m, width_);
}

WrappedInterval WrappedInterval::add(const WrappedInterval &other) const {
  if (isBottom() || other.isBottom())
    return bottom(std::max(width_, other.width_));
  const unsigned w = std::max(width_, other.width_);
  const WrappedInterval a = coerceWidth(w);
  const WrappedInterval b = other.coerceWidth(w);
  if (a.isTop() || b.isTop())
    return top(w);
  const __uint128_t maxCard =
      (w >= 64) ? (__uint128_t{1} << 64) : (__uint128_t{1} << w);
  if (a.cardinality() + b.cardinality() - 1 >= maxCard)
    return top(w);
  const uint64_t m = maskForWidth(w);
  return makeRange((a.lo_ + b.lo_) & m, (a.hi_ + b.hi_) & m, w);
}

WrappedInterval WrappedInterval::sub(const WrappedInterval &other) const {
  if (isBottom() || other.isBottom())
    return bottom(std::max(width_, other.width_));
  const unsigned w = std::max(width_, other.width_);
  const WrappedInterval a = coerceWidth(w);
  const WrappedInterval b = other.coerceWidth(w);
  return a.add(b.negate());
}

WrappedInterval WrappedInterval::mul(const WrappedInterval &other) const {
  if (isBottom() || other.isBottom())
    return bottom(std::max(width_, other.width_));
  const unsigned w = std::max(width_, other.width_);
  const WrappedInterval a = coerceWidth(w);
  const WrappedInterval b = other.coerceWidth(w);
  if (a.isPoint() && a.lo_ == 0)
    return point(0, w);
  if (b.isPoint() && b.lo_ == 0)
    return point(0, w);
  if (a.isTop() || b.isTop())
    return top(w);

  const __uint128_t maxCard =
      (w >= 64) ? (__uint128_t{1} << 64) : (__uint128_t{1} << w);
  if (!a.crossesNorthPole() && !b.crossesNorthPole()) {
    const __uint128_t pLo = static_cast<__uint128_t>(a.lo_) * b.lo_;
    const __uint128_t pHi = static_cast<__uint128_t>(a.hi_) * b.hi_;
    if (pHi - pLo + 1 < maxCard) {
      const uint64_t m = maskForWidth(w);
      return makeRange(static_cast<uint64_t>(pLo) & m,
                       static_cast<uint64_t>(pHi) & m, w);
    }
  }
  if (!a.crossesSouthPole() && !b.crossesSouthPole()) {
    const __int128 al = signExtend(a.lo_, w);
    const __int128 ah = signExtend(a.hi_, w);
    const __int128 bl = signExtend(b.lo_, w);
    const __int128 bh = signExtend(b.hi_, w);
    const __int128 p00 = al * bl, p01 = al * bh, p10 = ah * bl, p11 = ah * bh;
    const __int128 mn = std::min({p00, p01, p10, p11});
    const __int128 mx = std::max({p00, p01, p10, p11});
    if (static_cast<__uint128_t>(mx - mn) + 1 < maxCard) {
      const uint64_t m = maskForWidth(w);
      return makeRange(static_cast<uint64_t>(mn) & m,
                       static_cast<uint64_t>(mx) & m, w);
    }
  }
  return top(w);
}

WrappedInterval WrappedInterval::zextTo(unsigned dstW) const {
  dstW = clampWidth(dstW);
  if (isBottom())
    return bottom(dstW);
  if (dstW <= width_)
    return truncTo(dstW);
  const uint64_t m = maskForWidth(width_);
  if (isTop() || crossesNorthPole())
    return makeRange(0, m, dstW);
  return makeRange(lo_, hi_, dstW);
}

WrappedInterval WrappedInterval::sextTo(unsigned dstW) const {
  dstW = clampWidth(dstW);
  if (isBottom())
    return bottom(dstW);
  if (dstW <= width_)
    return truncTo(dstW);
  if (isTop() || crossesSouthPole()) {
    return makeRange(static_cast<uint64_t>(minSigned(width_)),
                     static_cast<uint64_t>(maxSigned(width_)), dstW);
  }
  return makeRange(static_cast<uint64_t>(signExtend(lo_, width_)),
                   static_cast<uint64_t>(signExtend(hi_, width_)), dstW);
}

WrappedInterval WrappedInterval::truncTo(unsigned dstW) const {
  dstW = clampWidth(dstW);
  if (isBottom())
    return bottom(dstW);
  if (dstW >= width_)
    return (width_ == dstW) ? *this : top(dstW);
  if (isTop())
    return top(dstW);
  const __uint128_t dstCard =
      (dstW >= 64) ? (__uint128_t{1} << 64) : (__uint128_t{1} << dstW);
  if (cardinality() >= dstCard)
    return top(dstW);
  const uint64_t dm = maskForWidth(dstW);
  return makeRange(lo_ & dm, hi_ & dm, dstW);
}

//===----------------------------------------------------------------------===//
// WrappedIntervalDomain helpers & transfer
//===----------------------------------------------------------------------===//

namespace {

unsigned valueBitWidth(const llvm::Value *V) {
  if (V && V->getType()->isIntegerTy()) {
    unsigned bw = V->getType()->getIntegerBitWidth();
    return std::max(1u, std::min(64u, bw));
  }
  return 64;
}

WrappedInterval getWrappedValue(const WrappedIntervalState &state,
                                const llvm::Value *V) {
  if (!V)
    return WrappedInterval::top(64);
  if (state.isBottom())
    return WrappedInterval::bottom(valueBitWidth(V));
  if (auto opt = state.get(V))
    return *opt;
  if (const auto *C = llvm::dyn_cast<llvm::ConstantInt>(V)) {
    if (C->getBitWidth() >= 1 && C->getBitWidth() <= 64)
      return WrappedInterval::point(C->getZExtValue(), C->getBitWidth());
    return WrappedInterval::top(64);
  }
  if (const auto *CPN = llvm::dyn_cast<llvm::ConstantPointerNull>(V)) {
    if (CPN->getType()->getPointerAddressSpace() == 0)
      return WrappedInterval::point(0, 64);
  }
  return WrappedInterval::top(valueBitWidth(V));
}

Interval getSignedInterval(const WrappedIntervalState &state,
                           const llvm::Value *V) {
  if (!V)
    return Interval::top();
  if (state.isBottom())
    return Interval::bottom();
  if (const auto *C = llvm::dyn_cast<llvm::ConstantInt>(V)) {
    if (C->getBitWidth() > 64)
      return Interval::top();
    if (C->getBitWidth() == 1)
      return Interval::point(C->isZero() ? 0 : 1);
    return Interval::point(C->getSExtValue());
  }
  if (const auto *CPN = llvm::dyn_cast<llvm::ConstantPointerNull>(V)) {
    if (CPN->getType()->getPointerAddressSpace() == 0)
      return Interval::point(0);
  }
  if (auto opt = state.get(V))
    return opt->toSignedInterval();
  return Interval::top();
}

bool isFunctionLocalValue(const llvm::Function *F, const llvm::Value *V) {
  if (!F || !V)
    return false;
  if (const auto *I = llvm::dyn_cast<llvm::Instruction>(V))
    return I->getFunction() == F;
  if (const auto *A = llvm::dyn_cast<llvm::Argument>(V))
    return A->getParent() == F;
  if (const auto *BB = llvm::dyn_cast<llvm::BasicBlock>(V))
    return BB->getParent() == F;
  return false;
}

PointerAbstractValue resolvePointerValue(const WrappedIntervalState &state,
                                         const llvm::Value *V,
                                         const HeapRegionOracle *oracle,
                                         const llvm::DataLayout *dl,
                                         const llvm::Function *F) {
  if (!dl && oracle)
    dl = &oracle->getDataLayout();
  if (!V || !V->getType()->isPointerTy())
    return PointerAbstractValue::top();
  if (state.isBottom())
    return PointerAbstractValue::bottom();
  if (const auto *CPN = llvm::dyn_cast<llvm::ConstantPointerNull>(V)) {
    if (CPN->getType()->getPointerAddressSpace() == 0)
      return PointerAbstractValue::nullPtr();
    return PointerAbstractValue::top();
  }
  if (auto opt = state.getPointer(V))
    return *opt;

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
          if (*sz <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max()))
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
      p.allocBytes = Interval{static_cast<int64_t>(deref), std::nullopt, false};
    }
    return p;
  }
  if (const auto *CE = llvm::dyn_cast<llvm::ConstantExpr>(V)) {
    if (CE->getOpcode() == llvm::Instruction::BitCast)
      return resolvePointerValue(state, CE->getOperand(0), oracle, dl, F);
    if (CE->getOpcode() == llvm::Instruction::GetElementPtr && dl) {
      const auto *GEP = llvm::cast<llvm::GEPOperator>(CE);
      PointerAbstractValue base =
          resolvePointerValue(state, GEP->getPointerOperand(), oracle, dl, F);
      if (base.isBottom() || base.isDefinitelyNull())
        return base;
      const Interval delta = computeGepByteDelta(
          *GEP, *dl,
          [&](const llvm::Value *idx) { return getSignedInterval(state, idx); });
      if (delta.isBottom())
        return PointerAbstractValue::bottom();
      base.offset = base.offset.add(delta);
      if (!GEP->isInBounds() && !GEP->hasAllZeroIndices()) {
        const bool strictlyInBounds =
            base.offset.lo && base.offset.hi && base.allocBytes.lo &&
            *base.offset.lo >= 0 && *base.offset.hi < *base.allocBytes.lo;
        if (!strictlyInBounds)
          base.mayBeNull = true;
      }
      return base;
    }
  }
  return PointerAbstractValue::top();
}

void foldRecencyForRegion(WrappedIntervalState &state, uint32_t summaryId,
                          uint32_t recentId) {
  if (summaryId == 0 || recentId == 0 || summaryId == recentId)
    return;
  state.regionMemory().foldRecentToSummary(recentId, summaryId);
  state.pointerRegionMemory().foldRecentToSummary(recentId, summaryId);
  state.zeroInitRegions().erase(recentId);
  for (auto &kv : state.pointers())
    kv.second.replaceRegionId(recentId, summaryId);
  state.pointerRegionMemory().transformValues(
      [&](PointerAbstractValue &pv) {
        pv.replaceRegionId(recentId, summaryId);
      });
}

void tightenWrappedOperand(WrappedIntervalState &out, const llvm::Value *v,
                           const WrappedInterval &req) {
  if (out.isBottom() || !v || llvm::isa<llvm::Constant>(v))
    return;
  WrappedInterval cur = getWrappedValue(out, v);
  WrappedInterval next = cur.meet(req);
  if (next.isBottom()) {
    out.setBottom(true);
    return;
  }
  out.set(v, next);
  if (auto orig = out.getOrigin(v)) {
    const unsigned bw = valueBitWidth(orig->base);
    if (bw == next.width()) {
      WrappedInterval baseReq = next.sub(
          WrappedInterval::point(static_cast<uint64_t>(orig->delta), bw));
      WrappedInterval curBase = getWrappedValue(out, orig->base);
      WrappedInterval nextBase = curBase.meet(baseReq);
      if (nextBase.isBottom()) {
        out.setBottom(true);
        return;
      }
      if (!llvm::isa<llvm::Constant>(orig->base))
        out.set(orig->base, nextBase);
    }
  }
}

WrappedIntervalState refineForPredicate(WrappedIntervalState out,
                                        const llvm::ICmpInst &cmp, bool truthy,
                                        const HeapRegionOracle *oracle,
                                        const llvm::DataLayout *dl) {
  if (out.isBottom())
    return out;
  const llvm::Value *lhs = cmp.getOperand(0);
  const llvm::Value *rhs = cmp.getOperand(1);
  const llvm::Function *F = cmp.getFunction();
  llvm::CmpInst::Predicate pred =
      truthy ? cmp.getPredicate() : cmp.getInversePredicate();

  if (lhs->getType()->isPointerTy() && rhs->getType()->isPointerTy()) {
    PointerAbstractValue pL = resolvePointerValue(out, lhs, oracle, dl, F);
    PointerAbstractValue pR = resolvePointerValue(out, rhs, oracle, dl, F);
    if (pL.isBottom() || pR.isBottom())
      return WrappedIntervalState(true);
    if (pred == llvm::CmpInst::ICMP_EQ) {
      if (pL.isDefinitelyNull() && !llvm::isa<llvm::Constant>(rhs)) {
        if (pR.isDefinitelyNonNull())
          return WrappedIntervalState(true);
        out.setPointer(rhs, PointerAbstractValue::nullPtr());
        out.set(rhs, WrappedInterval::point(0, 64));
        return out;
      }
      if (pR.isDefinitelyNull() && !llvm::isa<llvm::Constant>(lhs)) {
        if (pL.isDefinitelyNonNull())
          return WrappedIntervalState(true);
        out.setPointer(lhs, PointerAbstractValue::nullPtr());
        out.set(lhs, WrappedInterval::point(0, 64));
        return out;
      }
    } else if (pred == llvm::CmpInst::ICMP_NE) {
      if (pL.isDefinitelyNull() && pR.isDefinitelyNull())
        return WrappedIntervalState(true);
      if (pL.isDefinitelyNull() && !llvm::isa<llvm::Constant>(rhs)) {
        pR.mayBeNull = false;
        out.setPointer(rhs, pR);
      } else if (pR.isDefinitelyNull() && !llvm::isa<llvm::Constant>(lhs)) {
        pL.mayBeNull = false;
        out.setPointer(lhs, pL);
      }
    } else if (llvm::CmpInst::isUnsigned(pred)) {
      auto bL = pL.singleKnownRegionId();
      auto bR = pR.singleKnownRegionId();
      if (bL && bR && *bL == *bR && pL.offset.lo && *pL.offset.lo >= 0 &&
          pR.offset.lo && *pR.offset.lo >= 0) {
        Interval oL = pL.offset, oR = pR.offset;
        if (pred == llvm::CmpInst::ICMP_ULT && oR.hi &&
            *oR.hi > std::numeric_limits<int64_t>::min())
          oL = oL.intersect(Interval{std::nullopt, *oR.hi - 1, false});
        else if (pred == llvm::CmpInst::ICMP_ULE)
          oL = oL.intersect(Interval{std::nullopt, oR.hi, false});
        else if (pred == llvm::CmpInst::ICMP_UGT && oR.lo &&
                 *oR.lo < std::numeric_limits<int64_t>::max())
          oL = oL.intersect(Interval{*oR.lo + 1, std::nullopt, false});
        else if (pred == llvm::CmpInst::ICMP_UGE)
          oL = oL.intersect(Interval{oR.lo, std::nullopt, false});
        if (oL.isBottom())
          return WrappedIntervalState(true);
        pL.offset = oL;
        if (!llvm::isa<llvm::Constant>(lhs))
          out.setPointer(lhs, pL);
      }
    }
    return out;
  }

  if (!lhs->getType()->isIntegerTy() || lhs->getType()->getIntegerBitWidth() > 64)
    return out;
  const unsigned bw = valueBitWidth(lhs);
  const uint64_t m = WrappedInterval::maskForWidth(bw);
  const WrappedInterval wL = getWrappedValue(out, lhs);
  const WrappedInterval wR = getWrappedValue(out, rhs);
  if (wL.isBottom() || wR.isBottom())
    return WrappedIntervalState(true);

  if (pred == llvm::CmpInst::ICMP_EQ) {
    WrappedInterval inter = wL.meet(wR);
    if (inter.isBottom())
      return WrappedIntervalState(true);
    tightenWrappedOperand(out, lhs, inter);
    tightenWrappedOperand(out, rhs, inter);
    return out;
  }
  if (pred == llvm::CmpInst::ICMP_NE) {
    if (wL.isPoint() && wR.isPoint() && wL.lo() == wR.lo())
      return WrappedIntervalState(true);
    if (wR.isPoint() && !wL.isTop()) {
      if (wL.lo() == wR.lo())
        tightenWrappedOperand(out, lhs,
                              WrappedInterval::makeRange((wL.lo() + 1) & m, wL.hi(), bw));
      else if (wL.hi() == wR.lo())
        tightenWrappedOperand(out, lhs,
                              WrappedInterval::makeRange(wL.lo(), (wL.hi() - 1) & m, bw));
    }
    return out;
  }

  if (llvm::CmpInst::isUnsigned(pred)) {
    const uint64_t maxU = m;
    Interval uR = wR.toUnsignedInterval();
    Interval uL = wL.toUnsignedInterval();
    const uint64_t rLo = uR.lo ? static_cast<uint64_t>(*uR.lo) : 0;
    const uint64_t rHi = uR.hi ? static_cast<uint64_t>(*uR.hi) : maxU;
    const uint64_t lLo = uL.lo ? static_cast<uint64_t>(*uL.lo) : 0;
    const uint64_t lHi = uL.hi ? static_cast<uint64_t>(*uL.hi) : maxU;

    if (pred == llvm::CmpInst::ICMP_ULT) {
      if (rHi == 0)
        return WrappedIntervalState(true);
      tightenWrappedOperand(out, lhs, WrappedInterval::makeRange(0, rHi - 1, bw));
      if (lLo < maxU)
        tightenWrappedOperand(out, rhs,
                              WrappedInterval::makeRange(lLo + 1, maxU, bw));
    } else if (pred == llvm::CmpInst::ICMP_ULE) {
      tightenWrappedOperand(out, lhs, WrappedInterval::makeRange(0, rHi, bw));
      tightenWrappedOperand(out, rhs, WrappedInterval::makeRange(lLo, maxU, bw));
    } else if (pred == llvm::CmpInst::ICMP_UGT) {
      if (rLo == maxU)
        return WrappedIntervalState(true);
      tightenWrappedOperand(out, lhs,
                            WrappedInterval::makeRange(rLo + 1, maxU, bw));
      if (lHi > 0)
        tightenWrappedOperand(out, rhs,
                              WrappedInterval::makeRange(0, lHi - 1, bw));
    } else if (pred == llvm::CmpInst::ICMP_UGE) {
      tightenWrappedOperand(out, lhs, WrappedInterval::makeRange(rLo, maxU, bw));
      tightenWrappedOperand(out, rhs, WrappedInterval::makeRange(0, lHi, bw));
    }
    return out;
  }

  if (llvm::CmpInst::isSigned(pred)) {
    const int64_t minS = WrappedInterval::minSigned(bw);
    const int64_t maxS = WrappedInterval::maxSigned(bw);
    Interval sL = wL.toSignedInterval();
    Interval sR = wR.toSignedInterval();
    const int64_t rLo = sR.lo.value_or(minS);
    const int64_t rHi = sR.hi.value_or(maxS);
    const int64_t lLo = sL.lo.value_or(minS);
    const int64_t lHi = sL.hi.value_or(maxS);
    if (pred == llvm::CmpInst::ICMP_SLT) {
      if (rHi == minS)
        return WrappedIntervalState(true);
      tightenWrappedOperand(
          out, lhs,
          WrappedInterval::makeRange(static_cast<uint64_t>(minS),
                                     static_cast<uint64_t>(rHi - 1), bw));
      if (lLo < maxS)
        tightenWrappedOperand(
            out, rhs,
            WrappedInterval::makeRange(static_cast<uint64_t>(lLo + 1),
                                       static_cast<uint64_t>(maxS), bw));
    } else if (pred == llvm::CmpInst::ICMP_SLE) {
      tightenWrappedOperand(
          out, lhs,
          WrappedInterval::makeRange(static_cast<uint64_t>(minS),
                                     static_cast<uint64_t>(rHi), bw));
      tightenWrappedOperand(
          out, rhs,
          WrappedInterval::makeRange(static_cast<uint64_t>(lLo),
                                     static_cast<uint64_t>(maxS), bw));
    } else if (pred == llvm::CmpInst::ICMP_SGT) {
      if (rLo == maxS)
        return WrappedIntervalState(true);
      tightenWrappedOperand(
          out, lhs,
          WrappedInterval::makeRange(static_cast<uint64_t>(rLo + 1),
                                     static_cast<uint64_t>(maxS), bw));
      if (lHi > minS)
        tightenWrappedOperand(
            out, rhs,
            WrappedInterval::makeRange(static_cast<uint64_t>(minS),
                                       static_cast<uint64_t>(lHi - 1), bw));
    } else if (pred == llvm::CmpInst::ICMP_SGE) {
      tightenWrappedOperand(
          out, lhs,
          WrappedInterval::makeRange(static_cast<uint64_t>(rLo),
                                     static_cast<uint64_t>(maxS), bw));
      tightenWrappedOperand(
          out, rhs,
          WrappedInterval::makeRange(static_cast<uint64_t>(minS),
                                     static_cast<uint64_t>(lHi), bw));
    }
  }
  return out;
}

WrappedIntervalState refineForCondition(WrappedIntervalState out,
                                        const llvm::Value *cond, bool truthy,
                                        const HeapRegionOracle *oracle,
                                        const llvm::DataLayout *dl,
                                        unsigned depth = 0) {
  if (out.isBottom() || !cond)
    return out;
  if (const auto *C = llvm::dyn_cast<llvm::ConstantInt>(cond))
    return ((!C->isZero()) == truthy) ? out : WrappedIntervalState(true);
  if (const auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(cond)) {
    out = refineForPredicate(std::move(out), *cmp, truthy, oracle, dl);
    if (out.isBottom())
      return out;
  } else if (const auto *bo = llvm::dyn_cast<llvm::BinaryOperator>(cond)) {
    if (bo->getType()->isIntegerTy(1) && depth < 8) {
      if (bo->getOpcode() == llvm::Instruction::And && truthy) {
        out = refineForCondition(std::move(out), bo->getOperand(0), true, oracle,
                                 dl, depth + 1);
        out = refineForCondition(std::move(out), bo->getOperand(1), true, oracle,
                                 dl, depth + 1);
      } else if (bo->getOpcode() == llvm::Instruction::Or && !truthy) {
        out = refineForCondition(std::move(out), bo->getOperand(0), false,
                                 oracle, dl, depth + 1);
        out = refineForCondition(std::move(out), bo->getOperand(1), false,
                                 oracle, dl, depth + 1);
      } else if (bo->getOpcode() == llvm::Instruction::Xor) {
        if (const auto *c0 =
                llvm::dyn_cast<llvm::ConstantInt>(bo->getOperand(0));
            c0 && c0->getBitWidth() == 1) {
          out = refineForCondition(std::move(out), bo->getOperand(1),
                                   c0->isOne() ? !truthy : truthy, oracle, dl,
                                   depth + 1);
        } else if (const auto *c1 =
                       llvm::dyn_cast<llvm::ConstantInt>(bo->getOperand(1));
                   c1 && c1->getBitWidth() == 1) {
          out = refineForCondition(std::move(out), bo->getOperand(0),
                                   c1->isOne() ? !truthy : truthy, oracle, dl,
                                   depth + 1);
        }
      }
    }
  } else if (const auto *z = llvm::dyn_cast<llvm::ZExtInst>(cond)) {
    if (z->getSrcTy()->isIntegerTy(1) && depth < 8)
      return refineForCondition(std::move(out), z->getOperand(0), truthy,
                                oracle, dl, depth + 1);
  }
  if (cond->getType()->isIntegerTy(1)) {
    tightenWrappedOperand(out, cond,
                          WrappedInterval::point(truthy ? 1 : 0, 1));
  }
  return out;
}

WrappedInterval transferWrappedScalar(const llvm::Instruction &I,
                                      WrappedIntervalState &out,
                                      const HeapRegionOracle *oracle,
                                      const llvm::DataLayout *dl) {
  const unsigned w = valueBitWidth(&I);
  const auto *op0 = I.getNumOperands() >= 1 ? I.getOperand(0) : nullptr;
  const auto *op1 = I.getNumOperands() >= 2 ? I.getOperand(1) : nullptr;
  switch (I.getOpcode()) {
  case llvm::Instruction::Add: {
    WrappedInterval L = getWrappedValue(out, op0);
    WrappedInterval R = getWrappedValue(out, op1);
    if (!llvm::isa<llvm::Constant>(op0)) {
      if (const auto *C1 = llvm::dyn_cast<llvm::ConstantInt>(op1);
          C1 && C1->getBitWidth() <= 64) {
        out.setOrigin(&I, {op0, C1->getSExtValue()});
      }
    } else if (!llvm::isa<llvm::Constant>(op1)) {
      if (const auto *C0 = llvm::dyn_cast<llvm::ConstantInt>(op0);
          C0 && C0->getBitWidth() <= 64) {
        out.setOrigin(&I, {op1, C0->getSExtValue()});
      }
    }
    return L.add(R);
  }
  case llvm::Instruction::Sub: {
    WrappedInterval L = getWrappedValue(out, op0);
    WrappedInterval R = getWrappedValue(out, op1);
    if (!llvm::isa<llvm::Constant>(op0)) {
      if (const auto *C1 = llvm::dyn_cast<llvm::ConstantInt>(op1);
          C1 && C1->getBitWidth() <= 64 &&
          C1->getSExtValue() != std::numeric_limits<int64_t>::min()) {
        out.setOrigin(&I, {op0, -C1->getSExtValue()});
      }
    }
    return L.sub(R);
  }
  case llvm::Instruction::Mul:
    return getWrappedValue(out, op0).mul(getWrappedValue(out, op1));
  case llvm::Instruction::Xor: {
    WrappedInterval L = getWrappedValue(out, op0);
    WrappedInterval R = getWrappedValue(out, op1);
    if (L.isPoint() && R.isPoint())
      return WrappedInterval::point(L.lo() ^ R.lo(), w);
    if (R.isPoint() && R.lo() == WrappedInterval::maskForWidth(w))
      return L.bitNot();
    return WrappedInterval::top(w);
  }
  case llvm::Instruction::And: {
    WrappedInterval L = getWrappedValue(out, op0);
    WrappedInterval R = getWrappedValue(out, op1);
    if (L.isPoint() && R.isPoint())
      return WrappedInterval::point(L.lo() & R.lo(), w);
    if (R.isPoint())
      return WrappedInterval::makeRange(0, R.lo(), w);
    if (L.isPoint())
      return WrappedInterval::makeRange(0, L.lo(), w);
    return WrappedInterval::top(w);
  }
  case llvm::Instruction::Or: {
    WrappedInterval L = getWrappedValue(out, op0);
    WrappedInterval R = getWrappedValue(out, op1);
    if (L.isPoint() && R.isPoint())
      return WrappedInterval::point(L.lo() | R.lo(), w);
    return WrappedInterval::top(w);
  }
  case llvm::Instruction::Shl: {
    WrappedInterval L = getWrappedValue(out, op0);
    WrappedInterval R = getWrappedValue(out, op1);
    if (R.isPoint() && R.lo() < w) {
      if (L.isPoint())
        return WrappedInterval::point(L.lo() << R.lo(), w);
      uint64_t factor = uint64_t{1} << R.lo();
      return L.mul(WrappedInterval::point(factor, w));
    }
    return WrappedInterval::top(w);
  }
  case llvm::Instruction::LShr: {
    WrappedInterval L = getWrappedValue(out, op0);
    WrappedInterval R = getWrappedValue(out, op1);
    if (R.isPoint() && R.lo() < w && !L.crossesNorthPole() && !L.isTop()) {
      return WrappedInterval::makeRange(L.lo() >> R.lo(), L.hi() >> R.lo(), w);
    }
    return WrappedInterval::top(w);
  }
  case llvm::Instruction::AShr: {
    WrappedInterval L = getWrappedValue(out, op0);
    WrappedInterval R = getWrappedValue(out, op1);
    if (R.isPoint() && R.lo() < w && !L.crossesSouthPole() && !L.isTop()) {
      int64_t sl = WrappedInterval::signExtend(L.lo(), w) >> R.lo();
      int64_t sh = WrappedInterval::signExtend(L.hi(), w) >> R.lo();
      return WrappedInterval::makeRange(static_cast<uint64_t>(sl),
                                        static_cast<uint64_t>(sh), w);
    }
    return WrappedInterval::top(w);
  }
  case llvm::Instruction::UDiv: {
    WrappedInterval L = getWrappedValue(out, op0);
    WrappedInterval R = getWrappedValue(out, op1);
    if (!L.crossesNorthPole() && !L.isTop() && !R.crossesNorthPole() &&
        !R.isTop() && R.lo() > 0) {
      return WrappedInterval::makeRange(L.lo() / R.hi(), L.hi() / R.lo(), w);
    }
    return WrappedInterval::top(w);
  }
  case llvm::Instruction::SDiv: {
    WrappedInterval L = getWrappedValue(out, op0);
    WrappedInterval R = getWrappedValue(out, op1);
    if (!L.crossesSouthPole() && !L.isTop() && R.isPoint()) {
      int64_t d = WrappedInterval::signExtend(R.lo(), w);
      if (d != 0) {
        int64_t al = WrappedInterval::signExtend(L.lo(), w);
        int64_t ah = WrappedInterval::signExtend(L.hi(), w);
        const int64_t minS = WrappedInterval::minSigned(w);
        if (!(d == -1 && al == minS)) {
          int64_t q1 = al / d;
          int64_t q2 = ah / d;
          return WrappedInterval::makeRange(
              static_cast<uint64_t>(std::min(q1, q2)),
              static_cast<uint64_t>(std::max(q1, q2)), w);
        }
      }
    }
    return WrappedInterval::top(w);
  }
  case llvm::Instruction::URem: {
    WrappedInterval L = getWrappedValue(out, op0);
    WrappedInterval R = getWrappedValue(out, op1);
    if (!R.crossesNorthPole() && !R.isTop() && R.hi() > 0) {
      if (R.isPoint() && !L.crossesNorthPole() && !L.isTop() && L.hi() < R.lo())
        return L;
      return WrappedInterval::makeRange(0, R.hi() - 1, w);
    }
    return WrappedInterval::top(w);
  }
  case llvm::Instruction::SRem: {
    WrappedInterval L = getWrappedValue(out, op0);
    WrappedInterval R = getWrappedValue(out, op1);
    if (!R.crossesSouthPole() && !R.isTop()) {
      int64_t rl = WrappedInterval::signExtend(R.lo(), w);
      int64_t rh = WrappedInterval::signExtend(R.hi(), w);
      if (rl > 0) {
        if (!L.crossesSouthPole() && !L.isTop() &&
            WrappedInterval::signExtend(L.lo(), w) >= 0) {
          int64_t lh = WrappedInterval::signExtend(L.hi(), w);
          int64_t hi = (R.isPoint() && lh < rh) ? lh : (rh - 1);
          return WrappedInterval::makeRange(0, static_cast<uint64_t>(hi), w);
        }
        return WrappedInterval::makeRange(
            static_cast<uint64_t>(-(rh - 1)),
            static_cast<uint64_t>(rh - 1), w);
      }
    }
    return WrappedInterval::top(w);
  }
  case llvm::Instruction::Trunc:
    return getWrappedValue(out, op0).truncTo(w);
  case llvm::Instruction::ZExt:
    return getWrappedValue(out, op0).zextTo(w);
  case llvm::Instruction::SExt:
    return getWrappedValue(out, op0).sextTo(w);
  case llvm::Instruction::BitCast:
  case llvm::Instruction::PtrToInt:
  case llvm::Instruction::IntToPtr:
    return getWrappedValue(out, op0).coerceWidth(w);
  case llvm::Instruction::Select: {
    WrappedInterval cond = getWrappedValue(out, I.getOperand(0));
    WrappedInterval tv = getWrappedValue(out, I.getOperand(1));
    WrappedInterval fv = getWrappedValue(out, I.getOperand(2));
    if (!cond.isBottom() && !cond.containsZero())
      return tv;
    if (cond.isPoint() && cond.lo() == 0)
      return fv;
    return tv.join(fv);
  }
  case llvm::Instruction::ICmp: {
    const auto *Cmp = llvm::cast<llvm::ICmpInst>(&I);
    WrappedInterval L = getWrappedValue(out, op0);
    WrappedInterval R = getWrappedValue(out, op1);
    if (L.isBottom() || R.isBottom())
      return WrappedInterval::bottom(1);
    WrappedIntervalState tSt = refineForPredicate(out, *Cmp, true, oracle, dl);
    WrappedIntervalState fSt = refineForPredicate(out, *Cmp, false, oracle, dl);
    if (tSt.isBottom() && fSt.isBottom())
      return WrappedInterval::bottom(1);
    if (fSt.isBottom())
      return WrappedInterval::point(1, 1);
    if (tSt.isBottom())
      return WrappedInterval::point(0, 1);
    return WrappedInterval::top(1);
  }
  default:
    return WrappedInterval::top(w);
  }
}

} // namespace

const HeapRegionOracle *
WrappedIntervalDomain::resolveOracle(const llvm::Module *M) const {
  if (oracle_)
    return oracle_;
  if (!aliasAnalysis_ || !M)
    return nullptr;
  if (!ownedOracle_ || ownedOracleModule_ != M) {
    ownedOracle_ = std::make_shared<HeapRegionOracle>(*M, aliasAnalysis_);
    ownedOracleModule_ = M;
  }
  return ownedOracle_.get();
}

bool WrappedIntervalDomain::leq(const State &a, const State &b) const {
  if (a.isBottom())
    return true;
  if (b.isBottom())
    return false;
  for (const auto &kv : b.values()) {
    WrappedInterval wa =
        a.get(kv.first).value_or(WrappedInterval::top(kv.second.width()));
    if (!wa.leq(kv.second))
      return false;
  }
  if (!a.regionMemory().leq(b.regionMemory()))
    return false;
  if (!a.pointerRegionMemory().leq(b.pointerRegionMemory()))
    return false;
  for (const auto &kv : b.pointers()) {
    auto pa = a.getPointer(kv.first).value_or(PointerAbstractValue::top());
    if (!pa.leq(kv.second))
      return false;
  }
  for (uint32_t z : b.zeroInitRegions()) {
    if (a.zeroInitRegions().count(z) == 0)
      return false;
  }
  return true;
}

WrappedIntervalState WrappedIntervalDomain::join(const State &a,
                                                 const State &b) const {
  if (a.isBottom())
    return b;
  if (b.isBottom())
    return a;
  State r(false);
  for (const auto &kv : a.values()) {
    auto ob = b.get(kv.first);
    if (!ob)
      continue;
    r.set(kv.first, kv.second.join(*ob));
  }
  for (const auto &kv : a.origins()) {
    auto ob = b.getOrigin(kv.first);
    if (ob && *ob == kv.second)
      r.setOrigin(kv.first, kv.second);
  }
  r.regionMemory() = a.regionMemory();
  r.regionMemory().joinWith(b.regionMemory());
  r.pointerRegionMemory() = a.pointerRegionMemory();
  r.pointerRegionMemory().joinWith(b.pointerRegionMemory());
  for (const auto &kv : a.pointers()) {
    auto ob = b.getPointer(kv.first);
    if (!ob)
      continue;
    r.setPointer(kv.first, kv.second.join(*ob));
  }
  for (uint32_t z : a.zeroInitRegions()) {
    if (b.zeroInitRegions().count(z) != 0)
      r.zeroInitRegions().insert(z);
  }
  return r;
}

WrappedIntervalState WrappedIntervalDomain::widen(const State &previous,
                                                  const State &next) const {
  return widenWithThresholds(previous, next, {});
}

WrappedIntervalState WrappedIntervalDomain::widenWithThresholds(
    const State &previous, const State &next,
    const std::vector<int64_t> &thresholds) const {
  if (next.isBottom())
    return previous;
  if (previous.isBottom())
    return next;
  State r(false);
  for (const auto &kv : next.values()) {
    auto op = previous.get(kv.first);
    if (!op)
      continue;
    r.set(kv.first, thresholds.empty()
                        ? op->widen(kv.second)
                        : op->widenWithThresholds(kv.second, thresholds));
  }
  for (const auto &kv : next.origins()) {
    auto op = previous.getOrigin(kv.first);
    if (op && *op == kv.second)
      r.setOrigin(kv.first, kv.second);
  }
  r.regionMemory() = previous.regionMemory();
  r.regionMemory().widenWithFn(next.regionMemory(),
                               [&](const Interval &a, const Interval &b) {
                                 return thresholds.empty()
                                            ? a.widen(b)
                                            : a.widenWithThresholds(b, thresholds);
                               });
  r.pointerRegionMemory() = previous.pointerRegionMemory();
  r.pointerRegionMemory().widenWithFn(
      next.pointerRegionMemory(),
      [&](const PointerAbstractValue &a, const PointerAbstractValue &b) {
        return thresholds.empty()
                   ? a.widen(b)
                   : a.widenWithThresholds(b, thresholds);
      });
  for (const auto &kv : next.pointers()) {
    auto op = previous.getPointer(kv.first);
    if (!op)
      continue;
    r.setPointer(kv.first,
                 thresholds.empty()
                     ? op->widen(kv.second)
                     : op->widenWithThresholds(kv.second, thresholds));
  }
  for (uint32_t z : previous.zeroInitRegions()) {
    if (next.zeroInitRegions().count(z) != 0)
      r.zeroInitRegions().insert(z);
  }
  return r;
}

WrappedIntervalState WrappedIntervalDomain::narrow(const State &previous,
                                                   const State &next) const {
  if (previous.isBottom() || next.isBottom())
    return bottom();
  State r(false);
  for (const auto &kv : previous.values()) {
    auto on = next.get(kv.first);
    WrappedInterval wv = on ? kv.second.narrow(*on) : kv.second;
    if (wv.isBottom())
      return bottom();
    r.set(kv.first, wv);
  }
  for (const auto &kv : next.values()) {
    if (!previous.get(kv.first).has_value())
      r.set(kv.first, kv.second);
  }
  for (const auto &kv : previous.origins())
    r.setOrigin(kv.first, kv.second);
  for (const auto &kv : next.origins()) {
    if (!previous.getOrigin(kv.first).has_value())
      r.setOrigin(kv.first, kv.second);
  }
  bool hitBottom = false;
  r.regionMemory() = previous.regionMemory();
  r.regionMemory().narrowWithFn(next.regionMemory(),
                                [&](const Interval &a, const Interval &b) {
                                  Interval n = a.narrow(b);
                                  if (n.isBottom())
                                    hitBottom = true;
                                  return n;
                                });
  if (hitBottom)
    return bottom();
  r.pointerRegionMemory() = previous.pointerRegionMemory();
  r.pointerRegionMemory().narrowWithFn(
      next.pointerRegionMemory(),
      [&](const PointerAbstractValue &a, const PointerAbstractValue &b) {
        PointerAbstractValue n = a.narrow(b);
        if (n.isBottom())
          hitBottom = true;
        return n;
      });
  if (hitBottom)
    return bottom();
  for (const auto &kv : previous.pointers()) {
    auto on = next.getPointer(kv.first);
    PointerAbstractValue pv = on ? kv.second.narrow(*on) : kv.second;
    if (pv.isBottom())
      return bottom();
    r.setPointer(kv.first, pv);
  }
  for (const auto &kv : next.pointers()) {
    if (!previous.getPointer(kv.first).has_value())
      r.setPointer(kv.first, kv.second);
  }
  r.zeroInitRegions() = previous.zeroInitRegions();
  r.zeroInitRegions().insert(next.zeroInitRegions().begin(),
                             next.zeroInitRegions().end());
  return r;
}

WrappedIntervalState WrappedIntervalDomain::post(const Transition &t,
                                                  const State &in) const {
  if (in.isBottom() || t.kind != TransitionKind::Edge || !t.source)
    return in;

  State out = in;
  const llvm::Function &F = *t.source->getParent();
  const llvm::Module *M = F.getParent();
  const HeapRegionOracle *O = M ? resolveOracle(M) : oracle_;
  const llvm::DataLayout *dl = M ? &M->getDataLayout() : nullptr;

  auto havocNonConfined = [&]() {
    if (!O) {
      out.clearRegionMemory();
      return;
    }
    auto notConfined = [&](const RegionKey &k) {
      return !O->isStrictlyLocalTo(k.regionId, F);
    };
    out.regionMemory().eraseIf(notConfined);
    out.pointerRegionMemory().eraseIf(notConfined);
    for (auto zit = out.zeroInitRegions().begin();
         zit != out.zeroInitRegions().end();) {
      if (!O->isStrictlyLocalTo(*zit, F))
        zit = out.zeroInitRegions().erase(zit);
      else
        ++zit;
    }
  };

  auto applyCallEffect = [&](const llvm::CallBase &CB) {
    if (!O) {
      if (CB.getType()->isPointerTy())
        out.setPointer(&CB, PointerAbstractValue::top());
      else if (CB.getType()->isIntegerTy() &&
               CB.getType()->getIntegerBitWidth() <= 64)
        out.set(&CB, WrappedInterval::top(valueBitWidth(&CB)));
      return;
    }
    const CallModRefEffect eff = O->resolveModRef(CB);
    if (eff.modifiesUnknownMemory) {
      havocNonConfined();
    } else if (!eff.modifiedRegions.empty()) {
      std::vector<RegionKey> expanded = eff.modifiedRegions;
      for (const RegionKey &mk : eff.modifiedRegions) {
        if (auto rId = O->findRecentRegion(mk.regionId))
          expanded.push_back(RegionKey{*rId, mk.offset, mk.size, true});
      }
      out.regionMemory().havocRegions(expanded);
      out.pointerRegionMemory().havocRegions(expanded);
      for (const RegionKey &mk : expanded)
        out.zeroInitRegions().erase(mk.regionId);
    }
    if (eff.updatesOptind && eff.optindRegion) {
      out.regionMemory().strongUpdate(*eff.optindRegion,
                                      Interval{1, std::nullopt, false});
    }
    if (CB.getType()->isPointerTy()) {
      if (eff.returnsFreshAllocation) {
        std::optional<uint32_t> summaryId =
            O->getCanonicalAllocationRegionId(F, CB);
        uint32_t effId = 0;
        if (summaryId) {
          const uint32_t recentId = O->getOrCreateRecentRegion(*summaryId);
          if (recentId != 0) {
            foldRecencyForRegion(out, *summaryId, recentId);
            effId = recentId;
          } else {
            effId = *summaryId;
          }
          out.regionMemory().havocRegionId(effId);
          out.pointerRegionMemory().havocRegionId(effId);
          out.zeroInitRegions().erase(effId);
          if (eff.returnsZeroInitialized) {
            out.zeroInitRegions().insert(effId);
            out.regionMemory().setSmashed(effId, Interval::point(0), 0);
            out.pointerRegionMemory().setSmashed(
                effId, PointerAbstractValue::nullPtr(), 0);
          }
        }
        Interval allocIv = Interval::top();
        if (eff.freshAllocSizeBytes &&
            *eff.freshAllocSizeBytes <=
                static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
          allocIv =
              Interval::point(static_cast<int64_t>(*eff.freshAllocSizeBytes));
        } else {
          const DynamicAllocSizeArgs args = O->getDynamicAllocSizeArgs(CB);
          if (args.sizeArgIdx >= 0 &&
              static_cast<unsigned>(args.sizeArgIdx) < CB.arg_size()) {
            Interval s = getSignedInterval(
                out, CB.getArgOperand(static_cast<unsigned>(args.sizeArgIdx)));
            if (!s.isBottom() && s.lo && *s.lo >= 0)
              allocIv = s;
          }
        }
        const PointerObjectFacts pof = O->getPointerObjectFacts(F, &CB);
        out.setPointer(&CB, PointerAbstractValue::singleton(
                                effId, Interval::point(0), allocIv,
                                pof.mayBeNull));
      } else if (eff.returnsAliasToArg0 && CB.arg_size() >= 1) {
        PointerAbstractValue pv =
            resolvePointerValue(out, CB.getArgOperand(0), O, dl, &F);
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
        out.setPointer(&CB, pv);
      } else {
        const PointerObjectFacts pof = O->getPointerObjectFacts(F, &CB);
        PointerAbstractValue pv = PointerAbstractValue::top();
        pv.mayBeNull = pof.mayBeNull;
        out.setPointer(&CB, pv);
      }
    } else if (CB.getType()->isIntegerTy() &&
               CB.getType()->getIntegerBitWidth() <= 64) {
      const unsigned bw = valueBitWidth(&CB);
      Interval retIv = Interval::top();
      if (eff.returnIntMin.has_value())
        retIv.lo = *eff.returnIntMin;
      if (eff.returnIntMax.has_value())
        retIv.hi = *eff.returnIntMax;
      if (eff.returnIntMaxArgIdx >= 0 &&
          static_cast<unsigned>(eff.returnIntMaxArgIdx) < CB.arg_size()) {
        const Interval argIv = getSignedInterval(
            out, CB.getArgOperand(static_cast<unsigned>(eff.returnIntMaxArgIdx)));
        if (!argIv.isBottom() && argIv.lo && *argIv.lo >= 0 && argIv.hi) {
          retIv.hi = retIv.hi ? std::min(*retIv.hi, *argIv.hi) : argIv.hi;
        }
      }
      WrappedInterval wRes = WrappedInterval::top(bw);
      if (retIv.lo && *retIv.lo >= WrappedInterval::minSigned(bw)) {
        const int64_t hiBound =
            retIv.hi ? std::min(*retIv.hi, WrappedInterval::maxSigned(bw))
                     : WrappedInterval::maxSigned(bw);
        if (*retIv.lo <= hiBound) {
          wRes = WrappedInterval::makeRange(static_cast<uint64_t>(*retIv.lo),
                                            static_cast<uint64_t>(hiBound), bw);
        }
      }
      out.set(&CB, wRes);
    }
  };

  auto it = t.segmentStart ? t.segmentStart->getIterator() : t.source->begin();
  while (it != t.source->end() && llvm::isa<llvm::PHINode>(&*it))
    ++it;

  for (; it != t.source->end(); ++it) {
    const llvm::Instruction &I = *it;
    if (&I == t.stopBefore || I.isTerminator())
      break;
    out.clearOrigin(&I);
    if (I.getType()->isVoidTy()) {
      if (O && dl && llvm::isa<llvm::StoreInst>(&I)) {
        const auto *SI = llvm::cast<llvm::StoreInst>(&I);
        llvm::Type *valTy = SI->getValueOperand()->getType();
        const auto ts = dl->getTypeStoreSize(valTy);
        if (ts.isScalable()) {
          havocNonConfined();
        } else {
          ResolvedAccess ra = O->resolveAccess(
              F, &I, SI->getPointerOperand(), ts.getFixedSize(), valTy);
          if (ra.kind == AccessResolutionKind::ExactTargets) {
            for (const RegionKey &rk : ra.targets)
              out.zeroInitRegions().erase(rk.regionId);
            if (!SI->isVolatile() && valTy->isPointerTy()) {
              const PointerAbstractValue pv =
                  resolvePointerValue(out, SI->getValueOperand(), O, dl, &F);
              out.pointerRegionMemory().store(ra.targets, pv);
              if (pv.isDefinitelyNull())
                out.regionMemory().store(ra.targets, Interval::point(0));
              else
                out.regionMemory().havocRegions(ra.targets);
            } else if (!SI->isVolatile() && valTy->isIntegerTy()) {
              const Interval iv =
                  getSignedInterval(out, SI->getValueOperand());
              out.regionMemory().store(ra.targets, iv);
              out.pointerRegionMemory().havocRegions(ra.targets);
            } else {
              out.regionMemory().havocRegions(ra.targets);
              out.pointerRegionMemory().havocRegions(ra.targets);
            }
          } else if (ra.kind == AccessResolutionKind::Unknown) {
            havocNonConfined();
          }
        }
      } else if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
        const llvm::Value *op =
            CB->getCalledOperand() ? CB->getCalledOperand()->stripPointerCasts()
                                   : nullptr;
        const auto *callee = llvm::dyn_cast_or_null<llvm::Function>(op);
        if (callee && (callee->getName() == "llvm.assume" ||
                       callee->getName() == "__VERIFIER_assume" ||
                       callee->getName() == "__CPROVER_assume") &&
            CB->arg_size() >= 1) {
          out = refineForCondition(std::move(out), CB->getArgOperand(0), true,
                                   O, dl);
          if (out.isBottom())
            return out;
        } else if (O && llvm::isa<llvm::MemSetInst>(&I)) {
          const auto *MSI = llvm::cast<llvm::MemSetInst>(&I);
          uint64_t lenConst = 0;
          if (const auto *LCI =
                  llvm::dyn_cast<llvm::ConstantInt>(MSI->getLength())) {
            if (LCI->getBitWidth() <= 64)
              lenConst = LCI->getZExtValue();
          }
          ResolvedAccess ra =
              O->resolveAccess(F, &I, MSI->getRawDest(), lenConst, nullptr);
          const auto *ValCI =
              llvm::dyn_cast<llvm::ConstantInt>(MSI->getValue());
          const bool isZeroByte = ValCI && ValCI->isZero();
          if (ra.kind == AccessResolutionKind::ExactTargets) {
            for (const RegionKey &rk : ra.targets) {
              if (isZeroByte) {
                out.zeroInitRegions().insert(rk.regionId);
                out.regionMemory().setSmashed(rk.regionId, Interval::point(0),
                                              0);
                out.pointerRegionMemory().setSmashed(
                    rk.regionId, PointerAbstractValue::nullPtr(), 0);
              } else {
                out.zeroInitRegions().erase(rk.regionId);
                out.regionMemory().havocRegionId(rk.regionId);
                out.pointerRegionMemory().havocRegionId(rk.regionId);
              }
            }
          } else if (ra.kind == AccessResolutionKind::Unknown) {
            havocNonConfined();
          }
        } else {
          applyCallEffect(*CB);
        }
      }
      continue;
    }

    if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
      applyCallEffect(*CB);
      continue;
    }

    if (const auto *AI = llvm::dyn_cast<llvm::AllocaInst>(&I)) {
      Interval allocIv = Interval::top();
      if (dl && AI->getAllocatedType() && AI->getAllocatedType()->isSized()) {
        const auto ts = dl->getTypeAllocSize(AI->getAllocatedType());
        if (!ts.isScalable() &&
            ts.getFixedSize() <=
                static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
          Interval elemSz =
              Interval::point(static_cast<int64_t>(ts.getFixedSize()));
          Interval cnt = AI->isArrayAllocation()
                             ? getSignedInterval(out, AI->getArraySize())
                             : Interval::point(1);
          if (!cnt.isBottom() && cnt.lo && *cnt.lo >= 0)
            allocIv = cnt.multiply(elemSz);
        }
      }
      uint32_t effId = 0;
      if (O) {
        if (auto rid = O->getCanonicalAllocationRegionId(F, *AI)) {
          effId = *rid;
          out.regionMemory().havocRegionId(effId);
          out.pointerRegionMemory().havocRegionId(effId);
          out.zeroInitRegions().erase(effId);
        }
      }
      out.setPointer(&I, PointerAbstractValue::singleton(
                             effId, Interval::point(0), allocIv, false));
    } else if (const auto *GEP = llvm::dyn_cast<llvm::GetElementPtrInst>(&I)) {
      PointerAbstractValue bp =
          resolvePointerValue(out, GEP->getPointerOperand(), O, dl, &F);
      if (dl && !bp.isBottom() && !bp.isDefinitelyNull()) {
        Interval delta = computeGepByteDelta(
            *llvm::cast<llvm::GEPOperator>(GEP), *dl,
            [&](const llvm::Value *idx) { return getSignedInterval(out, idx); });
        bp.offset = bp.offset.add(delta);
        if (!GEP->isInBounds() && !GEP->hasAllZeroIndices()) {
          const bool ok = bp.offset.lo && bp.offset.hi && bp.allocBytes.lo &&
                          *bp.offset.lo >= 0 && *bp.offset.hi < *bp.allocBytes.lo;
          if (!ok)
            bp.mayBeNull = true;
        }
      }
      out.setPointer(&I, bp);
    } else if (const auto *LI = llvm::dyn_cast<llvm::LoadInst>(&I)) {
      if (LI->getType()->isPointerTy()) {
        PointerAbstractValue pLoaded = PointerAbstractValue::top();
        if (O && dl && !LI->isVolatile()) {
          const auto ts = dl->getTypeStoreSize(LI->getType());
          if (!ts.isScalable()) {
            ResolvedAccess ra = O->resolveAccess(
                F, &I, LI->getPointerOperand(), ts.getFixedSize(),
                LI->getType());
            if (ra.kind == AccessResolutionKind::ExactTargets &&
                !ra.targets.empty()) {
              pLoaded = out.pointerRegionMemory().load(ra.targets);
            }
          }
        }
        out.setPointer(&I, pLoaded);
      } else if (LI->getType()->isIntegerTy() &&
                 LI->getType()->getIntegerBitWidth() <= 64) {
        WrappedInterval wLoaded = WrappedInterval::top(valueBitWidth(&I));
        if (O && dl && !LI->isVolatile()) {
          const auto ts = dl->getTypeStoreSize(LI->getType());
          if (!ts.isScalable()) {
            ResolvedAccess ra = O->resolveAccess(
                F, &I, LI->getPointerOperand(), ts.getFixedSize(),
                LI->getType());
            if (ra.kind == AccessResolutionKind::ExactTargets &&
                !ra.targets.empty()) {
              Interval iv = out.regionMemory().load(ra.targets);
              if (!iv.isBottom() && !iv.isTop() && iv.lo && iv.hi &&
                  *iv.lo >= WrappedInterval::minSigned(wLoaded.width()) &&
                  *iv.hi <= WrappedInterval::maxSigned(wLoaded.width())) {
                wLoaded = WrappedInterval::makeRange(
                    static_cast<uint64_t>(*iv.lo),
                    static_cast<uint64_t>(*iv.hi), wLoaded.width());
              }
            }
          }
        }
        out.set(&I, wLoaded);
      }
    } else if (I.getType()->isPointerTy()) {
      PointerAbstractValue ptrRes = PointerAbstractValue::top();
      if (llvm::isa<llvm::BitCastInst>(&I)) {
        ptrRes = resolvePointerValue(out, I.getOperand(0), O, dl, &F);
      } else if (const auto *ASC = llvm::dyn_cast<llvm::AddrSpaceCastInst>(&I)) {
        if (ASC->getSrcAddressSpace() == 0 && ASC->getDestAddressSpace() == 0)
          ptrRes = resolvePointerValue(out, I.getOperand(0), O, dl, &F);
      } else if (llvm::isa<llvm::IntToPtrInst>(&I)) {
        WrappedInterval wv = getWrappedValue(out, I.getOperand(0));
        if (wv.isPoint() && wv.lo() == 0)
          ptrRes = PointerAbstractValue::nullPtr();
        else if (!wv.isBottom() && !wv.containsZero())
          ptrRes.mayBeNull = false;
      } else if (const auto *SI = llvm::dyn_cast<llvm::SelectInst>(&I)) {
        WrappedInterval cond = getWrappedValue(out, SI->getCondition());
        PointerAbstractValue tp =
            resolvePointerValue(out, SI->getTrueValue(), O, dl, &F);
        PointerAbstractValue fp =
            resolvePointerValue(out, SI->getFalseValue(), O, dl, &F);
        if (!cond.isBottom() && !cond.containsZero())
          ptrRes = tp;
        else if (cond.isPoint() && cond.lo() == 0)
          ptrRes = fp;
        else
          ptrRes = tp.join(fp);
      }
      out.setPointer(&I, ptrRes);
    } else if (I.getType()->isIntegerTy() &&
               I.getType()->getIntegerBitWidth() <= 64) {
      out.set(&I, transferWrappedScalar(I, out, O, dl));
      if (out.isBottom())
        return out;
    }
  }

  if (t.stopBefore == nullptr && t.landsAtBlockEntry()) {
    const llvm::Instruction *term = t.source->getTerminator();
    if (const auto *br = llvm::dyn_cast<llvm::BranchInst>(term);
        br && br->isConditional()) {
      if (br->getSuccessor(0) == br->getSuccessor(1)) {
        if (br->getSuccessor(0) != t.target)
          return bottom();
      } else if (br->getSuccessor(0) == t.target) {
        out = refineForCondition(std::move(out), br->getCondition(), true, O, dl);
      } else if (br->getSuccessor(1) == t.target) {
        out = refineForCondition(std::move(out), br->getCondition(), false, O, dl);
      } else {
        return bottom();
      }
    } else if (const auto *sw = llvm::dyn_cast<llvm::SwitchInst>(term)) {
      const llvm::Value *cond = sw->getCondition();
      if (cond && cond->getType()->isIntegerTy() &&
          cond->getType()->getIntegerBitWidth() <= 64 &&
          !llvm::isa<llvm::Constant>(cond)) {
        const unsigned cw = valueBitWidth(cond);
        WrappedInterval matched = WrappedInterval::bottom(cw);
        const bool isDefault = (sw->getDefaultDest() == t.target);
        for (const auto &c : sw->cases()) {
          if (c.getCaseSuccessor() == t.target) {
            matched = matched.join(
                WrappedInterval::point(c.getCaseValue()->getZExtValue(), cw));
          }
        }
        if (!matched.isBottom() && !isDefault) {
          tightenWrappedOperand(out, cond, matched);
        }
      }
    }
    if (out.isBottom())
      return out;
    if (t.target) {
      std::vector<std::pair<const llvm::PHINode *, WrappedInterval>> updates;
      std::vector<std::pair<const llvm::PHINode *, PointerAbstractValue>>
          ptrUpdates;
      for (const llvm::Instruction &I : *t.target) {
        const auto *phi = llvm::dyn_cast<llvm::PHINode>(&I);
        if (!phi)
          break;
        const int idx =
            phi->getBasicBlockIndex(const_cast<llvm::BasicBlock *>(t.source));
        const llvm::Value *inc =
            idx >= 0 ? phi->getIncomingValue(static_cast<unsigned>(idx))
                     : nullptr;
        if (phi->getType()->isPointerTy()) {
          ptrUpdates.emplace_back(
              phi,
              resolvePointerValue(out, inc, O, dl, t.target->getParent()));
        } else if (phi->getType()->isIntegerTy() &&
                   phi->getType()->getIntegerBitWidth() <= 64) {
          updates.emplace_back(phi, getWrappedValue(out, inc));
        }
      }
      for (const auto &u : updates) {
        out.clearOrigin(u.first);
        out.set(u.first, u.second);
      }
      for (const auto &u : ptrUpdates)
        out.setPointer(u.first, u.second);
    }
  }
  return out;
}

WrappedIntervalState
WrappedIntervalDomain::postCall(const Transition &t,
                                const State &callerState) const {
  if (callerState.isBottom() || !t.call || !t.callee)
    return callerState;
  State projected(false);
  const llvm::Function *caller = t.source ? t.source->getParent() : nullptr;
  const llvm::Module *M =
      t.callee ? t.callee->getParent()
               : (caller ? caller->getParent() : nullptr);
  const HeapRegionOracle *O = M ? resolveOracle(M) : oracle_;
  const llvm::DataLayout *dl = M ? &M->getDataLayout() : nullptr;

  for (const auto &kv : callerState.values()) {
    if (!isFunctionLocalValue(caller, kv.first))
      projected.set(kv.first, kv.second);
  }
  for (const auto &kv : callerState.pointers()) {
    if (!isFunctionLocalValue(caller, kv.first))
      projected.setPointer(kv.first, kv.second);
  }
  projected.regionMemory() = callerState.regionMemory();
  projected.pointerRegionMemory() = callerState.pointerRegionMemory();
  projected.zeroInitRegions() = callerState.zeroInitRegions();
  if (O) {
    auto drop = [&](const RegionKey &k) {
      return (caller && O->isStrictlyLocalTo(k.regionId, *caller)) ||
             O->isLocalAllocaOf(k.regionId, *t.callee);
    };
    projected.regionMemory().eraseIf(drop);
    projected.pointerRegionMemory().eraseIf(drop);
  }
  unsigned actualIdx = 0;
  for (const llvm::Argument &formal : t.callee->args()) {
    if (actualIdx >= t.call->arg_size())
      break;
    const llvm::Value *actual = t.call->getArgOperand(actualIdx);
    if (formal.getType()->isPointerTy()) {
      projected.setPointer(
          &formal, resolvePointerValue(callerState, actual, O, dl, caller));
    } else if (formal.getType()->isIntegerTy() &&
               formal.getType()->getIntegerBitWidth() <= 64) {
      projected.set(&formal, getWrappedValue(callerState, actual));
    }
    ++actualIdx;
  }
  return projected;
}

WrappedIntervalState WrappedIntervalDomain::postReturn(
    const Transition &t, const State &callerState,
    const State &calleeSummary) const {
  if (callerState.isBottom() || calleeSummary.isBottom())
    return bottom();
  State out = callerState;
  const llvm::Function *caller = t.source ? t.source->getParent() : nullptr;
  const llvm::Function *callee = t.callee;
  const llvm::Module *M =
      callee ? callee->getParent() : (caller ? caller->getParent() : nullptr);
  const HeapRegionOracle *O = M ? resolveOracle(M) : oracle_;
  const llvm::DataLayout *dl = M ? &M->getDataLayout() : nullptr;

  out.regionMemory() = calleeSummary.regionMemory();
  out.pointerRegionMemory() = calleeSummary.pointerRegionMemory();
  out.zeroInitRegions() = calleeSummary.zeroInitRegions();
  if (O && caller) {
    for (const auto &kv : callerState.regionMemory().entries()) {
      if (O->isStrictlyLocalTo(kv.first.regionId, *caller))
        out.regionMemory().strongUpdate(kv.first, kv.second);
    }
    for (const auto &kv : callerState.pointerRegionMemory().entries()) {
      if (O->isStrictlyLocalTo(kv.first.regionId, *caller))
        out.pointerRegionMemory().strongUpdate(kv.first, kv.second);
    }
  }
  if (t.call && !t.call->getType()->isVoidTy() && callee) {
    if (t.call->getType()->isPointerTy()) {
      PointerAbstractValue acc = PointerAbstractValue::bottom();
      for (const llvm::BasicBlock &bb : *callee) {
        if (const auto *ret =
                llvm::dyn_cast_or_null<llvm::ReturnInst>(bb.getTerminator());
            ret && ret->getNumOperands() > 0) {
          PointerAbstractValue p = resolvePointerValue(
              calleeSummary, ret->getReturnValue(), O, dl, callee);
          acc = acc.isBottom() ? p : acc.join(p);
        }
      }
      out.setPointer(t.call, acc.isBottom() ? PointerAbstractValue::top() : acc);
    } else if (t.call->getType()->isIntegerTy() &&
               t.call->getType()->getIntegerBitWidth() <= 64) {
      WrappedInterval acc = WrappedInterval::bottom(valueBitWidth(t.call));
      for (const llvm::BasicBlock &bb : *callee) {
        if (const auto *ret =
                llvm::dyn_cast_or_null<llvm::ReturnInst>(bb.getTerminator());
            ret && ret->getNumOperands() > 0) {
          WrappedInterval wv = getWrappedValue(calleeSummary, ret->getReturnValue());
          acc = acc.isBottom() ? wv : acc.join(wv);
        }
      }
      out.set(t.call,
              acc.isBottom() ? WrappedInterval::top(valueBitWidth(t.call)) : acc);
    }
  }
  return out;
}

WrappedInterval WrappedIntervalDomain::queryWrapped(const State &state,
                                                    const llvm::Value *v) {
  return getWrappedValue(state, v);
}

Interval WrappedIntervalDomain::queryInterval(const State &state,
                                              const llvm::Value *v) {
  return getSignedInterval(state, v);
}

PointerAbstractValue
WrappedIntervalDomain::queryPointer(const State &state, const llvm::Value *v,
                                    const HeapRegionOracle *oracle) {
  const llvm::Module *M = nullptr;
  const llvm::Function *F = nullptr;
  if (const auto *I = llvm::dyn_cast_or_null<llvm::Instruction>(v)) {
    F = I->getFunction();
    M = F ? F->getParent() : nullptr;
  } else if (const auto *Arg = llvm::dyn_cast_or_null<llvm::Argument>(v)) {
    F = Arg->getParent();
    M = F ? F->getParent() : nullptr;
  } else if (const auto *GV = llvm::dyn_cast_or_null<llvm::GlobalValue>(v)) {
    M = GV->getParent();
  }
  const llvm::DataLayout *dl = M ? &M->getDataLayout() : nullptr;
  return resolvePointerValue(state, v, oracle, dl, F);
}

WrappedIntervalState
WrappedIntervalDomain::assumeCondition(const State &in,
                                       const llvm::Value *condition,
                                       bool truthy) const {
  const llvm::Module *M = nullptr;
  if (const auto *I = llvm::dyn_cast_or_null<llvm::Instruction>(condition))
    M = I->getFunction() ? I->getFunction()->getParent() : nullptr;
  const HeapRegionOracle *O = M ? resolveOracle(M) : oracle_;
  const llvm::DataLayout *dl = M ? &M->getDataLayout() : nullptr;
  return refineForCondition(in, condition, truthy, O, dl);
}

void WrappedIntervalState::print(llvm::raw_ostream &out) const {
  if (isBottom_) {
    out << "  bottom\n";
    return;
  }
  if (values_.empty() && pointers_.empty()) {
    out << "  top\n";
    return;
  }
  for (const auto &kv : values_) {
    out << "  ";
    if (kv.first && kv.first->hasName())
      out << "%" << kv.first->getName();
    else
      out << kv.first;
    out << " : ";
    if (kv.second.isBottom())
      out << "bottom";
    else if (kv.second.isTop())
      out << "top";
    else
      out << "[" << kv.second.lo() << ", " << kv.second.hi() << "]_i"
          << kv.second.width();
    out << "\n";
  }
}
