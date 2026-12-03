//===-- Verification/Plasma/Domain/CongruenceDomain.h -----------------------===//
//
// Congruence abstract domain (mZ + r, Granger 1989) for Plasma:
// tracks affine modular congruences on scalars and pointer byte alignments,
// supporting exact meet, Granger join, reduced product exchange with intervals,
// and bitwidth wraparound soundness.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/ADT/DenseMap.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Value.h"

#include "Verification/Plasma/Support/BlockTransferPolicy.h"
#include "Verification/Plasma/Support/Transition.h"
#include "Verification/Plasma/Domain/Core/AbstractDomain.h"
#include "Verification/Plasma/Domain/Core/DomainTransform.h"
#include "Verification/Plasma/Domain/Primitives/Integer.h"
#include "Verification/Plasma/Domain/Primitives/IntervalValue.h"
#include "Verification/Plasma/Domain/Primitives/LinearConstraints.h"
#include "Verification/Plasma/Domain/Primitives/MachineInt.h"
#include "Verification/Plasma/Domain/Primitives/PointerAbstractValue.h"
#include "Verification/Plasma/Memory/HeapRegionOracle.h"
#include "Verification/Plasma/Memory/RegionMemoryMap.h"

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <unordered_map>
#include <vector>

namespace llvm {
class Module;
class raw_ostream;
} // namespace llvm

namespace lotus {
class AliasAnalysisWrapper;
namespace plasma {

/// Congruence element aZ + b representing { b + a*k | k in Z }.
/// - isBottom_: empty set.
/// - mod_ == 0: singleton { static_cast<int64_t>(rem_) }.
/// - mod_ == 1: Top (all integers), rem_ == 0.
/// - mod_ > 1: rem_ in [0, mod_ - 1].
class Congruence {
public:
  Congruence() = default;

  static Congruence bottom() {
    Congruence c;
    c.isBottom_ = true;
    return c;
  }
  static Congruence top() { return Congruence{}; }
  static Congruence constant(int64_t val) {
    Congruence c;
    c.mod_ = 0;
    c.rem_ = Integer(val);
    return c;
  }
  static Congruence constant(const Integer &val) {
    Congruence c;
    c.mod_ = 0;
    c.rem_ = val;
    return c;
  }
  static Congruence constant(const MachineInt &val);
  static Congruence constant(const llvm::APInt &val, bool isSigned = true);
  static Congruence fromModRem(const Integer &mod, const Integer &rem) {
    return fromIntegers(mod, rem);
  }
  static Congruence create(uint64_t mod, int64_t rem);

  bool isBottom() const { return isBottom_; }
  bool isTop() const { return !isBottom_ && mod_ == 1; }
  bool isExactConstant() const { return !isBottom_ && mod_ == 0; }
  bool isConstant() const {
    return !isBottom_ && mod_ == 0 && rem_.fitsInt64();
  }
  int64_t constantValue() const { return rem_.int64(); }
  const Integer &mod() const { return mod_; }
  const Integer &rem() const { return rem_; }

  bool contains(int64_t v) const;
  bool contains(const Integer &v) const;
  bool leq(const Congruence &other) const;
  Congruence join(const Congruence &other) const;
  Congruence meet(const Congruence &other) const;
  Congruence widen(const Congruence &other) const { return join(other); }
  /// Terminating descending narrowing (Crab-style): refines only from Top so
  /// infinite descending chains (2^k Z) always stabilize in finite steps.
  Congruence narrowDescending(const Congruence &other) const {
    if (isBottom_ || other.isBottom_)
      return bottom();
    return isTop() ? other : *this;
  }

  Congruence add(const Congruence &other) const;
  Congruence sub(const Congruence &other) const;
  Congruence mul(const Congruence &other) const;
  Congruence shl(const Congruence &other) const;
  Congruence scale(const Integer &factor) const;
  Congruence preimageMultiply(const Integer &factor) const;
  Congruence divide(const Congruence &other) const;
  Congruence ashr(const Congruence &other) const;
  Congruence logicalShiftRight(unsigned amount, unsigned width) const;
  Congruence shift(unsigned opcode, const Congruence &amount, unsigned width,
                   bool noSignedWrap = false) const;
  Congruence unsignedDivide(const Congruence &other, unsigned width) const;
  Congruence unsignedRemainder(const Congruence &other, unsigned width) const;
  Congruence remainder(const Congruence &other) const;
  Congruence bitwise(unsigned opcode, const Congruence &other,
                     unsigned width) const;
  Congruence toUnsigned(unsigned width) const;
  Congruence wrapToBitWidth(unsigned w, bool noSignedWrap = false,
                            bool noUnsignedWrap = false) const;

