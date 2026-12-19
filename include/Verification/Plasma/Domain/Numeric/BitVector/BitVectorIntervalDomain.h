//===-- Verification/Plasma/Domain/Numeric/BitVector/BitVectorIntervalDomain.h ------===//
//
// Bit-vector interval domain I from TR-1789.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/IR/ConstantRange.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Instructions.h"
#include "llvm/Support/raw_ostream.h"

#include "Verification/Plasma/Domain/Core/AbstractDomain.h"
#include "Verification/Plasma/Domain/Core/DomainTransform.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorDetail.h"
#include "Verification/Plasma/Domain/Primitives/Integer.h"
#include "Verification/Plasma/Domain/Primitives/IntervalValue.h"
#include "Verification/Plasma/Domain/Primitives/LinearConstraints.h"
#include "Verification/Plasma/Domain/Primitives/MachineInteger.h"
#include "Verification/Plasma/Support/Transition.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <tuple>
#include <utility>
#include <vector>

namespace lotus {
namespace plasma {

class BitVectorIntervalState {
public:
  using Map = std::map<const llvm::Value *, Interval>;
  using RangeMap = std::map<const llvm::Value *, llvm::ConstantRange>;
  BitVectorIntervalState() = default;
  explicit BitVectorIntervalState(bool bottom) : bottom_(bottom) {}
  bool isBottom() const { return bottom_; }
  bool operator==(const BitVectorIntervalState &other) const {
    return bottom_ == other.bottom_ && values_ == other.values_ &&
           ranges_ == other.ranges_;
  }
  bool operator!=(const BitVectorIntervalState &other) const {
    return !(*this == other);
  }
  void setBottom(bool bottom) {
    bottom_ = bottom;
    if (bottom_) {
      values_.clear();
      ranges_.clear();
    }
  }
  const Map &values() const { return values_; }
  Map &values() { return values_; }
  const RangeMap &ranges() const { return ranges_; }
  RangeMap &ranges() { return ranges_; }

  llvm::ConstantRange getRange(const llvm::Value *value) const {
    if (bottom_) {
      const unsigned w = value && value->getType()->isIntegerTy() &&
                                 value->getType()->getIntegerBitWidth() <= 64
                             ? value->getType()->getIntegerBitWidth()
                             : 1;
      return llvm::ConstantRange::getEmpty(w);
    }
    if (const auto *constant =
            llvm::dyn_cast_or_null<llvm::ConstantInt>(value)) {
      if (constant->getBitWidth() >= 1 && constant->getBitWidth() <= 64)
        return llvm::ConstantRange(constant->getValue());
    }
    auto it = ranges_.find(value);
    if (it != ranges_.end())
      return it->second;
    const unsigned width = value && value->getType()->isIntegerTy() &&
                                   value->getType()->getIntegerBitWidth() <= 64
                               ? value->getType()->getIntegerBitWidth()
                               : 1;
    return llvm::ConstantRange::getFull(width);
  }

  Interval get(const llvm::Value *value) const {
    if (bottom_)
      return Interval::bottom();
    if (const auto *constant =
            llvm::dyn_cast_or_null<llvm::ConstantInt>(value)) {
      if (constant->getBitWidth() <= 64) {
        const uint64_t raw = constant->getZExtValue();
        if (raw <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max()))
          return Interval::point(static_cast<int64_t>(raw));
        return machine_integer::unsignedRange(constant->getBitWidth());
      }
    }
    auto it = values_.find(value);
    if (it != values_.end())
      return it->second;
    return bitvector_detail::intervalForType(value);
  }

  void set(const llvm::Value *value, Interval interval) {
    if (!value || bottom_ || !value->getType()->isIntegerTy())
      return;
    const unsigned width = value->getType()->getIntegerBitWidth();
    if (!width || width > 64)
      return;
    interval = interval.intersect(bitvector_detail::intervalForType(value));
    if (interval.isBottom()) {
      setBottom(true);
      return;
    }
    setRange(value, bitvector_detail::toUnsignedRange(interval, width));
  }

