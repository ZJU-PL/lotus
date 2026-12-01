//===-- Verification/Sifa/Domain/WrappedIntervalDomain.h ------------------===//
//
// Signedness-agnostic Wrapped Interval domain (Navas et al.
// VMCAI 2012) over modular bitvector circles Z / 2^w Z (w in [1, 64]) with
// first-class pointer tracking, region memory, threshold widening, narrowing,
// and affine sub/add backward refinement for unsigned range checks.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Value.h"

#include "Verification/Sifa/BlockTransferPolicy.h"
#include "Verification/Sifa/Cfg/Transition.h"
#include "Verification/Sifa/Domain/Core/AbstractDomain.h"
#include "Verification/Sifa/Domain/Primitives/IntervalValue.h"
#include "Verification/Sifa/Domain/Primitives/MachineInt.h"
#include "Verification/Sifa/Domain/Primitives/PointerAbstractValue.h"
#include "Verification/Sifa/HeapRegionOracle.h"
#include "Verification/Sifa/RegionMemoryMap.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace llvm {
class Module;
class raw_ostream;
} // namespace llvm

namespace lotus {
class AliasAnalysisWrapper;
namespace sifa {

/// Clockwise modular interval [lo, hi] mod 2^width for 1 <= width <= 64.
/// Full circle (hi + 1 == lo mod 2^width) canonicalizes to Kind::Top.
class WrappedInterval {
public:
  enum class Kind : uint8_t { Bottom = 0, Range = 1, Top = 2 };

  WrappedInterval() = default;
  explicit WrappedInterval(unsigned w, Kind k = Kind::Top)
      : width_(clampWidth(w)), kind_(k) {}

  static WrappedInterval bottom(unsigned w = 64) {
    return WrappedInterval(w, Kind::Bottom);
  }
  static WrappedInterval top(unsigned w = 64) {
    return WrappedInterval(w, Kind::Top);
  }
  static WrappedInterval point(uint64_t v, unsigned w) {
    w = clampWidth(w);
    uint64_t m = maskForWidth(w);
    return makeRange(v & m, v & m, w);
  }
  static WrappedInterval makeRange(uint64_t lo, uint64_t hi, unsigned w) {
    w = clampWidth(w);
    const uint64_t m = maskForWidth(w);
    lo &= m;
    hi &= m;
    if (((hi + 1) & m) == lo)
      return top(w);
    WrappedInterval wi(w, Kind::Range);
    wi.lo_ = lo;
    wi.hi_ = hi;
    return wi;
  }

  static uint64_t maskForWidth(unsigned w) {
    if (w == 0)
      return 0;
    if (w >= 64)
      return ~uint64_t{0};
    return (uint64_t{1} << w) - 1;
  }
  static int64_t signExtend(uint64_t v, unsigned w) {
    w = clampWidth(w);
    if (w >= 64)
      return static_cast<int64_t>(v);
    uint64_t m = maskForWidth(w);
    uint64_t u = v & m;
    uint64_t signBit = uint64_t{1} << (w - 1);
    if (u & signBit)
      u |= ~m;
    return static_cast<int64_t>(u);
  }
  static int64_t minSigned(unsigned w) {
    w = clampWidth(w);
    if (w == 1)
      return -1;
    if (w >= 64)
      return std::numeric_limits<int64_t>::min();
    return -static_cast<int64_t>(uint64_t{1} << (w - 1));
  }
  static int64_t maxSigned(unsigned w) {
    w = clampWidth(w);
    if (w == 1)
      return 0;
    if (w >= 64)
      return std::numeric_limits<int64_t>::max();
    return static_cast<int64_t>((uint64_t{1} << (w - 1)) - 1);
  }

  unsigned width() const { return width_; }
  Kind kind() const { return kind_; }
  uint64_t lo() const { return lo_; }
  uint64_t hi() const { return hi_; }
  bool isBottom() const { return kind_ == Kind::Bottom; }
  bool isTop() const { return kind_ == Kind::Top; }
  bool isPoint() const { return kind_ == Kind::Range && lo_ == hi_; }

  __uint128_t cardinality() const {
    if (kind_ == Kind::Bottom)
      return 0;
    if (kind_ == Kind::Top)
      return (width_ >= 64) ? (__uint128_t{1} << 64)
                            : (__uint128_t{1} << width_);
    const uint64_t m = maskForWidth(width_);
    return static_cast<__uint128_t>((hi_ - lo_) & m) + 1;
  }

  bool contains(uint64_t x) const {
    if (kind_ == Kind::Bottom)
      return false;
    if (kind_ == Kind::Top)
      return true;
    const uint64_t m = maskForWidth(width_);
    x &= m;
    return ((x - lo_) & m) <= ((hi_ - lo_) & m);
  }

  bool containsZero() const { return contains(0); }

