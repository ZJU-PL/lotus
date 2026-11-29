//===-- Verification/Sifa/Domain/GaugeDomain.cpp --------------------------===//
//
// Self-contained pure-C++17 Gauge domain implementation.
//
//===----------------------------------------------------------------------===//

#include "Verification/Sifa/Domain/GaugeDomain.h"

#include "llvm/IR/Constants.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Operator.h"
#include "llvm/Support/raw_ostream.h"

#include "Alias/Infrastructure/AliasAnalysisWrapper/AliasAnalysisWrapper.h"
#include "Verification/Sifa/Domain/IntervalDomain.h"
#include "Verification/Sifa/HeapRegionOracle.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <set>
#include <vector>

using namespace lotus::sifa;

namespace {

int64_t satMul64(int64_t a, int64_t b, bool &ok) {
  int64_t r = 0;
  if (__builtin_mul_overflow(a, b, &r)) {
    ok = false;
    return 0;
  }
  return r;
}

int64_t satAdd64(int64_t a, int64_t b, bool &ok) {
  int64_t r = 0;
  if (__builtin_add_overflow(a, b, &r)) {
    ok = false;
    return 0;
  }
  return r;
}

int64_t satSub64(int64_t a, int64_t b, bool &ok) {
  int64_t r = 0;
  if (__builtin_sub_overflow(a, b, &r)) {
    ok = false;
    return 0;
  }
  return r;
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

std::optional<int64_t> constantIntValue(const llvm::Value *v) {
  const auto *C = llvm::dyn_cast_or_null<llvm::ConstantInt>(v);
  if (!C || C->getBitWidth() > 64)
    return std::nullopt;
  if (C->getBitWidth() == 1)
    return C->isZero() ? int64_t{0} : int64_t{1};
  return C->getSExtValue();
}

Interval evalBoundInterval(const GaugeValue &gv,
                           const std::map<uint32_t, Interval> &cBounds) {
  return gv.toInterval(cBounds);
}

uint32_t stableCounterId(const llvm::Value *anchor) {
  if (!anchor)
    return 1;
  uintptr_t p = reinterpret_cast<uintptr_t>(anchor);
  uint32_t h = static_cast<uint32_t>(p ^ (p >> 32) ^ (p >> 16));
  return h == 0 ? 1u : h;
}

} // namespace

std::optional<int64_t>
GaugeBound::evalMin(const std::map<uint32_t, Interval> &cBounds) const {
  if (!finite)
    return isLower ? std::nullopt
                   : std::optional<int64_t>(std::numeric_limits<int64_t>::min());
  __int128 acc = constant;
  for (const auto &kv : coeffs) {
    auto it = cBounds.find(kv.first);
    Interval cb = (it == cBounds.end())
                      ? Interval{int64_t{0}, std::nullopt, false}
                      : it->second;
    if (cb.isBottom())
      return std::nullopt;
    const int64_t loC = cb.lo ? std::max<int64_t>(0, *cb.lo) : 0;
    if (kv.second > 0) {
      acc += static_cast<__int128>(kv.second) * loC;
    } else if (kv.second < 0) {
      if (!cb.hi)
        return std::nullopt;
      acc += static_cast<__int128>(kv.second) * (*cb.hi);
    }
  }
  if (acc < std::numeric_limits<int64_t>::min() ||
      acc > std::numeric_limits<int64_t>::max())
    return std::nullopt;
  return static_cast<int64_t>(acc);
}

std::optional<int64_t>
GaugeBound::evalMax(const std::map<uint32_t, Interval> &cBounds) const {
  if (!finite)
    return std::nullopt;
  __int128 acc = constant;
  for (const auto &kv : coeffs) {
    auto it = cBounds.find(kv.first);
    Interval cb = (it == cBounds.end())
                      ? Interval{int64_t{0}, std::nullopt, false}
                      : it->second;
    if (cb.isBottom())
      return std::nullopt;
    const int64_t loC = cb.lo ? std::max<int64_t>(0, *cb.lo) : 0;
    if (kv.second > 0) {
      if (!cb.hi)
        return std::nullopt;
      acc += static_cast<__int128>(kv.second) * (*cb.hi);
    } else if (kv.second < 0) {
      acc += static_cast<__int128>(kv.second) * loC;
    }
  }
  if (acc < std::numeric_limits<int64_t>::min() ||
      acc > std::numeric_limits<int64_t>::max())
    return std::nullopt;
  return static_cast<int64_t>(acc);
}

GaugeBound GaugeBound::add(const GaugeBound &rhs) const {
  if (!finite || !rhs.finite || isLower != rhs.isLower)
    return isLower ? negInf() : posInf();
  bool ok = true;
  GaugeBound out;
  out.finite = true;
  out.isLower = isLower;
  out.constant = satAdd64(constant, rhs.constant, ok);
  if (!ok)
    return isLower ? negInf() : posInf();
  out.coeffs = coeffs;
  for (const auto &kv : rhs.coeffs) {
    int64_t sum = satAdd64(out.coeffs[kv.first], kv.second, ok);
    if (!ok)
      return isLower ? negInf() : posInf();
    if (sum == 0)
      out.coeffs.erase(kv.first);
    else
      out.coeffs[kv.first] = sum;
  }
  return out;
}

GaugeBound GaugeBound::negate(bool resultIsLower) const {
  if (!finite)
    return resultIsLower ? negInf() : posInf();
  bool ok = true;
  GaugeBound out;
  out.finite = true;
  out.isLower = resultIsLower;
  out.constant = satSub64(0, constant, ok);
  if (!ok)
    return resultIsLower ? negInf() : posInf();
  for (const auto &kv : coeffs) {
    int64_t neg = satSub64(0, kv.second, ok);
    if (!ok)
      return resultIsLower ? negInf() : posInf();
    if (neg != 0)
      out.coeffs[kv.first] = neg;
  }
  return out;
}

GaugeBound GaugeBound::sub(const GaugeBound &rhs, bool resultIsLower) const {
  return add(rhs.negate(resultIsLower));
}

GaugeBound GaugeBound::scale(int64_t factor, bool resultIsLower) const {
  if (factor == 0)
    return point(0, resultIsLower);
  if (!finite)
    return resultIsLower ? negInf() : posInf();
  bool ok = true;
  GaugeBound out;
  out.finite = true;
  out.isLower = resultIsLower;
  out.constant = satMul64(constant, factor, ok);
  if (!ok)
    return resultIsLower ? negInf() : posInf();
  for (const auto &kv : coeffs) {
    int64_t p = satMul64(kv.second, factor, ok);
    if (!ok)
      return resultIsLower ? negInf() : posInf();
    if (p != 0)
      out.coeffs[kv.first] = p;
  }
  return out;
}

GaugeBound GaugeBound::shiftCounter(uint32_t cid, int64_t delta) const {
  if (!finite)
    return *this;
  auto it = coeffs.find(cid);
  if (it == coeffs.end() || it->second == 0)
    return *this;
  bool ok = true;
  int64_t shift = satMul64(it->second, delta, ok);
  int64_t nc = ok ? satAdd64(constant, shift, ok) : 0;
  if (!ok)
    return isLower ? negInf() : posInf();
  GaugeBound out = *this;
  out.constant = nc;
  return out;
}

Interval GaugeValue::toInterval(const std::map<uint32_t, Interval> &cBounds) const {
  if (isBottom_)
    return Interval::bottom();
  auto lo = lb.evalMin(cBounds);
  auto hi = ub.evalMax(cBounds);
  if (lo && hi && *lo > *hi)
    return Interval::bottom();
  return Interval{lo, hi, false};
}

GaugeValue GaugeValue::add(const GaugeValue &rhs) const {
  if (isBottom_ || rhs.isBottom_)
    return bottom();
  GaugeValue out;
  out.lb = lb.add(rhs.lb);
  out.ub = ub.add(rhs.ub);
  return out;
}

GaugeValue GaugeValue::sub(const GaugeValue &rhs) const {
  if (isBottom_ || rhs.isBottom_)
    return bottom();
  GaugeValue out;
  out.lb = lb.sub(rhs.ub, true);
  out.ub = ub.sub(rhs.lb, false);
  return out;
}

GaugeValue GaugeValue::scale(int64_t k) const {
  if (isBottom_)
    return bottom();
  if (k >= 0) {
    GaugeValue out;
    out.lb = lb.scale(k, true);
    out.ub = ub.scale(k, false);
    return out;
  }
  GaugeValue out;
  out.lb = ub.scale(k, true);
  out.ub = lb.scale(k, false);
  return out;
}

GaugeValue GaugeValue::shiftCounter(uint32_t cid, int64_t delta) const {
  if (isBottom_)
    return bottom();
  GaugeValue out;
  out.lb = lb.shiftCounter(cid, delta);
  out.ub = ub.shiftCounter(cid, delta);
  return out;
}

GaugeValue GaugeValue::join(const GaugeValue &rhs,
                            const std::map<uint32_t, Interval> &aBounds,
                            const std::map<uint32_t, Interval> &bBounds) const {
  if (isBottom_)
    return rhs;
  if (rhs.isBottom_)
    return *this;
  GaugeValue out;
  if (lb == rhs.lb) {
    out.lb = lb;
  } else if (lb.finite && rhs.lb.finite && lb.coeffs == rhs.lb.coeffs) {
    out.lb = lb;
    out.lb.constant = std::min(lb.constant, rhs.lb.constant);
  } else {
    auto la = lb.evalMin(aBounds);
    auto lbv = rhs.lb.evalMin(bBounds);
    out.lb = (la && lbv) ? GaugeBound::point(std::min(*la, *lbv), true)
                         : GaugeBound::negInf();
  }
  if (ub == rhs.ub) {
    out.ub = ub;
  } else if (ub.finite && rhs.ub.finite && ub.coeffs == rhs.ub.coeffs) {
    out.ub = ub;
    out.ub.constant = std::max(ub.constant, rhs.ub.constant);
  } else {
    auto ua = ub.evalMax(aBounds);
    auto ubv = rhs.ub.evalMax(bBounds);
    out.ub = (ua && ubv) ? GaugeBound::point(std::max(*ua, *ubv), false)
                         : GaugeBound::posInf();
  }
  return out;
}

namespace {

GaugeValue queryGauge(const GaugeState &state, const llvm::Value *V) {
  if (!V)
    return GaugeValue::top();
  if (state.isBottom())
    return GaugeValue::bottom();
  if (const auto c = constantIntValue(V))
    return GaugeValue::point(*c);
  if (const auto *CPN = llvm::dyn_cast<llvm::ConstantPointerNull>(V)) {
    if (CPN->getType()->getPointerAddressSpace() == 0)
      return GaugeValue::point(0);
  }
  return state.get(V);
}

Interval queryGaugeInterval(const GaugeState &state, const llvm::Value *V) {
  return queryGauge(state, V).toInterval(state.counterBounds());
}

PointerAbstractValue resolvePointerValue(const GaugeState &state,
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
  if (const auto *CE = llvm::dyn_cast<llvm::ConstantExpr>(V)) {
    if (CE->getOpcode() == llvm::Instruction::BitCast)
      return resolvePointerValue(state, CE->getOperand(0), oracle, dl, F);
    if (CE->getOpcode() == llvm::Instruction::GetElementPtr && dl) {
      const auto *GEP = llvm::cast<llvm::GEPOperator>(CE);
      PointerAbstractValue base =
          resolvePointerValue(state, GEP->getPointerOperand(), oracle, dl, F);
      if (base.isBottom() || base.isDefinitelyNull())
        return base;
      Interval delta = computeGepByteDelta(
          *GEP, *dl, [&](const llvm::Value *idx) {
            return queryGaugeInterval(state, idx);
          });
      if (delta.isBottom())
        return PointerAbstractValue::bottom();
      base.offset = base.offset.add(delta);
      return base;
    }
  }
  return PointerAbstractValue::top();
}

void tightenCounterAgainstUpper(GaugeState &out, const GaugeValue &gv,
                                int64_t maxVal) {
  if (out.isBottom() || !gv.lb.finite || gv.lb.coeffs.size() != 1)
    return;
  const auto kv = *gv.lb.coeffs.begin();
  const uint32_t cid = kv.first;
  const int64_t coeff = kv.second;
  if (coeff <= 0)
    return;
  // constant + coeff * lambda <= maxVal  ==>  lambda <= floor((maxVal - constant)/coeff)
  const __int128 num =
      static_cast<__int128>(maxVal) - static_cast<__int128>(gv.lb.constant);
  if (num < 0) {
    out.setBottom(true);
    return;
  }
  const int64_t upperLambda = static_cast<int64_t>(num / coeff);
  Interval cb = out.getCounterBound(cid);
  Interval narrowed = cb.intersect(Interval{int64_t{0}, upperLambda, false});
  if (narrowed.isBottom()) {
    out.setBottom(true);
    return;
  }
  out.setCounterBound(cid, narrowed);
}

void tightenCounterAgainstLower(GaugeState &out, const GaugeValue &gv,
                                int64_t minVal) {
  if (out.isBottom())
    return;
  if (gv.ub.finite && gv.ub.coeffs.size() == 1) {
    const auto kv = *gv.ub.coeffs.begin();
    const uint32_t cid = kv.first;
    const int64_t coeff = kv.second;
    if (coeff < 0) {
      // constant + coeff * lambda >= minVal (coeff < 0)
      // ==> (-coeff) * lambda <= constant - minVal
      const __int128 num =
          static_cast<__int128>(gv.ub.constant) - static_cast<__int128>(minVal);
      if (num < 0) {
        out.setBottom(true);
        return;
      }
      const int64_t upperLambda = static_cast<int64_t>(num / (-coeff));
      Interval cb = out.getCounterBound(cid);
      Interval narrowed = cb.intersect(Interval{int64_t{0}, upperLambda, false});
      if (narrowed.isBottom()) {
        out.setBottom(true);
        return;
      }
      out.setCounterBound(cid, narrowed);
    } else if (coeff > 0 && gv.ub.constant < minVal) {
      // constant + coeff * lambda >= minVal (coeff > 0)
      // ==> lambda >= ceil((minVal - constant) / coeff)
      const __int128 diff =
          static_cast<__int128>(minVal) - static_cast<__int128>(gv.ub.constant);
      const __int128 ceilL = (diff + coeff - 1) / coeff;
      if (ceilL <= std::numeric_limits<int64_t>::max()) {
        Interval cb = out.getCounterBound(cid);
        Interval narrowed = cb.intersect(
            Interval{static_cast<int64_t>(ceilL), std::nullopt, false});
        if (narrowed.isBottom()) {
          out.setBottom(true);
          return;
        }
        out.setCounterBound(cid, narrowed);
      }
    }
  }
}

GaugeState refineForPredicate(GaugeState out, const llvm::ICmpInst &cmp,
                              bool truthy, const HeapRegionOracle *oracle,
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
      return GaugeState(true);
    if (pred == llvm::CmpInst::ICMP_EQ && pL.isDefinitelyNull() &&
        !llvm::isa<llvm::Constant>(rhs)) {
      if (pR.isDefinitelyNonNull())
        return GaugeState(true);
      out.setPointer(rhs, PointerAbstractValue::nullPtr());
    } else if (pred == llvm::CmpInst::ICMP_NE && pL.isDefinitelyNull() &&
               !llvm::isa<llvm::Constant>(rhs)) {
      pR.mayBeNull = false;
      out.setPointer(rhs, pR);
    } else if (pred == llvm::CmpInst::ICMP_NE && pR.isDefinitelyNull() &&
               !llvm::isa<llvm::Constant>(lhs)) {
      pL.mayBeNull = false;
      out.setPointer(lhs, pL);
    }
    return out;
  }

