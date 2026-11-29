//===-- Verification/Sifa/Domain/NonZeroDomain.h --------------------------===//
//
// Lightweight flat domain tracking definitely-zero/null and definitely-non-zero/
// non-null scalar and pointer values (Route-B client support for NullDeref,
// DivisionByZero, and Assertion checking).
//
// Lattice per Value*: Bottom < {Zero, NonZero} < Top (omitted from map).
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalValue.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Operator.h"
#include "llvm/IR/Value.h"
#include "llvm/Support/Casting.h"

#include "Verification/Sifa/Cfg/Transition.h"
#include "Verification/Sifa/Domain/AbstractDomain.h"

#include <cstdint>
#include <unordered_map>
#include <vector>

namespace lotus {
namespace sifa {

enum class NonZeroFact : std::uint8_t {
  Zero = 0,
  NonZero = 1,
  Top = 2,
};

class NonZeroState {
public:
  NonZeroState() = default;
  explicit NonZeroState(bool isBottom) : isBottom_(isBottom) {}

  bool isBottom() const { return isBottom_; }
  void setBottom(bool b) {
    isBottom_ = b;
    if (b)
      facts_.clear();
  }

  NonZeroFact get(const llvm::Value *v) const {
    auto it = facts_.find(v);
    return (it == facts_.end()) ? NonZeroFact::Top : it->second;
  }

  void set(const llvm::Value *v, NonZeroFact f) {
    if (!v || isBottom_)
      return;
    if (f == NonZeroFact::Top)
      facts_.erase(v);
    else
      facts_[v] = f;
  }

  const std::unordered_map<const llvm::Value *, NonZeroFact> &facts() const {
    return facts_;
  }

  bool operator==(const NonZeroState &rhs) const {
    return isBottom_ == rhs.isBottom_ && facts_ == rhs.facts_;
  }

private:
  bool isBottom_ = false;
  std::unordered_map<const llvm::Value *, NonZeroFact> facts_;
};

class NonZeroDomain final : public AbstractDomain<Transition, NonZeroState> {
public:
  using State = NonZeroState;

  State top() const override { return State(false); }
  State bottom() const override { return State(true); }
  bool isBottom(const State &s) const override { return s.isBottom(); }

  bool leq(const State &a, const State &b) const override {
    if (a.isBottom())
      return true;
    if (b.isBottom())
      return false;
    for (const auto &kv : b.facts()) {
      if (a.get(kv.first) != kv.second)
        return false;
    }
    return true;
  }

  State join(const State &a, const State &b) const override {
    if (a.isBottom())
      return b;
    if (b.isBottom())
      return a;
    State out(false);
    for (const auto &kv : a.facts()) {
      if (b.get(kv.first) == kv.second)
        out.set(kv.first, kv.second);
    }
    return out;
  }

  State widen(const State &prev, const State &next) const override {
    return join(prev, next);
  }

  static NonZeroFact queryFact(const State &state, const llvm::Value *v) {
    if (!v || state.isBottom())
      return NonZeroFact::Top;
    const NonZeroFact stored = state.get(v);
    if (stored != NonZeroFact::Top)
      return stored;
    return intrinsicFact(v);
  }

  /// Narrow \p in by assuming \p condition evaluates to \p truthy.
  State assumeCondition(const State &in, const llvm::Value *condition,
                        bool truthy = true) const {
    return refineForCondition(in, condition, truthy);
  }

  State post(const Transition &t, const State &in) const override {
    if (in.isBottom())
      return in;
    if (t.kind != TransitionKind::Edge || !t.source)
      return in;

    State out = in;
    auto it =
        t.segmentStart ? t.segmentStart->getIterator() : t.source->begin();
    while (it != t.source->end() && llvm::isa<llvm::PHINode>(&*it))
      ++it;

    for (; it != t.source->end(); ++it) {
      const llvm::Instruction &I = *it;
      if (&I == t.stopBefore || I.isTerminator())
        break;
      if (I.getType()->isVoidTy())
        continue;
      if (I.getType()->isIntegerTy() || I.getType()->isPointerTy()) {
        out.set(&I, transferInstruction(I, out));
      }
    }

    out = refineForTakenEdge(t, std::move(out));
    return applyIncomingPhis(t, std::move(out));
  }

