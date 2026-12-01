//===-- Verification/Sifa/Domain/IntervalDomain.h
//--------------------------===//
//
// Interval domain for Sifa
//
// State: map from LLVM Value* to [lo, hi]. Join = interval hull, widen =
// standard. post(Edge): applies instruction-level transfer over the source
// block (sound over-approximation). Implementation in IntervalDomain.cpp.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Verification/Sifa/BlockTransferPolicy.h"
#include "Verification/Sifa/Cfg/Transition.h"
#include "Verification/Sifa/Domain/Core/AbstractDomain.h"
#include "Verification/Sifa/Domain/Primitives/IntervalValue.h"
#include "Verification/Sifa/Domain/Primitives/PointerAbstractValue.h"
#include "Verification/Sifa/HeapRegionOracle.h"
#include "Verification/Sifa/RegionMemoryMap.h"

namespace llvm {
class Module;
class raw_ostream;
} // namespace llvm
namespace lotus {
class AliasAnalysisWrapper;
} // namespace lotus
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Value.h"

#include <algorithm>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <unordered_map>

namespace lotus {
namespace sifa {

/// Interval state: map from Value* to Interval (registers) + optional region
/// memory (region -> Interval for Load/Store) + first-class pointer tracking.
class IntervalState {
public:
  IntervalState() = default;
  explicit IntervalState(bool isBot) : isBottom_(isBot) {}

  bool isBottom() const { return isBottom_; }
  void setBottom(bool b) {
    isBottom_ = b;
    if (isBottom_) {
      intervals_.clear();
      memory_.clear();
      regionMemory_.clear();
      pointers_.clear();
      pointerRegionMemory_.clear();
      zeroInitRegions_.clear();
    }
  }

  std::optional<Interval> get(const llvm::Value *v) const {
    auto it = intervals_.find(v);
    if (it == intervals_.end())
      return std::nullopt;
    return it->second;
  }
  void set(const llvm::Value *v, Interval i) {
    if (!v || isBottom_)
      return;
    if (i.isBottom()) {
      setBottom(true);
      return;
    }
    if (i.isTop())
      intervals_.erase(v);
    else
      intervals_[v] = std::move(i);
  }
  const std::unordered_map<const llvm::Value *, Interval> &intervals() const {
    return intervals_;
  }

  /// Region memory (allocas, globals). Used when alias analysis is set.
  std::optional<Interval> getMemory(const llvm::Value *region) const {
    auto it = memory_.find(region);
    if (it == memory_.end())
      return std::nullopt;
    return it->second;
  }
  void setMemory(const llvm::Value *region, Interval i) {
    if (!region || isBottom_)
      return;
    if (i.isBottom()) {
      setBottom(true);
      return;
    }
    if (i.isTop())
      memory_.erase(region);
    else
      memory_[region] = std::move(i);
  }
  const std::unordered_map<const llvm::Value *, Interval> &memory() const {
    return memory_;
  }
  void clearMemory() { memory_.clear(); }

  using RegionMap = RegionMemoryMap<Interval, IntervalRegionOps>;
  RegionMap &regionMemory() { return regionMemory_; }
  const RegionMap &regionMemory() const { return regionMemory_; }
  using PointerRegionMap =
      RegionMemoryMap<PointerAbstractValue, PointerRegionOps>;
  PointerRegionMap &pointerRegionMemory() { return pointerRegionMemory_; }
  const PointerRegionMap &pointerRegionMemory() const {
    return pointerRegionMemory_;
  }
  std::optional<PointerAbstractValue> getPointer(const llvm::Value *v) const {
    auto it = pointers_.find(v);
    if (it == pointers_.end())
      return std::nullopt;
    return it->second;
  }
  void setPointer(const llvm::Value *v, PointerAbstractValue p) {
    if (!v || isBottom_)
      return;
    if (p.isBottom()) {
      setBottom(true);
      return;
    }
    if (p.isTop())
      pointers_.erase(v);
    else
      pointers_[v] = std::move(p);
  }
  std::unordered_map<const llvm::Value *, PointerAbstractValue> &pointers() {
    return pointers_;
  }
  const std::unordered_map<const llvm::Value *, PointerAbstractValue> &
  pointers() const {
    return pointers_;
  }
  std::set<uint32_t> &zeroInitRegions() { return zeroInitRegions_; }
  const std::set<uint32_t> &zeroInitRegions() const { return zeroInitRegions_; }
  void clearRegionMemory() {
    regionMemory_.clear();
    pointerRegionMemory_.clear();
    zeroInitRegions_.clear();
  }