  if (!lhs->getType()->isIntegerTy() || lhs->getType()->getIntegerBitWidth() > 64)
    return out;

  const GaugeValue gL = queryGauge(out, lhs);
  const GaugeValue gR = queryGauge(out, rhs);
  const Interval iL = evalBoundInterval(gL, out.counterBounds());
  const Interval iR = evalBoundInterval(gR, out.counterBounds());
  if (iL.isBottom() || iR.isBottom())
    return GaugeState(true);

  if (llvm::CmpInst::isUnsigned(pred) &&
      ((!iL.lo || *iL.lo < 0) || (!iR.lo || *iR.lo < 0))) {
    return out;
  }

  auto applyUpperL = [&](int64_t u) {
    tightenCounterAgainstUpper(out, gL, u);
    if (out.isBottom())
      return;
    Interval refined = iL.intersect(Interval{std::nullopt, u, false});
    if (refined.isBottom()) {
      out.setBottom(true);
      return;
    }
    if (!llvm::isa<llvm::Constant>(lhs) && gL.lb.coeffs.empty() &&
        gL.ub.coeffs.empty()) {
      out.set(lhs, GaugeValue::fromInterval(refined));
    }
  };
  auto applyLowerL = [&](int64_t l) {
    tightenCounterAgainstLower(out, gL, l);
    if (out.isBottom())
      return;
    Interval refined = iL.intersect(Interval{l, std::nullopt, false});
    if (refined.isBottom()) {
      out.setBottom(true);
      return;
    }
    if (!llvm::isa<llvm::Constant>(lhs) && gL.lb.coeffs.empty() &&
        gL.ub.coeffs.empty()) {
      out.set(lhs, GaugeValue::fromInterval(refined));
    }
  };

