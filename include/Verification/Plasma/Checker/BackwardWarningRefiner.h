//===-- Verification/Plasma/Checker/BackwardWarningRefiner.h ----------------===//
//
// Shared backward-refinement helper templates used only by the Basic and
// Relational property-checker domain TUs (kept out of PropertyChecker.cpp and
// PropertyCheckerProductDomains.cpp to avoid parsing BackwardTransfer.h there).
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Verification/Plasma/Checker/NativePropertyRunner.h"

#include "Verification/Plasma/Domain/Core/BackwardTransfer.h"
#include "Verification/SymAbsAI/Core/Integration/Checks.h"

#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/ConstantRange.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/InstrTypes.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>

namespace lotus {
namespace plasma {
namespace detail {

template <typename DomainT>
void refineVarZeroForBackward(typename DomainT::State &state,
                              const llvm::Value *v, unsigned bw) {
  if (!v || bw == 0 || bw > 64)
    return;
  if (const auto *CI = llvm::dyn_cast<llvm::ConstantInt>(v)) {
    if (!CI->isZero())
      state.setBottom(true);
    return;
  }
  if constexpr (std::is_same_v<DomainT, IntervalDomain> ||
                std::is_same_v<DomainT, OctagonDomain> ||
                std::is_same_v<DomainT, ZoneDomain>) {
    DomainT::refineInterval(state, v, Interval::point(0));
  } else if constexpr (std::is_same_v<DomainT, SplitWrappedIntervalDomain>) {
    SplitWrappedIntervalDomain::refineSplitWrapped(
        state, v, SplitWrappedInterval::point(0, bw));
  } else if constexpr (std::is_same_v<DomainT, WrappedIntervalDomain>) {
    const WrappedInterval cur = WrappedIntervalDomain::queryWrapped(state, v);
    const WrappedInterval met = cur.meet(WrappedInterval::point(0, bw));
    if (met.isBottom())
      state.setBottom(true);
    else if (!llvm::isa<llvm::Constant>(v))
      state.set(v, met);
  } else if constexpr (std::is_same_v<DomainT, KnownBitsDomain>) {
    KnownBitsDomain::refineKnownBits(
        state, v, KnownBitsValue::constant(llvm::APInt(bw, 0)));
  } else if constexpr (std::is_same_v<DomainT, CongruenceDomain>) {
    const Congruence cur = CongruenceDomain::queryCongruence(state, v);
    const Congruence met = cur.meet(Congruence::constant(0));
    if (met.isBottom())
      state.setBottom(true);
    else if (!llvm::isa<llvm::Constant>(v))
      state.set(v, met);
  }
}

template <typename DomainT>
void refineVarShiftNegForBackward(typename DomainT::State &state,
                                  const llvm::Value *v, unsigned bw) {
  if (!v || bw == 0 || bw > 64)
    return;
  if (const auto *CI = llvm::dyn_cast<llvm::ConstantInt>(v)) {
    const bool neg = (bw == 1) ? !CI->isZero() : (CI->getSExtValue() < 0);
    if (!neg)
      state.setBottom(true);
    return;
  }
  if constexpr (std::is_same_v<DomainT, IntervalDomain> ||
                std::is_same_v<DomainT, OctagonDomain> ||
                std::is_same_v<DomainT, ZoneDomain>) {
    DomainT::refineInterval(state, v,
                            Interval{std::nullopt, int64_t{-1}, false});
  } else if constexpr (std::is_same_v<DomainT, SplitWrappedIntervalDomain>) {
    const SplitWrappedInterval negSW =
        (bw == 1) ? SplitWrappedInterval::point(1, 1)
                  : SplitWrappedInterval::fromSignedRange(
                        SplitWrappedInterval::minSigned(bw), -1, bw);
    SplitWrappedIntervalDomain::refineSplitWrapped(state, v, negSW);
  } else if constexpr (std::is_same_v<DomainT, WrappedIntervalDomain>) {
    const WrappedInterval negWI =
        (bw == 1)
            ? WrappedInterval::point(1, 1)
            : WrappedInterval::makeRange(uint64_t{1} << (bw - 1),
                                         WrappedInterval::maskForWidth(bw), bw);
    const WrappedInterval cur = WrappedIntervalDomain::queryWrapped(state, v);
    const WrappedInterval met = cur.meet(negWI);
    if (met.isBottom())
      state.setBottom(true);
    else if (!llvm::isa<llvm::Constant>(v))
      state.set(v, met);
  } else if constexpr (std::is_same_v<DomainT, KnownBitsDomain>) {
    if (bw == 1) {
      KnownBitsDomain::refineKnownBits(
          state, v, KnownBitsValue::constant(llvm::APInt(1, 1)));
    } else {
      llvm::KnownBits kb(bw);
      kb.One.setSignBit();
      KnownBitsDomain::refineKnownBits(
          state, v, KnownBitsValue::fromKnownBits(std::move(kb)));
    }
  } else if constexpr (std::is_same_v<DomainT, CongruenceDomain>) {
    if (bw == 1) {
      const Congruence cur = CongruenceDomain::queryCongruence(state, v);
      const Congruence met = cur.meet(Congruence::constant(1));
      if (met.isBottom())
        state.setBottom(true);
      else if (!llvm::isa<llvm::Constant>(v))
        state.set(v, met);
    }
  }
}

template <typename DomainT>
void refineVarShiftGeBwForBackward(typename DomainT::State &state,
                                   const llvm::Value *v, unsigned bw) {
  if (!v || bw == 0 || bw > 64)
    return;
  if (const auto *CI = llvm::dyn_cast<llvm::ConstantInt>(v)) {
    const int64_t sval = (bw == 1) ? static_cast<int64_t>(CI->getZExtValue())
                                   : CI->getSExtValue();
    if (sval < static_cast<int64_t>(bw))
      state.setBottom(true);
    return;
  }
  if constexpr (std::is_same_v<DomainT, IntervalDomain> ||
                std::is_same_v<DomainT, OctagonDomain> ||
                std::is_same_v<DomainT, ZoneDomain>) {
    DomainT::refineInterval(
        state, v, Interval{static_cast<int64_t>(bw), std::nullopt, false});
  } else if constexpr (std::is_same_v<DomainT, SplitWrappedIntervalDomain>) {
    if (bw == 1) {
      SplitWrappedIntervalDomain::refineSplitWrapped(
          state, v, SplitWrappedInterval::point(1, 1));
    } else if (bw == 2) {
      // All invalid i2 shift amounts ({2, 3}) are negative in signed i2 and
      // already covered by the `< 0` disjunct.
      state.setBottom(true);
    } else {
      const SplitWrappedInterval geSW = SplitWrappedInterval::fromSignedRange(
          static_cast<int64_t>(bw), SplitWrappedInterval::maxSigned(bw), bw);
      SplitWrappedIntervalDomain::refineSplitWrapped(state, v, geSW);
    }
  } else if constexpr (std::is_same_v<DomainT, WrappedIntervalDomain>) {
    if (bw == 1) {
      const WrappedInterval cur = WrappedIntervalDomain::queryWrapped(state, v);
      const WrappedInterval met = cur.meet(WrappedInterval::point(1, 1));
      if (met.isBottom())
        state.setBottom(true);
      else if (!llvm::isa<llvm::Constant>(v))
        state.set(v, met);
    } else if (bw == 2) {
      state.setBottom(true);
    } else {
      const WrappedInterval geWI = WrappedInterval::makeRange(
          static_cast<uint64_t>(bw), (uint64_t{1} << (bw - 1)) - 1, bw);
      const WrappedInterval cur = WrappedIntervalDomain::queryWrapped(state, v);
      const WrappedInterval met = cur.meet(geWI);
      if (met.isBottom())
        state.setBottom(true);
      else if (!llvm::isa<llvm::Constant>(v))
        state.set(v, met);
    }
  } else if constexpr (std::is_same_v<DomainT, KnownBitsDomain>) {
    if (bw == 1) {
      KnownBitsDomain::refineKnownBits(
          state, v, KnownBitsValue::constant(llvm::APInt(1, 1)));
    } else if (bw == 2) {
      state.setBottom(true);
    } else {
      const llvm::ConstantRange cr(llvm::APInt(bw, bw),
                                   llvm::APInt::getSignedMinValue(bw));
      KnownBitsDomain::refineKnownBits(state, v,
                                       KnownBitsValue::fromConstantRange(cr));
    }
  } else if constexpr (std::is_same_v<DomainT, CongruenceDomain>) {
    if (bw == 1) {
      const Congruence cur = CongruenceDomain::queryCongruence(state, v);
      const Congruence met = cur.meet(Congruence::constant(1));
      if (met.isBottom())
        state.setBottom(true);
      else if (!llvm::isa<llvm::Constant>(v))
        state.set(v, met);
    }
  }
}

template <typename DomainT>
std::optional<std::vector<typename DomainT::State>>
buildViolatingPostStates(const DomainT &dom,
                         const typename DomainT::State &preCheckState,
                         const llvm::Instruction &checkInst,
                         PropertyKind kind) {
  using State = typename DomainT::State;
  if (dom.isBottom(preCheckState))
    return std::vector<State>{};

  if (kind == PropertyKind::DivisionByZero) {
    if (checkInst.getNumOperands() < 2)
      return std::nullopt;
    const llvm::Value *divisor = checkInst.getOperand(1);
    if (!divisor || !divisor->getType()->isIntegerTy())
      return std::nullopt;
    const unsigned bw = divisor->getType()->getIntegerBitWidth();
    if (bw == 0 || bw > 64)
      return std::nullopt;
    State bad = preCheckState;
    refineVarZeroForBackward<DomainT>(bad, divisor, bw);
    return std::vector<State>{std::move(bad)};
  }

  if (kind == PropertyKind::Assertion) {
    const auto *CB = llvm::dyn_cast<llvm::CallBase>(&checkInst);
    if (!CB || CB->arg_size() < 1)
      return std::nullopt;
    const llvm::Function *callee = symabs_ai::getDirectCalledFunction(*CB);
    if (!callee || !isPredicateAssertName(callee->getName()))
      return std::nullopt;
    const llvm::Value *cond = CB->getArgOperand(0);
    if (!cond || !cond->getType()->isIntegerTy())
      return std::nullopt;
    const unsigned bw = cond->getType()->getIntegerBitWidth();
    if (bw == 0 || bw > 64)
      return std::nullopt;
    State bad = dom.assumeCondition(preCheckState, cond, false);
    if (!dom.isBottom(bad))
      refineVarZeroForBackward<DomainT>(bad, cond, bw);
    return std::vector<State>{std::move(bad)};
  }

  if (kind == PropertyKind::ShiftOutOfBounds) {
    if (checkInst.getNumOperands() < 2)
      return std::nullopt;
    const llvm::Value *amt = checkInst.getOperand(1);
    if (!amt || !amt->getType()->isIntegerTy())
      return std::nullopt;
    const unsigned bw = amt->getType()->getIntegerBitWidth();
    if (bw == 0 || bw > 64)
      return std::nullopt;
    State badNeg = preCheckState;
    refineVarShiftNegForBackward<DomainT>(badNeg, amt, bw);
    State badGeBw = preCheckState;
    refineVarShiftGeBwForBackward<DomainT>(badGeBw, amt, bw);
    return std::vector<State>{std::move(badNeg), std::move(badGeBw)};
  }

  return std::nullopt;
}

template <typename DomainT>
bool tryRefuteSingleDisjunctBackward(
    const llvm::Function &F, llvm::BasicBlock *checkBB,
    const llvm::Instruction &checkInst, const DomainT &dom,
    const typename DomainT::State &blockEntry,
    const typename DomainT::State &badAtCheck,
    llvm::function_ref<bool(const llvm::BasicBlock *, typename DomainT::State &)>
        lookupPredEntry,
    unsigned maxDepth) {
  using State = typename DomainT::State;
  if (dom.isBottom(badAtCheck) || dom.isBottom(blockEntry))
    return true;

  BackwardTransfer<DomainT> bt(dom);
  const llvm::Instruction *firstNonPhi = &*checkBB->getFirstNonPHI();
  const Transition segTrans =
      Transition::makeEdge(0, checkBB, checkBB, 0, 1, firstNonPhi, &checkInst);
  State curAtEntry = bt.backwardPost(segTrans, blockEntry, badAtCheck);
  if (dom.isBottom(curAtEntry))
    return true;

  if (checkBB == &F.getEntryBlock() || maxDepth == 0)
    return false;

  struct WorkItem {
    llvm::BasicBlock *bb = nullptr;
    State postAtEntry;
    unsigned depth = 0;
    llvm::SmallVector<const llvm::BasicBlock *, 8> path;
  };

  std::deque<WorkItem> worklist;
  WorkItem root;
  root.bb = checkBB;
  root.postAtEntry = std::move(curAtEntry);
  root.depth = 0;
  root.path.push_back(checkBB);
  worklist.push_back(std::move(root));

  constexpr std::size_t kMaxWorkSteps = 64;
  std::size_t steps = 0;

  while (!worklist.empty()) {
    WorkItem item = std::move(worklist.front());
    worklist.pop_front();

    if (++steps > kMaxWorkSteps)
      return false;
    if (item.bb == &F.getEntryBlock() || item.depth >= maxDepth)
      return false;

    for (llvm::BasicBlock *pred : llvm::predecessors(item.bb)) {
      if (!pred)
        return false;
      State predEntry = dom.bottom();
      if (!lookupPredEntry(pred, predEntry))
        return false; // Unmodeled predecessor: conservatively refuse to refute.
      if (dom.isBottom(predEntry))
        continue; // Dead predecessor path.

      // Avoid cycles unsoundly dropping loop iterations: if pred is already
      // on the current backward path, conservatively refuse to refute.
      if (std::find(item.path.begin(), item.path.end(), pred) !=
          item.path.end()) {
        return false;
      }

      const Transition edgeT = Transition::makeEdge(0, pred, item.bb, 0, 0);
      State backAtPredEntry =
          bt.backwardPost(edgeT, predEntry, item.postAtEntry);
      if (dom.isBottom(backAtPredEntry))
        continue; // Predecessor path refuted.

      if (pred == &F.getEntryBlock() || item.depth + 1 >= maxDepth)
        return false;

      WorkItem nextItem;
      nextItem.bb = pred;
      nextItem.postAtEntry = std::move(backAtPredEntry);
      nextItem.depth = item.depth + 1;
      nextItem.path = item.path;
      nextItem.path.push_back(pred);
      worklist.push_back(std::move(nextItem));
    }
  }
  return true;
}

template <typename DomainT>
bool tryRefuteBaseDomainBackward(
    const llvm::Function &F, llvm::BasicBlock *checkBB,
    const llvm::Instruction &checkInst, PropertyKind kind, const DomainT &dom,
    const typename DomainT::State &blockEntry,
    const typename DomainT::State &preCheckState,
    llvm::function_ref<bool(const llvm::BasicBlock *, typename DomainT::State &)>
        lookupPredEntry,
    unsigned maxDepth) {
  auto disjuncts = buildViolatingPostStates(dom, preCheckState, checkInst, kind);
  if (!disjuncts.has_value())
    return false;
  for (const auto &bad : *disjuncts) {
    if (!tryRefuteSingleDisjunctBackward(F, checkBB, checkInst, dom, blockEntry,
                                         bad, lookupPredEntry, maxDepth)) {
      return false;
    }
  }
  return true;
}

} // namespace detail
} // namespace plasma
} // namespace lotus