  bool operator==(const IntervalState &o) const {
    if (isBottom_ != o.isBottom_)
      return false;
    if (isBottom_)
      return true;
    return intervals_ == o.intervals_ && memory_ == o.memory_ &&
           regionMemory_ == o.regionMemory_ && pointers_ == o.pointers_ &&
           pointerRegionMemory_ == o.pointerRegionMemory_ &&
           zeroInitRegions_ == o.zeroInitRegions_;
  }

  /// Print the state to an output stream.
  void print(llvm::raw_ostream &out) const;

private:
  bool isBottom_ = false;
  std::unordered_map<const llvm::Value *, Interval> intervals_;
  std::unordered_map<const llvm::Value *, Interval> memory_;
  RegionMap regionMemory_;
  std::unordered_map<const llvm::Value *, PointerAbstractValue> pointers_;
  PointerRegionMap pointerRegionMemory_;
  std::set<uint32_t> zeroInitRegions_;
};

/// Interval domain implementing AbstractDomain<Transition, IntervalState>.
/// post(Edge) applies real block transfer (instruction semantics) for
/// soundness. When BlockTransferPolicy is set and marks a block as block-wise,
/// post(Edge) uses a fast havoc transfer for that block (less precise, faster).
class IntervalDomain final : public AbstractDomain<Transition, IntervalState> {
public:
  using State = IntervalState;
  static std::vector<const llvm::Value *> trackedVariables(const State &state) {
    std::vector<const llvm::Value *> result;
    for (const auto &entry : state.intervals())
      result.push_back(entry.first);
    return result;
  }

  IntervalDomain() = default;
  explicit IntervalDomain(const BlockTransferPolicy *policy)
      : blockTransferPolicy_(policy) {}
  /// When \p aliasAnalysis is non-null, Load/Store use region-based memory
  /// (IKOS/CLAM style).
  IntervalDomain(const BlockTransferPolicy *policy,
                 class lotus::AliasAnalysisWrapper *aliasAnalysis)
      : blockTransferPolicy_(policy), aliasAnalysis_(aliasAnalysis) {}
  IntervalDomain(const BlockTransferPolicy *policy,
                 class lotus::AliasAnalysisWrapper *aliasAnalysis,
                 const HeapRegionOracle *oracle)
      : blockTransferPolicy_(policy), aliasAnalysis_(aliasAnalysis),
        oracle_(oracle) {}

  void setBlockTransferPolicy(const BlockTransferPolicy *policy) {
    blockTransferPolicy_ = policy;
  }
  const BlockTransferPolicy *getBlockTransferPolicy() const {
    return blockTransferPolicy_;
  }
  void setAliasAnalysis(lotus::AliasAnalysisWrapper *aa) {
    aliasAnalysis_ = aa;
    ownedOracle_.reset();
    ownedOracleModule_ = nullptr;
  }
  lotus::AliasAnalysisWrapper *getAliasAnalysis() const {
    return aliasAnalysis_;
  }
  void setRegionOracle(const HeapRegionOracle *oracle) { oracle_ = oracle; }
  const HeapRegionOracle *getRegionOracle() const { return oracle_; }
  const HeapRegionOracle *resolveOracle(const llvm::Module *M) const;