  if (pred == llvm::CmpInst::ICMP_SLT || pred == llvm::CmpInst::ICMP_ULT) {
    if (iR.hi && *iR.hi > std::numeric_limits<int64_t>::min())
      applyUpperL(*iR.hi - 1);
  } else if (pred == llvm::CmpInst::ICMP_SLE || pred == llvm::CmpInst::ICMP_ULE) {
    if (iR.hi)
      applyUpperL(*iR.hi);
  } else if (pred == llvm::CmpInst::ICMP_SGT || pred == llvm::CmpInst::ICMP_UGT) {
    if (iR.lo && *iR.lo < std::numeric_limits<int64_t>::max())
      applyLowerL(*iR.lo + 1);
  } else if (pred == llvm::CmpInst::ICMP_SGE || pred == llvm::CmpInst::ICMP_UGE) {
    if (iR.lo)
      applyLowerL(*iR.lo);
  } else if (pred == llvm::CmpInst::ICMP_EQ) {
    if (iR.isPoint() && iR.lo) {
      applyUpperL(*iR.lo);
      if (!out.isBottom())
        applyLowerL(*iR.lo);
    } else if (iL.isPoint() && iL.lo && !llvm::isa<llvm::Constant>(rhs)) {
      Interval r = iR.intersect(*iL.lo ? Interval::point(*iL.lo) : Interval::point(0));
      if (r.isBottom())
        out.setBottom(true);
    }
  }
  return out;
}

GaugeState refineForCondition(GaugeState out, const llvm::Value *cond,
                              bool truthy, const HeapRegionOracle *oracle,
                              const llvm::DataLayout *dl, unsigned depth = 0) {
  if (out.isBottom() || !cond)
    return out;
  if (const auto *C = llvm::dyn_cast<llvm::ConstantInt>(cond))
    return ((!C->isZero()) == truthy) ? out : GaugeState(true);
  if (const auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(cond)) {
    out = refineForPredicate(std::move(out), *cmp, truthy, oracle, dl);
  } else if (const auto *bo = llvm::dyn_cast<llvm::BinaryOperator>(cond);
             bo && bo->getType()->isIntegerTy(1) && depth < 8) {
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
    }
  }
  if (!out.isBottom() && cond->getType()->isIntegerTy(1)) {
    Interval cur = queryGaugeInterval(out, cond);
    Interval req = cur.intersect(Interval::point(truthy ? 1 : 0));
    if (req.isBottom())
      return GaugeState(true);
    if (!llvm::isa<llvm::Constant>(cond) &&
        out.get(cond).lb.coeffs.empty() && out.get(cond).ub.coeffs.empty())
      out.set(cond, GaugeValue::fromInterval(req));
  }
  return out;
}

} // namespace