  Interval toInterval() const {
    if (isBottom_)
      return Interval::bottom();
    if (mod_ == 0)
      return rem_.fitsInt64() ? Interval::point(rem_.int64()) : Interval::top();
    return Interval::top();
  }

  /// Refine \p iv to endpoints satisfying this congruence; returns Bottom on
  /// contradiction.
  Interval refineInterval(const Interval &iv) const;

  bool operator==(const Congruence &o) const {
    if (isBottom_ || o.isBottom_)
      return isBottom_ == o.isBottom_;
    return mod_ == o.mod_ && rem_ == o.rem_;
  }
  bool operator!=(const Congruence &o) const { return !(*this == o); }

private:
  bool isBottom_ = false;
  Integer mod_ = 1;
  Integer rem_ = 0;
  static Congruence fromIntegers(Integer mod, Integer rem);
};

struct CongruenceRegionOps {
  static Congruence top() { return Congruence::top(); }
  static bool isTop(const Congruence &c) { return c.isTop(); }
  static Congruence join(const Congruence &a, const Congruence &b) {
    return a.join(b);
  }
  static Congruence widen(const Congruence &a, const Congruence &b) {
    return a.widen(b);
  }
  static Congruence meet(const Congruence &a, const Congruence &b) {
    return a.meet(b);
  }
  static bool leq(const Congruence &a, const Congruence &b) { return a.leq(b); }
  static bool equals(const Congruence &a, const Congruence &b) {
    return a == b;
  }
  static std::optional<uint64_t> asConstantBytes(const Congruence &c,
                                                 uint64_t numBytes) {
    if (!c.isConstant() || numBytes == 0 || numBytes > 8)
      return std::nullopt;
    const uint64_t mask =
        (numBytes >= 8) ? ~uint64_t{0} : ((uint64_t{1} << (numBytes * 8)) - 1);
    return static_cast<uint64_t>(c.constantValue()) & mask;
  }
  static Congruence fromConstantBytes(uint64_t rawBits, uint64_t numBytes) {
    if (numBytes == 0 || numBytes > 8)
      return Congruence::top();
    if (numBytes == 8)
      return Congruence::constant(static_cast<int64_t>(rawBits));
    const unsigned bits = static_cast<unsigned>(numBytes * 8);
    const uint64_t mask = (uint64_t{1} << bits) - 1;
    uint64_t v = rawBits & mask;
    if (v & (uint64_t{1} << (bits - 1)))
      v |= ~mask;
    return Congruence::constant(static_cast<int64_t>(v));
  }
};

class CongruenceState {
public:
  using Map = llvm::DenseMap<const llvm::Value *, Congruence>;
  using RegionMap = RegionMemoryMap<Congruence, CongruenceRegionOps>;

  CongruenceState() = default;
  explicit CongruenceState(bool isBot) : isBottom_(isBot) {}

  bool isBottom() const { return isBottom_; }
  bool isTop() const {
    return !isBottom_ && values_.empty() && ptrAligns_.empty() &&
           regionMemory_.empty();
  }
  void setBottom(bool b) {
    isBottom_ = b;
    if (b) {
      values_.clear();
      ptrAligns_.clear();
      regionMemory_.clear();
    }
  }

  Congruence get(const llvm::Value *v) const {
    if (isBottom_)
      return Congruence::bottom();
    const auto &m = values_.read();
    auto it = m.find(v);
    return (it == m.end()) ? Congruence::top() : it->second;
  }
  void set(const llvm::Value *v, Congruence c) {
    if (!v || isBottom_)
      return;
    if (c.isBottom()) {
      setBottom(true);
      return;
    }
    if (c.isTop()) {
      const auto &m = values_.read();
      if (m.find(v) == m.end())
        return;
      if (m.size() == 1) {
        values_.clear();
        return;
      }
      values_.write().erase(v);
    } else {
      const auto &m = values_.read();
      auto it = m.find(v);
      if (it != m.end() && it->second == c)
        return;
      values_.write()[v] = std::move(c);
    }
  }
  const Map &values() const { return values_.read(); }

