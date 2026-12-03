//===-- Verification/Plasma/Domain/IntervalDomain.cpp -----------------------===//
//
// Instruction-level block transfer for Plasma Interval domain.
// Applies sound over-approximating transfer for each LLVM instruction in a
// basic block so that post(Edge) models real program semantics.
// When alias analysis is set, Load/Store use region-based memory (IKOS/CLAM
// style) reusing lib/Alias.
//
//===----------------------------------------------------------------------===//

#include "Verification/Plasma/Domain/Numeric/IntervalDomain.h"

#include "Verification/Plasma/Domain/Core/BackwardTransfer.h"

#include "llvm/IR/Constants.h"
#include "llvm/IR/GlobalValue.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/ModuleSlotTracker.h"
#include "llvm/IR/Operator.h"
#include "llvm/Support/Casting.h"
#include "llvm/Support/raw_ostream.h"

#include "Verification/Plasma/Domain/Primitives/LinearConstraints.h"
#include "Verification/Plasma/Domain/Primitives/MachineInteger.h"
#include "Verification/Plasma/Domain/Primitives/MemoryEffects.h"
#include "Verification/Plasma/Memory/HeapRegionOracle.h"
#include "Verification/Plasma/Memory/RegionMemory.h"

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>

using namespace lotus::plasma;