const HeapRegionOracle *
GaugeDomain::resolveOracle(const llvm::Module *M) const {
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

bool GaugeDomain::leq(const State &a, const State &b) const {
  if (a.isBottom())
    return true;
  if (b.isBottom())
    return false;

  auto checkDirect = [&](const State &candA, const State &origA,
                         int64_t counterDelta) -> bool {
    std::set<uint32_t> referencedCounters;
    for (const auto &kv : b.values()) {
      const GaugeValue va = candA.get(kv.first);
      const GaugeValue &vb = kv.second;
      if (!vb.lb.finite && !vb.ub.finite)
        continue;
      bool linearMatch = true;
      if (vb.lb.finite) {
        if (va.lb.finite && va.lb.coeffs == vb.lb.coeffs &&
            va.lb.constant >= vb.lb.constant) {
          for (const auto &ckv : vb.lb.coeffs)
            referencedCounters.insert(ckv.first);
        } else {
          Interval ia = evalBoundInterval(va, candA.counterBounds());
          Interval ib = evalBoundInterval(vb, b.counterBounds());
          if (!vb.lb.coeffs.empty() || !ia.lo || !ib.lo || *ia.lo < *ib.lo)
            linearMatch = false;
        }
      }
      if (vb.ub.finite && linearMatch) {
        if (va.ub.finite && va.ub.coeffs == vb.ub.coeffs &&
            va.ub.constant <= vb.ub.constant) {
          for (const auto &ckv : vb.ub.coeffs)
            referencedCounters.insert(ckv.first);
        } else {
          Interval ia = evalBoundInterval(va, candA.counterBounds());
          Interval ib = evalBoundInterval(vb, b.counterBounds());
          if (!vb.ub.coeffs.empty() || !ia.hi || !ib.hi || *ia.hi > *ib.hi)
            linearMatch = false;
        }
      }
      if (!linearMatch)
        return false;
    }
    for (uint32_t cid : referencedCounters) {
      Interval cbA = origA.getCounterBound(cid);
      if (counterDelta != 0 && !cbA.isBottom()) {
        if (cbA.lo) {
          int64_t nl = 0;
          if (__builtin_add_overflow(*cbA.lo, counterDelta, &nl))
            cbA.lo = std::nullopt;
          else
            cbA.lo = nl;
        }
        if (cbA.hi) {
          int64_t nh = 0;
          if (__builtin_add_overflow(*cbA.hi, counterDelta, &nh))
            cbA.hi = std::nullopt;
          else
            cbA.hi = nh;
        }
      }
      Interval cbB = b.getCounterBound(cid);
      if (!IntervalDomain::intervalLeq(cbA, cbB))
        return false;
    }
    return true;
  };

  bool valsOk = checkDirect(a, a, 0);
  if (!valsOk && !b.counterBounds().empty()) {
    // Check inductive step lambda_b = lambda_a + 1 for shared loop counters.
    State shifted = a;
    for (const auto &ckv : b.counterBounds()) {
      for (const auto &vkv : a.values()) {
        if (vkv.second.lb.coeffs.count(ckv.first) ||
            vkv.second.ub.coeffs.count(ckv.first)) {
          shifted.set(vkv.first, vkv.second.shiftCounter(ckv.first, -1));
        }
      }
    }
    valsOk = checkDirect(shifted, a, 1);
  }
  if (!valsOk)
    return false;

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

GaugeState GaugeDomain::join(const State &a, const State &b) const {
  if (a.isBottom())
    return b;
  if (b.isBottom())
    return a;
  State r(false);
  std::set<uint32_t> liveCounters;
  for (const auto &kv : a.values()) {
    GaugeValue gb = b.get(kv.first);
    if (gb.isTop())
      continue;
    GaugeValue j =
        kv.second.join(gb, a.counterBounds(), b.counterBounds());
    if (!j.isTop()) {
      for (const auto &c : j.lb.coeffs)
        liveCounters.insert(c.first);
      for (const auto &c : j.ub.coeffs)
        liveCounters.insert(c.first);
      r.set(kv.first, j);
    }
  }
  for (uint32_t cid : liveCounters) {
    r.setCounterBound(cid, a.getCounterBound(cid).join(b.getCounterBound(cid)));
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

GaugeState GaugeDomain::widen(const State &previous, const State &next) const {
  return widenWithThresholds(previous, next, {});
}

GaugeState GaugeDomain::widenWithThresholds(
    const State &previous, const State &next,
    const std::vector<int64_t> &thresholds) const {
  if (next.isBottom())
    return previous;
  if (previous.isBottom())
    return next;
  State r(false);

  // Assign one fresh shared counter ID for variables whose constant/linear bounds
  // stepped uniformly between `previous` and `next` (interpolation widening).
  const llvm::Value *anchor = nullptr;
  for (const auto &kv : next.values()) {
    if (!previous.get(kv.first).isTop()) {
      anchor = kv.first;
      break;
    }
  }
  const uint32_t loopCid = stableCounterId(anchor);
  bool usedLoopCid = false;

  for (const auto &kv : next.values()) {
    const llvm::Value *v = kv.first;
    GaugeValue gp = previous.get(v);
    if (gp.isTop())
      continue;
    const GaugeValue &gn = kv.second;

    if (gp.lb.finite && gn.lb.finite && gp.ub.finite && gn.ub.finite &&
        gp.lb.coeffs.empty() && gp.ub.coeffs.empty() &&
        gn.lb.coeffs.empty() && gn.ub.coeffs.empty() &&
        (gp.lb.constant != gn.lb.constant || gp.ub.constant != gn.ub.constant)) {
      const __int128 dLo = static_cast<__int128>(gn.lb.constant) -
                           static_cast<__int128>(gp.lb.constant);
      const __int128 dHi = static_cast<__int128>(gn.ub.constant) -
                           static_cast<__int128>(gp.ub.constant);
      if (dLo >= std::numeric_limits<int64_t>::min() &&
          dLo <= std::numeric_limits<int64_t>::max() &&
          dHi >= std::numeric_limits<int64_t>::min() &&
          dHi <= std::numeric_limits<int64_t>::max()) {
        // Interpolate: gp + (gn - gp) * lambda_loop
        GaugeValue interp;
        interp.lb = GaugeBound::point(gp.lb.constant, true);
        if (dLo != 0)
          interp.lb.coeffs[loopCid] = static_cast<int64_t>(dLo);
        interp.ub = GaugeBound::point(gp.ub.constant, false);
        if (dHi != 0)
          interp.ub.coeffs[loopCid] = static_cast<int64_t>(dHi);
        usedLoopCid = true;
        r.set(v, interp);
        continue;
      }
    }

    // Fallback to interval threshold widening if counters did not match cleanly.
    Interval ip = gp.toInterval(previous.counterBounds());
    Interval in = gn.toInterval(next.counterBounds());
    if (gp == gn) {
      for (const auto &c : gp.lb.coeffs)
        r.setCounterBound(c.first,
                          previous.getCounterBound(c.first).widenWithThresholds(
                              next.getCounterBound(c.first), thresholds));
      for (const auto &c : gp.ub.coeffs)
        r.setCounterBound(c.first,
                          previous.getCounterBound(c.first).widenWithThresholds(
                              next.getCounterBound(c.first), thresholds));
      r.set(v, gp);
    } else {
      Interval iw = thresholds.empty()
                        ? ip.widen(in)
                        : ip.widenWithThresholds(in, thresholds);
      r.set(v, GaugeValue::fromInterval(iw));
    }
  }
  if (usedLoopCid) {
    r.setCounterBound(loopCid, Interval{int64_t{0}, std::nullopt, false});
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
        return thresholds.empty() ? a.widen(b)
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

GaugeState GaugeDomain::narrow(const State &previous, const State &next) const {
  if (previous.isBottom() || next.isBottom())
    return bottom();
  State r = previous;
  for (const auto &ckv : next.counterBounds()) {
    if (r.counterBounds().count(ckv.first)) {
      r.setCounterBound(ckv.first,
                        r.getCounterBound(ckv.first).narrow(ckv.second));
      if (r.isBottom())
        return bottom();
    }
  }
  for (const auto &kv : previous.values()) {
    GaugeValue gn = next.get(kv.first);
    if (kv.second.lb.coeffs.empty() && kv.second.ub.coeffs.empty() &&
        !gn.isTop()) {
      Interval n = kv.second.toInterval(previous.counterBounds())
                       .narrow(gn.toInterval(next.counterBounds()));
      if (n.isBottom())
        return bottom();
      r.set(kv.first, GaugeValue::fromInterval(n));
    }
  }
  return r;
}

GaugeState GaugeDomain::post(const Transition &t, const State &in) const {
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
  };

  auto it = t.segmentStart ? t.segmentStart->getIterator() : t.source->begin();
  while (it != t.source->end() && llvm::isa<llvm::PHINode>(&*it))
    ++it;

  for (; it != t.source->end(); ++it) {
    const llvm::Instruction &I = *it;
    if (&I == t.stopBefore || I.isTerminator())
      break;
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
            if (!SI->isVolatile() && valTy->isIntegerTy() &&
                valTy->getIntegerBitWidth() <= 64) {
              out.regionMemory().store(
                  ra.targets, queryGaugeInterval(out, SI->getValueOperand()));
            } else if (!SI->isVolatile() && valTy->isPointerTy()) {
              out.pointerRegionMemory().store(
                  ra.targets,
                  resolvePointerValue(out, SI->getValueOperand(), O, dl, &F));
            } else {
              out.regionMemory().havocRegions(ra.targets);
              out.pointerRegionMemory().havocRegions(ra.targets);
            }
          } else if (ra.kind == AccessResolutionKind::Unknown) {
            havocNonConfined();
          }
        }
      } else if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
        const auto *callee = llvm::dyn_cast_or_null<llvm::Function>(
            CB->getCalledOperand() ? CB->getCalledOperand()->stripPointerCasts()
                                   : nullptr);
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
          const auto *ValCI = llvm::dyn_cast<llvm::ConstantInt>(MSI->getValue());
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
        } else if (O) {
          const CallModRefEffect eff = O->resolveModRef(*CB);
          if (eff.modifiesUnknownMemory)
            havocNonConfined();
          else if (!eff.modifiedRegions.empty()) {
            out.regionMemory().havocRegions(eff.modifiedRegions);
            out.pointerRegionMemory().havocRegions(eff.modifiedRegions);
            for (const RegionKey &mk : eff.modifiedRegions)
              out.zeroInitRegions().erase(mk.regionId);
          }
        }
      }
      continue;
    }

    if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
      if (O) {
        const CallModRefEffect eff = O->resolveModRef(*CB);
        if (eff.modifiesUnknownMemory)
          havocNonConfined();
        else if (!eff.modifiedRegions.empty()) {
          out.regionMemory().havocRegions(eff.modifiedRegions);
          out.pointerRegionMemory().havocRegions(eff.modifiedRegions);
          for (const RegionKey &mk : eff.modifiedRegions)
            out.zeroInitRegions().erase(mk.regionId);
        }
        if (eff.updatesOptind && eff.optindRegion) {
          out.regionMemory().strongUpdate(*eff.optindRegion,
                                          Interval{1, std::nullopt, false});
        }
        if (CB->getType()->isPointerTy() && eff.returnsFreshAllocation) {
          uint32_t effId =
              O->getCanonicalAllocationRegionId(F, *CB).value_or(0);
          if (effId != 0) {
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
            const DynamicAllocSizeArgs args = O->getDynamicAllocSizeArgs(*CB);
            if (args.sizeArgIdx >= 0 &&
                static_cast<unsigned>(args.sizeArgIdx) < CB->arg_size()) {
              Interval s = queryGaugeInterval(
                  out, CB->getArgOperand(static_cast<unsigned>(args.sizeArgIdx)));
              if (!s.isBottom() && s.lo && *s.lo >= 0)
                allocIv = s;
            }
          }
          const PointerObjectFacts pof = O->getPointerObjectFacts(F, CB);
          out.setPointer(CB, PointerAbstractValue::singleton(
                                 effId, Interval::point(0), allocIv,
                                 pof.mayBeNull));
          continue;
        }
        if (CB->getType()->isPointerTy()) {
          if (eff.returnsAliasToArg0 && CB->arg_size() >= 1) {
            PointerAbstractValue pv =
                resolvePointerValue(out, CB->getArgOperand(0), O, dl, &F);
            const PointerObjectFacts pof = O->getPointerObjectFacts(F, CB);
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
            out.setPointer(CB, pv);
          } else {
            PointerAbstractValue pv = PointerAbstractValue::top();
            pv.mayBeNull = O->getPointerObjectFacts(F, CB).mayBeNull;
            out.setPointer(CB, pv);
          }
          continue;
        }
        if (CB->getType()->isIntegerTy() &&
            CB->getType()->getIntegerBitWidth() <= 64) {
          Interval retIv = Interval::top();
          if (eff.returnIntMin.has_value())
            retIv.lo = *eff.returnIntMin;
          if (eff.returnIntMax.has_value())
            retIv.hi = *eff.returnIntMax;
          if (eff.returnIntMaxArgIdx >= 0 &&
              static_cast<unsigned>(eff.returnIntMaxArgIdx) < CB->arg_size()) {
            const Interval argIv = queryGaugeInterval(
                out,
                CB->getArgOperand(static_cast<unsigned>(eff.returnIntMaxArgIdx)));
            if (!argIv.isBottom() && argIv.lo && *argIv.lo >= 0 && argIv.hi) {
              retIv.hi = retIv.hi ? std::min(*retIv.hi, *argIv.hi) : argIv.hi;
            }
          }
          out.set(CB, GaugeValue::fromInterval(retIv));
          continue;
        }
      }
      if (CB->getType()->isPointerTy())
        out.setPointer(CB, PointerAbstractValue::top());
      else if (CB->getType()->isIntegerTy() &&
               CB->getType()->getIntegerBitWidth() <= 64)
        out.set(CB, GaugeValue::top());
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
                             ? queryGaugeInterval(out, AI->getArraySize())
                             : Interval::point(1);
          if (!cnt.isBottom() && cnt.lo && *cnt.lo >= 0)
            allocIv = cnt.multiply(elemSz);
        }
      }
      uint32_t rid = O ? O->getCanonicalAllocationRegionId(F, *AI).value_or(0) : 0;
      if (rid != 0) {
        out.regionMemory().havocRegionId(rid);
        out.pointerRegionMemory().havocRegionId(rid);
        out.zeroInitRegions().erase(rid);
      }
      out.setPointer(&I, PointerAbstractValue::singleton(
                             rid, Interval::point(0), allocIv, false));
    } else if (const auto *GEP = llvm::dyn_cast<llvm::GetElementPtrInst>(&I)) {
      PointerAbstractValue bp =
          resolvePointerValue(out, GEP->getPointerOperand(), O, dl, &F);
      if (dl && !bp.isBottom() && !bp.isDefinitelyNull()) {
        Interval delta = computeGepByteDelta(
            *llvm::cast<llvm::GEPOperator>(GEP), *dl,
            [&](const llvm::Value *idx) {
              return queryGaugeInterval(out, idx);
            });
        bp.offset = bp.offset.add(delta);
        if (!GEP->isInBounds() && !GEP->hasAllZeroIndices()) {
          const bool ok = bp.offset.lo && bp.offset.hi && bp.allocBytes.lo &&
                          *bp.offset.lo >= 0 && *bp.offset.hi < *bp.allocBytes.lo;
          if (!ok)
            bp.mayBeNull = true;
        }
      }
      out.setPointer(&I, bp);
    } else if (I.getType()->isPointerTy()) {
      PointerAbstractValue pv = PointerAbstractValue::top();
      if (llvm::isa<llvm::BitCastInst>(&I)) {
        pv = resolvePointerValue(out, I.getOperand(0), O, dl, &F);
      } else if (const auto *LI = llvm::dyn_cast<llvm::LoadInst>(&I)) {
        if (O && dl && !LI->isVolatile()) {
          const auto ts = dl->getTypeStoreSize(LI->getType());
          if (!ts.isScalable()) {
            ResolvedAccess ra = O->resolveAccess(
                F, &I, LI->getPointerOperand(), ts.getFixedSize(),
                LI->getType());
            if (ra.kind == AccessResolutionKind::ExactTargets &&
                !ra.targets.empty()) {
              pv = out.pointerRegionMemory().load(ra.targets);
            }
          }
        }
      } else if (const auto *SI = llvm::dyn_cast<llvm::SelectInst>(&I)) {
        Interval cond = queryGaugeInterval(out, SI->getCondition());
        PointerAbstractValue tp =
            resolvePointerValue(out, SI->getTrueValue(), O, dl, &F);
        PointerAbstractValue fp =
            resolvePointerValue(out, SI->getFalseValue(), O, dl, &F);
        if (!cond.isBottom() && !cond.containsZero())
          pv = tp;
        else if (cond.isPoint() && cond.lo && *cond.lo == 0)
          pv = fp;
        else
          pv = tp.join(fp);
      }
      out.setPointer(&I, pv);
    } else if (I.getType()->isIntegerTy() &&
               I.getType()->getIntegerBitWidth() <= 64) {
      GaugeValue gv = GaugeValue::top();
      if (I.getOpcode() == llvm::Instruction::Add) {
        gv = queryGauge(out, I.getOperand(0)).add(queryGauge(out, I.getOperand(1)));
      } else if (I.getOpcode() == llvm::Instruction::Sub) {
        gv = queryGauge(out, I.getOperand(0)).sub(queryGauge(out, I.getOperand(1)));
      } else if (I.getOpcode() == llvm::Instruction::Mul) {
        if (auto k1 = constantIntValue(I.getOperand(1)))
          gv = queryGauge(out, I.getOperand(0)).scale(*k1);
        else if (auto k0 = constantIntValue(I.getOperand(0)))
          gv = queryGauge(out, I.getOperand(1)).scale(*k0);
        else {
          Interval a = queryGaugeInterval(out, I.getOperand(0));
          Interval b = queryGaugeInterval(out, I.getOperand(1));
          gv = GaugeValue::fromInterval(a.multiply(b));
        }
      } else if (I.getOpcode() == llvm::Instruction::SDiv) {
        Interval a = queryGaugeInterval(out, I.getOperand(0));
        Interval b = queryGaugeInterval(out, I.getOperand(1));
        if (!a.isBottom() && !b.isBottom() && !b.containsZero() &&
            b.isPoint() && b.lo && *b.lo != 0 && a.lo && a.hi) {
          int64_t v1 = *a.lo / *b.lo;
          int64_t v2 = *a.hi / *b.lo;
          gv = GaugeValue::fromInterval(
              Interval{std::min(v1, v2), std::max(v1, v2), false});
        }
      } else if (I.getOpcode() == llvm::Instruction::UDiv) {
        Interval a = queryGaugeInterval(out, I.getOperand(0));
        Interval b = queryGaugeInterval(out, I.getOperand(1));
        if (!a.isBottom() && !b.isBottom() && a.lo && *a.lo >= 0 && b.lo &&
            *b.lo > 0 && a.hi) {
          gv = GaugeValue::fromInterval(
              Interval{*a.lo / (b.hi ? *b.hi : *b.lo), *a.hi / *b.lo, false});
        }
      } else if (I.getOpcode() == llvm::Instruction::SRem ||
                 I.getOpcode() == llvm::Instruction::URem) {
        Interval b = queryGaugeInterval(out, I.getOperand(1));
        if (!b.isBottom() && b.hi && *b.hi > 0 && b.lo && *b.lo > 0) {
          if (I.getOpcode() == llvm::Instruction::URem)
            gv = GaugeValue::fromInterval(Interval{0, *b.hi - 1, false});
          else {
            Interval a = queryGaugeInterval(out, I.getOperand(0));
            if (a.lo && *a.lo >= 0)
              gv = GaugeValue::fromInterval(Interval{0, *b.hi - 1, false});
            else
              gv = GaugeValue::fromInterval(
                  Interval{-(*b.hi - 1), *b.hi - 1, false});
          }
        }
      } else if (I.getOpcode() == llvm::Instruction::Shl) {
        if (auto sh = constantIntValue(I.getOperand(1));
            sh && *sh >= 0 && *sh < 62) {
          gv = queryGauge(out, I.getOperand(0)).scale(int64_t{1} << *sh);
        }
      } else if (I.getOpcode() == llvm::Instruction::ZExt ||
                 I.getOpcode() == llvm::Instruction::SExt ||
                 I.getOpcode() == llvm::Instruction::BitCast ||
                 I.getOpcode() == llvm::Instruction::PtrToInt ||
                 I.getOpcode() == llvm::Instruction::IntToPtr) {
        gv = queryGauge(out, I.getOperand(0));
      } else if (I.getOpcode() == llvm::Instruction::Trunc) {
        Interval a = queryGaugeInterval(out, I.getOperand(0));
        const unsigned w = I.getType()->getIntegerBitWidth();
        if (w == 64) {
          gv = queryGauge(out, I.getOperand(0));
        } else if (a.lo && a.hi) {
          const int64_t minS =
              (w == 1) ? -1 : -static_cast<int64_t>(uint64_t{1} << (w - 1));
          const int64_t maxS =
              (w == 1) ? 0
                       : static_cast<int64_t>((uint64_t{1} << (w - 1)) - 1);
          if (*a.lo >= minS && *a.hi <= maxS)
            gv = queryGauge(out, I.getOperand(0));
        }
      } else if (const auto *SI = llvm::dyn_cast<llvm::SelectInst>(&I)) {
        Interval cond = queryGaugeInterval(out, SI->getCondition());
        GaugeValue tv = queryGauge(out, SI->getTrueValue());
        GaugeValue fv = queryGauge(out, SI->getFalseValue());
        if (!cond.isBottom() && !cond.containsZero())
          gv = tv;
        else if (cond.isPoint() && cond.lo && *cond.lo == 0)
          gv = fv;
        else
          gv = tv.join(fv, out.counterBounds(), out.counterBounds());
      } else if (const auto *Cmp = llvm::dyn_cast<llvm::ICmpInst>(&I)) {
        GaugeState tSt = refineForPredicate(out, *Cmp, true, O, dl);
        GaugeState fSt = refineForPredicate(out, *Cmp, false, O, dl);
        if (tSt.isBottom() && fSt.isBottom())
          return bottom();
        if (tSt.isBottom())
          gv = GaugeValue::point(0);
        else if (fSt.isBottom())
          gv = GaugeValue::point(1);
        else
          gv = GaugeValue::fromInterval(Interval{0, 1, false});
      } else if (const auto *LI = llvm::dyn_cast<llvm::LoadInst>(&I)) {
        if (O && dl && !LI->isVolatile()) {
          const auto ts = dl->getTypeStoreSize(LI->getType());
          if (!ts.isScalable()) {
            ResolvedAccess ra = O->resolveAccess(
                F, &I, LI->getPointerOperand(), ts.getFixedSize(),
                LI->getType());
            if (ra.kind == AccessResolutionKind::ExactTargets &&
                !ra.targets.empty()) {
              gv = GaugeValue::fromInterval(out.regionMemory().load(ra.targets));
            }
          }
        }
      }
      out.set(&I, gv);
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
        Interval matched;
        bool hasCase = false;
        bool isDefault = (sw->getDefaultDest() == t.target);
        for (const auto &c : sw->cases()) {
          if (c.getCaseSuccessor() == t.target) {
            Interval ci = Interval::point(c.getCaseValue()->getSExtValue());
            matched = hasCase ? matched.join(ci) : ci;
            hasCase = true;
          }
        }
        if (hasCase && !isDefault) {
          Interval cur = queryGaugeInterval(out, cond);
          Interval ref = cur.intersect(matched);
          if (ref.isBottom())
            return bottom();
          GaugeValue gCond = queryGauge(out, cond);
          if (gCond.lb.coeffs.empty() && gCond.ub.coeffs.empty())
            out.set(cond, GaugeValue::fromInterval(ref));
        }
      }
    }
    if (out.isBottom())
      return out;
    if (t.target) {
      std::vector<std::pair<const llvm::PHINode *, GaugeValue>> updates;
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
          updates.emplace_back(phi, queryGauge(out, inc));
        }
      }
      for (const auto &u : updates)
        out.set(u.first, u.second);
      for (const auto &u : ptrUpdates)
        out.setPointer(u.first, u.second);
    }
  }
  return out;
}