  State postCall(const Transition &t,
                 const State &callerState) const override {
    if (callerState.isBottom() || !t.call || !t.callee)
      return callerState;
    State projected(false);
    const llvm::Function *caller = t.source ? t.source->getParent() : nullptr;
    for (const auto &kv : callerState.facts()) {
      if (!isFunctionLocalValue(caller, kv.first))
        projected.set(kv.first, kv.second);
    }
    unsigned actualIdx = 0;
    for (const llvm::Argument &formal : t.callee->args()) {
      if (actualIdx >= t.call->arg_size())
        break;
      const NonZeroFact f =
          queryFact(callerState, t.call->getArgOperand(actualIdx));
      if (f != NonZeroFact::Top)
        projected.set(&formal, f);
      else if (formal.getType()->isPointerTy() &&
               (formal.hasNonNullAttr() ||
                formal.getDereferenceableBytes() > 0))
        projected.set(&formal, NonZeroFact::NonZero);
      ++actualIdx;
    }
    return projected;
  }

  State postReturn(const Transition &t, const State &callerState,
                   const State &calleeSummary) const override {
    if (callerState.isBottom() || calleeSummary.isBottom())
      return bottom();
    State out = callerState;
    const llvm::Function *callee = t.callee;
    for (const auto &kv : calleeSummary.facts()) {
      if (!isFunctionLocalValue(callee, kv.first))
        out.set(kv.first, kv.second);
    }
    if (t.call && !t.call->getType()->isVoidTy() && callee) {
      out.set(t.call, returnedFact(*callee, calleeSummary));
    }
    return out;
  }

private:
  static NonZeroFact intrinsicFact(const llvm::Value *v) {
    if (!v)
      return NonZeroFact::Top;
    if (const auto *CI = llvm::dyn_cast<llvm::ConstantInt>(v))
      return CI->isZero() ? NonZeroFact::Zero : NonZeroFact::NonZero;
    if (const auto *CPN = llvm::dyn_cast<llvm::ConstantPointerNull>(v)) {
      if (CPN->getType()->getPointerAddressSpace() == 0)
        return NonZeroFact::Zero;
      return NonZeroFact::Top;
    }
    if (llvm::isa<llvm::AllocaInst>(v))
      return NonZeroFact::NonZero;
    if (const auto *GV = llvm::dyn_cast<llvm::GlobalValue>(v)) {
      if (!GV->hasExternalWeakLinkage())
        return NonZeroFact::NonZero;
      return NonZeroFact::Top;
    }
    if (const auto *Arg = llvm::dyn_cast<llvm::Argument>(v)) {
      if (Arg->getType()->isPointerTy() &&
          Arg->getType()->getPointerAddressSpace() == 0 &&
          (Arg->hasNonNullAttr() || Arg->getDereferenceableBytes() > 0))
        return NonZeroFact::NonZero;
    }
    return NonZeroFact::Top;
  }

  static NonZeroFact joinFacts(NonZeroFact a, NonZeroFact b) {
    return (a == b) ? a : NonZeroFact::Top;
  }

  static bool isFunctionLocalValue(const llvm::Function *F,
                                   const llvm::Value *V) {
    if (!F || !V)
      return false;
    if (const auto *I = llvm::dyn_cast<llvm::Instruction>(V))
      return I->getFunction() == F;
    if (const auto *A = llvm::dyn_cast<llvm::Argument>(V))
      return A->getParent() == F;
    return false;
  }

  static NonZeroFact transferInstruction(const llvm::Instruction &I,
                                         const State &state) {
    if (llvm::isa<llvm::AllocaInst>(&I))
      return NonZeroFact::NonZero;

    if (const auto *BC = llvm::dyn_cast<llvm::BitCastInst>(&I)) {
      llvm::Type *srcTy = BC->getSrcTy();
      llvm::Type *dstTy = BC->getDestTy();
      if ((srcTy->isPointerTy() && dstTy->isPointerTy()) ||
          (srcTy->isIntegerTy() && dstTy->isIntegerTy())) {
        return queryFact(state, BC->getOperand(0));
      }
      return NonZeroFact::Top;
    }

    if (const auto *ZE = llvm::dyn_cast<llvm::ZExtInst>(&I))
      return queryFact(state, ZE->getOperand(0));
    if (const auto *SE = llvm::dyn_cast<llvm::SExtInst>(&I))
      return queryFact(state, SE->getOperand(0));

    if (const auto *GEP = llvm::dyn_cast<llvm::GetElementPtrInst>(&I)) {
      const NonZeroFact baseFact = queryFact(state, GEP->getPointerOperand());
      if (GEP->isInBounds() && baseFact == NonZeroFact::NonZero &&
          GEP->getType()->getPointerAddressSpace() == 0) {
        return NonZeroFact::NonZero;
      }
      if (GEP->hasAllZeroIndices())
        return baseFact;
      return NonZeroFact::Top;
    }

    if (const auto *Sel = llvm::dyn_cast<llvm::SelectInst>(&I)) {
      const NonZeroFact cf = queryFact(state, Sel->getCondition());
      const NonZeroFact tf = queryFact(state, Sel->getTrueValue());
      const NonZeroFact ff = queryFact(state, Sel->getFalseValue());
      if (cf == NonZeroFact::NonZero)
        return tf;
      if (cf == NonZeroFact::Zero)
        return ff;
      return joinFacts(tf, ff);
    }

    if (const auto *Phi = llvm::dyn_cast<llvm::PHINode>(&I)) {
      if (Phi->getNumIncomingValues() == 0)
        return NonZeroFact::Top;
      NonZeroFact acc = queryFact(state, Phi->getIncomingValue(0));
      for (unsigned i = 1, e = Phi->getNumIncomingValues(); i < e; ++i) {
        acc = joinFacts(acc, queryFact(state, Phi->getIncomingValue(i)));
        if (acc == NonZeroFact::Top)
          break;
      }
      return acc;
    }

    return NonZeroFact::Top;
  }