namespace {

Interval getInterval(const IntervalState &state, const llvm::Value *V);
PointerAbstractValue resolvePointerValue(const IntervalState &state,
                                         const llvm::Value *V,
                                         const HeapRegionOracle *oracle,
                                         const llvm::DataLayout *dl,
                                         const llvm::Function *F = nullptr);
bool isFunctionLocalValue(const llvm::Function *F, const llvm::Value *V);
IntervalState refineForTakenEdge(const Transition &t, IntervalState out,
                                 const HeapRegionOracle *oracle,
                                 const llvm::DataLayout *dl);
IntervalState projectCallState(const Transition &t,
                               const IntervalState &callerState,
                               const HeapRegionOracle *oracle,
                               const llvm::DataLayout *dl);
IntervalState mergeReturnState(const Transition &t,
                               const IntervalState &callerState,
                               const IntervalState &calleeSummary,
                               const HeapRegionOracle *oracle,
                               const llvm::DataLayout *dl);

llvm::BasicBlock::const_iterator
segmentBegin(const llvm::BasicBlock *bb,
             const llvm::Instruction *segmentStart) {
  if (segmentStart) {
    return segmentStart->getIterator();
  }
  auto it = bb->begin();
  while (it != bb->end() && llvm::isa<llvm::PHINode>(&*it)) {
    ++it;
  }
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

PointerAbstractValue resolvePointerValue(const IntervalState &state,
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
    if (CE->getOpcode() == llvm::Instruction::BitCast) {
      return resolvePointerValue(state, CE->getOperand(0), oracle, dl, F);
    }
    if (CE->getOpcode() == llvm::Instruction::AddrSpaceCast) {
      const auto *srcPT =
          llvm::dyn_cast<llvm::PointerType>(CE->getOperand(0)->getType());
      const auto *dstPT = llvm::dyn_cast<llvm::PointerType>(CE->getType());
      if (srcPT && dstPT && srcPT->getAddressSpace() == 0 &&
          dstPT->getAddressSpace() == 0) {
        return resolvePointerValue(state, CE->getOperand(0), oracle, dl, F);
      }
    }
    if (CE->getOpcode() == llvm::Instruction::GetElementPtr && dl) {
      const auto *GEP = llvm::cast<llvm::GEPOperator>(CE);
      PointerAbstractValue base =
          resolvePointerValue(state, GEP->getPointerOperand(), oracle, dl, F);
      if (base.isBottom())
        return base;
      const Interval delta =
          computeGepByteDelta(*GEP, *dl, [&](const llvm::Value *idx) {
            return getInterval(state, idx);
          });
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

  return PointerAbstractValue::top();
}

void foldRecencyForRegion(IntervalState &state, uint32_t summaryId,
                          uint32_t recentId) {
  if (summaryId == 0 || recentId == 0 || summaryId == recentId)
    return;
  const bool recentWasZeroInit = state.zeroInitRegions().count(recentId) != 0;
  state.regionMemory().foldRecentToSummary(recentId, summaryId);
  state.pointerRegionMemory().foldRecentToSummary(recentId, summaryId);
  if (!recentWasZeroInit)
    state.zeroInitRegions().erase(summaryId);
  state.zeroInitRegions().erase(recentId);
  state.foldedRecentRegions().insert(recentId);
  for (auto &kv : state.pointers())
    kv.second.replaceRegionId(recentId, summaryId);
  state.pointerRegionMemory().transformValues([&](PointerAbstractValue &pv) {
    pv.replaceRegionId(recentId, summaryId);
  });
}

IntervalState applyIncomingPhis(const Transition &t, IntervalState out,
                                const HeapRegionOracle *oracle,
                                const llvm::DataLayout *dl) {
  if (out.isBottom() || !t.source)
    return out;
  const llvm::Function *F = t.source->getParent();
  if (!t.target) {
    if (t.stopBefore == nullptr && t.targetOrdinal == 0 && F && !F->empty()) {
      if (const auto *ret = llvm::dyn_cast_or_null<llvm::ReturnInst>(
              t.source->getTerminator())) {
        if (ret->getNumOperands() > 0) {
          const llvm::Value *retVal = ret->getReturnValue();
          if (retVal->getType()->isPointerTy()) {
            out.setPointer(&F->getEntryBlock(),
                           resolvePointerValue(out, retVal, oracle, dl, F));
            const Interval rv = getInterval(out, retVal);
            if (rv.isPoint() && rv.lo && *rv.lo == 0)
              out.set(&F->getEntryBlock(), rv);
          } else {
            out.set(&F->getEntryBlock(), getInterval(out, retVal));
          }
        }
      }
    }
    return out;
  }
  if (!t.landsAtBlockEntry())
    return out;
  std::vector<std::pair<const llvm::PHINode *, Interval>> updates;
  std::vector<std::pair<const llvm::PHINode *, PointerAbstractValue>>
      ptrUpdates;
  for (const llvm::Instruction &I : *t.target) {
    const auto *phi = llvm::dyn_cast<llvm::PHINode>(&I);
    if (!phi)
      break;
    const llvm::Value *inc = incomingValueForPredecessor(*phi, t.source);
    if (phi->getType()->isPointerTy()) {
      ptrUpdates.emplace_back(phi, resolvePointerValue(out, inc, oracle, dl,
                                                       t.target->getParent()));
      const Interval iv = getInterval(out, inc);
      updates.emplace_back(phi, iv);
    } else {
      updates.emplace_back(phi, getInterval(out, inc));
    }
  }
  for (const auto &upd : updates) {
    out.set(upd.first, upd.second);
  }
  for (const auto &upd : ptrUpdates) {
    out.setPointer(upd.first, upd.second);
  }
  return out;
}

std::optional<int64_t> constantIntValue(const llvm::ConstantInt *C) {
  if (!C || C->getBitWidth() > 64)
    return std::nullopt;
  // Canonicalize 1-bit booleans to {0, 1} so ret i1 true, ICmp, and br i1
  // agree on true == 1 and false == 0. Wider integers use signed two's
  // complement via getSExtValue().
  if (C->getBitWidth() == 1)
    return C->isZero() ? int64_t{0} : int64_t{1};
  return C->getSExtValue();
}

/// Return the interval for \p V from \p state, or Interval::top() if unknown.
Interval getInterval(const IntervalState &state, const llvm::Value *V) {
  if (!V)
    return Interval::top();
  if (state.isBottom())
    return Interval::bottom();
  auto opt = state.get(V);
  if (opt.has_value())
    return *opt;
  if (const auto *C = llvm::dyn_cast<llvm::ConstantInt>(V)) {
    if (const auto val = constantIntValue(C))
      return Interval::point(*val);
    return Interval::top();
  }
  if (const auto *CPN = llvm::dyn_cast<llvm::ConstantPointerNull>(V)) {
    if (CPN->getType()->getPointerAddressSpace() == 0)
      return Interval::point(0);
  }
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

std::optional<int64_t> decrementBound(const std::optional<int64_t> &bound,
                                      bool &overflowed) {
  if (!bound.has_value())
    return std::nullopt;
  if (*bound == std::numeric_limits<int64_t>::min()) {
    overflowed = true;
    return std::nullopt;
  }
  return *bound - 1;
}

std::optional<int64_t> incrementBound(const std::optional<int64_t> &bound,
                                      bool &overflowed) {
  if (!bound.has_value())
    return std::nullopt;
  if (*bound == std::numeric_limits<int64_t>::max()) {
    overflowed = true;
    return std::nullopt;
  }
  return *bound + 1;
}

Interval intersectWithUpper(const Interval &input,
                            const std::optional<int64_t> &upper) {
  if (input.isBottom())
    return input;
  Interval bound{std::nullopt, upper, false};
  return input.intersect(bound);
}

Interval intersectWithLower(const Interval &input,
                            const std::optional<int64_t> &lower) {
  if (input.isBottom())
    return input;
  Interval bound{lower, std::nullopt, false};
  return input.intersect(bound);
}

bool isDefinitelyNonNegative(const Interval &interval) {
  return !interval.isBottom() && interval.lo.has_value() && *interval.lo >= 0;
}

bool isDefinitelyNegative(const Interval &interval) {
  return !interval.isBottom() && interval.hi.has_value() && *interval.hi < 0;
}

bool evaluateUnsignedPredicate(llvm::CmpInst::Predicate predicate, uint64_t lhs,
                               uint64_t rhs) {
  switch (predicate) {
  case llvm::CmpInst::ICMP_EQ:
    return lhs == rhs;
  case llvm::CmpInst::ICMP_NE:
    return lhs != rhs;
  case llvm::CmpInst::ICMP_ULT:
    return lhs < rhs;
  case llvm::CmpInst::ICMP_ULE:
    return lhs <= rhs;
  case llvm::CmpInst::ICMP_UGT:
    return lhs > rhs;
  case llvm::CmpInst::ICMP_UGE:
    return lhs >= rhs;
  default:
    return false;
  }
}

bool evaluateSignedPredicate(llvm::CmpInst::Predicate predicate, int64_t lhs,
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
  default:
    return false;
  }
}

IntervalState bottomState() {
  IntervalState s(true);
  return s;
}

IntervalState setOperandInterval(IntervalState state,
                                 const llvm::Value *operand,
                                 const Interval &interval) {
  if (!operand || llvm::isa<llvm::Constant>(operand))
    return state;
  if (interval.isBottom())
    return bottomState();
  state.set(operand, interval);
  return state;
}

IntervalState setOperandPointer(IntervalState state, const llvm::Value *operand,
                                const PointerAbstractValue &ptr) {
  if (!operand || llvm::isa<llvm::Constant>(operand))
    return state;
  if (ptr.isBottom())
    return bottomState();
  state.setPointer(operand, ptr);
  return state;
}

IntervalState refineForPredicate(IntervalState out, const llvm::ICmpInst &cmp,
                                 bool truthy, const HeapRegionOracle *oracle,
                                 const llvm::DataLayout *dl) {
  if (out.isBottom())
    return out;
  const llvm::Value *lhsValue = cmp.getOperand(0);
  const llvm::Value *rhsValue = cmp.getOperand(1);
  const llvm::Function *F = cmp.getFunction();
  llvm::CmpInst::Predicate predicate = cmp.getPredicate();
  if (!truthy)
    predicate = cmp.getInversePredicate();

  if (lhsValue->getType()->isPointerTy() &&
      rhsValue->getType()->isPointerTy()) {
    PointerAbstractValue pL = resolvePointerValue(out, lhsValue, oracle, dl, F);
    PointerAbstractValue pR = resolvePointerValue(out, rhsValue, oracle, dl, F);
    if (pL.isBottom() || pR.isBottom())
      return bottomState();

    const bool lIsNull = pL.isDefinitelyNull();
    const bool rIsNull = pR.isDefinitelyNull();
    if (predicate == llvm::CmpInst::ICMP_EQ) {
      if (lIsNull && rIsNull)
        return out;
      if (lIsNull) {
        if (pR.isDefinitelyNonNull())
          return bottomState();
        out = setOperandPointer(std::move(out), rhsValue,
                                PointerAbstractValue::nullPtr());
        return setOperandInterval(std::move(out), rhsValue, Interval::point(0));
      }
      if (rIsNull) {
        if (pL.isDefinitelyNonNull())
          return bottomState();
        out = setOperandPointer(std::move(out), lhsValue,
                                PointerAbstractValue::nullPtr());
        return setOperandInterval(std::move(out), lhsValue, Interval::point(0));
      }
      auto baseL = pL.singleKnownRegionId();
      auto baseR = pR.singleKnownRegionId();
      if (baseL && baseR && *baseL == *baseR) {
        const Interval off = pL.offset.intersect(pR.offset);
        const Interval sz = pL.allocBytes.intersect(pR.allocBytes);
        const bool bothMayBeNull = pL.mayBeNull && pR.mayBeNull;
        if (off.isBottom() || sz.isBottom()) {
          if (bothMayBeNull) {
            out = setOperandPointer(std::move(out), lhsValue,
                                    PointerAbstractValue::nullPtr());
            out = setOperandInterval(std::move(out), lhsValue,
                                     Interval::point(0));
            out = setOperandPointer(std::move(out), rhsValue,
                                    PointerAbstractValue::nullPtr());
            return setOperandInterval(std::move(out), rhsValue,
                                      Interval::point(0));
          }
          return bottomState();
        }
        pL.mayBeNull = bothMayBeNull;
        pR.mayBeNull = bothMayBeNull;
        pL.offset = off;
        pL.allocBytes = sz;
        pR.offset = off;
        pR.allocBytes = sz;
        out = setOperandPointer(std::move(out), lhsValue, pL);
        if (!out.isBottom())
          out = setOperandPointer(std::move(out), rhsValue, pR);
      }
      return out;
    }

    auto isSingleLiveBase = [&](uint32_t rid) {
      return !oracle || !oracle->getRegionMeta(rid) ||
             oracle->isSingleLiveObjectRegion(rid);
    };
    if (predicate == llvm::CmpInst::ICMP_NE) {
      if (lIsNull && rIsNull)
        return bottomState();
      if (lIsNull && !llvm::isa<llvm::Constant>(rhsValue)) {
        pR.mayBeNull = false;
        out = setOperandPointer(std::move(out), rhsValue, pR);
      } else if (rIsNull && !llvm::isa<llvm::Constant>(lhsValue)) {
        pL.mayBeNull = false;
        out = setOperandPointer(std::move(out), lhsValue, pL);
      } else {
        auto baseL = pL.singleKnownRegionId();
        auto baseR = pR.singleKnownRegionId();
        if (baseL && baseR && *baseL == *baseR && isSingleLiveBase(*baseL) &&
            !pL.mayBeNull && !pR.mayBeNull && pL.offset.isPoint() &&
            pR.offset.isPoint() && *pL.offset.lo == *pR.offset.lo) {
          return bottomState();
        }
      }
      return out;
    }

    if (llvm::CmpInst::isUnsigned(predicate)) {
      auto baseL = pL.singleKnownRegionId();
      auto baseR = pR.singleKnownRegionId();
      if (baseL && baseR && *baseL == *baseR && isSingleLiveBase(*baseL) &&
          !pL.mayBeNull && !pR.mayBeNull && isDefinitelyNonNegative(pL.offset) &&
          isDefinitelyNonNegative(pR.offset)) {
        Interval offL = pL.offset;
        Interval offR = pR.offset;
        bool overflowed = false;
        switch (predicate) {
        case llvm::CmpInst::ICMP_ULT:
          offL = intersectWithUpper(offL,
                                    decrementBound(pR.offset.hi, overflowed));
          offR = intersectWithLower(offR,
                                    incrementBound(pL.offset.lo, overflowed));
          break;
        case llvm::CmpInst::ICMP_ULE:
          offL = intersectWithUpper(offL, pR.offset.hi);
          offR = intersectWithLower(offR, pL.offset.lo);
          break;
        case llvm::CmpInst::ICMP_UGT:
          offL = intersectWithLower(offL,
                                    incrementBound(pR.offset.lo, overflowed));
          offR = intersectWithUpper(offR,
                                    decrementBound(pL.offset.hi, overflowed));
          break;
        case llvm::CmpInst::ICMP_UGE:
          offL = intersectWithLower(offL, pR.offset.lo);
          offR = intersectWithUpper(offR, pL.offset.hi);
          break;
        default:
          break;
        }
        if (overflowed || offL.isBottom() || offR.isBottom())
          return bottomState();
        pL.offset = offL;
        pR.offset = offR;
        out = setOperandPointer(std::move(out), lhsValue, pL);
        if (!out.isBottom())
          out = setOperandPointer(std::move(out), rhsValue, pR);
      }
    }
    return out;
  }

  const Interval lhs = getInterval(out, lhsValue);
  const Interval rhs = getInterval(out, rhsValue);
  if (lhs.isBottom() || rhs.isBottom())
    return bottomState();

  const unsigned opBw = lhsValue->getType()->isIntegerTy()
                            ? lhsValue->getType()->getIntegerBitWidth()
                            : 0;

  if (opBw == 1 && llvm::CmpInst::isSigned(predicate)) {
    if (lhs.isPoint() && rhs.isPoint()) {
      const int64_t lSigned = (*lhs.lo & 1) ? int64_t{-1} : int64_t{0};
      const int64_t rSigned = (*rhs.lo & 1) ? int64_t{-1} : int64_t{0};
      return evaluateSignedPredicate(predicate, lSigned, rSigned)
                 ? out
                 : bottomState();
    }
    return out;
  }

  if (llvm::CmpInst::isUnsigned(predicate)) {
    if (opBw >= 1 && opBw <= 64) {
      if (lhs.isPoint() && rhs.isPoint()) {
        const uint64_t mask =
            opBw == 64 ? ~uint64_t{0} : ((uint64_t{1} << opBw) - 1);
        const uint64_t uL = static_cast<uint64_t>(*lhs.lo) & mask;
        const uint64_t uR = static_cast<uint64_t>(*rhs.lo) & mask;
        return evaluateUnsignedPredicate(predicate, uL, uR) ? out
                                                            : bottomState();
      }

      const bool swapped = (predicate == llvm::CmpInst::ICMP_UGT ||
                            predicate == llvm::CmpInst::ICMP_UGE);
      const bool strict = (predicate == llvm::CmpInst::ICMP_ULT ||
                           predicate == llvm::CmpInst::ICMP_UGT);
      const Interval &a = swapped ? rhs : lhs;
      const Interval &b = swapped ? lhs : rhs;

      const Interval aPos = opBw == 1 ? a.intersect(Interval{0, 1, false})
                                      : intersectWithLower(a, int64_t{0});
      const Interval aNeg =
          opBw == 1 ? Interval::bottom() : intersectWithUpper(a, int64_t{-1});
      const Interval bPos = opBw == 1 ? b.intersect(Interval{0, 1, false})
                                      : intersectWithLower(b, int64_t{0});
      const Interval bNeg =
          opBw == 1 ? Interval::bottom() : intersectWithUpper(b, int64_t{-1});

      auto refineSignedPair =
          [](const Interval &x, const Interval &y,
             bool isStrict) -> std::pair<Interval, Interval> {
        if (x.isBottom() || y.isBottom())
          return {Interval::bottom(), Interval::bottom()};
        if (!isStrict) {
          Interval rX = intersectWithUpper(x, y.hi);
          Interval rY = intersectWithLower(y, x.lo);
          if (rX.isBottom() || rY.isBottom())
            return {Interval::bottom(), Interval::bottom()};
          return {rX, rY};
        }
        bool xOverflow = false;
        bool yOverflow = false;
        const auto upper = decrementBound(y.hi, yOverflow);
        const auto lower = incrementBound(x.lo, xOverflow);
        if (xOverflow || yOverflow)
          return {Interval::bottom(), Interval::bottom()};
        Interval rX = intersectWithUpper(x, upper);
        Interval rY = intersectWithLower(y, lower);
        if (rX.isBottom() || rY.isBottom())
          return {Interval::bottom(), Interval::bottom()};
        return {rX, rY};
      };

      Interval outA = Interval::bottom();
      Interval outB = Interval::bottom();
      auto accumulate = [&](const Interval &rA, const Interval &rB) {
        if (rA.isBottom() || rB.isBottom())
          return;
        outA = outA.join(rA);
        outB = outB.join(rB);
      };

      // Partition signed values into non-negative and strictly-negative pieces.
      // Unsigned ordering coincides with signed ordering within each piece,
      // every non-negative value is strictly <u every strictly-negative value,
      // and no strictly-negative value is <=u any non-negative value.
      if (!aPos.isBottom() && !bPos.isBottom()) {
        auto [rA, rB] = refineSignedPair(aPos, bPos, strict);
        accumulate(rA, rB);
      }
      if (!aNeg.isBottom() && !bNeg.isBottom()) {
        auto [rA, rB] = refineSignedPair(aNeg, bNeg, strict);
        accumulate(rA, rB);
      }
      if (!aPos.isBottom() && !bNeg.isBottom()) {
        accumulate(aPos, bNeg);
      }

      if (outA.isBottom() || outB.isBottom())
        return bottomState();

      if (opBw == 1) {
        if (a.isTop() && outA == Interval{0, 1, false})
          outA = Interval::top();
        if (b.isTop() && outB == Interval{0, 1, false})
          outB = Interval::top();
      }

      const Interval &refinedL = swapped ? outB : outA;
      const Interval &refinedR = swapped ? outA : outB;
      out = setOperandInterval(std::move(out), lhsValue, refinedL);
      if (out.isBottom())
        return out;
      return setOperandInterval(std::move(out), rhsValue, refinedR);
    }

    if (!isDefinitelyNonNegative(lhs) || !isDefinitelyNonNegative(rhs))
      return out;
    switch (predicate) {
    case llvm::CmpInst::ICMP_ULT:
      predicate = llvm::CmpInst::ICMP_SLT;
      break;
    case llvm::CmpInst::ICMP_ULE:
      predicate = llvm::CmpInst::ICMP_SLE;
      break;
    case llvm::CmpInst::ICMP_UGT:
      predicate = llvm::CmpInst::ICMP_SGT;
      break;
    case llvm::CmpInst::ICMP_UGE:
      predicate = llvm::CmpInst::ICMP_SGE;
      break;
    default:
      break;
    }
  }

  if (lhs.isPoint() && rhs.isPoint()) {
    return evaluateSignedPredicate(predicate, *lhs.lo, *rhs.lo) ? out
                                                                : bottomState();
  }

  Interval refinedL = lhs;
  Interval refinedR = rhs;
  const bool fitsSigned64 = (opBw >= 1 && opBw <= 64);

  switch (predicate) {
  case llvm::CmpInst::ICMP_EQ: {
    const Interval common = lhs.intersect(rhs);
    if (common.isBottom())
      return bottomState();
    refinedL = common;
    refinedR = common;
    break;
  }
  case llvm::CmpInst::ICMP_NE:
    if (lhs.isPoint() && rhs.isPoint() && *lhs.lo == *rhs.lo)
      return bottomState();
    return out;
  case llvm::CmpInst::ICMP_SLT: {
    bool lhsOverflow = false;
    bool rhsOverflow = false;
    const auto upper = decrementBound(rhs.hi, rhsOverflow);
    const auto lower = incrementBound(lhs.lo, lhsOverflow);
    if (rhsOverflow && (fitsSigned64 || lhs.lo.has_value()))
      return bottomState();
    if (lhsOverflow && (fitsSigned64 || rhs.hi.has_value()))
      return bottomState();
    refinedL = intersectWithUpper(lhs, upper);
    refinedR = intersectWithLower(rhs, lower);
    break;
  }
  case llvm::CmpInst::ICMP_SLE:
    refinedL = intersectWithUpper(lhs, rhs.hi);
    refinedR = intersectWithLower(rhs, lhs.lo);
    break;
  case llvm::CmpInst::ICMP_SGT: {
    bool lhsOverflow = false;
    bool rhsOverflow = false;
    const auto lower = incrementBound(rhs.lo, lhsOverflow);
    const auto upper = decrementBound(lhs.hi, rhsOverflow);
    if (lhsOverflow && (fitsSigned64 || lhs.hi.has_value()))
      return bottomState();
    if (rhsOverflow && (fitsSigned64 || rhs.lo.has_value()))
      return bottomState();
    refinedL = intersectWithLower(lhs, lower);
    refinedR = intersectWithUpper(rhs, upper);
    break;
  }
  case llvm::CmpInst::ICMP_SGE:
    refinedL = intersectWithLower(lhs, rhs.lo);
    refinedR = intersectWithUpper(rhs, lhs.hi);
    break;
  default:
    return out;
  }

  if (refinedL.isBottom() || refinedR.isBottom())
    return bottomState();
  out = setOperandInterval(std::move(out), lhsValue, refinedL);
  if (out.isBottom())
    return out;
  out = setOperandInterval(std::move(out), rhsValue, refinedR);
  return out;
}

struct ConjunctComparison {
  const llvm::ICmpInst *cmp = nullptr;
  bool truthy = true;
};

void collectConditionConjuncts(
    const llvm::Value *condition, bool truthy, unsigned depth,
    std::vector<ConjunctComparison> &comparisons,
    std::vector<std::pair<const llvm::Value *, int64_t>> &valueBounds,
    std::vector<const llvm::Value *> &nonZeroValues, bool &contradiction) {
  if (!condition || contradiction)
    return;
  if (const auto *constant = llvm::dyn_cast<llvm::ConstantInt>(condition)) {
    const bool isTrue = !constant->isZero();
    if (isTrue != truthy)
      contradiction = true;
    return;
  }
  if (const auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(condition)) {
    comparisons.push_back({cmp, truthy});
    valueBounds.emplace_back(cmp, truthy ? int64_t{1} : int64_t{0});
    return;
  }
  if (const auto *bo = llvm::dyn_cast<llvm::BinaryOperator>(condition)) {
    if (bo->getType()->isIntegerTy(1) && depth < 8) {
      if (bo->getOpcode() == llvm::Instruction::And && truthy) {
        valueBounds.emplace_back(bo, int64_t{1});
        collectConditionConjuncts(bo->getOperand(0), true, depth + 1,
                                  comparisons, valueBounds, nonZeroValues,
                                  contradiction);
        collectConditionConjuncts(bo->getOperand(1), true, depth + 1,
                                  comparisons, valueBounds, nonZeroValues,
                                  contradiction);
        return;
      }
      if (bo->getOpcode() == llvm::Instruction::Or && !truthy) {
        valueBounds.emplace_back(bo, int64_t{0});
        collectConditionConjuncts(bo->getOperand(0), false, depth + 1,
                                  comparisons, valueBounds, nonZeroValues,
                                  contradiction);
        collectConditionConjuncts(bo->getOperand(1), false, depth + 1,
                                  comparisons, valueBounds, nonZeroValues,
                                  contradiction);
        return;
      }
      if (bo->getOpcode() == llvm::Instruction::Xor) {
        if (const auto *c0 =
                llvm::dyn_cast<llvm::ConstantInt>(bo->getOperand(0))) {
          if (c0->getBitWidth() == 1) {
            valueBounds.emplace_back(bo, truthy ? int64_t{1} : int64_t{0});
            collectConditionConjuncts(bo->getOperand(1),
                                      c0->isOne() ? !truthy : truthy, depth + 1,
                                      comparisons, valueBounds, nonZeroValues,
                                      contradiction);
            return;
          }
        } else if (const auto *c1 =
                       llvm::dyn_cast<llvm::ConstantInt>(bo->getOperand(1))) {
          if (c1->getBitWidth() == 1) {
            valueBounds.emplace_back(bo, truthy ? int64_t{1} : int64_t{0});
            collectConditionConjuncts(bo->getOperand(0),
                                      c1->isOne() ? !truthy : truthy, depth + 1,
                                      comparisons, valueBounds, nonZeroValues,
                                      contradiction);
            return;
          }
        }
      }
    }
  } else if (const auto *zext = llvm::dyn_cast<llvm::ZExtInst>(condition)) {
    if (zext->getSrcTy()->isIntegerTy(1) && depth < 8) {
      valueBounds.emplace_back(zext, truthy ? int64_t{1} : int64_t{0});
      collectConditionConjuncts(zext->getOperand(0), truthy, depth + 1,
                                comparisons, valueBounds, nonZeroValues,
                                contradiction);
      return;
    }
  } else if (const auto *sext = llvm::dyn_cast<llvm::SExtInst>(condition)) {
    if (sext->getSrcTy()->isIntegerTy(1) && depth < 8) {
      valueBounds.emplace_back(sext, truthy ? int64_t{-1} : int64_t{0});
      collectConditionConjuncts(sext->getOperand(0), truthy, depth + 1,
                                comparisons, valueBounds, nonZeroValues,
                                contradiction);
      return;
    }
  }

  if (!truthy || condition->getType()->isIntegerTy(1)) {
    valueBounds.emplace_back(condition, truthy ? int64_t{1} : int64_t{0});
  } else {
    nonZeroValues.push_back(condition);
  }
}

IntervalState refineForCondition(IntervalState out,
                                 const llvm::Value *condition, bool truthy,
                                 const HeapRegionOracle *oracle = nullptr,
                                 const llvm::DataLayout *dl = nullptr,
                                 unsigned depth = 0) {
  if (out.isBottom() || !condition)
    return out;

  std::vector<ConjunctComparison> comparisons;
  std::vector<std::pair<const llvm::Value *, int64_t>> valueBounds;
  std::vector<const llvm::Value *> nonZeroValues;
  bool contradiction = false;
  collectConditionConjuncts(condition, truthy, depth, comparisons, valueBounds,
                            nonZeroValues, contradiction);
  if (contradiction)
    return bottomState();

  for (const auto &vb : valueBounds) {
    const Interval refined =
        getInterval(out, vb.first).intersect(Interval::point(vb.second));
    if (refined.isBottom())
      return bottomState();
    out = setOperandInterval(std::move(out), vb.first, refined);
    if (out.isBottom())
      return out;
  }

  for (const llvm::Value *nz : nonZeroValues) {
    const Interval cur = getInterval(out, nz);
    if (cur.isPoint() && cur.lo && *cur.lo == 0)
      return bottomState();
  }

  if (!comparisons.empty()) {
    constexpr unsigned kMaxFixpointIters = 4;
    for (unsigned iter = 0; iter < kMaxFixpointIters; ++iter) {
      bool predChanged = false;
      for (const auto &entry : comparisons) {
        const llvm::Value *lhsVal = entry.cmp->getOperand(0);
        const llvm::Value *rhsVal = entry.cmp->getOperand(1);
        const bool isPtr = lhsVal->getType()->isPointerTy() &&
                           rhsVal->getType()->isPointerTy();
        const Interval prevL = getInterval(out, lhsVal);
        const Interval prevR = getInterval(out, rhsVal);
        std::optional<PointerAbstractValue> prevPtrL;
        std::optional<PointerAbstractValue> prevPtrR;
        if (isPtr) {
          prevPtrL = out.getPointer(lhsVal);
          prevPtrR = out.getPointer(rhsVal);
        }
        out = refineForPredicate(std::move(out), *entry.cmp, entry.truthy,
                                 oracle, dl);
        if (out.isBottom())
          return out;
        if (!(prevL == getInterval(out, lhsVal)) ||
            !(prevR == getInterval(out, rhsVal))) {
          predChanged = true;
        } else if (isPtr && (prevPtrL != out.getPointer(lhsVal) ||
                             prevPtrR != out.getPointer(rhsVal))) {
          predChanged = true;
        }
      }

      std::vector<LinearConstraint> constraints;
      constraints.reserve(comparisons.size());
      auto query = [&](const llvm::Value *v) { return getInterval(out, v); };
      for (const auto &entry : comparisons) {
        if (auto c = comparisonConstraint(*entry.cmp, entry.truthy, query))
          constraints.push_back(std::move(*c));
      }

      bool solverChanged = false;
      if (!constraints.empty()) {
        if (!solveLinearConstraints(
                constraints, query,
                [&](const llvm::Value *v, const Interval &iv) {
                  const Interval prev = getInterval(out, v);
                  IntervalDomain::refineInterval(out, v, iv);
                  if (out.isBottom())
                    return false;
                  if (!(prev == getInterval(out, v)))
                    solverChanged = true;
                  return true;
                },
                /*cycles=*/8, /*localRefinement=*/true)) {
          return bottomState();
        }
        if (out.isBottom())
          return out;
      }

      if (!predChanged && !solverChanged)
        break;
      if (comparisons.size() == 1 && !solverChanged)
        break;
    }
  }

  return out;
}

IntervalState refineForSwitch(const Transition &t, IntervalState out,
                              const llvm::SwitchInst &switchInst) {
  const Interval condition = getInterval(out, switchInst.getCondition());
  const llvm::BasicBlock *target = t.target;
  if (!target)
    return out;

  const bool targetIsDefault = (switchInst.getDefaultDest() == target);
  if (targetIsDefault) {
    if (condition.isPoint() && condition.lo.has_value()) {
      for (const auto &caseHandle : switchInst.cases()) {
        if (caseHandle.getCaseSuccessor() == target)
          continue;
        const auto val = constantIntValue(caseHandle.getCaseValue());
        if (!val.has_value())
          continue;
        if (*condition.lo == *val)
          return bottomState();
      }
    } else if (condition.lo.has_value() && condition.hi.has_value() &&
               static_cast<uint64_t>(*condition.hi) -
                       static_cast<uint64_t>(*condition.lo) <=
                   256) {
      std::vector<int64_t> nonDefaultVals;
      for (const auto &caseHandle : switchInst.cases()) {
        if (caseHandle.getCaseSuccessor() == target)
          continue;
        if (const auto val = constantIntValue(caseHandle.getCaseValue()))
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
        if (!minMiss)
          return bottomState();
        if (*minMiss != *condition.lo || *maxMiss != *condition.hi) {
          return setOperandInterval(std::move(out), switchInst.getCondition(),
                                    Interval{*minMiss, *maxMiss, false});
        }
      }
    }
    return out;
  }

  Interval hull = Interval::bottom();
  bool targetIsCase = false;
  bool hasPointMatch = false;
  for (const auto &caseHandle : switchInst.cases()) {
    if (caseHandle.getCaseSuccessor() != target)
      continue;
    targetIsCase = true;
    const auto val = constantIntValue(caseHandle.getCaseValue());
    if (!val.has_value())
      return out;
    hull = hull.join(Interval::point(*val));
    if (condition.isPoint() && condition.lo.has_value() &&
        *condition.lo == *val)
      hasPointMatch = true;
  }

  if (!targetIsCase)
    return out;
  if (condition.isPoint() && condition.lo.has_value() && !hasPointMatch)
    return bottomState();
  const Interval refined = condition.intersect(hull);
  if (refined.isBottom())
    return bottomState();
  return setOperandInterval(std::move(out), switchInst.getCondition(), refined);
}

IntervalState refineForTakenEdge(const Transition &t, IntervalState out,
                                 const HeapRegionOracle *oracle,
                                 const llvm::DataLayout *dl) {
  if (out.isBottom() || !t.source || t.stopBefore != nullptr ||
      !t.landsAtBlockEntry())
    return out;
  const llvm::Instruction *terminator = t.source->getTerminator();
  const auto *branch = llvm::dyn_cast<llvm::BranchInst>(terminator);
  if (branch && branch->isConditional()) {
    if (branch->getSuccessor(0) == branch->getSuccessor(1))
      return branch->getSuccessor(0) == t.target ? out : bottomState();
    if (branch->getSuccessor(0) == t.target)
      return refineForCondition(std::move(out), branch->getCondition(), true,
                                oracle, dl);
    if (branch->getSuccessor(1) == t.target)
      return refineForCondition(std::move(out), branch->getCondition(), false,
                                oracle, dl);
    return bottomState();
  }

  const auto *switchInst = llvm::dyn_cast<llvm::SwitchInst>(terminator);
  if (switchInst)
    return refineForSwitch(t, std::move(out), *switchInst);

  return out;
}

IntervalState projectCallState(const Transition &t,
                               const IntervalState &callerState,
                               const HeapRegionOracle *oracle,
                               const llvm::DataLayout *dl) {
  if (callerState.isBottom())
    return callerState;
  if (!t.call || !t.callee)
    return callerState;

  IntervalState projected(false);
  const llvm::Function *caller = t.source ? t.source->getParent() : nullptr;
  {
    const auto &ci = callerState.intervals();
    if (!ci.empty()) {
      IntervalState::Map *pi = nullptr;
      for (const auto &kv : ci) {
        if (!isFunctionLocalValue(caller, kv.first)) {
          if (!pi) {
            pi = &projected.intervalsWrite();
            pi->reserve(ci.size());
          }
          pi->try_emplace(kv.first, kv.second);
        }
      }
    }
    const auto &cp = callerState.pointers();
    if (!cp.empty()) {
      IntervalState::PointerMap *pp = nullptr;
      for (const auto &kv : cp) {
        if (!isFunctionLocalValue(caller, kv.first)) {
          if (!pp) {
            pp = &projected.pointers();
            pp->reserve(cp.size());
          }
          pp->try_emplace(kv.first, kv.second);
        }
      }
    }
  }
  projected.shareMemoryFrom(callerState);
  projected.shareRegionStateFrom(callerState);
  if (oracle) {
    const symabs_ai::FunctionMemoryFootprint *fp =
        t.callee ? &oracle->getTransitiveFunctionFootprint(*t.callee) : nullptr;
    const bool filterByFootprint =
        fp && !fp->readsUnknownMemory && !fp->modifiesUnknownMemory;
    auto shouldDropRegionId = [&](uint32_t rid) {
      if ((caller && oracle->isStrictlyLocalTo(rid, *caller)) ||
          oracle->isLocalAllocaOf(rid, *t.callee))
        return true;
      if (filterByFootprint) {
        const uint32_t canon = oracle->canonicalizeRegionId(rid);
        return fp->readRegions.count(canon) == 0 &&
               fp->modifiedRegions.count(canon) == 0;
      }
      return false;
    };
    auto shouldDrop = [&](const RegionKey &k) {
      return shouldDropRegionId(k.regionId);
    };
    projected.regionMemory().eraseIf(shouldDrop);
    projected.pointerRegionMemory().eraseIf(shouldDrop);
    for (auto zit = projected.zeroInitRegions().begin();
         zit != projected.zeroInitRegions().end();) {
      if (shouldDropRegionId(*zit))
        zit = projected.zeroInitRegions().erase(zit);
      else
        ++zit;
    }
  }

  unsigned actualIndex = 0;
  for (const llvm::Argument &formal : t.callee->args()) {
    if (actualIndex >= t.call->arg_size())
      break;
    const llvm::Value *actual = t.call->getArgOperand(actualIndex);
    if (formal.getType()->isPointerTy()) {
      projected.setPointer(&formal, resolvePointerValue(callerState, actual,
                                                        oracle, dl, caller));
      const Interval iv = getInterval(callerState, actual);
      if (iv.isPoint() && iv.lo && *iv.lo == 0)
        projected.set(&formal, iv);
    } else {
      projected.set(&formal, getInterval(callerState, actual));
    }
    ++actualIndex;
  }
  return projected;
}

Interval returnedInterval(const llvm::Function &callee,
                          const IntervalState &calleeSummary) {
  if (!callee.empty() && !callee.getReturnType()->isPointerTy()) {
    if (const auto retSlot = calleeSummary.get(&callee.getEntryBlock()))
      return *retSlot;
  } else if (!callee.empty() && callee.getReturnType()->isPointerTy()) {
    if (const auto retSlot = calleeSummary.get(&callee.getEntryBlock()))
      return *retSlot;
  }
  Interval result = Interval::bottom();
  bool sawReturn = false;
  for (const llvm::BasicBlock &bb : callee) {
    const auto *ret = llvm::dyn_cast<llvm::ReturnInst>(bb.getTerminator());
    if (!ret || ret->getNumOperands() == 0)
      continue;
    const Interval value = getInterval(calleeSummary, ret->getReturnValue());
    result = sawReturn ? result.join(value) : value;
    sawReturn = true;
  }
  return sawReturn ? result : Interval::top();
}

PointerAbstractValue returnedPointer(const llvm::Function &callee,
                                     const IntervalState &calleeSummary,
                                     const HeapRegionOracle *oracle,
                                     const llvm::DataLayout *dl) {
  if (!callee.empty()) {
    if (const auto retSlot = calleeSummary.getPointer(&callee.getEntryBlock()))
      return *retSlot;
  }
  PointerAbstractValue result = PointerAbstractValue::bottom();
  bool sawReturn = false;
  for (const llvm::BasicBlock &bb : callee) {
    const auto *ret = llvm::dyn_cast<llvm::ReturnInst>(bb.getTerminator());
    if (!ret || ret->getNumOperands() == 0)
      continue;
    const PointerAbstractValue value = resolvePointerValue(
        calleeSummary, ret->getReturnValue(), oracle, dl, &callee);
    result = sawReturn ? result.join(value) : value;
    sawReturn = true;
  }
  return sawReturn ? result : PointerAbstractValue::top();
}

IntervalState mergeReturnState(const Transition &t,
                               const IntervalState &callerState,
                               const IntervalState &calleeSummary,
                               const HeapRegionOracle *oracle,
                               const llvm::DataLayout *dl) {
  if (callerState.isBottom() || calleeSummary.isBottom())
    return bottomState();
  IntervalState out = callerState;
  const llvm::Function *caller = t.source ? t.source->getParent() : nullptr;
  const llvm::Function *callee = t.callee;
  for (const auto &kv : calleeSummary.intervals()) {
    if (!isFunctionLocalValue(callee, kv.first))
      out.set(kv.first, kv.second);
  }
  for (const auto &kv : calleeSummary.pointers()) {
    if (!isFunctionLocalValue(callee, kv.first))
      out.setPointer(kv.first, kv.second);
  }
  // postCall passed callerState.memory() into callee, so calleeSummary.memory()
  // captures all surviving (non-top) memory facts after the call.
  out.clearMemory();
  for (const auto &kv : calleeSummary.memory()) {
    if (!isFunctionLocalValue(callee, kv.first))
      out.setMemory(kv.first, kv.second);
  }
  out.shareRegionStateFrom(calleeSummary);
  const symabs_ai::FunctionMemoryFootprint *fp =
      (oracle && callee) ? &oracle->getTransitiveFunctionFootprint(*callee)
                         : nullptr;
  auto isPreservedFromCaller = [&](uint32_t id) {
    if (!oracle)
      return false;
    if (caller && oracle->isStrictlyLocalTo(id, *caller))
      return true;
    if (callee && oracle->isLocalAllocaOf(id, *callee))
      return false;
    if (fp && !fp->modifiesUnknownMemory) {
      const uint32_t canon = oracle->canonicalizeRegionId(id);
      return fp->modifiedRegions.count(canon) == 0;
    }
    return false;
  };
  if (oracle) {
    auto dropFromCallee = [&](uint32_t id) {
      return (callee && oracle->isLocalAllocaOf(id, *callee)) ||
             isPreservedFromCaller(id);
    };
    auto dropKey = [&](const RegionKey &k) {
      return dropFromCallee(k.regionId);
    };
    out.regionMemory().eraseIf(dropKey);
    out.pointerRegionMemory().eraseIf(dropKey);
    for (auto zit = out.zeroInitRegions().begin();
         zit != out.zeroInitRegions().end();) {
      if (dropFromCallee(*zit))
        zit = out.zeroInitRegions().erase(zit);
      else
        ++zit;
    }
  }
  if (oracle) {
    auto restoreFramed = [&](auto &destination, const auto &source) {
      std::set<uint32_t> regions;
      for (const auto &entry : source.entries())
        regions.insert(entry.first.regionId);
      for (const auto &entry : source.smashedEntries())
        regions.insert(entry.first);
      for (uint32_t region : regions)
        if (isPreservedFromCaller(region))
          destination.copyRegionFrom(source, region);
    };
    restoreFramed(out.regionMemory(), callerState.regionMemory());
    restoreFramed(out.pointerRegionMemory(), callerState.pointerRegionMemory());
    for (uint32_t zid : callerState.zeroInitRegions()) {
      if (isPreservedFromCaller(zid))
        out.zeroInitRegions().insert(zid);
    }
  }
  const auto &calleeFolded = calleeSummary.foldedRecentRegions();
  if (!calleeFolded.empty()) {
    out.foldedRecentRegions().insert(calleeFolded.begin(), calleeFolded.end());
    if (oracle) {
      std::vector<std::pair<uint32_t, uint32_t>> foldPairs;
      foldPairs.reserve(calleeFolded.size());
      for (uint32_t recentId : calleeFolded) {
        if (const RegionMeta *rm = oracle->getRegionMeta(recentId)) {
          if (rm->isRecentInstance && rm->pairedSummaryRegionId != 0)
            foldPairs.emplace_back(recentId, rm->pairedSummaryRegionId);
        }
      }
      if (!foldPairs.empty()) {
        for (auto &kv : out.pointers()) {
          for (const auto &fp : foldPairs)
            kv.second.includeRegionId(fp.first, fp.second);
        }
        out.pointerRegionMemory().transformValues(
            [&](PointerAbstractValue &pv) {
              for (const auto &fp : foldPairs)
                pv.includeRegionId(fp.first, fp.second);
            });
      }
    }
  }
  if (t.call && !t.call->getType()->isVoidTy() && callee) {
    if (t.call->getType()->isPointerTy()) {
      PointerAbstractValue rp =
          returnedPointer(*callee, calleeSummary, oracle, dl);
      out.setPointer(t.call, rp);
      out.set(t.call,
              rp.isDefinitelyNull() ? Interval::point(0) : Interval::top());
    } else {
      out.set(t.call, returnedInterval(*callee, calleeSummary));
    }
  }
  return out;
}

/// Wrap/widen interval to signed range of \p bits (e.g. i32 -> [-2^31,
/// 2^31-1]). Two's-complement arithmetic/casts wrap on overflow; never returns
/// bottom unless \p i itself is bottom.
Interval restrictToSigned(const Interval &i, unsigned bits,
                          bool noSignedWrap = false) {
  if (i.isBottom())
    return i;
  if (bits == 0)
    return Interval::top();
  if (bits >= 64)
    return i;
  int64_t minVal = -static_cast<int64_t>(uint64_t{1} << (bits - 1));
  int64_t maxVal = static_cast<int64_t>((uint64_t{1} << (bits - 1)) - 1);
  if (i.lo.has_value() && i.hi.has_value() && *i.lo >= minVal &&
      *i.hi <= maxVal)
    return i;
  if (i.isPoint()) {
    uint64_t mask = (uint64_t{1} << bits) - 1;
    uint64_t v = static_cast<uint64_t>(*i.lo) & mask;
    uint64_t signBit = uint64_t{1} << (bits - 1);
    if (v & signBit)
      v |= ~mask;
    return Interval::point(static_cast<int64_t>(v));
  }
  if (noSignedWrap) {
    Interval clamped = i.intersect(Interval{minVal, maxVal, false});
    if (!clamped.isBottom())
      return clamped;
  }
  return Interval{minVal, maxVal, false};
}

/// Wrap/widen interval to unsigned range [0, 2^bits - 1] (two's-complement
/// modular semantics; never returns bottom unless \p i itself is bottom).
Interval restrictToUnsigned(const Interval &i, unsigned bits) {
  if (i.isBottom())
    return i;
  if (bits == 0)
    return Interval::top();
  if (bits >= 64) {
    if (i.lo.has_value() && *i.lo >= 0)
      return i;
    return Interval::top();
  }
  int64_t maxVal = static_cast<int64_t>((uint64_t{1} << bits) - 1);
  if (i.lo.has_value() && i.hi.has_value() && *i.lo >= 0 && *i.hi <= maxVal)
    return i;
  if (i.isPoint()) {
    uint64_t mask = (uint64_t{1} << bits) - 1;
    return Interval::point(
        static_cast<int64_t>(static_cast<uint64_t>(*i.lo) & mask));
  }
  return Interval{int64_t{0}, maxVal, false};
}

Interval restrictToValueRange(const Interval &i, unsigned bits,
                              bool noSignedWrap = false) {
  if (bits == 1)
    return restrictToUnsigned(i, 1);
  return restrictToSigned(i, bits, noSignedWrap);
}

unsigned getBitWidth(const llvm::Value *V) {
  if (!V)
    return 64;
  auto *Ty = V->getType();
  if (Ty->isIntegerTy())
    return Ty->getIntegerBitWidth();
  return 64;
}

/// Transfer for a single instruction: compute result interval from operands.
Interval transferInstruction(const llvm::Instruction &I,
                             const IntervalState &state) {
  if (auto scalar = machine_integer::transfer(
          I, [&](const llvm::Value *v) { return getInterval(state, v); }))
    return *scalar;

  if (const auto *C = llvm::dyn_cast<llvm::ConstantInt>(&I)) {
    if (const auto val = constantIntValue(C))
      return Interval::point(*val);
    return Interval::top();
  }

  switch (I.getOpcode()) {
  case llvm::Instruction::PtrToInt:
  case llvm::Instruction::IntToPtr:
  case llvm::Instruction::BitCast:
    return restrictToValueRange(getInterval(state, I.getOperand(0)),
                                getBitWidth(&I));

  case llvm::Instruction::ICmp: {
    auto L = getInterval(state, I.getOperand(0));
    auto R = getInterval(state, I.getOperand(1));
    if (L.isBottom() || R.isBottom())
      return Interval::bottom();
    auto *Cmp = llvm::cast<llvm::CmpInst>(&I);
    const unsigned opBw =
        Cmp->getOperand(0)->getType()->isIntegerTy()
            ? Cmp->getOperand(0)->getType()->getIntegerBitWidth()
            : 0;
    switch (Cmp->getPredicate()) {
    case llvm::CmpInst::ICMP_EQ:
      if (L.isPoint() && R.isPoint() && *L.lo == *R.lo)
        return Interval::point(1);
      if (!L.intersect(R).isBottom())
        return Interval{0, 1, false};
      return Interval::point(0);
    case llvm::CmpInst::ICMP_NE:
      if (L.isPoint() && R.isPoint() && *L.lo == *R.lo)
        return Interval::point(0);
      if (!L.intersect(R).isBottom())
        return Interval{0, 1, false};
      return Interval::point(1);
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
      const auto pred = Cmp->getPredicate();
      if (L.hi && R.lo) {
        if (pred == llvm::CmpInst::ICMP_SLT && *L.hi < *R.lo)
          return Interval::point(1);
        if (pred == llvm::CmpInst::ICMP_SLE && *L.hi <= *R.lo)
          return Interval::point(1);
        if (pred == llvm::CmpInst::ICMP_SGT && *L.hi <= *R.lo)
          return Interval::point(0);
        if (pred == llvm::CmpInst::ICMP_SGE && *L.hi < *R.lo)
          return Interval::point(0);
      }
      if (L.lo && R.hi) {
        if (pred == llvm::CmpInst::ICMP_SGT && *L.lo > *R.hi)
          return Interval::point(1);
        if (pred == llvm::CmpInst::ICMP_SGE && *L.lo >= *R.hi)
          return Interval::point(1);
        if (pred == llvm::CmpInst::ICMP_SLT && *L.lo >= *R.hi)
          return Interval::point(0);
        if (pred == llvm::CmpInst::ICMP_SLE && *L.lo > *R.hi)
          return Interval::point(0);
      }
      return Interval{0, 1, false};
    }
    case llvm::CmpInst::ICMP_ULT:
    case llvm::CmpInst::ICMP_ULE:
    case llvm::CmpInst::ICMP_UGT:
    case llvm::CmpInst::ICMP_UGE: {
      const auto pred = Cmp->getPredicate();
      const bool lNonNeg = isDefinitelyNonNegative(L);
      const bool rNonNeg = isDefinitelyNonNegative(R);
      const bool lNeg = isDefinitelyNegative(L);
      const bool rNeg = isDefinitelyNegative(R);

      if (opBw >= 1 && opBw <= 64) {
        if (L.isPoint() && R.isPoint()) {
          const uint64_t mask =
              opBw == 64 ? ~uint64_t{0} : ((uint64_t{1} << opBw) - 1);
          const uint64_t uL = static_cast<uint64_t>(*L.lo) & mask;
          const uint64_t uR = static_cast<uint64_t>(*R.lo) & mask;
          return Interval::point(evaluateUnsignedPredicate(pred, uL, uR) ? 1
                                                                         : 0);
        }
        if (opBw >= 2) {
          if (lNonNeg && rNeg) {
            const bool res = (pred == llvm::CmpInst::ICMP_ULT ||
                              pred == llvm::CmpInst::ICMP_ULE);
            return Interval::point(res ? 1 : 0);
          }
          if (lNeg && rNonNeg) {
            const bool res = (pred == llvm::CmpInst::ICMP_UGT ||
                              pred == llvm::CmpInst::ICMP_UGE);
            return Interval::point(res ? 1 : 0);
          }
        }
        if (R.isPoint() && *R.lo == 0) {
          if (pred == llvm::CmpInst::ICMP_ULT)
            return Interval::point(0);
          if (pred == llvm::CmpInst::ICMP_UGE)
            return Interval::point(1);
          if (!L.containsZero()) {
            if (pred == llvm::CmpInst::ICMP_UGT)
              return Interval::point(1);
            if (pred == llvm::CmpInst::ICMP_ULE)
              return Interval::point(0);
          }
        }
        if (L.isPoint() && *L.lo == 0) {
          if (pred == llvm::CmpInst::ICMP_UGT)
            return Interval::point(0);
          if (pred == llvm::CmpInst::ICMP_ULE)
            return Interval::point(1);
          if (!R.containsZero()) {
            if (pred == llvm::CmpInst::ICMP_ULT)
              return Interval::point(1);
            if (pred == llvm::CmpInst::ICMP_UGE)
              return Interval::point(0);
          }
        }
        if (opBw >= 2 && R.isPoint() && *R.lo == -1) {
          if (pred == llvm::CmpInst::ICMP_UGT)
            return Interval::point(0);
          if (pred == llvm::CmpInst::ICMP_ULE)
            return Interval::point(1);
        }
        if (opBw >= 2 && L.isPoint() && *L.lo == -1) {
          if (pred == llvm::CmpInst::ICMP_ULT)
            return Interval::point(0);
          if (pred == llvm::CmpInst::ICMP_UGE)
            return Interval::point(1);
        }
      }

      const bool sameSign =
          (lNonNeg && rNonNeg) || (opBw >= 2 && opBw <= 64 && lNeg && rNeg);
      if (sameSign) {
        if (L.hi && R.lo) {
          if (pred == llvm::CmpInst::ICMP_ULT && *L.hi < *R.lo)
            return Interval::point(1);
          if (pred == llvm::CmpInst::ICMP_ULE && *L.hi <= *R.lo)
            return Interval::point(1);
          if (pred == llvm::CmpInst::ICMP_UGT && *L.hi <= *R.lo)
            return Interval::point(0);
          if (pred == llvm::CmpInst::ICMP_UGE && *L.hi < *R.lo)
            return Interval::point(0);
        }
        if (L.lo && R.hi) {
          if (pred == llvm::CmpInst::ICMP_UGT && *L.lo > *R.hi)
            return Interval::point(1);
          if (pred == llvm::CmpInst::ICMP_UGE && *L.lo >= *R.hi)
            return Interval::point(1);
          if (pred == llvm::CmpInst::ICMP_ULT && *L.lo >= *R.hi)
            return Interval::point(0);
          if (pred == llvm::CmpInst::ICMP_ULE && *L.lo > *R.hi)
            return Interval::point(0);
        }
      }
      return Interval{0, 1, false};
    }
    default:
      return Interval::top();
    }
  }
  case llvm::Instruction::Select: {
    auto Cond = getInterval(state, I.getOperand(0));
    auto TrueVal = getInterval(state, I.getOperand(1));
    auto FalseVal = getInterval(state, I.getOperand(2));
    if (TrueVal.isBottom() && FalseVal.isBottom())
      return Interval::bottom();
    if (!Cond.isBottom() && !Cond.containsZero())
      return TrueVal;
    if (Cond.isPoint() && Cond.lo && *Cond.lo == 0)
      return FalseVal;
    return TrueVal.join(FalseVal);
  }
  case llvm::Instruction::PHI: {
    auto *Phi = llvm::cast<llvm::PHINode>(&I);
    Interval acc = Interval::bottom();
    for (unsigned i = 0, e = Phi->getNumIncomingValues(); i < e; ++i) {
      Interval in = getInterval(state, Phi->getIncomingValue(i));
      acc = acc.isBottom() ? in : acc.join(in);
    }
    return acc.isBottom() ? Interval::top() : acc;
  }
  case llvm::Instruction::Alloca:
  case llvm::Instruction::Load:
  case llvm::Instruction::GetElementPtr:
  case llvm::Instruction::Call:
  case llvm::Instruction::Invoke:
  default:
    return Interval::top();
  }
}

} // namespace

const HeapRegionOracle *
IntervalDomain::resolveOracle(const llvm::Module *M) const {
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

IntervalState
IntervalDomain::applyBlockTransfer(llvm::BasicBlock *bb,
                                   const IntervalState &in) const {
  return applyBlockTransfer(bb, in, nullptr, nullptr);
}

IntervalState
IntervalDomain::applyBlockTransfer(llvm::BasicBlock *bb,
                                   const IntervalState &in,
                                   const llvm::Instruction *segmentStart,
                                   const llvm::Instruction *stopBefore) const {
  if (in.isBottom())
    return in;
  IntervalState out = in;

  const llvm::Function &F = *bb->getParent();
  const HeapRegionOracle *O = resolveOracle(F.getParent());
  const llvm::DataLayout &dl = F.getParent()->getDataLayout();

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

  auto resolveMemoryTargets = [&](const llvm::Instruction *ctxInst,
                                  const llvm::Value *ptr, uint64_t accessBytes,
                                  llvm::Type *accessType, bool /*isWrite*/,
                                  std::vector<RegionKey> &targetsOut) -> bool {
    if (!O)
      return false;
    const PointerAbstractValue pv = resolvePointerValue(out, ptr, O, &dl, &F);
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
  };

  auto computeDynamicAllocBytes = [&](const llvm::CallBase &CB,
                                      const CallModRefEffect &eff) -> Interval {
    if (eff.freshAllocSizeBytes.has_value() &&
        *eff.freshAllocSizeBytes <=
            static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
      return Interval::point(static_cast<int64_t>(*eff.freshAllocSizeBytes));
    }
    auto nonNegArg = [&](unsigned idx) -> Interval {
      if (idx >= CB.arg_size())
        return Interval::top();
      const llvm::Value *v = CB.getArgOperand(idx);
      if (!v->getType()->isIntegerTy() ||
          v->getType()->getIntegerBitWidth() > 64)
        return Interval::top();
      Interval iv = getInterval(out, v);
      if (!iv.isBottom() && iv.lo && *iv.lo >= 0)
        return iv;
      return Interval::top();
    };
    const DynamicAllocSizeArgs args = O->getDynamicAllocSizeArgs(CB);
    if (args.countArgIdx >= 0 && args.sizeArgIdx >= 0) {
      Interval a0 = nonNegArg(static_cast<unsigned>(args.countArgIdx));
      Interval a1 = nonNegArg(static_cast<unsigned>(args.sizeArgIdx));
      if (!a0.isTop() && !a1.isTop())
        return a0.multiply(a1);
    } else if (args.sizeArgIdx >= 0) {
      return nonNegArg(static_cast<unsigned>(args.sizeArgIdx));
    }
    return Interval::top();
  };

  auto applyCallEffect = [&](const llvm::CallBase &CB) {
    if (!O) {
      if (CB.getType()->isPointerTy())
        out.setPointer(&CB, PointerAbstractValue::top());
      else if (CB.getType()->isIntegerTy() &&
               CB.getType()->getIntegerBitWidth() <= 64)
        out.set(&CB, Interval::top());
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
        const auto ra = O->resolveAccess(F, &CB, &CB, 0, nullptr);
        std::optional<uint32_t> summaryId =
            O->getCanonicalAllocationRegionId(F, CB);
        if (!summaryId && ra.kind == AccessResolutionKind::ExactTargets &&
            ra.targets.size() == 1 && ra.targets.front().isValid()) {
          summaryId = ra.targets.front().regionId;
        }
        uint32_t effectiveRid = 0;
        if (summaryId) {
          const bool needRecency =
              ra.kind != AccessResolutionKind::ExactTargets ||
              ra.targets.empty() || ra.targets.front().isSummary;
          if (needRecency) {
            const uint32_t recentId = O->getOrCreateRecentRegion(*summaryId);
            if (recentId != 0) {
              foldRecencyForRegion(out, *summaryId, recentId);
              effectiveRid = recentId;
            } else {
              effectiveRid = *summaryId;
            }
          } else {
            effectiveRid = *summaryId;
          }
          out.regionMemory().havocRegionId(effectiveRid);
          out.pointerRegionMemory().havocRegionId(effectiveRid);
          out.zeroInitRegions().erase(effectiveRid);
          if (eff.returnsZeroInitialized) {
            out.zeroInitRegions().insert(effectiveRid);
            out.regionMemory().setSmashed(effectiveRid, Interval::point(0), 0);
            out.pointerRegionMemory().setSmashed(
                effectiveRid, PointerAbstractValue::nullPtr(), 0);
          }
        }
        const Interval allocIv = computeDynamicAllocBytes(CB, eff);
        const PointerObjectFacts pof = O->getPointerObjectFacts(F, &CB);
        const bool mayBeNull = pof.mayBeNull;
        out.setPointer(
            &CB, PointerAbstractValue::singleton(
                     effectiveRid, Interval::point(0), allocIv, mayBeNull));
      } else if (eff.returnsAliasToArg0 && CB.arg_size() >= 1) {
        PointerAbstractValue pv =
            resolvePointerValue(out, CB.getArgOperand(0), O, &dl, &F);
        const PointerObjectFacts pof = O->getPointerObjectFacts(F, &CB);
        if (!pv.isBottom()) {
          if (eff.returnsAliasSubpointer && !pv.isDefinitelyNull()) {
            pv.offset = pv.offset.add(Interval{0, std::nullopt, false});
          }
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
      out.set(&CB, Interval::top());
    } else if (CB.getType()->isIntegerTy() &&
               CB.getType()->getIntegerBitWidth() <= 64) {
      Interval retIv = Interval::top();
      if (eff.returnIntMin.has_value())
        retIv.lo = *eff.returnIntMin;
      if (eff.returnIntMax.has_value())
        retIv.hi = *eff.returnIntMax;
      if (eff.returnIntMaxArgIdx >= 0 &&
          static_cast<unsigned>(eff.returnIntMaxArgIdx) < CB.arg_size()) {
        const Interval argIv = getInterval(
            out,
            CB.getArgOperand(static_cast<unsigned>(eff.returnIntMaxArgIdx)));
        if (!argIv.isBottom() && argIv.lo && *argIv.lo >= 0 && argIv.hi) {
          retIv.hi = retIv.hi ? std::min(*retIv.hi, *argIv.hi) : argIv.hi;
        }
      }
      out.set(&CB,
              restrictToValueRange(retIv, CB.getType()->getIntegerBitWidth(),
                                   /*noSignedWrap=*/true));
    }
  };

  auto isHandledAtomicWrite = [&](const llvm::Instruction &I) -> bool {
    if (!O)
      return false;
    if (const auto *RMW = llvm::dyn_cast<llvm::AtomicRMWInst>(&I)) {
      llvm::Type *valTy = RMW->getValOperand()->getType();
      return valTy && valTy->isSized() && !dl.getTypeStoreSize(valTy).isScalable();
    }
    if (const auto *CX = llvm::dyn_cast<llvm::AtomicCmpXchgInst>(&I)) {
      llvm::Type *valTy = CX->getNewValOperand()->getType();
      return valTy && valTy->isSized() && !dl.getTypeStoreSize(valTy).isScalable();
    }
    return false;
  };

  for (llvm::BasicBlock::const_iterator it = segmentBegin(bb, segmentStart),
                                        end = bb->end();
       it != end; ++it) {
    const llvm::Instruction &I = *it;
    if (&I == stopBefore || I.isTerminator())
      break;
    const bool handledAtomic = isHandledAtomicWrite(I);
    if (!handledAtomic && needsConservativeMemoryHavoc(I, O != nullptr)) {
      out.clearMemory();
      out.clearRegionMemory();
    }
    if (handledAtomic) {
      out.clearMemory();
      const llvm::Value *ptrOp = nullptr;
      llvm::Type *valTy = nullptr;
      if (const auto *RMW = llvm::dyn_cast<llvm::AtomicRMWInst>(&I)) {
        ptrOp = RMW->getPointerOperand();
        valTy = RMW->getValOperand()->getType();
      } else {
        const auto *CX = llvm::cast<llvm::AtomicCmpXchgInst>(&I);
        ptrOp = CX->getPointerOperand();
        valTy = CX->getNewValOperand()->getType();
      }
      const uint64_t accessBytes = dl.getTypeStoreSize(valTy).getFixedSize();
      ResolvedAccess ra = O->resolveAccess(F, &I, ptrOp, accessBytes, valTy);
      if (ra.kind == AccessResolutionKind::ExactTargets &&
          !ra.targets.empty()) {
        std::vector<RegionKey> expanded = ra.targets;
        for (const RegionKey &rk : ra.targets) {
          if (auto rId = O->findRecentRegion(rk.regionId))
            expanded.push_back(RegionKey{*rId, rk.offset, rk.size, true});
        }
        for (const RegionKey &rk : expanded)
          out.zeroInitRegions().erase(rk.regionId);
        out.regionMemory().havocRegions(expanded);
        out.pointerRegionMemory().havocRegions(expanded);
      } else if (ra.kind != AccessResolutionKind::NullOnly) {
        havocNonConfined();
      }
      if (I.getType()->isIntegerTy() || I.getType()->isPointerTy()) {
        out.set(&I, Interval::top());
        if (I.getType()->isPointerTy())
          out.setPointer(&I, PointerAbstractValue::top());
      }
      continue;
    }
    if (I.getType()->isVoidTy()) {
      if (O && llvm::isa<llvm::StoreInst>(&I)) {
        auto *SI = llvm::cast<llvm::StoreInst>(&I);
        const llvm::Value *ptr = SI->getPointerOperand();
        const llvm::Value *valOp = SI->getValueOperand();
        llvm::Type *valTy = valOp->getType();
        const auto ts = dl.getTypeStoreSize(valTy);
        if (!ts.isScalable()) {
          std::vector<RegionKey> targets;
          if (resolveMemoryTargets(&I, ptr, ts.getFixedSize(), valTy,
                                   /*isWrite=*/true, targets)) {
            for (const RegionKey &rk : targets)
              out.zeroInitRegions().erase(rk.regionId);
            if (!SI->isVolatile() && valTy->isPointerTy()) {
              const PointerAbstractValue pvStore =
                  resolvePointerValue(out, valOp, O, &dl, &F);
              out.pointerRegionMemory().store(targets, pvStore);
              if (pvStore.isDefinitelyNull()) {
                out.regionMemory().store(targets, Interval::point(0));
              } else {
                out.regionMemory().havocRegions(targets);
              }
            } else if (!SI->isVolatile() && valTy->isIntegerTy()) {
              const Interval val = getInterval(out, valOp);
              out.regionMemory().store(targets, val);
              out.pointerRegionMemory().havocRegions(targets);
            } else {
              out.regionMemory().havocRegions(targets);
              out.pointerRegionMemory().havocRegions(targets);
            }
          } else {
            havocNonConfined();
          }
        } else {
          havocNonConfined();
        }
      } else if (const auto *MSI = llvm::dyn_cast<llvm::MemSetInst>(&I)) {
        if (O) {
          const llvm::Value *dst = MSI->getRawDest();
          const PointerAbstractValue dstPtr =
              resolvePointerValue(out, dst, O, &dl, &F);
          std::vector<RegionKey> targets;
          if (!resolveMemoryTargets(&I, dst, 0, nullptr, /*isWrite=*/true,
                                    targets)) {
            havocNonConfined();
          } else {
            for (const RegionKey &rk : targets) {
              out.regionMemory().havocRegionId(rk.regionId);
              out.pointerRegionMemory().havocRegionId(rk.regionId);
              out.zeroInitRegions().erase(rk.regionId);
            }
            std::optional<uint32_t> smashRid;
            if (targets.size() == 1 && targets.front().isValid() &&
                !dstPtr.mayBeNull) {
              smashRid = targets.front().regionId;
            }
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
              const Interval lenIv = getInterval(out, MSI->getLength());
              if (offIsZero && maxObjBytes && lenIv.lo &&
                  *lenIv.lo >= *maxObjBytes) {
                const Interval byteIv =
                    restrictToValueRange(getInterval(out, MSI->getValue()), 8);
                if (byteIv.isPoint() && byteIv.lo && *byteIv.lo == 0) {
                  out.regionMemory().setSmashed(*smashRid, Interval::point(0),
                                                0);
                  out.zeroInitRegions().insert(*smashRid);
                  out.pointerRegionMemory().setSmashed(
                      *smashRid, PointerAbstractValue::nullPtr(), 0);
                } else if (!byteIv.isBottom() && !byteIv.isTop()) {
                  out.regionMemory().setSmashed(*smashRid, byteIv, 1);
                }
              }
            }
          }
        }
      } else if (const auto *MTI = llvm::dyn_cast<llvm::MemTransferInst>(&I)) {
        bool handled = false;
        if (O && !MTI->isVolatile()) {
          std::optional<uint64_t> copyLen;
          if (const auto *CI =
                  llvm::dyn_cast<llvm::ConstantInt>(MTI->getLength())) {
            if (!CI->isNegative() && CI->getValue().getActiveBits() <= 63 &&
                !CI->isZero())
              copyLen = CI->getZExtValue();
          } else {
            const Interval lenIv = getInterval(out, MTI->getLength());
            if (lenIv.isPoint() && lenIv.lo && *lenIv.lo > 0)
              copyLen = static_cast<uint64_t>(*lenIv.lo);
          }
          if (copyLen && *copyLen > 0) {
            const uint64_t N = *copyLen;
            std::vector<RegionKey> dstTargets, srcTargets;
            const bool dstOk =
                resolveMemoryTargets(&I, MTI->getRawDest(), N, nullptr,
                                     /*isWrite=*/true, dstTargets);
            const bool srcOk =
                resolveMemoryTargets(&I, MTI->getRawSource(), N, nullptr,
                                     /*isWrite=*/false, srcTargets);
            if (dstOk && srcOk && dstTargets.size() == 1 &&
                srcTargets.size() == 1) {
              const RegionKey &dstKey = dstTargets.front();
              const RegionKey &srcKey = srcTargets.front();
              if (dstKey.isValid() && srcKey.isValid() && dstKey.offset >= 0 &&
                  srcKey.offset >= 0) {
                const uint32_t dstRegion = dstKey.regionId;
                const int64_t dstOff = dstKey.offset;
                const uint32_t srcRegion = srcKey.regionId;
                const int64_t srcOff = srcKey.offset;
                const bool dstMustAlias = !dstKey.isSummary;
                const __int128 srcLo = srcOff;
                const __int128 srcHi = srcLo + static_cast<__int128>(N);

                std::vector<std::pair<RegionKey, Interval>> snappedScalar;
                for (const auto &entry : out.regionMemory().entries()) {
                  const RegionKey &k = entry.first;
                  if (k.regionId != srcRegion || k.isWholeObject())
                    continue;
                  const __int128 cLo = k.offset;
                  const __int128 cHi = cLo + static_cast<__int128>(k.size);
                  if (cLo >= srcLo && cHi <= srcHi) {
                    const Interval v = out.regionMemory().lookup(k);
                    if (!v.isTop())
                      snappedScalar.emplace_back(k, v);
                  }
                }
                std::vector<std::pair<RegionKey, PointerAbstractValue>>
                    snappedPtr;
                for (const auto &entry : out.pointerRegionMemory().entries()) {
                  const RegionKey &k = entry.first;
                  if (k.regionId != srcRegion || k.isWholeObject())
                    continue;
                  const __int128 cLo = k.offset;
                  const __int128 cHi = cLo + static_cast<__int128>(k.size);
                  if (cLo >= srcLo && cHi <= srcHi) {
                    const PointerAbstractValue pv =
                        out.pointerRegionMemory().lookup(k);
                    if (!pv.isTop())
                      snappedPtr.emplace_back(k, pv);
                  }
                }

                const bool srcWasZeroInit =
                    out.zeroInitRegions().count(srcRegion) != 0;
                const bool dstWasZeroInit =
                    out.zeroInitRegions().count(dstRegion) != 0;

                std::vector<std::pair<RegionKey, Interval>> dstWeakScalar;
                std::vector<std::pair<RegionKey, PointerAbstractValue>>
                    dstWeakPtr;
                if (!dstMustAlias) {
                  for (const auto &item : snappedScalar) {
                    const __int128 newOff128 =
                        static_cast<__int128>(dstOff) +
                        (static_cast<__int128>(item.first.offset) - srcLo);
                    if (newOff128 < 0 ||
                        newOff128 > static_cast<__int128>(
                                        std::numeric_limits<int64_t>::max()))
                      continue;
                    RegionKey dk{dstRegion, static_cast<int64_t>(newOff128),
                                 item.first.size, true};
                    Interval joined =
                        out.regionMemory().lookup(dk).join(item.second);
                    if (!joined.isTop())
                      dstWeakScalar.emplace_back(dk, joined);
                  }
                  for (const auto &item : snappedPtr) {
                    const __int128 newOff128 =
                        static_cast<__int128>(dstOff) +
                        (static_cast<__int128>(item.first.offset) - srcLo);
                    if (newOff128 < 0 ||
                        newOff128 > static_cast<__int128>(
                                        std::numeric_limits<int64_t>::max()))
                      continue;
                    RegionKey dk{dstRegion, static_cast<int64_t>(newOff128),
                                 item.first.size, true};
                    PointerAbstractValue joined =
                        out.pointerRegionMemory().lookup(dk).join(item.second);
                    if (!joined.isTop())
                      dstWeakPtr.emplace_back(dk, joined);
                  }
                }

                const RegionKey dstRange{dstRegion, dstOff, N, !dstMustAlias};
                out.regionMemory().havocRegions({dstRange});
                out.pointerRegionMemory().havocRegions({dstRange});
                if (!(srcWasZeroInit && dstWasZeroInit))
                  out.zeroInitRegions().erase(dstRegion);

                if (srcWasZeroInit && dstMustAlias) {
                  std::optional<uint64_t> dstObjBytes =
                      O->getConstantObjectSizeBytes(dstRegion);
                  if (!dstObjBytes) {
                    const PointerAbstractValue dstPtr = resolvePointerValue(
                        out, MTI->getRawDest(), O, &dl, &F);
                    if (dstPtr.allocBytes.lo && dstPtr.allocBytes.hi &&
                        *dstPtr.allocBytes.lo >= 0)
                      dstObjBytes =
                          static_cast<uint64_t>(*dstPtr.allocBytes.hi);
                  }
                  if (dstOff == 0 && O->isSingleLiveObjectRegion(dstRegion) &&
                      dstObjBytes && N >= *dstObjBytes) {
                    out.regionMemory().setSmashed(dstRegion, Interval::point(0),
                                                  0);
                    out.pointerRegionMemory().setSmashed(
                        dstRegion, PointerAbstractValue::nullPtr(), 0);
                    out.zeroInitRegions().insert(dstRegion);
                  } else if (dstWasZeroInit) {
                    out.regionMemory().setSmashed(dstRegion, Interval::point(0),
                                                  0);
                    out.pointerRegionMemory().setSmashed(
                        dstRegion, PointerAbstractValue::nullPtr(), 0);
                  }
                } else if (srcWasZeroInit && dstWasZeroInit) {
                  out.regionMemory().setSmashed(dstRegion, Interval::point(0),
                                                0);
                  out.pointerRegionMemory().setSmashed(
                      dstRegion, PointerAbstractValue::nullPtr(), 0);
                }

                if (dstMustAlias) {
                  for (const auto &item : snappedScalar) {
                    const __int128 newOff128 =
                        static_cast<__int128>(dstOff) +
                        (static_cast<__int128>(item.first.offset) - srcLo);
                    if (newOff128 < 0 ||
                        newOff128 > static_cast<__int128>(
                                        std::numeric_limits<int64_t>::max()))
                      continue;
                    RegionKey dk{dstRegion, static_cast<int64_t>(newOff128),
                                 item.first.size, false};
                    out.regionMemory().strongUpdate(dk, item.second);
                  }
                  for (const auto &item : snappedPtr) {
                    const __int128 newOff128 =
                        static_cast<__int128>(dstOff) +
                        (static_cast<__int128>(item.first.offset) - srcLo);
                    if (newOff128 < 0 ||
                        newOff128 > static_cast<__int128>(
                                        std::numeric_limits<int64_t>::max()))
                      continue;
                    RegionKey dk{dstRegion, static_cast<int64_t>(newOff128),
                                 item.first.size, false};
                    out.pointerRegionMemory().strongUpdate(dk, item.second);
                  }
                } else {
                  for (const auto &item : dstWeakScalar)
                    out.regionMemory().strongUpdate(item.first, item.second);
                  for (const auto &item : dstWeakPtr)
                    out.pointerRegionMemory().strongUpdate(item.first,
                                                           item.second);
                }
                handled = true;
              }
            }
          }
        }
        if (!handled)
          applyCallEffect(*MTI);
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
            out = refineForCondition(std::move(out), CB->getArgOperand(0), true,
                                     O, &dl);
            if (out.isBottom())
              return out;
          }
        }
        if (!isAssume)
          applyCallEffect(*CB);
      }
      continue;
    }
    if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
      applyCallEffect(*CB);
      if (CB->getType()->isPointerTy() ||
          (CB->getType()->isIntegerTy() &&
           CB->getType()->getIntegerBitWidth() <= 64)) {
        continue;
      }
    }
    if (I.getType()->isIntegerTy() || I.getType()->isPointerTy()) {
      Interval res = Interval::top();
      if (const auto *AI = llvm::dyn_cast<llvm::AllocaInst>(&I)) {
        Interval allocIv = Interval::top();
        if (AI->getAllocatedType() && AI->getAllocatedType()->isSized()) {
          const auto ts = dl.getTypeAllocSize(AI->getAllocatedType());
          if (!ts.isScalable() &&
              ts.getFixedSize() <=
                  static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
            const Interval elemSz =
                Interval::point(static_cast<int64_t>(ts.getFixedSize()));
            const Interval cnt = AI->isArrayAllocation()
                                     ? getInterval(out, AI->getArraySize())
                                     : Interval::point(1);
            if (!cnt.isBottom() && cnt.lo && *cnt.lo >= 0)
              allocIv = cnt.multiply(elemSz);
          }
        }
        uint32_t effectiveRid = 0;
        if (O) {
          ResolvedAccess ra = O->resolveAccess(F, &I, &I, 0, nullptr);
          std::optional<uint32_t> summaryId =
              O->getCanonicalAllocationRegionId(F, *AI);
          if (!summaryId && ra.kind == AccessResolutionKind::ExactTargets &&
              !ra.targets.empty()) {
            summaryId = ra.targets.front().regionId;
          }
          if (summaryId) {
            const bool needRecency =
                !AI->isStaticAlloca() &&
                (ra.targets.empty() || ra.targets.front().isSummary);
            if (needRecency) {
              const uint32_t recentId = O->getOrCreateRecentRegion(*summaryId);
              if (recentId != 0) {
                foldRecencyForRegion(out, *summaryId, recentId);
                effectiveRid = recentId;
              } else {
                effectiveRid = *summaryId;
              }
            } else {
              effectiveRid = *summaryId;
            }
            out.regionMemory().havocRegionId(effectiveRid);
            out.pointerRegionMemory().havocRegionId(effectiveRid);
            out.zeroInitRegions().erase(effectiveRid);
          }
        }
        out.setPointer(&I, PointerAbstractValue::singleton(
                               effectiveRid, Interval::point(0), allocIv,
                               /*nullable=*/false));
        res = Interval::top();
      } else if (llvm::isa<llvm::LoadInst>(&I)) {
        const auto *LI = llvm::cast<llvm::LoadInst>(&I);
        const auto ts = dl.getTypeStoreSize(LI->getType());
        if (LI->getType()->isPointerTy()) {
          PointerAbstractValue ptrLoaded = PointerAbstractValue::top();
          if (O && !LI->isVolatile() && !ts.isScalable()) {
            std::vector<RegionKey> targets;
            if (resolveMemoryTargets(&I, LI->getPointerOperand(),
                                     ts.getFixedSize(), LI->getType(),
                                     /*isWrite=*/false, targets) &&
                !targets.empty()) {
              bool hasFirst = false;
              for (const RegionKey &k : targets) {
                if (!k.isValid()) {
                  ptrLoaded = PointerAbstractValue::top();
                  break;
                }
                PointerAbstractValue pv = out.pointerRegionMemory().lookup(k);
                if (pv.isTop()) {
                  if (out.zeroInitRegions().count(k.regionId) != 0) {
                    pv = PointerAbstractValue::nullPtr();
                  } else if (k.offset >= 0 && k.size > 0) {
                    if (auto init = O->lookupGlobalInitForRegion(
                            k, /*atProgramEntry=*/false, LI->getType())) {
                      if (init->kind == ConstantScalarInit::Kind::NullPointer) {
                        pv = PointerAbstractValue::nullPtr();
                      } else if (init->kind ==
                                     ConstantScalarInit::Kind::Pointer &&
                                 init->ptrTarget) {
                        pv = resolvePointerValue(out, init->ptrTarget, O, &dl,
                                                 &F);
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
          out.setPointer(&I, ptrLoaded);
          res = ptrLoaded.isDefinitelyNull() ? Interval::point(0)
                                             : Interval::top();
        } else {
          res = Interval::top();
          if (O && !LI->isVolatile() && !ts.isScalable()) {
            std::vector<RegionKey> targets;
            if (resolveMemoryTargets(&I, LI->getPointerOperand(),
                                     ts.getFixedSize(), LI->getType(),
                                     /*isWrite=*/false, targets) &&
                !targets.empty()) {
              bool hasFirst = false;
              for (const RegionKey &k : targets) {
                if (!k.isValid()) {
                  res = Interval::top();
                  break;
                }
                Interval v = out.regionMemory().lookup(k);
                if (v.isTop()) {
                  if (out.zeroInitRegions().count(k.regionId) != 0) {
                    v = Interval::point(0);
                  } else if (k.offset >= 0 && k.size > 0) {
                    if (auto init = O->lookupGlobalInitForRegion(
                            k, /*atProgramEntry=*/false, LI->getType())) {
                      if (init->kind == ConstantScalarInit::Kind::NullPointer) {
                        v = Interval::point(0);
                      } else if (init->kind ==
                                     ConstantScalarInit::Kind::Integer &&
                                 init->intVal.getBitWidth() <= 64) {
                        v = Interval::point(init->intVal.getBitWidth() == 1
                                                ? (init->intVal.isZero()
                                                       ? int64_t{0}
                                                       : int64_t{1})
                                                : init->intVal.getSExtValue());
                      }
                    }
                  }
                  if (v.isTop() && I.getType()->isIntegerTy()) {
                    if (auto arrRange = O->lookupConstantGlobalArrayRange(
                            k.regionId, LI->getType())) {
                      v = Interval{arrRange->first, arrRange->second, false};
                    }
                  }
                }
                res = hasFirst ? res.join(v) : v;
                hasFirst = true;
                if (res.isTop())
                  break;
              }
            }
          }
        }
      } else if (const auto *GEP =
                     llvm::dyn_cast<llvm::GetElementPtrInst>(&I)) {
        PointerAbstractValue basePtr =
            resolvePointerValue(out, GEP->getPointerOperand(), O, &dl, &F);
        const Interval delta = computeGepByteDelta(
            *llvm::cast<llvm::GEPOperator>(GEP), dl,
            [&](const llvm::Value *idx) { return getInterval(out, idx); });
        if (basePtr.isBottom() || delta.isBottom())
          return bottomState();
        basePtr = addPointerOffset(basePtr, delta, GEP->isInBounds());
        out.setPointer(&I, basePtr);
        res = basePtr.isDefinitelyNull() ? Interval::point(0) : Interval::top();
      } else if (I.getType()->isPointerTy()) {
        PointerAbstractValue ptrRes = PointerAbstractValue::top();
        if (llvm::isa<llvm::BitCastInst>(&I)) {
          ptrRes = resolvePointerValue(out, I.getOperand(0), O, &dl, &F);
        } else if (const auto *ASC =
                       llvm::dyn_cast<llvm::AddrSpaceCastInst>(&I)) {
          if (ASC->getSrcAddressSpace() == 0 && ASC->getDestAddressSpace() == 0)
            ptrRes = resolvePointerValue(out, I.getOperand(0), O, &dl, &F);
        } else if (llvm::isa<llvm::IntToPtrInst>(&I)) {
          const Interval iv = getInterval(out, I.getOperand(0));
          if (iv.isPoint() && iv.lo && *iv.lo == 0) {
            ptrRes = PointerAbstractValue::nullPtr();
          } else if (!iv.isBottom() && !iv.containsZero()) {
            ptrRes.mayBeNull = false;
          }
        } else if (const auto *SI = llvm::dyn_cast<llvm::SelectInst>(&I)) {
          const Interval cond = getInterval(out, SI->getCondition());
          const PointerAbstractValue tp =
              resolvePointerValue(out, SI->getTrueValue(), O, &dl, &F);
          const PointerAbstractValue fp =
              resolvePointerValue(out, SI->getFalseValue(), O, &dl, &F);
          if (!cond.isBottom() && !cond.containsZero())
            ptrRes = tp;
          else if (cond.isPoint() && cond.lo && *cond.lo == 0)
            ptrRes = fp;
          else
            ptrRes = tp.join(fp);
        } else if (llvm::isa<llvm::PHINode>(&I)) {
          auto *Phi = llvm::cast<llvm::PHINode>(&I);
          PointerAbstractValue acc = PointerAbstractValue::bottom();
          for (unsigned pi = 0, pe = Phi->getNumIncomingValues(); pi < pe;
               ++pi) {
            PointerAbstractValue pv =
                resolvePointerValue(out, Phi->getIncomingValue(pi), O, &dl, &F);
            acc = acc.isBottom() ? pv : acc.join(pv);
          }
          ptrRes = acc.isBottom() ? PointerAbstractValue::top() : acc;
        }
        out.setPointer(&I, ptrRes);
        res = transferInstruction(I, out);
      } else {
        res = transferInstruction(I, out);
      }
      out.set(&I, std::move(res));
    }
  }
  return out;
}

IntervalState
IntervalDomain::applyBlockWiseHavoc(llvm::BasicBlock *bb,
                                    const IntervalState &in) const {
  return applyBlockWiseHavoc(bb, in, nullptr, nullptr);
}

IntervalState
IntervalDomain::applyBlockWiseHavoc(llvm::BasicBlock *bb,
                                    const IntervalState &in,
                                    const llvm::Instruction *segmentStart,
                                    const llvm::Instruction *stopBefore) const {
  if (in.isBottom())
    return in;
  IntervalState out = in;
  const llvm::Function &F = *bb->getParent();
  const HeapRegionOracle *O = resolveOracle(F.getParent());
  const llvm::DataLayout &dl = F.getParent()->getDataLayout();
  auto havocNonConfined = [&]() {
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
  auto havocWithRecent = [&](const std::vector<RegionKey> &keys) {
    std::vector<RegionKey> expanded = keys;
    for (const RegionKey &rk : keys) {
      if (auto rId = O->findRecentRegion(rk.regionId))
        expanded.push_back(RegionKey{*rId, rk.offset, rk.size, true});
    }
    for (const RegionKey &rk : expanded)
      out.zeroInitRegions().erase(rk.regionId);
    out.regionMemory().havocRegions(expanded);
    out.pointerRegionMemory().havocRegions(expanded);
  };
  auto isHandledAtomicWrite = [&](const llvm::Instruction &I) -> bool {
    if (!O)
      return false;
    if (const auto *RMW = llvm::dyn_cast<llvm::AtomicRMWInst>(&I)) {
      llvm::Type *valTy = RMW->getValOperand()->getType();
      return valTy && valTy->isSized() && !dl.getTypeStoreSize(valTy).isScalable();
    }
    if (const auto *CX = llvm::dyn_cast<llvm::AtomicCmpXchgInst>(&I)) {
      llvm::Type *valTy = CX->getNewValOperand()->getType();
      return valTy && valTy->isSized() && !dl.getTypeStoreSize(valTy).isScalable();
    }
    return false;
  };

  for (llvm::BasicBlock::const_iterator it = segmentBegin(bb, segmentStart),
                                        end = bb->end();
       it != end; ++it) {
    const llvm::Instruction &I = *it;
    if (&I == stopBefore || I.isTerminator())
      break;
    const bool handledAtomic = isHandledAtomicWrite(I);
    if (!handledAtomic && needsConservativeMemoryHavoc(I, O != nullptr)) {
      out.clearMemory();
      out.clearRegionMemory();
    }
    if (handledAtomic) {
      out.clearMemory();
      const llvm::Value *ptrOp = nullptr;
      llvm::Type *valTy = nullptr;
      if (const auto *RMW = llvm::dyn_cast<llvm::AtomicRMWInst>(&I)) {
        ptrOp = RMW->getPointerOperand();
        valTy = RMW->getValOperand()->getType();
      } else {
        const auto *CX = llvm::cast<llvm::AtomicCmpXchgInst>(&I);
        ptrOp = CX->getPointerOperand();
        valTy = CX->getNewValOperand()->getType();
      }
      const uint64_t accessBytes = dl.getTypeStoreSize(valTy).getFixedSize();
      ResolvedAccess ra = O->resolveAccess(F, &I, ptrOp, accessBytes, valTy);
      if (ra.kind == AccessResolutionKind::ExactTargets &&
          !ra.targets.empty()) {
        std::vector<RegionKey> expanded = ra.targets;
        for (const RegionKey &rk : ra.targets) {
          if (auto rId = O->findRecentRegion(rk.regionId))
            expanded.push_back(RegionKey{*rId, rk.offset, rk.size, true});
        }
        for (const RegionKey &rk : expanded)
          out.zeroInitRegions().erase(rk.regionId);
        out.regionMemory().havocRegions(expanded);
        out.pointerRegionMemory().havocRegions(expanded);
      } else if (ra.kind != AccessResolutionKind::NullOnly) {
        havocNonConfined();
      }
      if (I.getType()->isIntegerTy() || I.getType()->isPointerTy()) {
        out.set(&I, Interval::top());
        if (I.getType()->isPointerTy())
          out.setPointer(&I, PointerAbstractValue::top());
      }
      continue;
    }
    if (O) {
      if (const auto *SI = llvm::dyn_cast<llvm::StoreInst>(&I)) {
        const auto ts = dl.getTypeStoreSize(SI->getValueOperand()->getType());
        if (ts.isScalable()) {
          havocNonConfined();
        } else {
          ResolvedAccess ra = O->resolveAccess(
              F, &I, SI->getPointerOperand(), ts.getFixedSize(),
              SI->getValueOperand()->getType());
          if (ra.kind == AccessResolutionKind::ExactTargets) {
            havocWithRecent(ra.targets);
          } else if (ra.kind == AccessResolutionKind::Unknown) {
            havocNonConfined();
          }
        }
      } else if (llvm::isa<llvm::AllocaInst>(&I)) {
        ResolvedAccess ra = O->resolveAccess(F, &I, &I, 0, nullptr);
        if (ra.kind == AccessResolutionKind::ExactTargets &&
            !ra.targets.empty()) {
          const uint32_t rid = ra.targets.front().regionId;
          out.regionMemory().havocRegionId(rid);
          out.pointerRegionMemory().havocRegionId(rid);
          out.zeroInitRegions().erase(rid);
          if (auto rId = O->findRecentRegion(rid)) {
            out.regionMemory().havocRegionId(*rId);
            out.pointerRegionMemory().havocRegionId(*rId);
            out.zeroInitRegions().erase(*rId);
          }
        }
      } else if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
        const CallModRefEffect eff = O->resolveModRef(*CB);
        if (eff.modifiesUnknownMemory) {
          havocNonConfined();
        } else if (!eff.modifiedRegions.empty()) {
          havocWithRecent(eff.modifiedRegions);
        }
      }
    }
    if (I.getType()->isVoidTy())
      continue;
    if (I.getType()->isIntegerTy() || I.getType()->isPointerTy()) {
      out.set(&I, Interval::top());
      if (I.getType()->isPointerTy())
        out.setPointer(&I, PointerAbstractValue::top());
    }
  }
  return out;
}

IntervalState IntervalDomain::post(const Transition &t,
                                   const IntervalState &in) const {
  if (in.isBottom())
    return in;
  if (t.kind == TransitionKind::Marker)
    return in;
  if (t.kind == TransitionKind::EnterCall)
    return in;
  if (t.kind == TransitionKind::ReturnSummary)
    return in;
  if (t.kind != TransitionKind::Edge || !t.source)
    return in;
  const llvm::Module *M =
      t.source->getParent() ? t.source->getParent()->getParent() : nullptr;
  const HeapRegionOracle *O = resolveOracle(M);
  const llvm::DataLayout *dl = M ? &M->getDataLayout() : nullptr;
  IntervalState out =
      blockTransferPolicy_ && blockTransferPolicy_->useBlockWise(t.source)
          ? applyBlockWiseHavoc(t.source, in, t.segmentStart, t.stopBefore)
          : applyBlockTransfer(t.source, in, t.segmentStart, t.stopBefore);
  out = refineForTakenEdge(t, std::move(out), O, dl);
  return applyIncomingPhis(t, std::move(out), O, dl);
}

IntervalState IntervalDomain::backwardPost(const Transition &t,
                                           const IntervalState &preInvariant,
                                           const IntervalState &postState) const {
  return BackwardTransfer<IntervalDomain>(*this).backwardPost(
      t, preInvariant, postState);
}

IntervalState IntervalDomain::postCall(const Transition &t,
                                       const IntervalState &callerState) const {
  const llvm::Module *M = t.callee ? t.callee->getParent()
                                   : (t.source && t.source->getParent()
                                          ? t.source->getParent()->getParent()
                                          : nullptr);
  const HeapRegionOracle *O = M ? resolveOracle(M) : oracle_;
  const llvm::DataLayout *dl = M ? &M->getDataLayout() : nullptr;
  return projectCallState(t, callerState, O, dl);
}

IntervalState
IntervalDomain::postReturn(const Transition &t,
                           const IntervalState &callerState,
                           const IntervalState &calleeSummary) const {
  const llvm::Module *M = t.callee ? t.callee->getParent()
                                   : (t.source && t.source->getParent()
                                          ? t.source->getParent()->getParent()
                                          : nullptr);
  const HeapRegionOracle *O = M ? resolveOracle(M) : oracle_;
  const llvm::DataLayout *dl = M ? &M->getDataLayout() : nullptr;
  return mergeReturnState(t, callerState, calleeSummary, O, dl);
}

namespace {

const llvm::Module *getModuleForValue(const llvm::Value *V) {
  if (!V)
    return nullptr;
  if (const auto *Arg = llvm::dyn_cast<llvm::Argument>(V))
    return Arg->getParent() ? Arg->getParent()->getParent() : nullptr;
  if (const auto *BB = llvm::dyn_cast<llvm::BasicBlock>(V))
    return BB->getModule();
  if (const auto *I = llvm::dyn_cast<llvm::Instruction>(V))
    return I->getFunction() ? I->getFunction()->getParent() : nullptr;
  if (const auto *GV = llvm::dyn_cast<llvm::GlobalValue>(V))
    return GV->getParent();
  return nullptr;
}

std::string
formatIntervalValueName(const llvm::Value *V, const llvm::Module *&cachedModule,
                        std::unique_ptr<llvm::ModuleSlotTracker> &mst) {
  if (!V)
    return "<null>";
  std::string name = V->getName().str();
  if (!name.empty())
    return name;

  llvm::raw_string_ostream os(name);
  const llvm::Module *M = getModuleForValue(V);
  if (M) {
    if (M != cachedModule) {
      cachedModule = M;
      mst = std::make_unique<llvm::ModuleSlotTracker>(
          M, /*ShouldInitializeAllMetadata=*/false);
    }
    V->print(os, *mst);
  } else {
    V->print(os);
  }
  if (name.size() > 40)
    name = name.substr(0, 37) + "...";
  return name;
}

} // namespace

void IntervalState::print(llvm::raw_ostream &out) const {
  if (isBottom_) {
    out << "  (bottom)\n";
    return;
  }
  const llvm::Module *cachedModule = nullptr;
  std::unique_ptr<llvm::ModuleSlotTracker> mst;
  for (const auto &kv : intervals_.read()) {
    const std::string name =
        formatIntervalValueName(kv.first, cachedModule, mst);
    const Interval &i = kv.second;
    if (i.isBottom())
      out << "  " << name << " : bottom\n";
    else if (i.isTop())
      out << "  " << name << " : [-inf, +inf]\n";
    else {
      out << "  " << name << " : [";
      if (i.lo.has_value())
        out << *i.lo;
      else
        out << "-inf";
      out << ", ";
      if (i.hi.has_value())
        out << *i.hi;
      else
        out << "+inf";
      out << "]\n";
    }
  }
  for (const auto &kv : memory_.read()) {
    const std::string regName =
        formatIntervalValueName(kv.first, cachedModule, mst);
    const Interval &i = kv.second;
    out << "  mem(" << regName << ") : ";
    if (i.isBottom())
      out << "bottom\n";
    else if (i.isTop())
      out << "[-inf, +inf]\n";
    else
      out << "[" << (i.lo.has_value() ? std::to_string(*i.lo) : "-inf") << ", "
          << (i.hi.has_value() ? std::to_string(*i.hi) : "+inf") << "]\n";
  }
}

Interval IntervalDomain::queryInterval(const IntervalState &state,
                                       const llvm::Value *v) {
  return getInterval(state, v);
}

PointerAbstractValue
IntervalDomain::queryPointer(const IntervalState &state, const llvm::Value *v,
                             const HeapRegionOracle *oracle) {
  const llvm::Module *M = getModuleForValue(v);
  const llvm::DataLayout *dl = M ? &M->getDataLayout() : nullptr;
  const llvm::Function *F = nullptr;
  if (const auto *I = llvm::dyn_cast_or_null<llvm::Instruction>(v))
    F = I->getFunction();
  else if (const auto *Arg = llvm::dyn_cast_or_null<llvm::Argument>(v))
    F = Arg->getParent();
  return resolvePointerValue(state, v, oracle, dl, F);
}

IntervalState IntervalDomain::assumeCondition(const IntervalState &in,
                                              const llvm::Value *condition,
                                              bool truthy) const {
  const llvm::Module *M = getModuleForValue(condition);
  const HeapRegionOracle *O = M ? resolveOracle(M) : oracle_;
  const llvm::DataLayout *dl = M ? &M->getDataLayout() : nullptr;
  return refineForCondition(in, condition, truthy, O, dl);
}

IntervalState IntervalDomain::forget(State s, const llvm::Value *v) const {
  if (s.isBottom() || !v)
    return s;
  s.set(v, Interval::top());
  s.setPointer(v, PointerAbstractValue::top());
  return s;
}

IntervalState
IntervalDomain::forget(State s,
                       const std::vector<const llvm::Value *> &vars) const {
  if (s.isBottom())
    return s;
  for (const llvm::Value *v : vars) {
    if (!v)
      continue;
    s.set(v, Interval::top());
    s.setPointer(v, PointerAbstractValue::top());
  }
  return s;
}

IntervalState
IntervalDomain::project(State s,
                        const std::set<const llvm::Value *> &keep) const {
  if (s.isBottom())
    return s;
  if (!s.intervals().empty()) {
    std::vector<const llvm::Value *> drop;
    for (const auto &kv : s.intervals()) {
      if (!llvm::isa<llvm::Constant>(kv.first) && keep.count(kv.first) == 0)
        drop.push_back(kv.first);
    }
    for (const llvm::Value *v : drop)
      s.set(v, Interval::top());
  }
  if (!s.pointers().empty()) {
    std::vector<const llvm::Value *> drop;
    for (const auto &kv : s.pointers()) {
      if (!llvm::isa<llvm::Constant>(kv.first) && keep.count(kv.first) == 0)
        drop.push_back(kv.first);
    }
    for (const llvm::Value *v : drop)
      s.setPointer(v, PointerAbstractValue::top());
  }
  return s;
}

IntervalState IntervalDomain::rename(
    State s,
    const std::map<const llvm::Value *, const llvm::Value *> &names) const {
  domain_transform::validateVariableRenaming(names, true);
  if (s.isBottom() || names.empty())
    return s;
  const State before = s;
  for (const auto &entry : names) {
    s.set(entry.first, Interval::top());
    s.set(entry.second, Interval::top());
    s.setPointer(entry.first, PointerAbstractValue::top());
    s.setPointer(entry.second, PointerAbstractValue::top());
  }
  for (const auto &entry : names) {
    if (auto iv = before.get(entry.first))
      s.set(entry.second, *iv);
    if (auto pv = before.getPointer(entry.first))
      s.setPointer(entry.second, *pv);
  }
  return s;
}

IntervalState IntervalDomain::expand(State s, const llvm::Value *var,
                                     const llvm::Value *newVar) const {
  domain_transform::validateExpandPair(var, newVar, true);
  if (s.isBottom() || var == newVar)
    return s;
  s = forget(std::move(s), newVar);
  if (auto iv = s.get(var))
    s.set(newVar, *iv);
  if (auto pv = s.getPointer(var))
    s.setPointer(newVar, *pv);
  return s;
}

IntervalState IntervalDomain::minimize(State s) const {
  if (s.isBottom())
    return bottom();
  if (!s.intervals_.empty()) {
    auto &m = s.intervals_.write();
    domain_transform::pruneExplicitTop(
        m, [](const Interval &iv) { return iv.isTop(); });
    if (m.empty())
      s.intervals_.clear();
  }
  if (!s.memory_.empty()) {
    auto &m = s.memory_.write();
    domain_transform::pruneExplicitTop(
        m, [](const Interval &iv) { return iv.isTop(); });
    if (m.empty())
      s.memory_.clear();
  }
  if (!s.pointers_.empty()) {
    auto &m = s.pointers_.write();
    domain_transform::pruneExplicitTop(
        m, [](const PointerAbstractValue &pv) { return pv.isTop(); });
    if (m.empty())
      s.pointers_.clear();
  }
  return s;
}