  bool leq(const WrappedInterval &other) const {
    if (isBottom() || other.isTop())
      return true;
    if (other.isBottom() || isTop())
      return false;
    const unsigned w = std::max(width_, other.width_);
    const WrappedInterval a = coerceWidth(w);
    const WrappedInterval b = other.coerceWidth(w);
    if (a.isBottom() || b.isTop())
      return true;
    if (b.isBottom() || a.isTop())
      return false;
    const uint64_t m = maskForWidth(w);
    if (!b.contains(a.lo_))
      return false;
    return ((a.hi_ - a.lo_) & m) <= ((b.hi_ - a.lo_) & m);
  }

  WrappedInterval coerceWidth(unsigned targetW) const {
    targetW = clampWidth(targetW);
    if (width_ == targetW)
      return *this;
    if (isBottom())
      return bottom(targetW);
    return top(targetW);
  }

  WrappedInterval join(const WrappedInterval &other) const;
  WrappedInterval meet(const WrappedInterval &other) const;
  WrappedInterval widen(const WrappedInterval &next) const;
  WrappedInterval widen(const WrappedInterval &next,
                        unsigned growthFactor) const;
  WrappedInterval widenFast(const WrappedInterval &next) const {
    return widen(next, 8);
  }
  WrappedInterval
  widenWithThresholds(const WrappedInterval &next,
                      const std::vector<int64_t> &thresholds) const;
  WrappedInterval
  widenWithMachineThresholds(const WrappedInterval &next,
                             const std::vector<MachineInt> &thresholds) const;
  WrappedInterval narrow(const WrappedInterval &next) const;
  WrappedInterval
  narrowWithThresholds(const WrappedInterval &next,
                       const std::vector<int64_t> &thresholds) const;

  llvm::ConstantRange toConstantRange() const;

  /// Common value transfer used by both the public arithmetic API and LLVM
  /// instruction transfer. Empty sets represent no defined scalar result.
  WrappedInterval binary(unsigned opcode, const WrappedInterval &other,
                         unsigned noWrapFlags = 0) const;
  WrappedInterval add(const WrappedInterval &other) const;
  WrappedInterval sub(const WrappedInterval &other) const;
  WrappedInterval negate() const;
  WrappedInterval mul(const WrappedInterval &other) const;
  WrappedInterval zextTo(unsigned dstW) const;
  WrappedInterval sextTo(unsigned dstW) const;
  WrappedInterval truncTo(unsigned dstW) const;
  WrappedInterval bitNot() const;

  bool crossesNorthPole() const { return kind_ == Kind::Range && lo_ > hi_; }
  bool crossesSouthPole() const {
    if (kind_ != Kind::Range)
      return kind_ == Kind::Top;
    const uint64_t sp = uint64_t{1} << (width_ - 1); // 2^(w-1)
    return signExtend(lo_, width_) > signExtend(hi_, width_) &&
           contains((sp - 1) & maskForWidth(width_)) && contains(sp);
  }

  Interval toSignedInterval() const {
    if (isBottom())
      return Interval::bottom();
    const unsigned w = clampWidth(width_);
    if (isTop()) {
      if (w == 1)
        return Interval{0, 1, false};
      return Interval{minSigned(w), maxSigned(w), false};
    }
    if (w == 1) {
      return (lo_ == 0) ? Interval::point(0) : Interval::point(1);
    }
    if (!crossesSouthPole()) {
      return Interval{signExtend(lo_, w), signExtend(hi_, w), false};
    }
    return Interval{minSigned(w), maxSigned(w), false};
  }

  Interval toUnsignedInterval() const {
    if (isBottom())
      return Interval::bottom();
    const unsigned w = clampWidth(width_);
    if (isTop() || crossesNorthPole()) {
      if (w < 63)
        return Interval{0, static_cast<int64_t>(maskForWidth(w)), false};
      return Interval{0, std::nullopt, false};
    }
    std::optional<int64_t> uLo =
        (lo_ <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max()))
            ? std::optional<int64_t>(static_cast<int64_t>(lo_))
            : std::nullopt;
    std::optional<int64_t> uHi =
        (hi_ <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max()))
            ? std::optional<int64_t>(static_cast<int64_t>(hi_))
            : std::nullopt;
    return Interval{uLo, uHi, false};
  }

  bool operator==(const WrappedInterval &other) const {
    if (kind_ != other.kind_)
      return false;
    if (kind_ != Kind::Range)
      return true;
    return width_ == other.width_ && lo_ == other.lo_ && hi_ == other.hi_;
  }
  bool operator!=(const WrappedInterval &other) const {
    return !(*this == other);
  }

private:
  static unsigned clampWidth(unsigned w) {
    return (w == 0) ? 1 : (w > 64 ? 64 : w);
  }