  /// Apply transfer for all non-terminator instructions in \p bb (sound
  /// over-approximation). Implemented in IntervalDomain.cpp.
  State applyBlockTransfer(llvm::BasicBlock *bb, const State &in) const;
  State applyBlockTransfer(llvm::BasicBlock *bb, const State &in,
                           const llvm::Instruction *segmentStart,
                           const llvm::Instruction *stopBefore) const;
  /// Block-wise fast path: havoc all values defined in \p bb (sound, less
  /// precise).
  State applyBlockWiseHavoc(llvm::BasicBlock *bb, const State &in) const;
  State applyBlockWiseHavoc(llvm::BasicBlock *bb, const State &in,
                            const llvm::Instruction *segmentStart,
                            const llvm::Instruction *stopBefore) const;

  State top() const override { return State(false); }
  State bottom() const override {
    State s(true);
    return s;
  }
  bool isBottom(const State &s) const override { return s.isBottom(); }

  static bool intervalLeq(const Interval &ia, const Interval &ib) {
    if (ia.isBottom())
      return true;
    if (ib.isBottom())
      return false;
    if (ib.lo.has_value() && (!ia.lo.has_value() || *ia.lo < *ib.lo))
      return false;
    if (ib.hi.has_value() && (!ia.hi.has_value() || *ia.hi > *ib.hi))
      return false;
    return true;
  }

