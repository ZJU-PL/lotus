//===-- Verification/Sifa/Domain/CongruenceDomain.cpp ---------------------===//
//
// Implementation of the Congruence abstract domain (mZ + r).
//
//===----------------------------------------------------------------------===//

#include "Verification/Sifa/Domain/CongruenceDomain.h"

#include "llvm/IR/Constants.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Operator.h"
#include "llvm/Support/raw_ostream.h"

#include "Alias/Infrastructure/AliasAnalysisWrapper/AliasAnalysisWrapper.h"
#include "Verification/Sifa/HeapRegionOracle.h"

#include <algorithm>
#include <limits>

using namespace lotus::sifa;

namespace {

uint64_t uGcd(uint64_t a, uint64_t b) {
  while (b != 0) {
    uint64_t t = a % b;
    a = b;
    b = t;
  }
  return a;
}

uint64_t absDiffU64(int64_t a, int64_t b) {
  const __int128 d = static_cast<__int128>(a) - static_cast<__int128>(b);
  return static_cast<uint64_t>(d < 0 ? -d : d);
}

uint64_t posModI128(__int128 v, uint64_t m) {
  if (m == 0)
    return static_cast<uint64_t>(static_cast<int64_t>(v));
  const __int128 mm = static_cast<__int128>(m);
  __int128 r = v % mm;
  if (r < 0)
    r += mm;
  return static_cast<uint64_t>(r);
}

// Extended GCD over __int128 solving a*x + b*y = gcd(a, b) with a,b > 0.
__int128 extGcd(__int128 a, __int128 b, __int128 &x, __int128 &y) {
  if (b == 0) {
    x = 1;
    y = 0;
    return a;
  }
  __int128 x1 = 0, y1 = 0;
  __int128 g = extGcd(b, a % b, x1, y1);
  x = y1;
  y = x1 - (a / b) * y1;
  return g;
}

uint64_t gcd2Pow(uint64_t m, unsigned w) {
  if (m == 0)
    return 0;
  if (w >= 64) {
    // gcd(m, 2^64) = lowest set power-of-2 factor of m (m & -m).
    return m & (uint64_t{0} - m);
  }
  return uGcd(m, uint64_t{1} << w);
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

} // namespace

Congruence Congruence::create(uint64_t mod, int64_t rem) {
  Congruence c;
  c.isBottom_ = false;
  c.mod_ = mod;
  if (mod == 0) {
    c.rem_ = static_cast<uint64_t>(rem);
  } else if (mod == 1) {
    c.rem_ = 0;
  } else {
    c.rem_ = posModI128(rem, mod);
  }
  return c;
}

bool Congruence::contains(int64_t v) const {
  if (isBottom_)
    return false;
  if (mod_ == 1)
    return true;
  if (mod_ == 0)
    return v == static_cast<int64_t>(rem_);
  return posModI128(v, mod_) == rem_;
}

bool Congruence::leq(const Congruence &other) const {
  if (isBottom_ || other.isTop())
    return true;
  if (other.isBottom_ || isTop())
    return false;
  if (other.mod_ == 0)
    return mod_ == 0 && rem_ == other.rem_;
  if (mod_ == 0)
    return other.contains(static_cast<int64_t>(rem_));
  return (mod_ % other.mod_ == 0) &&
         posModI128(static_cast<__int128>(rem_), other.mod_) == other.rem_;
}

Congruence Congruence::join(const Congruence &other) const {
  if (isBottom_)
    return other;
  if (other.isBottom_)
    return *this;
  if (isTop() || other.isTop())
    return top();
  if (mod_ == 0 && other.mod_ == 0) {
    if (rem_ == other.rem_)
      return *this;
    uint64_t g = absDiffU64(static_cast<int64_t>(rem_),
                            static_cast<int64_t>(other.rem_));
    return create(g, static_cast<int64_t>(rem_));
  }
  uint64_t g = uGcd(mod_, other.mod_);
  uint64_t diff = 0;
  if (mod_ == 0 || other.mod_ == 0) {
    diff = absDiffU64(static_cast<int64_t>(rem_),
                      static_cast<int64_t>(other.rem_));
  } else {
    const uint64_t r1 = rem_ % g;
    const uint64_t r2 = other.rem_ % g;
    diff = (r1 >= r2) ? (r1 - r2) : (r2 - r1);
  }
  g = uGcd(g, diff);
  return create(g, (g == 0) ? 0 : static_cast<int64_t>(rem_ % g));
}

Congruence Congruence::meet(const Congruence &other) const {
  if (isBottom_ || other.isBottom_)
    return bottom();
  if (isTop())
    return other;
  if (other.isTop())
    return *this;
  if (mod_ == 0)
    return other.contains(static_cast<int64_t>(rem_)) ? *this : bottom();
  if (other.mod_ == 0)
    return contains(static_cast<int64_t>(other.rem_)) ? other : bottom();

  const __int128 m1 = static_cast<__int128>(mod_);
  const __int128 m2 = static_cast<__int128>(other.mod_);
  __int128 x = 0, y = 0;
  const __int128 g = extGcd(m1, m2, x, y);
  const __int128 diff =
      static_cast<__int128>(other.rem_) - static_cast<__int128>(rem_);
  if (diff % g != 0)
    return bottom();

  const __int128 lcm128 = (m1 / g) * m2;
  if (lcm128 > std::numeric_limits<int64_t>::max())
    return (mod_ >= other.mod_) ? *this : other;

  const uint64_t lcm = static_cast<uint64_t>(lcm128);
  const __int128 r =
      static_cast<__int128>(rem_) + (diff / g) * x * m1;
  return create(lcm, static_cast<int64_t>(posModI128(r, lcm)));
}

Congruence Congruence::add(const Congruence &other) const {
  if (isBottom_ || other.isBottom_)
    return bottom();
  if (mod_ == 0 && other.mod_ == 0) {
    int64_t sum = 0;
    if (__builtin_add_overflow(static_cast<int64_t>(rem_),
                               static_cast<int64_t>(other.rem_), &sum))
      return top();
    return constant(sum);
  }
  uint64_t g = uGcd(mod_, other.mod_);
  if (g <= 1)
    return top();
  const __int128 rSum =
      static_cast<__int128>(posModI128(static_cast<int64_t>(rem_), g)) +
      static_cast<__int128>(posModI128(static_cast<int64_t>(other.rem_), g));
  return create(g, static_cast<int64_t>(rSum % g));
}

Congruence Congruence::sub(const Congruence &other) const {
  if (isBottom_ || other.isBottom_)
    return bottom();
  if (mod_ == 0 && other.mod_ == 0) {
    int64_t diff = 0;
    if (__builtin_sub_overflow(static_cast<int64_t>(rem_),
                               static_cast<int64_t>(other.rem_), &diff))
      return top();
    return constant(diff);
  }
  uint64_t g = uGcd(mod_, other.mod_);
  if (g <= 1)
    return top();
  const __int128 r1 = posModI128(static_cast<int64_t>(rem_), g);
  const __int128 r2 = posModI128(static_cast<int64_t>(other.rem_), g);
  return create(g, static_cast<int64_t>(posModI128(r1 - r2, g)));
}

Congruence Congruence::mul(const Congruence &other) const {
  if (isBottom_ || other.isBottom_)
    return bottom();
  if ((isConstant() && constantValue() == 0) ||
      (other.isConstant() && other.constantValue() == 0))
    return constant(0);
  if (mod_ == 0 && other.mod_ == 0) {
    int64_t prod = 0;
    if (__builtin_mul_overflow(static_cast<int64_t>(rem_),
                               static_cast<int64_t>(other.rem_), &prod))
      return top();
    return constant(prod);
  }
  auto mulBounded = [](uint64_t a, uint64_t b, uint64_t &out) -> bool {
    if (a == 0 || b == 0) {
      out = 0;
      return true;
    }
    const __uint128_t p = static_cast<__uint128_t>(a) * b;
    if (p > std::numeric_limits<int64_t>::max())
      return false;
    out = static_cast<uint64_t>(p);
    return true;
  };
  auto absU = [](uint64_t raw, uint64_t mod) -> uint64_t {
    if (mod != 0)
      return raw;
    const int64_t sv = static_cast<int64_t>(raw);
    return sv < 0 ? (uint64_t{0} - static_cast<uint64_t>(sv))
                  : static_cast<uint64_t>(sv);
  };
  uint64_t p1 = 0, p2 = 0, p3 = 0;
  if (!mulBounded(mod_, other.mod_, p1) ||
      !mulBounded(mod_, absU(other.rem_, other.mod_), p2) ||
      !mulBounded(other.mod_, absU(rem_, mod_), p3))
    return top();
  uint64_t g = uGcd(p1, uGcd(p2, p3));
  if (g <= 1)
    return top();
  const __int128 r1 = posModI128(
      (mod_ == 0) ? static_cast<__int128>(constantValue())
                  : static_cast<__int128>(rem_),
      g);
  const __int128 r2 = posModI128(
      (other.mod_ == 0) ? static_cast<__int128>(other.constantValue())
                        : static_cast<__int128>(other.rem_),
      g);
  return create(g, static_cast<int64_t>((r1 * r2) % g));
}

Congruence Congruence::shl(const Congruence &other) const {
  if (isBottom_ || other.isBottom_)
    return bottom();
  if (!other.isConstant())
    return top();
  const int64_t amt = other.constantValue();
  if (amt < 0 || amt >= 63)
    return top();
  return mul(constant(int64_t{1} << amt));
}

Congruence Congruence::wrapToBitWidth(unsigned w, bool noSignedWrap) const {
  if (isBottom_ || w == 0 || w > 64)
    return isBottom_ ? bottom() : top();
  if (mod_ == 0) {
    if (noSignedWrap || w == 64)
      return *this;
    const uint64_t mask = (uint64_t{1} << w) - 1;
    uint64_t u = rem_ & mask;
    if (w > 1 && (u & (uint64_t{1} << (w - 1))))
      u |= ~mask;
    return constant(static_cast<int64_t>(u));
  }
  const uint64_t g = gcd2Pow(mod_, w);
  if (g <= 1)
    return top();
  return create(g, static_cast<int64_t>(rem_ % g));
}

Interval Congruence::refineInterval(const Interval &iv) const {
  if (isBottom_ || iv.isBottom())
    return Interval::bottom();
  if (mod_ == 0)
    return iv.intersect(Interval::point(static_cast<int64_t>(rem_)));
  if (mod_ == 1)
    return iv;
  std::optional<int64_t> nLo = iv.lo;
  std::optional<int64_t> nHi = iv.hi;
  const __int128 mm = static_cast<__int128>(mod_);
  if (nLo) {
    const uint64_t curR = posModI128(*nLo, mod_);
    const uint64_t step = (rem_ >= curR) ? (rem_ - curR) : (mod_ - curR + rem_);
    const __int128 up = static_cast<__int128>(*nLo) + static_cast<__int128>(step);
    if (up > std::numeric_limits<int64_t>::max())
      return Interval::bottom();
    nLo = static_cast<int64_t>(up);
  }
  if (nHi) {
    const uint64_t curR = posModI128(*nHi, mod_);
    const uint64_t step = (curR >= rem_) ? (curR - rem_) : (mod_ - rem_ + curR);
    const __int128 dn = static_cast<__int128>(*nHi) - static_cast<__int128>(step);
    if (dn < std::numeric_limits<int64_t>::min())
      return Interval::bottom();
    nHi = static_cast<int64_t>(dn);
  }
  if (nLo && nHi && *nLo > *nHi)
    return Interval::bottom();
  return Interval{nLo, nHi, false};
}

namespace {

Congruence queryScalar(const CongruenceState &state, const llvm::Value *V) {
  if (!V)
    return Congruence::top();
  if (state.isBottom())
    return Congruence::bottom();
  if (const auto *C = llvm::dyn_cast<llvm::ConstantInt>(V)) {
    if (C->getBitWidth() > 64)
      return Congruence::top();
    if (C->getBitWidth() == 1)
      return Congruence::constant(C->isZero() ? 0 : 1);
    return Congruence::constant(C->getSExtValue());
  }
  if (const auto *CPN = llvm::dyn_cast<llvm::ConstantPointerNull>(V)) {
    if (CPN->getType()->getPointerAddressSpace() == 0)
      return Congruence::constant(0);
  }
  return state.get(V);
}

Congruence resolveAlignment(const CongruenceState &state, const llvm::Value *V,
                            const llvm::DataLayout *dl) {
  if (!V || !V->getType()->isPointerTy())
    return Congruence::top();
  if (state.isBottom())
    return Congruence::bottom();
  Congruence stored = state.getPtrAlignment(V);
  if (!stored.isTop())
    return stored;
  if (const auto *GV = llvm::dyn_cast<llvm::GlobalVariable>(V)) {
    if (dl) {
      llvm::Align align = GV->getAlign().valueOrOne();
      if (GV->getValueType()->isSized())
        align = std::max(align, dl->getABITypeAlign(GV->getValueType()));
      if (align.value() > 1)
        return Congruence::create(align.value(), 0);
    }
  }
  return Congruence::top();
}

Congruence computeGepAlignDelta(const llvm::GEPOperator &GEP,
                                const llvm::DataLayout &DL,
                                const CongruenceState &state) {
  Congruence total = Congruence::constant(0);
  llvm::Type *curTy = GEP.getSourceElementType();
  for (unsigned idxPos = 0, idxEnd = GEP.getNumIndices(); idxPos < idxEnd;
       ++idxPos) {
    const llvm::Value *idxVal = GEP.getOperand(1 + idxPos);
    if (idxPos == 0) {
      if (!curTy || !curTy->isSized())
        return Congruence::top();
      const auto ts = DL.getTypeAllocSize(curTy);
      if (ts.isScalable() || ts.getFixedSize() > std::numeric_limits<int64_t>::max())
        return Congruence::top();
      total = total.add(queryScalar(state, idxVal).mul(
          Congruence::constant(static_cast<int64_t>(ts.getFixedSize()))));
      continue;
    }
    if (auto *ST = llvm::dyn_cast<llvm::StructType>(curTy)) {
      auto *CI = llvm::dyn_cast<llvm::ConstantInt>(idxVal);
      if (!CI || !ST->isSized())
        return Congruence::top();
      const unsigned fi = static_cast<unsigned>(CI->getZExtValue());
      if (fi >= ST->getNumElements())
        return Congruence::top();
      const uint64_t off = DL.getStructLayout(ST)->getElementOffset(fi);
      if (off > std::numeric_limits<int64_t>::max())
        return Congruence::top();
      total = total.add(Congruence::constant(static_cast<int64_t>(off)));
      curTy = ST->getElementType(fi);
    } else if (auto *AT = llvm::dyn_cast<llvm::ArrayType>(curTy)) {
      curTy = AT->getElementType();
      if (!curTy || !curTy->isSized())
        return Congruence::top();
      const auto ts = DL.getTypeAllocSize(curTy);
      if (ts.isScalable() || ts.getFixedSize() > std::numeric_limits<int64_t>::max())
        return Congruence::top();
      total = total.add(queryScalar(state, idxVal).mul(
          Congruence::constant(static_cast<int64_t>(ts.getFixedSize()))));
    } else {
      return Congruence::top();
    }
  }
  return total;
}

CongruenceState refineForPredicate(CongruenceState out,
                                   const llvm::ICmpInst &cmp, bool truthy) {
  if (out.isBottom())
    return out;
  const llvm::Value *lhs = cmp.getOperand(0);
  const llvm::Value *rhs = cmp.getOperand(1);
  llvm::CmpInst::Predicate pred =
      truthy ? cmp.getPredicate() : cmp.getInversePredicate();
  if (lhs->getType()->isIntegerTy() && lhs->getType()->getIntegerBitWidth() <= 64) {
    const Congruence cL = queryScalar(out, lhs);
    const Congruence cR = queryScalar(out, rhs);
    if (pred == llvm::CmpInst::ICMP_EQ) {
      Congruence m = cL.meet(cR);
      if (m.isBottom())
        return CongruenceState(true);
      if (!llvm::isa<llvm::Constant>(lhs))
        out.set(lhs, m);
      if (!llvm::isa<llvm::Constant>(rhs) && !out.isBottom())
        out.set(rhs, m);
    } else if (pred == llvm::CmpInst::ICMP_NE) {
      if (cL.isConstant() && cR.isConstant() &&
          cL.constantValue() == cR.constantValue())
        return CongruenceState(true);
    }
  }
  return out;
}

CongruenceState refineForCondition(CongruenceState out,
                                   const llvm::Value *cond, bool truthy,
                                   unsigned depth = 0) {
  if (out.isBottom() || !cond)
    return out;
  if (const auto *C = llvm::dyn_cast<llvm::ConstantInt>(cond))
    return ((!C->isZero()) == truthy) ? out : CongruenceState(true);
  if (const auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(cond)) {
    out = refineForPredicate(std::move(out), *cmp, truthy);
  } else if (const auto *bo = llvm::dyn_cast<llvm::BinaryOperator>(cond);
             bo && bo->getType()->isIntegerTy(1) && depth < 8) {
    if (bo->getOpcode() == llvm::Instruction::And && truthy) {
      out = refineForCondition(std::move(out), bo->getOperand(0), true,
                               depth + 1);
      out = refineForCondition(std::move(out), bo->getOperand(1), true,
                               depth + 1);
    } else if (bo->getOpcode() == llvm::Instruction::Or && !truthy) {
      out = refineForCondition(std::move(out), bo->getOperand(0), false,
                               depth + 1);
      out = refineForCondition(std::move(out), bo->getOperand(1), false,
                               depth + 1);
    }
  }
  if (!out.isBottom() && cond->getType()->isIntegerTy(1)) {
    Congruence req = queryScalar(out, cond).meet(Congruence::constant(truthy ? 1 : 0));
    if (req.isBottom())
      return CongruenceState(true);
    if (!llvm::isa<llvm::Constant>(cond))
      out.set(cond, req);
  }
  return out;
}

} // namespace

const HeapRegionOracle *
CongruenceDomain::resolveOracle(const llvm::Module *M) const {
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

bool CongruenceDomain::leq(const State &a, const State &b) const {
  if (a.isBottom())
    return true;
  if (b.isBottom())
    return false;
  for (const auto &kv : b.values()) {
    if (!a.get(kv.first).leq(kv.second))
      return false;
  }
  for (const auto &kv : b.ptrAligns()) {
    if (!a.getPtrAlignment(kv.first).leq(kv.second))
      return false;
  }
  return a.regionMemory().leq(b.regionMemory());
}

CongruenceState CongruenceDomain::join(const State &a, const State &b) const {
  if (a.isBottom())
    return b;
  if (b.isBottom())
    return a;
  State r(false);
  for (const auto &kv : a.values()) {
    Congruence cb = b.get(kv.first);
    if (!cb.isTop())
      r.set(kv.first, kv.second.join(cb));
  }
  for (const auto &kv : a.ptrAligns()) {
    Congruence cb = b.getPtrAlignment(kv.first);
    if (!cb.isTop())
      r.setPtrAlignment(kv.first, kv.second.join(cb));
  }
  r.regionMemory() = a.regionMemory();
  r.regionMemory().joinWith(b.regionMemory());
  return r;
}

CongruenceState CongruenceDomain::meet(const State &a, const State &b) const {
  if (a.isBottom() || b.isBottom())
    return bottom();
  State r = a;
  for (const auto &kv : b.values()) {
    Congruence m = r.get(kv.first).meet(kv.second);
    if (m.isBottom())
      return bottom();
    r.set(kv.first, m);
  }
  for (const auto &kv : b.ptrAligns()) {
    Congruence m = r.getPtrAlignment(kv.first).meet(kv.second);
    if (m.isBottom())
      return bottom();
    r.setPtrAlignment(kv.first, m);
  }
  for (const auto &kv : b.regionMemory().entries()) {
    Congruence m = r.regionMemory().lookup(kv.first).meet(kv.second);
    if (m.isBottom())
      return bottom();
    r.regionMemory().strongUpdate(kv.first, m);
  }
  return r;
}

CongruenceState CongruenceDomain::post(const Transition &t,
                                       const State &in) const {
  if (in.isBottom() || t.kind != TransitionKind::Edge || !t.source)
    return in;
  State out = in;
  const llvm::Function &F = *t.source->getParent();
  const llvm::Module *M = F.getParent();
  const HeapRegionOracle *O = M ? resolveOracle(M) : oracle_;
  const llvm::DataLayout *dl = M ? &M->getDataLayout() : nullptr;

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
        if (!ts.isScalable()) {
          ResolvedAccess ra = O->resolveAccess(
              F, &I, SI->getPointerOperand(), ts.getFixedSize(), valTy);
          if (ra.kind == AccessResolutionKind::ExactTargets) {
            if (!SI->isVolatile() && valTy->isIntegerTy() &&
                valTy->getIntegerBitWidth() <= 64) {
              out.regionMemory().store(ra.targets,
                                       queryScalar(out, SI->getValueOperand()));
            } else {
              out.regionMemory().havocRegions(ra.targets);
            }
          } else if (ra.kind == AccessResolutionKind::Unknown) {
            out.regionMemory().eraseIf([&](const RegionKey &k) {
              return !O->isStrictlyLocalTo(k.regionId, F);
            });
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
          out = refineForCondition(std::move(out), CB->getArgOperand(0), true);
          if (out.isBottom())
            return out;
        } else if (O) {
          const CallModRefEffect eff = O->resolveModRef(*CB);
          if (eff.modifiesUnknownMemory)
            out.regionMemory().eraseIf([&](const RegionKey &k) {
              return !O->isStrictlyLocalTo(k.regionId, F);
            });
          else if (!eff.modifiedRegions.empty())
            out.regionMemory().havocRegions(eff.modifiedRegions);
        }
      }
      continue;
    }

    if (const auto *AI = llvm::dyn_cast<llvm::AllocaInst>(&I)) {
      uint64_t alignVal = AI->getAlign().value();
      if (dl && AI->getAllocatedType() && AI->getAllocatedType()->isSized())
        alignVal = std::max<uint64_t>(
            alignVal, dl->getABITypeAlign(AI->getAllocatedType()).value());
      out.setPtrAlignment(AI, (alignVal > 1) ? Congruence::create(alignVal, 0)
                                             : Congruence::top());
    } else if (const auto *GEP = llvm::dyn_cast<llvm::GetElementPtrInst>(&I)) {
      Congruence ba = resolveAlignment(out, GEP->getPointerOperand(), dl);
      if (dl)
        ba = ba.add(computeGepAlignDelta(*llvm::cast<llvm::GEPOperator>(GEP),
                                         *dl, out));
      out.setPtrAlignment(&I, ba);
    } else if (const auto *BC = llvm::dyn_cast<llvm::BitCastInst>(&I)) {
      if (BC->getType()->isPointerTy())
        out.setPtrAlignment(&I, resolveAlignment(out, BC->getOperand(0), dl));
    } else if (const auto *ASC = llvm::dyn_cast<llvm::AddrSpaceCastInst>(&I)) {
      if (ASC->getType()->isPointerTy() && ASC->getSrcAddressSpace() == 0 &&
          ASC->getDestAddressSpace() == 0)
        out.setPtrAlignment(&I, resolveAlignment(out, ASC->getOperand(0), dl));
    } else if (const auto *SI = llvm::dyn_cast<llvm::SelectInst>(&I)) {
      if (SI->getType()->isPointerTy()) {
        Congruence cc = queryScalar(out, SI->getCondition());
        Congruence tp = resolveAlignment(out, SI->getTrueValue(), dl);
        Congruence fp = resolveAlignment(out, SI->getFalseValue(), dl);
        Congruence res = cc.isConstant()
                             ? ((cc.constantValue() != 0) ? tp : fp)
                             : tp.join(fp);
        out.setPtrAlignment(&I, res);
      }
    } else if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
      if (O) {
        const CallModRefEffect eff = O->resolveModRef(*CB);
        if (eff.modifiesUnknownMemory)
          out.regionMemory().eraseIf([&](const RegionKey &k) {
            return !O->isStrictlyLocalTo(k.regionId, F);
          });
        else if (!eff.modifiedRegions.empty())
          out.regionMemory().havocRegions(eff.modifiedRegions);
        if (CB->getType()->isPointerTy() && eff.returnsFreshAllocation) {
          uint64_t alignBytes = 8;
          if (const auto *callee = llvm::dyn_cast_or_null<llvm::Function>(
                  CB->getCalledOperand()
                      ? CB->getCalledOperand()->stripPointerCasts()
                      : nullptr)) {
            if ((callee->getName() == "aligned_alloc" ||
                 callee->getName() == "memalign") &&
                CB->arg_size() >= 1) {
              Congruence ac = queryScalar(out, CB->getArgOperand(0));
              if (ac.isConstant() && ac.constantValue() >= 8)
                alignBytes = static_cast<uint64_t>(ac.constantValue());
            }
          }
          out.setPtrAlignment(CB, Congruence::create(alignBytes, 0));
        } else if (CB->getType()->isPointerTy() && eff.returnsAliasToArg0 &&
                   !eff.returnsAliasSubpointer && CB->arg_size() >= 1) {
          out.setPtrAlignment(
              CB, resolveAlignment(out, CB->getArgOperand(0), dl));
        } else if (CB->getType()->isIntegerTy() &&
                   CB->getType()->getIntegerBitWidth() <= 64 &&
                   eff.returnIntMin.has_value() &&
                   eff.returnIntMax.has_value() &&
                   *eff.returnIntMin == *eff.returnIntMax) {
          out.set(CB, Congruence::constant(*eff.returnIntMin));
        }
      }
    } else if (I.getType()->isIntegerTy() &&
               I.getType()->getIntegerBitWidth() <= 64) {
      const unsigned w = I.getType()->getIntegerBitWidth();
      Congruence c = Congruence::top();
      const auto *op0 = I.getNumOperands() >= 1 ? I.getOperand(0) : nullptr;
      const auto *op1 = I.getNumOperands() >= 2 ? I.getOperand(1) : nullptr;
      const bool nsw = llvm::isa<llvm::OverflowingBinaryOperator>(&I) &&
                       llvm::cast<llvm::OverflowingBinaryOperator>(&I)
                           ->hasNoSignedWrap();
      switch (I.getOpcode()) {
      case llvm::Instruction::Add:
        c = queryScalar(out, op0).add(queryScalar(out, op1)).wrapToBitWidth(w, nsw);
        break;
      case llvm::Instruction::Sub:
        c = queryScalar(out, op0).sub(queryScalar(out, op1)).wrapToBitWidth(w, nsw);
        break;
      case llvm::Instruction::Mul:
        c = queryScalar(out, op0).mul(queryScalar(out, op1)).wrapToBitWidth(w, nsw);
        break;
      case llvm::Instruction::Shl:
        c = queryScalar(out, op0).shl(queryScalar(out, op1)).wrapToBitWidth(w, nsw);
        break;
      case llvm::Instruction::SDiv:
      case llvm::Instruction::UDiv: {
        Congruence c0 = queryScalar(out, op0);
        Congruence c1 = queryScalar(out, op1);
        if (c0.isConstant() && c1.isConstant() && c1.constantValue() != 0) {
          if (I.getOpcode() == llvm::Instruction::UDiv) {
            uint64_t mask = (w >= 64) ? ~uint64_t{0} : ((uint64_t{1} << w) - 1);
            uint64_t u0 = static_cast<uint64_t>(c0.constantValue()) & mask;
            uint64_t u1 = static_cast<uint64_t>(c1.constantValue()) & mask;
            if (u1 != 0)
              c = Congruence::constant(static_cast<int64_t>(u0 / u1))
                      .wrapToBitWidth(w, false);
          } else {
            const int64_t d = c1.constantValue();
            if (!(d == -1 && c0.constantValue() == std::numeric_limits<int64_t>::min()))
              c = Congruence::constant(c0.constantValue() / d);
          }
        }
        break;
      }
      case llvm::Instruction::URem:
      case llvm::Instruction::SRem: {
        Congruence c0 = queryScalar(out, op0);
        Congruence c1 = queryScalar(out, op1);
        if (c1.isConstant() && c1.constantValue() > 0) {
          uint64_t k = static_cast<uint64_t>(c1.constantValue());
          if (c0.isConstant() && I.getOpcode() == llvm::Instruction::SRem) {
            c = Congruence::constant(c0.constantValue() %
                                     static_cast<int64_t>(k));
          } else if (I.getOpcode() == llvm::Instruction::URem && c0.mod() != 1 &&
                     (c0.mod() == 0 || c0.mod() % k == 0)) {
            uint64_t val =
                c0.mod() == 0
                    ? (static_cast<uint64_t>(c0.constantValue()) % k)
                    : (c0.rem() % k);
            c = Congruence::constant(static_cast<int64_t>(val));
          }
        }
        break;
      }
      case llvm::Instruction::LShr:
      case llvm::Instruction::AShr: {
        Congruence c0 = queryScalar(out, op0);
        Congruence c1 = queryScalar(out, op1);
        if (c0.isConstant() && c1.isConstant() && c1.constantValue() >= 0 &&
            c1.constantValue() < static_cast<int64_t>(w)) {
          if (I.getOpcode() == llvm::Instruction::AShr) {
            c = Congruence::constant(c0.constantValue() >> c1.constantValue());
          } else {
            uint64_t mask = (w >= 64) ? ~uint64_t{0} : ((uint64_t{1} << w) - 1);
            uint64_t u0 = static_cast<uint64_t>(c0.constantValue()) & mask;
            c = Congruence::constant(
                    static_cast<int64_t>(u0 >> c1.constantValue()))
                    .wrapToBitWidth(w, false);
          }
        }
        break;
      }
      case llvm::Instruction::And:
        if (const auto *CI = llvm::dyn_cast_or_null<llvm::ConstantInt>(op1);
            CI && CI->isOne()) {
          Congruence c0 = queryScalar(out, op0);
          if (c0.mod() % 2 == 0)
            c = Congruence::constant(static_cast<int64_t>(c0.rem() & 1));
        } else {
          Congruence c0 = queryScalar(out, op0);
          Congruence c1 = queryScalar(out, op1);
          if (c0.isConstant() && c1.isConstant())
            c = Congruence::constant(c0.constantValue() & c1.constantValue());
        }
        break;
      case llvm::Instruction::Trunc:
        c = queryScalar(out, op0).wrapToBitWidth(w, false);
        break;
      case llvm::Instruction::ZExt:
      case llvm::Instruction::SExt:
      case llvm::Instruction::BitCast:
        c = queryScalar(out, op0);
        break;
      case llvm::Instruction::Load: {
        const auto *LI = llvm::cast<llvm::LoadInst>(&I);
        if (O && dl && !LI->isVolatile()) {
          const auto ts = dl->getTypeStoreSize(LI->getType());
          if (!ts.isScalable()) {
            ResolvedAccess ra = O->resolveAccess(
                F, &I, LI->getPointerOperand(), ts.getFixedSize(),
                LI->getType());
            if (ra.kind == AccessResolutionKind::ExactTargets &&
                !ra.targets.empty()) {
              c = out.regionMemory().load(ra.targets);
            }
          }
        }
        break;
      }
      case llvm::Instruction::Select: {
        Congruence cc = queryScalar(out, I.getOperand(0));
        Congruence tc = queryScalar(out, I.getOperand(1));
        Congruence fc = queryScalar(out, I.getOperand(2));
        if (cc.isConstant())
          c = (cc.constantValue() != 0) ? tc : fc;
        else
          c = tc.join(fc);
        break;
      }
      case llvm::Instruction::ICmp: {
        const auto *Cmp = llvm::cast<llvm::ICmpInst>(&I);
        CongruenceState tSt = refineForPredicate(out, *Cmp, true);
        CongruenceState fSt = refineForPredicate(out, *Cmp, false);
        if (tSt.isBottom() && fSt.isBottom())
          return bottom();
        if (fSt.isBottom())
          c = Congruence::constant(1);
        else if (tSt.isBottom())
          c = Congruence::constant(0);
        break;
      }
      default:
        break;
      }
      out.set(&I, c);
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
        out = refineForCondition(std::move(out), br->getCondition(), true);
      } else if (br->getSuccessor(1) == t.target) {
        out = refineForCondition(std::move(out), br->getCondition(), false);
      } else {
        return bottom();
      }
    } else if (const auto *sw = llvm::dyn_cast<llvm::SwitchInst>(term)) {
      const llvm::Value *cond = sw->getCondition();
      if (cond && cond->getType()->isIntegerTy() &&
          cond->getType()->getIntegerBitWidth() <= 64 &&
          !llvm::isa<llvm::Constant>(cond)) {
        Congruence matched = Congruence::bottom();
        const bool isDefault = (sw->getDefaultDest() == t.target);
        for (const auto &c : sw->cases()) {
          if (c.getCaseSuccessor() == t.target) {
            Congruence ci =
                Congruence::constant(c.getCaseValue()->getSExtValue());
            matched = matched.isBottom() ? ci : matched.join(ci);
          }
        }
        if (!matched.isBottom() && !isDefault) {
          Congruence met = queryScalar(out, cond).meet(matched);
          if (met.isBottom())
            return bottom();
          out.set(cond, met);
        }
      }
    }
    if (out.isBottom())
      return out;
    if (t.target) {
      std::vector<std::pair<const llvm::PHINode *, Congruence>> valUps;
      std::vector<std::pair<const llvm::PHINode *, Congruence>> ptrUps;
      for (const llvm::Instruction &I : *t.target) {
        const auto *phi = llvm::dyn_cast<llvm::PHINode>(&I);
        if (!phi)
          break;
        const int idx =
            phi->getBasicBlockIndex(const_cast<llvm::BasicBlock *>(t.source));
        const llvm::Value *inc =
            idx >= 0 ? phi->getIncomingValue(static_cast<unsigned>(idx))
                     : nullptr;
        if (phi->getType()->isPointerTy())
          ptrUps.emplace_back(phi, resolveAlignment(out, inc, dl));
        else if (phi->getType()->isIntegerTy() &&
                 phi->getType()->getIntegerBitWidth() <= 64)
          valUps.emplace_back(phi, queryScalar(out, inc));
      }
      for (const auto &u : valUps)
        out.set(u.first, u.second);
      for (const auto &u : ptrUps)
        out.setPtrAlignment(u.first, u.second);
    }
  }
  return out;
}