  uint64_t lo_ = 0;
  uint64_t hi_ = 0;
  unsigned width_ = 64;
  Kind kind_ = Kind::Top;
};

class WrappedIntervalState {
public:
  struct AffineOrigin {
    const llvm::Value *base = nullptr;
    enum class Kind { Affine, ZExt, SExt, Trunc, Add, Sub, Definition };
    int64_t delta = 0; // this == sign*base + delta (modulo the result width)
    int sign = 1;
    Kind kind = Kind::Affine;
    const llvm::Value *other = nullptr;
    bool fromInstruction = false;
    bool sameRelation(const AffineOrigin &o) const {
      return base == o.base && delta == o.delta && sign == o.sign &&
             kind == o.kind && other == o.other;
    }
    bool implies(const AffineOrigin &o) const {
      return sameRelation(o) && (!o.fromInstruction || fromInstruction);
    }
    bool operator==(const AffineOrigin &o) const {
      return sameRelation(o) && fromInstruction == o.fromInstruction;
    }
  };

  using RegionMap = RegionMemoryMap<Interval, IntervalRegionOps>;
  using WrappedRegionMap = std::map<RegionKey, WrappedInterval>;
  using PointerRegionMap =
      RegionMemoryMap<PointerAbstractValue, PointerRegionOps>;

  WrappedIntervalState() = default;
  explicit WrappedIntervalState(bool isBot) : isBottom_(isBot) {}

  bool isBottom() const { return isBottom_; }
  void setBottom(bool b) {
    isBottom_ = b;
    if (isBottom_) {
      values_.clear();
      origins_.clear();
      originUsers_.clear();
      regionMemory_.clear();
      wrappedRegionMemory_.clear();
      pointerRegionMemory_.clear();
      pointers_.clear();
      zeroInitRegions_.clear();
    }
  }

  std::optional<WrappedInterval> get(const llvm::Value *v) const {
    auto it = values_.find(v);
    if (it == values_.end())
      return std::nullopt;
    return it->second;
  }
  void set(const llvm::Value *v, WrappedInterval wv) {
    if (!v || isBottom_)
      return;
    if (wv.isBottom()) {
      setBottom(true);
      return;
    }
    if (wv.isTop())
      values_.erase(v);
    else
      values_[v] = std::move(wv);
  }
  const std::unordered_map<const llvm::Value *, WrappedInterval> &
  values() const {
    return values_;
  }

  std::optional<AffineOrigin> getOrigin(const llvm::Value *v) const {
    auto it = origins_.find(v);
    if (it == origins_.end())
      return std::nullopt;
    return it->second;
  }
  void setOrigin(const llvm::Value *v, AffineOrigin origin) {
    if (isBottom_)
      return;
    clearOrigin(v);
    if (!v || !origin.base || origin.base == v ||
        llvm::isa<llvm::Constant>(origin.base) ||
        !v->getType()->isIntegerTy() ||
        !origin.base->getType()->isIntegerTy() ||
        v->getType()->getIntegerBitWidth() > 64 ||
        origin.base->getType()->getIntegerBitWidth() > 64 ||
        (origin.sign != 1 && origin.sign != -1))
      return;
    if (origin.other &&
        (origin.other == v || !origin.other->getType()->isIntegerTy() ||
         origin.other->getType()->getIntegerBitWidth() > 64))
      return;
    origins_[v] = origin;
    originUsers_[origin.base].insert(v);
    if (origin.other)
      originUsers_[origin.other].insert(v);
  }
  void clearOrigin(const llvm::Value *v) {
    auto found = origins_.find(v);
    if (found == origins_.end())
      return;
    for (const auto *source : {found->second.base, found->second.other}) {
      auto users = originUsers_.find(source);
      if (users != originUsers_.end()) {
        users->second.erase(v);
        if (users->second.empty())
          originUsers_.erase(users);
      }
    }
    origins_.erase(found);
  }
  void forgetOriginRelations(const llvm::Value *v) {
    auto users = originUsers_.find(v);
    if (users != originUsers_.end()) {
      const auto dependents = users->second;
      for (auto *dependent : dependents)
        clearOrigin(dependent);
    }
    clearOrigin(v);
  }
  const std::unordered_set<const llvm::Value *> &
  originUsers(const llvm::Value *v) const {
    static const std::unordered_set<const llvm::Value *> empty;
    auto found = originUsers_.find(v);
    return found == originUsers_.end() ? empty : found->second;
  }
  const std::unordered_map<const llvm::Value *, AffineOrigin> &origins() const {
    return origins_;
  }