  bool leq(const State &a, const State &b) const override {
    if (a.isBottom())
      return true;
    if (b.isBottom())
      return false;
    for (const auto &kv : b.intervals()) {
      const Interval ia = a.get(kv.first).value_or(Interval::top());
      if (!intervalLeq(ia, kv.second))
        return false;
    }
    for (const auto &kv : b.memory()) {
      const Interval ia = a.getMemory(kv.first).value_or(Interval::top());
      if (!intervalLeq(ia, kv.second))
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

  State join(const State &a, const State &b) const override {
    if (a.isBottom())
      return b;
    if (b.isBottom())
      return a;
    State r(false);
    // Absent key denotes top ([-inf, +inf]); join with top stays top (omitted).
    for (const auto &kv : a.intervals()) {
      auto ob = b.get(kv.first);
      if (!ob)
        continue;
      r.set(kv.first, kv.second.join(*ob));
    }
    for (const auto &kv : a.memory()) {
      auto ob = b.getMemory(kv.first);
      if (!ob)
        continue;
      r.setMemory(kv.first, kv.second.join(*ob));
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

  State widen(const State &previous, const State &next) const override {
    if (next.isBottom())
      return previous;
    if (previous.isBottom())
      return next;
    State r(false);
    for (const auto &kv : next.intervals()) {
      const llvm::Value *v = kv.first;
      const Interval &in = kv.second;
      auto op = previous.get(v);
      // Absent in previous means previous[v] == top; widening top stays top.
      if (!op)
        continue;
      r.set(v, op->widen(in));
    }
    for (const auto &kv : next.memory()) {
      const llvm::Value *reg = kv.first;
      const Interval &in = kv.second;
      auto op = previous.getMemory(reg);
      if (!op)
        continue;
      r.setMemory(reg, op->widen(in));
    }
    r.regionMemory() = previous.regionMemory();
    r.regionMemory().widenWith(next.regionMemory());
    r.pointerRegionMemory() = previous.pointerRegionMemory();
    r.pointerRegionMemory().widenWith(next.pointerRegionMemory());
    for (const auto &kv : next.pointers()) {
      auto op = previous.getPointer(kv.first);
      if (!op)
        continue;
      r.setPointer(kv.first, op->widen(kv.second));
    }
    for (uint32_t z : previous.zeroInitRegions()) {
      if (next.zeroInitRegions().count(z) != 0)
        r.zeroInitRegions().insert(z);
    }
    return r;
  }

  State
  widenWithThresholds(const State &previous, const State &next,
                      const std::vector<int64_t> &thresholds) const override {
    if (next.isBottom())
      return previous;
    if (previous.isBottom())
      return next;
    if (thresholds.empty())
      return widen(previous, next);
    State r(false);
    for (const auto &kv : next.intervals()) {
      auto op = previous.get(kv.first);
      if (!op)
        continue;
      r.set(kv.first, op->widenWithThresholds(kv.second, thresholds));
    }
    for (const auto &kv : next.memory()) {
      auto op = previous.getMemory(kv.first);
      if (!op)
        continue;
      r.setMemory(kv.first, op->widenWithThresholds(kv.second, thresholds));
    }
    r.regionMemory() = previous.regionMemory();
    r.regionMemory().widenWithFn(next.regionMemory(),
                                 [&](const Interval &a, const Interval &b) {
                                   return a.widenWithThresholds(b, thresholds);
                                 });
    r.pointerRegionMemory() = previous.pointerRegionMemory();
    r.pointerRegionMemory().widenWithFn(
        next.pointerRegionMemory(),
        [&](const PointerAbstractValue &a, const PointerAbstractValue &b) {
          return a.widenWithThresholds(b, thresholds);
        });
    for (const auto &kv : next.pointers()) {
      auto op = previous.getPointer(kv.first);
      if (!op)
        continue;
      r.setPointer(kv.first, op->widenWithThresholds(kv.second, thresholds));
    }
    for (uint32_t z : previous.zeroInitRegions()) {
      if (next.zeroInitRegions().count(z) != 0)
        r.zeroInitRegions().insert(z);
    }
    return r;
  }

  State narrow(const State &previous, const State &next) const override {
    if (previous.isBottom() || next.isBottom())
      return bottom();
    State r(false);
    for (const auto &kv : previous.intervals()) {
      auto on = next.get(kv.first);
      Interval iv = on ? kv.second.narrow(*on) : kv.second;
      if (iv.isBottom())
        return bottom();
      r.set(kv.first, iv);
    }
    for (const auto &kv : next.intervals()) {
      if (!previous.get(kv.first).has_value())
        r.set(kv.first, kv.second);
    }
    for (const auto &kv : previous.memory()) {
      auto on = next.getMemory(kv.first);
      Interval iv = on ? kv.second.narrow(*on) : kv.second;
      if (iv.isBottom())
        return bottom();
      r.setMemory(kv.first, iv);
    }
    for (const auto &kv : next.memory()) {
      if (!previous.getMemory(kv.first).has_value())
        r.setMemory(kv.first, kv.second);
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

  bool supportsNarrowing() const override { return true; }
  State meet(const State &a, const State &b) const override {
    return narrow(a, b);
  }
  bool supportsMeet() const override { return true; }
  static void refineInterval(State &state, const llvm::Value *v,
                             const Interval &iv) {
    Interval refined = queryInterval(state, v).intersect(iv);
    if (refined.isBottom())
      state.setBottom(true);
    else if (v && !llvm::isa<llvm::Constant>(v))
      state.set(v, refined);
  }

  State post(const Transition &t, const State &in) const override;
  State postCall(const Transition &t, const State &callerState) const override;
  State postReturn(const Transition &t, const State &callerState,
                   const State &calleeSummary) const override;

  State postCall(const State &callerState) const override {
    return callerState;
  }
  State postReturn(const State &callerState,
                   const State &calleeSummary) const override {
    return join(callerState, calleeSummary);
  }

  /// Query the sound interval for \p v in \p state (evaluating constants
  /// cleanly).
  static Interval queryInterval(const State &state, const llvm::Value *v);

  /// Query abstract pointer (bases, nullability, offset, allocBytes) for \p v.
  static PointerAbstractValue
  queryPointer(const State &state, const llvm::Value *v,
               const HeapRegionOracle *oracle = nullptr);

  /// Narrow \p in by assuming \p condition evaluates to \p truthy.
  State assumeCondition(const State &in, const llvm::Value *condition,
                        bool truthy = true) const;

private:
  const BlockTransferPolicy *blockTransferPolicy_ = nullptr;
  lotus::AliasAnalysisWrapper *aliasAnalysis_ = nullptr;
  const HeapRegionOracle *oracle_ = nullptr;
  mutable std::shared_ptr<const HeapRegionOracle> ownedOracle_;
  mutable const llvm::Module *ownedOracleModule_ = nullptr;
};

} // namespace sifa
} // namespace lotus