  static State refineFact(State out, const llvm::Value *v, NonZeroFact req) {
    if (out.isBottom() || !v || req == NonZeroFact::Top)
      return out;
    const NonZeroFact cur = queryFact(out, v);
    if (cur != NonZeroFact::Top && cur != req)
      return State(true);
    if (!llvm::isa<llvm::Constant>(v))
      out.set(v, req);
    return out;
  }

  static State refineForPredicate(State out, const llvm::ICmpInst &cmp,
                                  bool truthy) {
    if (out.isBottom())
      return out;
    const llvm::Value *lhs = cmp.getOperand(0);
    const llvm::Value *rhs = cmp.getOperand(1);
    const NonZeroFact lf = queryFact(out, lhs);
    const NonZeroFact rf = queryFact(out, rhs);

    const llvm::CmpInst::Predicate pred =
        truthy ? cmp.getPredicate() : cmp.getInversePredicate();

    switch (pred) {
    case llvm::CmpInst::ICMP_EQ:
      if (lf != NonZeroFact::Top && rf != NonZeroFact::Top && lf != rf) {
        // Zero != NonZero; note two NonZero values could still differ, only
        // Zero vs NonZero is a contradiction.
        return State(true);
      }
      if (rf != NonZeroFact::Top)
        out = refineFact(std::move(out), lhs, rf);
      if (lf != NonZeroFact::Top && !out.isBottom())
        out = refineFact(std::move(out), rhs, lf);
      return out;
    case llvm::CmpInst::ICMP_NE:
      if (lf == NonZeroFact::Zero && rf == NonZeroFact::Zero)
        return State(true);
      if (rf == NonZeroFact::Zero)
        return refineFact(std::move(out), lhs, NonZeroFact::NonZero);
      if (lf == NonZeroFact::Zero)
        return refineFact(std::move(out), rhs, NonZeroFact::NonZero);
      return out;
    case llvm::CmpInst::ICMP_SGT:
    case llvm::CmpInst::ICMP_UGT:
      if (rf == NonZeroFact::Zero)
        return refineFact(std::move(out), lhs, NonZeroFact::NonZero);
      if (pred == llvm::CmpInst::ICMP_SGT && lf == NonZeroFact::Zero)
        return refineFact(std::move(out), rhs, NonZeroFact::NonZero);
      if (pred == llvm::CmpInst::ICMP_UGT && lf == NonZeroFact::Zero)
        return State(true); // 0 > unsigned x is impossible
      return out;
    case llvm::CmpInst::ICMP_SLT:
      if (rf == NonZeroFact::Zero || lf == NonZeroFact::Zero) {
        // x < 0 or 0 < y means x != 0 / y != 0
        if (rf == NonZeroFact::Zero)
          out = refineFact(std::move(out), lhs, NonZeroFact::NonZero);
        if (lf == NonZeroFact::Zero && !out.isBottom())
          out = refineFact(std::move(out), rhs, NonZeroFact::NonZero);
      }
      return out;
    case llvm::CmpInst::ICMP_ULT:
      if (rf == NonZeroFact::Zero)
        return State(true); // x <u 0 impossible
      if (lf == NonZeroFact::Zero)
        return refineFact(std::move(out), rhs, NonZeroFact::NonZero);
      return out;
    default:
      return out;
    }
  }