  RegionMap &regionMemory() { return regionMemory_; }
  const RegionMap &regionMemory() const { return regionMemory_; }
  WrappedRegionMap &wrappedRegionMemory() { return wrappedRegionMemory_; }
  const WrappedRegionMap &wrappedRegionMemory() const {
    return wrappedRegionMemory_;
  }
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
    wrappedRegionMemory_.clear();
    pointerRegionMemory_.clear();
    zeroInitRegions_.clear();
  }

  bool operator==(const WrappedIntervalState &o) const {
    if (isBottom_ != o.isBottom_)
      return false;
    if (isBottom_)
      return true;
    return values_ == o.values_ && origins_ == o.origins_ &&
           regionMemory_ == o.regionMemory_ &&
           wrappedRegionMemory_ == o.wrappedRegionMemory_ &&
           pointers_ == o.pointers_ &&
           pointerRegionMemory_ == o.pointerRegionMemory_ &&
           zeroInitRegions_ == o.zeroInitRegions_;
  }

  void print(llvm::raw_ostream &out) const;

private:
  bool isBottom_ = false;
  std::unordered_map<const llvm::Value *, WrappedInterval> values_;
  std::unordered_map<const llvm::Value *, AffineOrigin> origins_;
  std::unordered_map<const llvm::Value *,
                     std::unordered_set<const llvm::Value *>>
      originUsers_;
  RegionMap regionMemory_;
  WrappedRegionMap wrappedRegionMemory_;
  std::unordered_map<const llvm::Value *, PointerAbstractValue> pointers_;
  PointerRegionMap pointerRegionMemory_;
  std::set<uint32_t> zeroInitRegions_;
};

class WrappedIntervalDomain final
    : public AbstractDomain<Transition, WrappedIntervalState> {
public:
  using State = WrappedIntervalState;
  static std::vector<const llvm::Value *> trackedVariables(const State &state) {
    std::vector<const llvm::Value *> result;
    for (const auto &entry : state.values())
      result.push_back(entry.first);
    return result;
  }

  WrappedIntervalDomain() = default;
  explicit WrappedIntervalDomain(const BlockTransferPolicy *policy)
      : blockTransferPolicy_(policy) {}
  WrappedIntervalDomain(const BlockTransferPolicy *policy,
                        lotus::AliasAnalysisWrapper *aa,
                        const HeapRegionOracle *oracle = nullptr)
      : blockTransferPolicy_(policy), aliasAnalysis_(aa), oracle_(oracle) {}

  void setBlockTransferPolicy(const BlockTransferPolicy *policy) {
    blockTransferPolicy_ = policy;
  }
  const BlockTransferPolicy *getBlockTransferPolicy() const {
    return blockTransferPolicy_;
  }
  void setWrapPolicy(WrapPolicy policy) { wrapPolicy_ = policy; }
  WrapPolicy getWrapPolicy() const { return wrapPolicy_; }
  void setWideningGrowthFactor(unsigned factor) {
    wideningGrowthFactor_ = std::max(2u, factor);
  }
  unsigned getWideningGrowthFactor() const { return wideningGrowthFactor_; }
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

  State top() const override { return State(false); }
  State bottom() const override { return State(true); }
  bool isBottom(const State &s) const override { return s.isBottom(); }

  bool leq(const State &a, const State &b) const override;
  State join(const State &a, const State &b) const override;
  State widen(const State &previous, const State &next) const override;
  State
  widenWithThresholds(const State &previous, const State &next,
                      const std::vector<int64_t> &thresholds) const override;
  State widenWithMachineThresholds(
      const State &previous, const State &next,
      const std::vector<MachineInt> &thresholds) const;
  State narrow(const State &previous, const State &next) const override;
  State
  narrowWithThresholds(const State &previous, const State &next,
                       const std::vector<int64_t> &thresholds) const override;
  bool supportsNarrowing() const override { return true; }
  static void refineInterval(State &state, const llvm::Value *v,
                             const Interval &iv);

  State post(const Transition &t, const State &in) const override;
  State postCall(const Transition &t, const State &callerState) const override;
  State postReturn(const Transition &t, const State &callerState,
                   const State &calleeSummary) const override;

  static WrappedInterval queryWrapped(const State &state, const llvm::Value *v);
  static Interval queryInterval(const State &state, const llvm::Value *v);
  static PointerAbstractValue
  queryPointer(const State &state, const llvm::Value *v,
               const HeapRegionOracle *oracle = nullptr);

  State assumeCondition(const State &in, const llvm::Value *condition,
                        bool truthy = true) const;

private:
  const BlockTransferPolicy *blockTransferPolicy_ = nullptr;
  lotus::AliasAnalysisWrapper *aliasAnalysis_ = nullptr;
  const HeapRegionOracle *oracle_ = nullptr;
  WrapPolicy wrapPolicy_ = WrapPolicy::AssumeNoUB;
  unsigned wideningGrowthFactor_ = 2;
  mutable std::shared_ptr<const HeapRegionOracle> ownedOracle_;
  mutable const llvm::Module *ownedOracleModule_ = nullptr;
};

} // namespace sifa
} // namespace lotus