CongruenceState CongruenceDomain::postCall(const Transition &t,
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
  for (const auto &kv : callerState.ptrAligns()) {
    if (!isFunctionLocalValue(caller, kv.first))
      projected.setPtrAlignment(kv.first, kv.second);
  }
  projected.regionMemory() = callerState.regionMemory();
  if (O) {
    projected.regionMemory().eraseIf([&](const RegionKey &k) {
      return (caller && O->isStrictlyLocalTo(k.regionId, *caller)) ||
             O->isLocalAllocaOf(k.regionId, *t.callee);
    });
  }
  unsigned ai = 0;
  for (const llvm::Argument &formal : t.callee->args()) {
    if (ai >= t.call->arg_size())
      break;
    const llvm::Value *actual = t.call->getArgOperand(ai);
    if (formal.getType()->isPointerTy())
      projected.setPtrAlignment(&formal, resolveAlignment(callerState, actual, dl));
    else if (formal.getType()->isIntegerTy() &&
             formal.getType()->getIntegerBitWidth() <= 64)
      projected.set(&formal, queryScalar(callerState, actual));
    ++ai;
  }
  return projected;
}

CongruenceState CongruenceDomain::postReturn(const Transition &t,
                                             const State &callerState,
                                             const State &calleeSummary) const {
  if (callerState.isBottom() || calleeSummary.isBottom())
    return bottom();
  State out = callerState;
  const llvm::Function *caller = t.source ? t.source->getParent() : nullptr;
  const llvm::Function *callee = t.callee;
  const HeapRegionOracle *O =
      callee ? resolveOracle(callee->getParent()) : oracle_;
  out.regionMemory() = calleeSummary.regionMemory();
  if (O && caller) {
    for (const auto &kv : callerState.regionMemory().entries()) {
      if (O->isStrictlyLocalTo(kv.first.regionId, *caller))
        out.regionMemory().strongUpdate(kv.first, kv.second);
    }
  }
  if (t.call && callee && !t.call->getType()->isVoidTy() &&
      t.call->getType()->isIntegerTy() &&
      t.call->getType()->getIntegerBitWidth() <= 64) {
    Congruence acc = Congruence::bottom();
    for (const llvm::BasicBlock &bb : *callee) {
      if (const auto *ret =
              llvm::dyn_cast_or_null<llvm::ReturnInst>(bb.getTerminator());
          ret && ret->getNumOperands() > 0) {
        acc = acc.isBottom() ? queryScalar(calleeSummary, ret->getReturnValue())
                             : acc.join(queryScalar(calleeSummary, ret->getReturnValue()));
      }
    }
    out.set(t.call, acc.isBottom() ? Congruence::top() : acc);
  }
  return out;
}