  void setRange(const llvm::Value *value, llvm::ConstantRange range) {
    if (!value || bottom_)
      return;
    if (range.isEmptySet()) {
      setBottom(true);
      return;
    }
    if (llvm::isa<llvm::Constant>(value))
      return;
    if (range.isFullSet()) {
      ranges_.erase(value);
      values_.erase(value);
      return;
    }
    const Interval hull = bitvector_detail::fromUnsignedRange(range);
    ranges_.insert_or_assign(value, std::move(range));
    if (hull.isTop())
      values_.erase(value);
    else
      values_[value] = hull;
  }

  void forget(const llvm::Value *value) {
    if (!value)
      return;
    values_.erase(value);
    ranges_.erase(value);
  }

  void print(llvm::raw_ostream &out) const {
    if (bottom_) {
      out << "bottom\n";
      return;
    }
    out << "bit-vector intervals: " << ranges_.size() << "\n";
  }

private:
  bool bottom_ = false;
  Map values_;
  RangeMap ranges_;
};

class BitVectorIntervalDomain final
    : public AbstractDomain<Transition, BitVectorIntervalState> {
public:
  using State = BitVectorIntervalState;
  State top() const override { return State(false); }
  State bottom() const override { return State(true); }
  bool isBottom(const State &s) const override { return s.isBottom(); }
  bool isTop(const State &s) const override {
    return !s.isBottom() && s.values().empty() && s.ranges().empty();
  }
  bool leq(const State &a, const State &b) const override {
    if (a.isBottom())
      return true;
    if (b.isBottom())
      return false;
    std::set<const llvm::Value *> keys;
    for (const auto &entry : b.ranges())
      keys.insert(entry.first);
    for (const auto &entry : b.values())
      keys.insert(entry.first);
    for (const auto *value : keys) {
      if (!a.getRange(value).difference(b.getRange(value)).isEmptySet())
        return false;
    }
    return true;
  }
  State join(const State &a, const State &b) const override {
    if (a.isBottom())
      return b;
    if (b.isBottom())
      return a;
    State out;
    std::set<const llvm::Value *> keys;
    for (const auto &entry : a.ranges())
      keys.insert(entry.first);
    for (const auto &entry : b.ranges())
      keys.insert(entry.first);
    for (const auto *value : keys)
      out.setRange(value, a.getRange(value).unionWith(b.getRange(value)));
    return out;
  }
  State meet(const State &a, const State &b) const override {
    if (a.isBottom() || b.isBottom())
      return bottom();
    State out;
    std::set<const llvm::Value *> keys;
    for (const auto &entry : a.ranges())
      keys.insert(entry.first);
    for (const auto &entry : b.ranges())
      keys.insert(entry.first);
    for (const auto *value : keys) {
      out.setRange(value, a.getRange(value).intersectWith(b.getRange(value)));
      if (out.isBottom())
        return out;
    }
    return out;
  }
  bool supportsMeet() const override { return true; }

  /// Terminating bit-vector interval widening: unstable unsigned bounds jump
  /// directly to 0 / (2^w - 1) (or next threshold when provided), guaranteeing
  /// convergence in O(1) widening steps per variable even on 64-bit loops.
  static llvm::ConstantRange
  widenRange(const llvm::ConstantRange &prev, const llvm::ConstantRange &next,
             const std::vector<int64_t> &thresholds = {}) {
    const unsigned w = prev.getBitWidth();
    if (prev.isEmptySet())
      return next;
    if (next.isEmptySet())
      return prev;
    const llvm::ConstantRange u = prev.unionWith(next);
    if (u == prev || prev.isFullSet())
      return prev;
    if (u.isFullSet() || prev.isWrappedSet() || u.isWrappedSet())
      return llvm::ConstantRange::getFull(w);

    const uint64_t prevLo = prev.getUnsignedMin().getZExtValue();
    const uint64_t prevHi = prev.getUnsignedMax().getZExtValue();
    const uint64_t uLo = u.getUnsignedMin().getZExtValue();
    const uint64_t uHi = u.getUnsignedMax().getZExtValue();
    const uint64_t maxU = bitvector_detail::bitMask(w);

    uint64_t newLo = prevLo;
    if (uLo < prevLo) {
      newLo = 0;
      for (int64_t t : thresholds) {
        if (t >= 0) {
          const uint64_t ut = static_cast<uint64_t>(t);
          if (ut <= uLo && ut > newLo)
            newLo = ut;
        }
      }
    }
    uint64_t newHi = prevHi;
    if (uHi > prevHi) {
      newHi = maxU;
      for (int64_t t : thresholds) {
        if (t >= 0) {
          const uint64_t ut = static_cast<uint64_t>(t);
          if (ut <= maxU && ut >= uHi && ut < newHi)
            newHi = ut;
        }
      }
    }
    if (newLo == 0 && newHi == maxU)
      return llvm::ConstantRange::getFull(w);
    return llvm::ConstantRange::getNonEmpty(
        llvm::APInt(w, newLo),
        newHi == maxU ? llvm::APInt::getNullValue(w) : llvm::APInt(w, newHi + 1));
  }

  State widen(const State &a, const State &b) const override {
    if (a.isBottom())
      return b;
    if (b.isBottom())
      return a;
    State out;
    std::set<const llvm::Value *> keys;
    for (const auto &entry : a.ranges())
      keys.insert(entry.first);
    for (const auto &entry : b.ranges())
      keys.insert(entry.first);
    for (const auto *value : keys)
      out.setRange(value, widenRange(a.getRange(value), b.getRange(value)));
    return out;
  }
  State
  widenWithThresholds(const State &a, const State &b,
                      const std::vector<int64_t> &thresholds) const override {
    if (a.isBottom())
      return b;
    if (b.isBottom())
      return a;
    State out;
    std::set<const llvm::Value *> keys;
    for (const auto &entry : a.ranges())
      keys.insert(entry.first);
    for (const auto &entry : b.ranges())
      keys.insert(entry.first);
    for (const auto *value : keys)
      out.setRange(
          value, widenRange(a.getRange(value), b.getRange(value), thresholds));
    return out;
  }
  State narrow(const State &a, const State &b) const override {
    return meet(a, b);
  }
  bool supportsNarrowing() const override { return true; }

  State post(const Transition &transition, const State &input) const override {
    if (input.isBottom() || transition.kind != TransitionKind::Edge ||
        !transition.source)
      return input;
    State out = input;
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
      if (instruction.getType()->isIntegerTy()) {
        // Query wrapped ConstantRanges directly (not the unwrapped Interval
        // hull) and forget any instruction whose transfer is unhandled so
        // stale loop values never persist.
        auto range = bitvector_detail::transferUnsignedConstantRange(
            instruction, [&](const llvm::Value *v) { return out.getRange(v); },
            /*assumeNoUBFlags=*/false);
        if (range)
          out.setRange(&instruction, *range);
        else
          out.forget(&instruction);
        if (out.isBottom())
          return out;
      }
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
          if (rv && !bitvector_detail::isUndefOrPoison(rv) &&
              rv->getType()->isIntegerTy() &&
              rv->getType()->getIntegerBitWidth() <= 64) {
            out.setRange(retSlot, out.getRange(rv));
          }
        }
      }
    }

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
        if (cond && cond->getType()->isIntegerTy() &&
            cond->getType()->getIntegerBitWidth() <= 64) {
          const unsigned cw = cond->getType()->getIntegerBitWidth();
          const bool hitsDefault = sw->getDefaultDest() == transition.target;
          llvm::ConstantRange allowed = llvm::ConstantRange::getEmpty(cw);
          if (hitsDefault) {
            allowed = out.getRange(cond);
            for (const auto &c : sw->cases()) {
              if (c.getCaseSuccessor() != transition.target) {
                const llvm::ConstantRange excl =
                    llvm::ConstantRange::makeExactICmpRegion(
                        llvm::CmpInst::ICMP_NE,
                        c.getCaseValue()->getValue().zextOrTrunc(cw));
                allowed = allowed.intersectWith(excl);
              }
            }
          } else {
            for (const auto &c : sw->cases()) {
              if (c.getCaseSuccessor() == transition.target) {
                allowed = allowed.unionWith(llvm::ConstantRange(
                    c.getCaseValue()->getValue().zextOrTrunc(cw)));
              }
            }
          }
          if (bitvector_detail::isUndefOrPoison(cond)) {
            if (!hitsDefault && allowed.isEmptySet())
              return bottom();
          } else {
            out.setRange(cond, out.getRange(cond).intersectWith(allowed));
          }
        }
      }
      if (out.isBottom())
        return out;

      // Apply simultaneous incoming PHIs in `transition.target`.
      if (transition.landsAtBlockEntry()) {
        std::vector<std::pair<const llvm::PHINode *, llvm::ConstantRange>>
            updates;
        for (const llvm::PHINode &phi : transition.target->phis()) {
          if (!phi.getType()->isIntegerTy() ||
              phi.getType()->getIntegerBitWidth() > 64)
            continue;
          const unsigned pw = phi.getType()->getIntegerBitWidth();
          const llvm::Value *incoming =
              phi.getIncomingValueForBlock(transition.source);
          if (!incoming || bitvector_detail::isUndefOrPoison(incoming))
            updates.emplace_back(&phi, llvm::ConstantRange::getFull(pw));
          else
            updates.emplace_back(&phi, out.getRange(incoming));
        }
        for (auto &kv : updates) {
          out.setRange(kv.first, std::move(kv.second));
          if (out.isBottom())
            return out;
        }
      }
    }
    return out;
  }

  State postCall(const Transition &transition,
                 const State &caller) const override {
    if (caller.isBottom())
      return bottom();
    State callee = top();
    if (transition.call && transition.callee) {
      unsigned idx = 0;
      for (const llvm::Argument &arg : transition.callee->args()) {
        if (idx >= transition.call->arg_size())
          break;
        const llvm::Value *actual = transition.call->getArgOperand(idx++);
        if (!actual || bitvector_detail::isUndefOrPoison(actual))
          continue;
        if (arg.getType()->isIntegerTy() &&
            arg.getType()->getIntegerBitWidth() <= 64 &&
            actual->getType() == arg.getType()) {
          callee.setRange(&arg, caller.getRange(actual));
          if (callee.isBottom())
            return callee;
        }
      }
    }
    return callee;
  }

  State postReturn(const Transition &transition, const State &caller,
                   const State &summary) const override {
    if (caller.isBottom() || summary.isBottom())
      return bottom();
    State out = caller;
    if (transition.call && !transition.call->getType()->isVoidTy()) {
      out.forget(transition.call);
      if (transition.callee && transition.call->getType()->isIntegerTy() &&
          transition.call->getType()->getIntegerBitWidth() <= 64) {
        const llvm::Value *retSlot = &transition.callee->getEntryBlock();
        auto it = summary.ranges().find(retSlot);
        if (it != summary.ranges().end() &&
            it->second.getBitWidth() ==
                transition.call->getType()->getIntegerBitWidth()) {
          out.setRange(transition.call, it->second);
        }
      }
    }
    return out;
  }

  bool supportsForget() const override { return true; }
  State
  forgetVars(State s,
             const std::vector<const llvm::Value *> &values) const override {
    for (const auto *value : values)
      s.forget(value);
    return s;
  }
  bool supportsProject() const override { return true; }
  State projectVars(State s,
                    const std::set<const llvm::Value *> &keep) const override {
    for (auto it = s.values().begin(); it != s.values().end();) {
      if (!keep.count(it->first))
        it = s.values().erase(it);
      else
        ++it;
    }
    for (auto it = s.ranges().begin(); it != s.ranges().end();) {
      if (!keep.count(it->first))
        it = s.ranges().erase(it);
      else
        ++it;
    }
    return s;
  }
  bool supportsRename() const override { return true; }
  State renameVars(State s,
                   const std::map<const llvm::Value *, const llvm::Value *>
                       &names) const override {
    if (s.isBottom())
      return s;
    State out;
    for (const auto &entry : s.ranges()) {
      auto it = names.find(entry.first);
      const llvm::Value *target = it == names.end() ? entry.first : it->second;
      out.setRange(target, out.getRange(target).intersectWith(entry.second));
      if (out.isBottom())
        return out;
    }
    return out;
  }
  State expandVar(State s, const llvm::Value *var,
                  const llvm::Value *newVar) const override {
    if (s.isBottom() || !var || !newVar || var == newVar)
      return s;
    s.forget(newVar);
    auto it = s.ranges().find(var);
    if (it != s.ranges().end())
      s.setRange(newVar, it->second);
    return s;
  }
  bool supportsExpand() const override { return true; }

  /// Refine both operands of an integer `ICmpInst` across all 10 signed and
  /// unsigned predicates using LLVM's exact `ConstantRange::makeAllowedICmpRegion`.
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
      if (condition->getType()->isIntegerTy(1)) {
        State out = input;
        out.setRange(condition,
                     out.getRange(condition).intersectWith(llvm::ConstantRange(
                         llvm::APInt(1, truthy ? 1 : 0))));
        return out;
      }
      return input;
    }
    const llvm::Value *lhs = cmp->getOperand(0);
    const llvm::Value *rhs = cmp->getOperand(1);
    if (bitvector_detail::isUndefOrPoison(lhs) ||
        bitvector_detail::isUndefOrPoison(rhs))
      return input;
    if (!lhs->getType()->isIntegerTy() ||
        lhs->getType()->getIntegerBitWidth() > 64)
      return input;

    State out = input;
    const auto pred =
        truthy ? cmp->getPredicate()
               : llvm::ICmpInst::getInversePredicate(cmp->getPredicate());
    if (lhs == rhs && !bitvector_detail::isUndefOrPoison(lhs)) {
      const bool holds =
          pred == llvm::CmpInst::ICMP_EQ || pred == llvm::CmpInst::ICMP_SLE ||
          pred == llvm::CmpInst::ICMP_SGE || pred == llvm::CmpInst::ICMP_ULE ||
          pred == llvm::CmpInst::ICMP_UGE;
      return holds ? input : bottom();
    }
    const auto swappedPred = llvm::ICmpInst::getSwappedPredicate(pred);

    const llvm::ConstantRange lRange = out.getRange(lhs);
    const llvm::ConstantRange rRange = out.getRange(rhs);
    if (lRange.isEmptySet() || rRange.isEmptySet())
      return bottom();

    const llvm::ConstantRange newL =
        lRange.intersectWith(llvm::ConstantRange::makeAllowedICmpRegion(
            pred, rRange));
    const llvm::ConstantRange newR =
        rRange.intersectWith(llvm::ConstantRange::makeAllowedICmpRegion(
            swappedPred, lRange));
    if (newL.isEmptySet() || newR.isEmptySet())
      return bottom();
    if (!llvm::isa<llvm::Constant>(lhs))
      out.setRange(lhs, newL);
    if (!llvm::isa<llvm::Constant>(rhs))
      out.setRange(rhs, newR);
    return out;
  }

  static Interval queryInterval(const State &s, const llvm::Value *value) {
    return s.get(value);
  }
  static llvm::ConstantRange queryRange(const State &s,
                                        const llvm::Value *value) {
    return s.getRange(value);
  }
  static std::vector<const llvm::Value *> trackedVariables(const State &s) {
    std::vector<const llvm::Value *> out;
    for (const auto &entry : s.ranges())
      out.push_back(entry.first);
    for (const auto &entry : s.values())
      out.push_back(entry.first);
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
  }
};

using I = BitVectorIntervalDomain;

} // namespace plasma
} // namespace lotus