GaugeState GaugeDomain::postCall(const Transition &t,
                                 const State &callerState) const {
  if (callerState.isBottom() || !t.call || !t.callee)
    return callerState;
  State projected(false);
  const llvm::Function *caller = t.source ? t.source->getParent() : nullptr;
  for (const auto &kv : callerState.values()) {
    if (!isFunctionLocalValue(caller, kv.first))
      projected.set(kv.first, kv.second);
  }
  projected.counterBounds() = callerState.counterBounds();
  projected.regionMemory() = callerState.regionMemory();
  projected.pointerRegionMemory() = callerState.pointerRegionMemory();
  unsigned ai = 0;
  for (const llvm::Argument &formal : t.callee->args()) {
    if (ai >= t.call->arg_size())
      break;
    const llvm::Value *actual = t.call->getArgOperand(ai);
    if (formal.getType()->isIntegerTy() &&
        formal.getType()->getIntegerBitWidth() <= 64)
      projected.set(&formal, queryGauge(callerState, actual));
    ++ai;
  }
  return projected;
}

GaugeState GaugeDomain::postReturn(const Transition &t,
                                   const State &callerState,
                                   const State &calleeSummary) const {
  if (callerState.isBottom() || calleeSummary.isBottom())
    return bottom();
  State out = callerState;
  out.regionMemory() = calleeSummary.regionMemory();
  out.pointerRegionMemory() = calleeSummary.pointerRegionMemory();
  if (t.call && t.callee && !t.call->getType()->isVoidTy() &&
      t.call->getType()->isIntegerTy() &&
      t.call->getType()->getIntegerBitWidth() <= 64) {
    Interval acc = Interval::bottom();
    for (const llvm::BasicBlock &bb : *t.callee) {
      if (const auto *ret =
              llvm::dyn_cast_or_null<llvm::ReturnInst>(bb.getTerminator());
          ret && ret->getNumOperands() > 0) {
        Interval iv = queryGaugeInterval(calleeSummary, ret->getReturnValue());
        acc = acc.isBottom() ? iv : acc.join(iv);
      }
    }
    out.set(t.call, GaugeValue::fromInterval(acc.isBottom() ? Interval::top() : acc));
  }
  return out;
}