  static State refineForCondition(State out, const llvm::Value *cond,
                                  bool truthy) {
    if (out.isBottom() || !cond)
      return out;
    if (const auto *C = llvm::dyn_cast<llvm::ConstantInt>(cond))
      return ((!C->isZero()) == truthy) ? out : State(true);
    if (const auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(cond)) {
      out = refineForPredicate(std::move(out), *cmp, truthy);
      if (out.isBottom())
        return out;
    } else if (const auto *zext = llvm::dyn_cast<llvm::ZExtInst>(cond)) {
      if (zext->getSrcTy()->isIntegerTy(1)) {
        out = refineForCondition(std::move(out), zext->getOperand(0), truthy);
        if (out.isBottom())
          return out;
      }
    } else if (const auto *sext = llvm::dyn_cast<llvm::SExtInst>(cond)) {
      if (sext->getSrcTy()->isIntegerTy(1)) {
        out = refineForCondition(std::move(out), sext->getOperand(0), truthy);
        if (out.isBottom())
          return out;
      }
    }
    return refineFact(std::move(out), cond,
                      truthy ? NonZeroFact::NonZero : NonZeroFact::Zero);
  }

  static State refineForTakenEdge(const Transition &t, State out) {
    if (out.isBottom() || !t.source || t.stopBefore != nullptr ||
        !t.landsAtBlockEntry())
      return out;
    const llvm::Instruction *term = t.source->getTerminator();
    if (const auto *br = llvm::dyn_cast<llvm::BranchInst>(term)) {
      if (!br->isConditional())
        return out;
      if (br->getSuccessor(0) == br->getSuccessor(1))
        return br->getSuccessor(0) == t.target ? out : State(true);
      if (br->getSuccessor(0) == t.target)
        return refineForCondition(std::move(out), br->getCondition(), true);
      if (br->getSuccessor(1) == t.target)
        return refineForCondition(std::move(out), br->getCondition(), false);
      return State(true);
    }
    if (const auto *sw = llvm::dyn_cast<llvm::SwitchInst>(term)) {
      const llvm::Value *cond = sw->getCondition();
      const llvm::BasicBlock *target = t.target;
      if (!target)
        return out;
      if (sw->getDefaultDest() == target) {
        for (const auto &ch : sw->cases()) {
          if (ch.getCaseSuccessor() != target &&
              ch.getCaseValue()->isZero()) {
            return refineFact(std::move(out), cond, NonZeroFact::NonZero);
          }
        }
        return out;
      }
      bool hasCases = false;
      NonZeroFact acc = NonZeroFact::Top;
      for (const auto &ch : sw->cases()) {
        if (ch.getCaseSuccessor() != target)
          continue;
        NonZeroFact cf =
            ch.getCaseValue()->isZero() ? NonZeroFact::Zero : NonZeroFact::NonZero;
        if (!hasCases) {
          acc = cf;
          hasCases = true;
        } else {
          acc = joinFacts(acc, cf);
        }
      }
      if (hasCases && acc != NonZeroFact::Top)
        return refineFact(std::move(out), cond, acc);
    }
    return out;
  }

  static State applyIncomingPhis(const Transition &t, State out) {
    if (out.isBottom() || !t.source || !t.target || !t.landsAtBlockEntry())
      return out;
    std::vector<std::pair<const llvm::PHINode *, NonZeroFact>> updates;
    for (const llvm::Instruction &I : *t.target) {
      const auto *phi = llvm::dyn_cast<llvm::PHINode>(&I);
      if (!phi)
        break;
      const int idx =
          phi->getBasicBlockIndex(const_cast<llvm::BasicBlock *>(t.source));
      const llvm::Value *inc =
          idx >= 0 ? phi->getIncomingValue(static_cast<unsigned>(idx))
                   : nullptr;
      updates.emplace_back(phi, queryFact(out, inc));
    }
    for (const auto &u : updates)
      out.set(u.first, u.second);
    return out;
  }

  static NonZeroFact returnedFact(const llvm::Function &callee,
                                  const State &calleeSummary) {
    NonZeroFact result = NonZeroFact::Top;
    bool sawReturn = false;
    for (const llvm::BasicBlock &bb : callee) {
      const auto *ret = llvm::dyn_cast<llvm::ReturnInst>(bb.getTerminator());
      if (!ret || ret->getNumOperands() == 0)
        continue;
      const NonZeroFact f = queryFact(calleeSummary, ret->getReturnValue());
      result = sawReturn ? joinFacts(result, f) : f;
      sawReturn = true;
      if (result == NonZeroFact::Top)
        break;
    }
    return sawReturn ? result : NonZeroFact::Top;
  }
};

} // namespace sifa
} // namespace lotus