Congruence CongruenceDomain::queryCongruence(const State &state,
                                             const llvm::Value *v) {
  return queryScalar(state, v);
}

Congruence
CongruenceDomain::queryPointerAlignment(const State &state,
                                        const llvm::Value *v,
                                        const HeapRegionOracle *oracle) {
  const llvm::DataLayout *dl = oracle ? &oracle->getDataLayout() : nullptr;
  return resolveAlignment(state, v, dl);
}

CongruenceState CongruenceDomain::assumeCondition(const State &in,
                                                  const llvm::Value *condition,
                                                  bool truthy) const {
  return refineForCondition(in, condition, truthy);
}

void CongruenceState::print(llvm::raw_ostream &out) const {
  if (isBottom_) {
    out << "  bottom\n";
    return;
  }
  if (values_.empty() && ptrAligns_.empty()) {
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
    if (kv.second.isConstant())
      out << kv.second.constantValue();
    else
      out << kv.second.mod() << "Z + " << kv.second.rem();
    out << "\n";
  }
  for (const auto &kv : ptrAligns_) {
    out << "  align(";
    if (kv.first && kv.first->hasName())
      out << "%" << kv.first->getName();
    else
      out << kv.first;
    out << ") : " << kv.second.mod() << "Z + " << kv.second.rem() << "\n";
  }
}