  Congruence getPtrAlignment(const llvm::Value *v) const {
    if (isBottom_)
      return Congruence::bottom();
    const auto &m = ptrAligns_.read();
    auto it = m.find(v);
    return (it == m.end()) ? Congruence::top() : it->second;
  }
  void setPtrAlignment(const llvm::Value *v, Congruence c) {
    if (!v || isBottom_)
      return;
    if (c.isBottom()) {
      setBottom(true);
      return;
    }
    if (c.isTop()) {
      const auto &m = ptrAligns_.read();
      if (m.find(v) == m.end())
        return;
      if (m.size() == 1) {
        ptrAligns_.clear();
        return;
      }
      ptrAligns_.write().erase(v);
    } else {
      const auto &m = ptrAligns_.read();
      auto it = m.find(v);
      if (it != m.end() && it->second == c)
        return;
      ptrAligns_.write()[v] = std::move(c);
    }
  }
  const Map &ptrAligns() const { return ptrAligns_.read(); }

  RegionMap &regionMemory() { return regionMemory_.write(); }
  const RegionMap &regionMemory() const { return regionMemory_.read(); }

  bool operator==(const CongruenceState &o) const {
    if (isBottom_ || o.isBottom_)
      return isBottom_ == o.isBottom_;
    return values_ == o.values_ && ptrAligns_ == o.ptrAligns_ &&
           regionMemory_ == o.regionMemory_;
  }

  void print(llvm::raw_ostream &out) const;

private:
  friend class CongruenceDomain;

  template <typename T> class CowStorage {
  public:
    CowStorage() : ptr_(emptyShared()) {}
    CowStorage(const CowStorage &) = default;
    CowStorage &operator=(const CowStorage &) = default;
    CowStorage(CowStorage &&other) noexcept : ptr_(std::move(other.ptr_)) {
      other.ptr_ = emptyShared();
    }
    CowStorage &operator=(CowStorage &&other) noexcept {
      if (this != &other) {
        ptr_ = std::move(other.ptr_);
        other.ptr_ = emptyShared();
      }
      return *this;
    }

    const T &read() const { return *ptr_; }
    T &write() {
      ensureUnique();
      return *ptr_;
    }
    void clear() { ptr_ = emptyShared(); }
    bool empty() const { return ptr_->empty(); }
    bool sameBacking(const CowStorage &other) const {
      return ptr_ == other.ptr_;
    }
    bool operator==(const CowStorage &other) const {
      return ptr_ == other.ptr_ || *ptr_ == *other.ptr_;
    }
    bool operator!=(const CowStorage &other) const { return !(*this == other); }

  private:
    static const std::shared_ptr<T> &emptyShared() {
      static const std::shared_ptr<T> kEmpty = std::make_shared<T>();
      return kEmpty;
    }
    void ensureUnique() {
      if (ptr_.use_count() != 1)
        ptr_ = std::make_shared<T>(*ptr_);
    }
    std::shared_ptr<T> ptr_;
  };