Interval GaugeDomain::queryInterval(const State &state, const llvm::Value *v) {
  return queryGaugeInterval(state, v);
}

PointerAbstractValue
GaugeDomain::queryPointer(const State &state, const llvm::Value *v,
                          const HeapRegionOracle *oracle) {
  const llvm::Module *M = nullptr;
  const llvm::Function *F = nullptr;
  if (const auto *I = llvm::dyn_cast_or_null<llvm::Instruction>(v)) {
    F = I->getFunction();
    M = F ? F->getParent() : nullptr;
  } else if (const auto *GV = llvm::dyn_cast_or_null<llvm::GlobalValue>(v)) {
    M = GV->getParent();
  }
  const llvm::DataLayout *dl = M ? &M->getDataLayout() : nullptr;
  return resolvePointerValue(state, v, oracle, dl, F);
}

GaugeState GaugeDomain::assumeCondition(const State &in,
                                        const llvm::Value *condition,
                                        bool truthy) const {
  const llvm::Module *M = nullptr;
  if (const auto *I = llvm::dyn_cast_or_null<llvm::Instruction>(condition))
    M = I->getFunction() ? I->getFunction()->getParent() : nullptr;
  const HeapRegionOracle *O = M ? resolveOracle(M) : oracle_;
  const llvm::DataLayout *dl = M ? &M->getDataLayout() : nullptr;
  return refineForCondition(in, condition, truthy, O, dl);
}

void GaugeState::print(llvm::raw_ostream &out) const {
  if (isBottom_) {
    out << "  bottom\n";
    return;
  }
  if (values_.empty() && pointers_.empty()) {
    out << "  top\n";
    return;
  }
  for (const auto &kv : values_) {
    Interval iv = kv.second.toInterval(counterBounds_);
    out << "  ";
    if (kv.first && kv.first->hasName())
      out << "%" << kv.first->getName();
    else
      out << kv.first;
    out << " : ";
    if (iv.isBottom())
      out << "bottom";
    else if (iv.isTop())
      out << "[-inf, +inf]";
    else
      out << "[" << (iv.lo ? std::to_string(*iv.lo) : "-inf") << ", "
          << (iv.hi ? std::to_string(*iv.hi) : "+inf") << "]";
    if (!kv.second.lb.coeffs.empty() || !kv.second.ub.coeffs.empty())
      out << " (gauge)";
    out << "\n";
  }
}