  bool isBottom_ = false;
  CowStorage<Map> values_;
  CowStorage<Map> ptrAligns_;
  CowStorage<RegionMap> regionMemory_;
};

class CongruenceDomain final
    : public AbstractDomain<Transition, CongruenceState> {
public:
  using State = CongruenceState;
  static std::vector<const llvm::Value *> trackedVariables(const State &state) {
    std::vector<const llvm::Value *> result;
    for (const auto &entry : state.values())
      result.push_back(entry.first);
    return result;
  }
  static void addConstraints(State &state,
                             const std::vector<LinearConstraint> &constraints);
  /// Granger's Theorem 4.4 coupled linear congruence system solver using exact
  /// arbitrary-precision unimodular Extended-Euclid / Hermite row reduction.
  static void
  solveCoupledLinearCongruences(State &state,
                                const std::vector<LinearConstraint> &constraints);
  static void refineInterval(State &state, const llvm::Value *v,
                             const Interval &iv) {
    if (state.isBottom())
      return;
    auto value = queryCongruence(state, v).refineInterval(iv);
    if (value.isBottom())
      state.setBottom(true);
    else if (value.isPoint() && v && !llvm::isa<llvm::Constant>(v))
      state.set(v, Congruence::constant(*value.lo));
  }

  CongruenceDomain() = default;
  explicit CongruenceDomain(const BlockTransferPolicy *policy)
      : blockTransferPolicy_(policy) {}
  CongruenceDomain(const BlockTransferPolicy *policy,
                   lotus::AliasAnalysisWrapper *aa,
                   const HeapRegionOracle *oracle = nullptr)
      : blockTransferPolicy_(policy), aliasAnalysis_(aa), oracle_(oracle) {}

  void setAliasAnalysis(lotus::AliasAnalysisWrapper *aa) {
    aliasAnalysis_ = aa;
    ownedOracle_.reset();
    ownedOracleModule_ = nullptr;
  }
  void setRegionOracle(const HeapRegionOracle *oracle) { oracle_ = oracle; }
  const HeapRegionOracle *resolveOracle(const llvm::Module *M) const;
  void setWrapPolicy(WrapPolicy policy) { wrapPolicy_ = policy; }
  WrapPolicy getWrapPolicy() const { return wrapPolicy_; }

  State top() const override { return State(false); }
  State bottom() const override { return State(true); }
  bool isBottom(const State &s) const override { return s.isBottom(); }
  bool isTop(const State &s) const override { return s.isTop(); }

  bool leq(const State &a, const State &b) const override;
  State join(const State &a, const State &b) const override;
  State widen(const State &prev, const State &next) const override {
    return join(prev, next);
  }
  State meet(const State &a, const State &b) const override;
  bool supportsMeet() const override { return true; }
  State narrow(const State &prev, const State &next) const override;
  State
  narrowWithThresholds(const State &prev, const State &next,
                       const std::vector<int64_t> &thresholds) const override {
    (void)thresholds;
    return narrow(prev, next);
  }
  bool supportsNarrowing() const override { return true; }

  State forget(State s, const llvm::Value *v) const;
  State forget(State s, const std::vector<const llvm::Value *> &vars) const;
  State project(State s, const std::set<const llvm::Value *> &keep) const;
  State rename(
      State s,
      const std::map<const llvm::Value *, const llvm::Value *> &names) const;
  State expand(State s, const llvm::Value *var,
               const llvm::Value *newVar) const;
  State minimize(State s) const;
  bool supportsForget() const override { return true; }
  State forgetVars(State s,
                   const std::vector<const llvm::Value *> &vars) const override {
    return forget(std::move(s), vars);
  }
  bool supportsProject() const override { return true; }
  State projectVars(State s,
                    const std::set<const llvm::Value *> &keep) const override {
    return project(std::move(s), keep);
  }
  bool supportsRename() const override { return true; }
  State renameVars(
      State s,
      const std::map<const llvm::Value *, const llvm::Value *> &names)
      const override {
    return rename(std::move(s), names);
  }
  bool supportsExpand() const override { return true; }
  State expandVar(State s, const llvm::Value *var,
                  const llvm::Value *newVar) const override {
    return expand(std::move(s), var, newVar);
  }
  bool supportsMinimize() const override { return true; }
  State minimizeState(State s) const override { return minimize(std::move(s)); }

  State post(const Transition &t, const State &in) const override;
  bool supportsBackwardPost() const override { return true; }
  State backwardPost(const Transition &t, const State &preInvariant,
                     const State &postState) const override;
  State postCall(const Transition &t, const State &callerState) const override;
  State postReturn(const Transition &t, const State &callerState,
                   const State &calleeSummary) const override;

  static Congruence queryCongruence(const State &state, const llvm::Value *v);
  static Congruence
  queryPointerAlignment(const State &state, const llvm::Value *v,
                        const HeapRegionOracle *oracle = nullptr);
  static Interval queryInterval(const State &state, const llvm::Value *v) {
    const auto value = queryCongruence(state, v);
    if (v && v->getType()->isIntegerTy()) {
      const unsigned width = v->getType()->getIntegerBitWidth();
      if (width > 64)
        return value.isBottom() ? Interval::bottom() : Interval::top();
      return value.refineInterval(machine_integer::range(width));
    }
    return value.toInterval();
  }
  static PointerAbstractValue
  queryPointer(const State &state, const llvm::Value *v,
               const HeapRegionOracle *oracle = nullptr) {
    (void)state;
    (void)v;
    (void)oracle;
    return PointerAbstractValue::top();
  }

  State assumeCondition(const State &in, const llvm::Value *condition,
                        bool truthy = true) const;

private:
  const BlockTransferPolicy *blockTransferPolicy_ = nullptr;
  lotus::AliasAnalysisWrapper *aliasAnalysis_ = nullptr;
  const HeapRegionOracle *oracle_ = nullptr;
  WrapPolicy wrapPolicy_ = WrapPolicy::AssumeNoUB;
  mutable std::shared_ptr<const HeapRegionOracle> ownedOracle_;
  mutable const llvm::Module *ownedOracleModule_ = nullptr;
};

} // namespace plasma
} // namespace lotus
