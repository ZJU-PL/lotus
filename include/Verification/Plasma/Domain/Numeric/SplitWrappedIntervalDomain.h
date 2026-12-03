//===-- Verification/Plasma/Domain/Numeric/SplitWrappedIntervalDomain.h -----===//
//
// Crab-style Split Wrapped Interval domain (swrapped_interval) and its reduced
// product with KnownBitsDomain (ReducedSplitWrappedKnownBitsDomain, analogous
// to Crab's switv_stnum_domain).
//
// Represents each fixed-width machine integer (1 <= width <= 64) as two
// non-wrapping hemispheres:
//   - Non-negative hemisphere (MSB == 0): optional [lo0, hi0] in [0, 2^(w-1)-1]
//   - Negative hemisphere     (MSB == 1): optional [lo1, hi1] in [2^(w-1), 2^w-1]
// (For w == 1, hemisphere 0 is {0} and hemisphere 1 is {1}.)
//
// Unlike single-arc wrapped intervals, SplitWrappedInterval forms a true
// lattice with associative, monotonic, exact per-hemisphere join and meet
// (exact GLB), exact simultaneous signed/unsigned intervals, fast per-
// hemisphere widening, and optimal bidirectional reduction with KnownBits and
// Congruence.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/ADT/DenseMap.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/ConstantRange.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/Value.h"

#include "Verification/Plasma/Support/BlockTransferPolicy.h"
#include "Verification/Plasma/Support/Transition.h"
#include "Verification/Plasma/Domain/Core/AbstractDomain.h"
#include "Verification/Plasma/Domain/Core/DomainTransform.h"
#include "Verification/Plasma/Domain/Numeric/KnownBitsDomain.h"
#include "Verification/Plasma/Domain/Primitives/IntervalValue.h"
#include "Verification/Plasma/Domain/Primitives/MachineInt.h"
#include "Verification/Plasma/Domain/Primitives/PointerAbstractValue.h"
#include "Verification/Plasma/Memory/HeapRegionOracle.h"
#include "Verification/Plasma/Memory/RegionMemoryMap.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <utility>
#include <vector>
#include <vector>

namespace llvm {
class Module;
class raw_ostream;
} // namespace llvm

namespace lotus {
class AliasAnalysisWrapper;
namespace plasma {

class Congruence;
class WrappedInterval;

/// Two-hemisphere split wrapped interval over Z / 2^width Z (1 <= width <= 64).
class SplitWrappedInterval {
public:
  SplitWrappedInterval() : width_(64) { setTop(); }

  explicit SplitWrappedInterval(unsigned w, bool isBot = false)
      : width_(clampWidth(w)) {
    if (isBot)
      setBottom();
    else
      setTop();
  }

  static SplitWrappedInterval bottom(unsigned w = 64) {
    return SplitWrappedInterval(w, true);
  }
  static SplitWrappedInterval top(unsigned w = 64) {
    return SplitWrappedInterval(w, false);
  }
  static SplitWrappedInterval point(uint64_t v, unsigned w);
  static SplitWrappedInterval fromUnsignedRange(uint64_t lo, uint64_t hi,
                                                unsigned w);
  static SplitWrappedInterval fromSignedRange(int64_t lo, int64_t hi,
                                              unsigned w);
  static SplitWrappedInterval fromConstantRange(const llvm::ConstantRange &cr);
  static SplitWrappedInterval fromWrappedInterval(const WrappedInterval &wi);
  static SplitWrappedInterval fromKnownBits(const KnownBitsValue &kb);

  static SplitWrappedInterval fromHemispheres(unsigned w, bool hasH0,
                                              uint64_t lo0, uint64_t hi0,
                                              bool hasH1, uint64_t lo1,
                                              uint64_t hi1);

  static constexpr uint64_t maskForWidth(unsigned w) noexcept {
    return (w == 0) ? 0 : (w >= 64 ? ~uint64_t{0} : ((uint64_t{1} << w) - 1));
  }
  static constexpr uint64_t minH0(unsigned /*w*/) noexcept { return 0; }
  static constexpr uint64_t maxH0(unsigned w) noexcept {
    return (w <= 1) ? 0 : ((uint64_t{1} << (w - 1)) - 1);
  }
  static constexpr uint64_t minH1(unsigned w) noexcept {
    return (w <= 1) ? 1 : (uint64_t{1} << (w - 1));
  }
  static constexpr uint64_t maxH1(unsigned w) noexcept {
    return maskForWidth(w);
  }
  static int64_t signExtend(uint64_t v, unsigned w) noexcept {
    w = clampWidth(w);
    if (w >= 64)
      return static_cast<int64_t>(v);
    const uint64_t m = maskForWidth(w);
    uint64_t u = v & m;
    const uint64_t signBit = uint64_t{1} << (w - 1);
    if (u & signBit)
      u |= ~m;
    return static_cast<int64_t>(u);
  }
  static int64_t minSigned(unsigned w) noexcept {
    w = clampWidth(w);
    if (w == 1)
      return -1;
    if (w >= 64)
      return std::numeric_limits<int64_t>::min();
    return -static_cast<int64_t>(uint64_t{1} << (w - 1));
  }
  static int64_t maxSigned(unsigned w) noexcept {
    w = clampWidth(w);
    if (w == 1)
      return 0;
    if (w >= 64)
      return std::numeric_limits<int64_t>::max();
    return static_cast<int64_t>((uint64_t{1} << (w - 1)) - 1);
  }

  unsigned width() const noexcept { return width_; }
  bool hasH0() const noexcept { return hasH0_; }
  bool hasH1() const noexcept { return hasH1_; }
  uint64_t lo0() const noexcept { return lo0_; }
  uint64_t hi0() const noexcept { return hi0_; }
  uint64_t lo1() const noexcept { return lo1_; }
  uint64_t hi1() const noexcept { return hi1_; }

  bool isBottom() const noexcept { return !hasH0_ && !hasH1_; }
  bool isTop0() const noexcept {
    return hasH0_ && lo0_ == 0 && hi0_ == maxH0(width_);
  }
  bool isTop1() const noexcept {
    return hasH1_ && lo1_ == minH1(width_) && hi1_ == maxH1(width_);
  }
  bool isTop() const noexcept { return isTop0() && isTop1(); }
  bool isSingleton() const noexcept {
    return (hasH0_ && !hasH1_ && lo0_ == hi0_) ||
           (!hasH0_ && hasH1_ && lo1_ == hi1_);
  }
  uint64_t singletonBits() const noexcept { return hasH0_ ? lo0_ : lo1_; }

  __uint128_t cardinality() const noexcept {
    __uint128_t c = 0;
    if (hasH0_)
      c += static_cast<__uint128_t>(hi0_ - lo0_) + 1;
    if (hasH1_)
      c += static_cast<__uint128_t>(hi1_ - lo1_) + 1;
    return c;
  }

  bool contains(uint64_t x) const noexcept {
    if (isBottom())
      return false;
    x &= maskForWidth(width_);
    if (x <= maxH0(width_))
      return hasH0_ && lo0_ <= x && x <= hi0_;
    return hasH1_ && lo1_ <= x && x <= hi1_;
  }
  bool containsZero() const noexcept { return contains(0); }

  uint64_t signedMinBits() const noexcept { return hasH1_ ? lo1_ : lo0_; }
  uint64_t signedMaxBits() const noexcept { return hasH0_ ? hi0_ : hi1_; }
  uint64_t unsignedMinBits() const noexcept { return hasH0_ ? lo0_ : lo1_; }
  uint64_t unsignedMaxBits() const noexcept { return hasH1_ ? hi1_ : hi0_; }

  SplitWrappedInterval coerceWidth(unsigned targetW) const;

  //--- True lattice operations (exact LUB join, exact GLB meet) --------------

  bool leq(const SplitWrappedInterval &other) const;
  SplitWrappedInterval join(const SplitWrappedInterval &other) const;
  SplitWrappedInterval meet(const SplitWrappedInterval &other) const;

  /// Crab-style fast per-hemisphere widening (default growthRate = 8).
  SplitWrappedInterval widen(const SplitWrappedInterval &next,
                             unsigned growthRate = 8) const;
  SplitWrappedInterval
  widenWithThresholds(const SplitWrappedInterval &next,
                      const std::vector<int64_t> &thresholds,
                      unsigned growthRate = 8) const;
  SplitWrappedInterval
  widenWithMachineThresholds(const SplitWrappedInterval &next,
                             const std::vector<MachineInt> &thresholds,
                             unsigned growthRate = 8) const;

  /// Classical terminating per-hemisphere narrowing (tightens hemisphere
  /// boundary endpoints or drops emptied hemispheres; terminates in <= 4 steps).
  SplitWrappedInterval narrow(const SplitWrappedInterval &next) const;
  SplitWrappedInterval
  narrowWithThresholds(const SplitWrappedInterval &next,
                       const std::vector<int64_t> &thresholds) const;

  //--- Arithmetic, bitwise, shift, and cast transfers ------------------------

  SplitWrappedInterval binary(unsigned opcode,
                              const SplitWrappedInterval &other,
                              unsigned noWrapFlags = 0) const;
  SplitWrappedInterval add(const SplitWrappedInterval &other,
                           unsigned noWrapFlags = 0) const;
  SplitWrappedInterval sub(const SplitWrappedInterval &other,
                           unsigned noWrapFlags = 0) const;
  SplitWrappedInterval mul(const SplitWrappedInterval &other,
                           unsigned noWrapFlags = 0) const;
  SplitWrappedInterval sdiv(const SplitWrappedInterval &other) const;
  SplitWrappedInterval udiv(const SplitWrappedInterval &other) const;
  SplitWrappedInterval srem(const SplitWrappedInterval &other) const;
  SplitWrappedInterval urem(const SplitWrappedInterval &other) const;
  SplitWrappedInterval shl(const SplitWrappedInterval &other,
                           unsigned noWrapFlags = 0) const;
  SplitWrappedInterval lshr(const SplitWrappedInterval &other) const;
  SplitWrappedInterval ashr(const SplitWrappedInterval &other) const;
  SplitWrappedInterval bitAnd(const SplitWrappedInterval &other) const;
  SplitWrappedInterval bitOr(const SplitWrappedInterval &other) const;
  SplitWrappedInterval bitXor(const SplitWrappedInterval &other) const;
  SplitWrappedInterval negate() const;
  SplitWrappedInterval bitNot() const;

  SplitWrappedInterval truncTo(unsigned dstW) const;
  SplitWrappedInterval zextTo(unsigned dstW) const;
  SplitWrappedInterval sextTo(unsigned dstW) const;

  //--- Comparisons & refinement ----------------------------------------------

  std::optional<bool> evaluatePredicate(llvm::CmpInst::Predicate pred,
                                        const SplitWrappedInterval &rhs) const;

  static std::pair<SplitWrappedInterval, SplitWrappedInterval>
  refineComparison(llvm::CmpInst::Predicate pred,
                   const SplitWrappedInterval &lhs,
                   const SplitWrappedInterval &rhs);

  SplitWrappedInterval excludePoint(uint64_t v) const;

  //--- Conversions & reductions ----------------------------------------------

  std::vector<llvm::ConstantRange> toHemisphereRanges() const;
  llvm::ConstantRange toConstantRange() const;
  Interval toSignedInterval() const;
  Interval toUnsignedInterval() const;
  KnownBitsValue toKnownBits() const;

  /// Optimal bidirectional reduction between SplitWrappedInterval and
  /// KnownBitsValue (Crab switv_stnum style). Returns true if either changed.
  static bool reduceWithKnownBits(SplitWrappedInterval &sw, KnownBitsValue &kb);

  /// Per-hemisphere reduction against a Congruence element.
  SplitWrappedInterval reduceWithCongruence(const Congruence &c) const;

  bool operator==(const SplitWrappedInterval &other) const {
    if (isBottom() || other.isBottom())
      return isBottom() == other.isBottom();
    if (isTop() && other.isTop())
      return true;
    return width_ == other.width_ && hasH0_ == other.hasH0_ &&
           hasH1_ == other.hasH1_ && (!hasH0_ || (lo0_ == other.lo0_ &&
                                                  hi0_ == other.hi0_)) &&
           (!hasH1_ || (lo1_ == other.lo1_ && hi1_ == other.hi1_));
  }
  bool operator!=(const SplitWrappedInterval &other) const {
    return !(*this == other);
  }

  void print(llvm::raw_ostream &out) const;

private:
  static constexpr unsigned clampWidth(unsigned w) noexcept {
    return (w == 0) ? 1 : (w > 64 ? 64 : w);
  }

  void setBottom() noexcept {
    hasH0_ = false;
    hasH1_ = false;
    lo0_ = hi0_ = lo1_ = hi1_ = 0;
  }
  void setTop() noexcept {
    hasH0_ = true;
    lo0_ = 0;
    hi0_ = maxH0(width_);
    hasH1_ = true;
    lo1_ = minH1(width_);
    hi1_ = maxH1(width_);
  }

  unsigned width_ = 64;
  bool hasH0_ = true;
  bool hasH1_ = true;
  uint64_t lo0_ = 0;
  uint64_t hi0_ = maxH0(64);
  uint64_t lo1_ = minH1(64);
  uint64_t hi1_ = maxH1(64);
};

struct SplitWrappedIntervalRegionOps {
  static SplitWrappedInterval top() { return SplitWrappedInterval::top(64); }
  static bool isTop(const SplitWrappedInterval &v) { return v.isTop(); }
  static SplitWrappedInterval join(const SplitWrappedInterval &a,
                                   const SplitWrappedInterval &b) {
    return a.join(b);
  }
  static SplitWrappedInterval widen(const SplitWrappedInterval &a,
                                    const SplitWrappedInterval &b) {
    return a.widen(b);
  }
  static SplitWrappedInterval meet(const SplitWrappedInterval &a,
                                   const SplitWrappedInterval &b) {
    return a.meet(b);
  }
  static bool leq(const SplitWrappedInterval &a,
                  const SplitWrappedInterval &b) {
    return a.leq(b);
  }
  static bool equals(const SplitWrappedInterval &a,
                     const SplitWrappedInterval &b) {
    return a == b;
  }
  static std::optional<uint64_t>
  asConstantBytes(const SplitWrappedInterval &v, uint64_t numBytes) {
    if (!v.isSingleton() || numBytes == 0 || numBytes > 8)
      return std::nullopt;
    const unsigned targetBits = static_cast<unsigned>(numBytes * 8);
    if (v.width() != targetBits &&
        !(numBytes == 1 && v.width() == 1 && v.singletonBits() == 0))
      return std::nullopt;
    const uint64_t mask =
        (numBytes >= 8) ? ~uint64_t{0} : ((uint64_t{1} << targetBits) - 1);
    return v.singletonBits() & mask;
  }
  static SplitWrappedInterval fromConstantBytes(uint64_t rawBits,
                                                uint64_t numBytes) {
    if (numBytes == 0 || numBytes > 8)
      return top();
    return SplitWrappedInterval::point(rawBits,
                                       static_cast<unsigned>(numBytes * 8));
  }
};

/// State for SplitWrappedIntervalDomain backed by copy-on-write DenseMap
/// (O(1) copy + pointer-identity short-circuiting), direct
/// SplitWrappedInterval region memory, and first-class pointer tracking.
class SplitWrappedIntervalState {
public:
  using ValueMap = llvm::DenseMap<const llvm::Value *, SplitWrappedInterval>;
  using PointerMap = llvm::DenseMap<const llvm::Value *, PointerAbstractValue>;
  using RegionMap =
      RegionMemoryMap<SplitWrappedInterval, SplitWrappedIntervalRegionOps>;
  using PointerRegionMap =
      RegionMemoryMap<PointerAbstractValue, PointerRegionOps>;

  SplitWrappedIntervalState() = default;
  explicit SplitWrappedIntervalState(bool isBot) : isBottom_(isBot) {}

  bool isBottom() const { return isBottom_; }
  void setBottom(bool b) {
    isBottom_ = b;
    if (isBottom_) {
      values_.clear();
      pointers_.clear();
      regionMemory_.clear();
      pointerRegionMemory_.clear();
      zeroInitRegions_.clear();
    }
  }

  std::optional<SplitWrappedInterval> get(const llvm::Value *v) const {
    if (isBottom_ || !v)
      return std::nullopt;
    const auto &m = values_.read();
    auto it = m.find(v);
    if (it == m.end())
      return std::nullopt;
    return it->second;
  }

  void set(const llvm::Value *v, SplitWrappedInterval sw) {
    if (!v || isBottom_)
      return;
    if (sw.isBottom()) {
      setBottom(true);
      return;
    }
    if (sw.isTop()) {
      const auto &m = values_.read();
      if (m.find(v) == m.end())
        return;
      reduced_product_detail::recordTouchedVar(v);
      if (m.size() == 1) {
        values_.clear();
        return;
      }
      values_.write().erase(v);
    } else {
      const auto &m = values_.read();
      auto it = m.find(v);
      if (it != m.end() && it->second == sw)
        return;
      reduced_product_detail::recordTouchedVar(v);
      values_.write()[v] = std::move(sw);
    }
  }

  const ValueMap &values() const { return values_.read(); }
  ValueMap &values() { return values_.write(); }
  std::uint64_t valuesVersion() const noexcept {
    return isBottom_ ? 0 : values_.version();
  }
  bool sameValuesBacking(const SplitWrappedIntervalState &o) const {
    return values_.sameBacking(o.values_);
  }

  std::optional<PointerAbstractValue> getPointer(const llvm::Value *v) const {
    if (isBottom_ || !v)
      return std::nullopt;
    const auto &m = pointers_.read();
    auto it = m.find(v);
    if (it == m.end())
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
    if (p.isTop()) {
      const auto &m = pointers_.read();
      if (m.find(v) == m.end())
        return;
      if (m.size() == 1) {
        pointers_.clear();
        return;
      }
      pointers_.write().erase(v);
    } else {
      const auto &m = pointers_.read();
      auto it = m.find(v);
      if (it != m.end() && it->second == p)
        return;
      pointers_.write()[v] = std::move(p);
    }
  }

  const PointerMap &pointers() const { return pointers_.read(); }
  PointerMap &pointers() { return pointers_.write(); }
  bool samePointersBacking(const SplitWrappedIntervalState &o) const {
    return pointers_.sameBacking(o.pointers_);
  }

  RegionMap &regionMemory() { return regionMemory_.write(); }
  const RegionMap &regionMemory() const { return regionMemory_.read(); }
  const RegionMap &regionMemoryRead() const { return regionMemory_.read(); }
  bool sameRegionMemoryBacking(const SplitWrappedIntervalState &o) const {
    return regionMemory_.sameBacking(o.regionMemory_);
  }

  PointerRegionMap &pointerRegionMemory() {
    return pointerRegionMemory_.write();
  }
  const PointerRegionMap &pointerRegionMemory() const {
    return pointerRegionMemory_.read();
  }
  const PointerRegionMap &pointerRegionMemoryRead() const {
    return pointerRegionMemory_.read();
  }
  bool samePointerRegionMemoryBacking(
      const SplitWrappedIntervalState &o) const {
    return pointerRegionMemory_.sameBacking(o.pointerRegionMemory_);
  }

  std::set<uint32_t> &zeroInitRegions() { return zeroInitRegions_.write(); }
  const std::set<uint32_t> &zeroInitRegions() const {
    return zeroInitRegions_.read();
  }
  const std::set<uint32_t> &zeroInitRegionsRead() const {
    return zeroInitRegions_.read();
  }
  bool sameZeroInitRegionsBacking(const SplitWrappedIntervalState &o) const {
    return zeroInitRegions_.sameBacking(o.zeroInitRegions_);
  }
  void eraseZeroInitRegion(uint32_t rid) {
    const auto &z = zeroInitRegions_.read();
    if (z.find(rid) == z.end())
      return;
    if (z.size() == 1) {
      zeroInitRegions_.clear();
      return;
    }
    zeroInitRegions_.write().erase(rid);
  }

  void clearRegionMemory() {
    if (!regionMemory_.empty())
      regionMemory_.clear();
    if (!pointerRegionMemory_.empty())
      pointerRegionMemory_.clear();
    if (!zeroInitRegions_.empty())
      zeroInitRegions_.clear();
  }

  bool operator==(const SplitWrappedIntervalState &o) const {
    if (isBottom_ != o.isBottom_)
      return false;
    if (isBottom_)
      return true;
    return values_ == o.values_ && pointers_ == o.pointers_ &&
           regionMemory_ == o.regionMemory_ &&
           pointerRegionMemory_ == o.pointerRegionMemory_ &&
           zeroInitRegions_ == o.zeroInitRegions_;
  }
  bool operator!=(const SplitWrappedIntervalState &o) const {
    return !(*this == o);
  }

  void print(llvm::raw_ostream &out) const;

private:
  friend class SplitWrappedIntervalDomain;
  friend class ReducedSplitWrappedKnownBitsDomain;

  template <typename T> class CowStorage {
  public:
    CowStorage() : ptr_(emptyShared()) {}
    CowStorage(const CowStorage &) = default;
    CowStorage &operator=(const CowStorage &) = default;
    CowStorage(CowStorage &&other) noexcept
        : ptr_(std::move(other.ptr_)), version_(other.version_) {
      other.ptr_ = emptyShared();
      other.version_ = 1;
    }
    CowStorage &operator=(CowStorage &&other) noexcept {
      if (this != &other) {
        ptr_ = std::move(other.ptr_);
        version_ = other.version_;
        other.ptr_ = emptyShared();
        other.version_ = 1;
      }
      return *this;
    }

    const T &read() const { return *ptr_; }
    T &write() {
      ensureUnique();
      version_ = reduced_product_detail::nextCowStateVersion();
      return *ptr_;
    }
    void clear() {
      ptr_ = emptyShared();
      version_ = 1;
    }
    std::uint64_t version() const noexcept { return version_; }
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
      if (ptr_.use_count() > 1)
        ptr_ = std::make_shared<T>(*ptr_);
    }

    std::shared_ptr<T> ptr_;
    std::uint64_t version_ = 1;
  };

  bool isBottom_ = false;
  CowStorage<ValueMap> values_;
  CowStorage<PointerMap> pointers_;
  CowStorage<RegionMap> regionMemory_;
  CowStorage<PointerRegionMap> pointerRegionMemory_;
  CowStorage<std::set<uint32_t>> zeroInitRegions_;
};

/// Split Wrapped Interval abstract domain for Plasma.
class SplitWrappedIntervalDomain final
    : public AbstractDomain<Transition, SplitWrappedIntervalState> {
public:
  using State = SplitWrappedIntervalState;

  static std::vector<const llvm::Value *> trackedVariables(const State &state) {
    std::vector<const llvm::Value *> result;
    result.reserve(state.values().size());
    for (const auto &entry : state.values())
      result.push_back(entry.first);
    return result;
  }

  SplitWrappedIntervalDomain() = default;
  explicit SplitWrappedIntervalDomain(const BlockTransferPolicy *policy)
      : blockTransferPolicy_(policy) {}
  SplitWrappedIntervalDomain(const BlockTransferPolicy *policy,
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
  void setWideningGrowthRate(unsigned rate) {
    wideningGrowthRate_ = std::max(2u, rate);
  }
  unsigned getWideningGrowthRate() const { return wideningGrowthRate_; }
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
  State meet(const State &a, const State &b) const override;
  bool supportsMeet() const override { return true; }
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

  State post(const Transition &t, const State &in) const override;
  bool supportsBackwardPost() const override { return true; }
  State backwardPost(const Transition &t, const State &preInvariant,
                     const State &postState) const override;
  State postCall(const Transition &t, const State &callerState) const override;
  State postReturn(const Transition &t, const State &callerState,
                   const State &calleeSummary) const override;

  static SplitWrappedInterval querySplitWrapped(const State &state,
                                                const llvm::Value *v);
  static Interval queryInterval(const State &state, const llvm::Value *v);
  static Interval queryUnsignedInterval(const State &state,
                                        const llvm::Value *v);
  static PointerAbstractValue
  queryPointer(const State &state, const llvm::Value *v,
               const HeapRegionOracle *oracle = nullptr);
  static void refineSplitWrapped(State &state, const llvm::Value *v,
                                 const SplitWrappedInterval &sw);
  static void refineInterval(State &state, const llvm::Value *v,
                             const Interval &iv);

  State assumeCondition(const State &in, const llvm::Value *condition,
                        bool truthy = true) const;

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

private:
  const BlockTransferPolicy *blockTransferPolicy_ = nullptr;
  lotus::AliasAnalysisWrapper *aliasAnalysis_ = nullptr;
  const HeapRegionOracle *oracle_ = nullptr;
  WrapPolicy wrapPolicy_ = WrapPolicy::AssumeNoUB;
  unsigned wideningGrowthRate_ = 8;
  mutable std::shared_ptr<const HeapRegionOracle> ownedOracle_;
  mutable const llvm::Module *ownedOracleModule_ = nullptr;
};

//===----------------------------------------------------------------------===//
// ReducedSplitWrappedKnownBitsDomain (Crab switv_stnum_domain analogue)
//===----------------------------------------------------------------------===//

struct ReducedSplitWrappedKnownBitsState {
  SplitWrappedIntervalState splitWrapped;
  KnownBitsState knownBits;
  bool isReduced = true;

  ReducedSplitWrappedKnownBitsState() = default;
  explicit ReducedSplitWrappedKnownBitsState(bool isBot)
      : splitWrapped(isBot), knownBits(isBot), isReduced(true) {}
  ReducedSplitWrappedKnownBitsState(SplitWrappedIntervalState sw,
                                    KnownBitsState kb,
                                    bool reduced = false)
      : splitWrapped(std::move(sw)), knownBits(std::move(kb)),
        isReduced(reduced) {
    if (splitWrapped.isBottom() || knownBits.isBottom()) {
      splitWrapped.setBottom(true);
      knownBits.setBottom(true);
      isReduced = true;
    }
  }

  bool isBottom() const {
    return splitWrapped.isBottom() || knownBits.isBottom();
  }
  void setBottom(bool b) {
    splitWrapped.setBottom(b);
    knownBits.setBottom(b);
  }

  bool operator==(const ReducedSplitWrappedKnownBitsState &o) const {
    if (isBottom() != o.isBottom())
      return false;
    if (isBottom())
      return true;
    return splitWrapped == o.splitWrapped && knownBits == o.knownBits;
  }
  bool operator!=(const ReducedSplitWrappedKnownBitsState &o) const {
    return !(*this == o);
  }

  void print(llvm::raw_ostream &out) const;
};

/// Reduced product of SplitWrappedIntervalDomain x KnownBitsDomain.
///
/// Performs bidirectional variable and region-memory reduction on every
/// transfer, join, meet, narrow, postCall, and postReturn, while delaying
/// reduction during widen / widenWithThresholds to preserve widening
/// termination.
class ReducedSplitWrappedKnownBitsDomain final
    : public AbstractDomain<Transition, ReducedSplitWrappedKnownBitsState> {
public:
  using State = ReducedSplitWrappedKnownBitsState;

  ReducedSplitWrappedKnownBitsDomain() = default;
  explicit ReducedSplitWrappedKnownBitsDomain(const BlockTransferPolicy *policy)
      : swDomain_(policy), kbDomain_(policy) {}
  ReducedSplitWrappedKnownBitsDomain(const BlockTransferPolicy *policy,
                                     lotus::AliasAnalysisWrapper *aa,
                                     const HeapRegionOracle *oracle = nullptr)
      : swDomain_(policy, aa, oracle), kbDomain_(policy, aa, oracle) {}

  void setBlockTransferPolicy(const BlockTransferPolicy *policy) {
    swDomain_.setBlockTransferPolicy(policy);
    kbDomain_.setBlockTransferPolicy(policy);
  }
  void setWrapPolicy(WrapPolicy policy) {
    swDomain_.setWrapPolicy(policy);
    kbDomain_.setWrapPolicy(policy);
  }
  WrapPolicy getWrapPolicy() const { return swDomain_.getWrapPolicy(); }
  void setWideningGrowthRate(unsigned rate) {
    swDomain_.setWideningGrowthRate(rate);
  }
  void setAliasAnalysis(lotus::AliasAnalysisWrapper *aa) {
    swDomain_.setAliasAnalysis(aa);
    kbDomain_.setAliasAnalysis(aa);
  }
  void setRegionOracle(const HeapRegionOracle *oracle) {
    swDomain_.setRegionOracle(oracle);
    kbDomain_.setRegionOracle(oracle);
  }

  SplitWrappedIntervalDomain &splitWrappedDomain() { return swDomain_; }
  const SplitWrappedIntervalDomain &splitWrappedDomain() const {
    return swDomain_;
  }
  KnownBitsDomain &knownBitsDomain() { return kbDomain_; }
  const KnownBitsDomain &knownBitsDomain() const { return kbDomain_; }

  static void reduceVariable(State &state, const llvm::Value *v);
  static void reduce(State &state);

  State top() const override { return State(false); }
  State bottom() const override { return State(true); }
  bool isBottom(const State &s) const override { return s.isBottom(); }

  bool leq(const State &a, const State &b) const override;
  State join(const State &a, const State &b) const override;
  State meet(const State &a, const State &b) const override;
  bool supportsMeet() const override { return true; }
  /// Widening intentionally delays reduction to guarantee termination.
  State widen(const State &previous, const State &next) const override;
  State
  widenWithThresholds(const State &previous, const State &next,
                      const std::vector<int64_t> &thresholds) const override;
  State narrow(const State &previous, const State &next) const override;
  State
  narrowWithThresholds(const State &previous, const State &next,
                       const std::vector<int64_t> &thresholds) const override;
  bool supportsNarrowing() const override { return true; }

  State post(const Transition &t, const State &in) const override;
  bool supportsBackwardPost() const override { return true; }
  State backwardPost(const Transition &t, const State &preInvariant,
                     const State &postState) const override;
  State postCall(const Transition &t, const State &callerState) const override;
  State postReturn(const Transition &t, const State &callerState,
                   const State &calleeSummary) const override;

  static SplitWrappedInterval querySplitWrapped(const State &state,
                                                const llvm::Value *v);
  static KnownBitsValue queryKnownBits(const State &state,
                                       const llvm::Value *v);
  static Interval queryInterval(const State &state, const llvm::Value *v);
  static Interval queryUnsignedInterval(const State &state,
                                        const llvm::Value *v);
  static PointerAbstractValue
  queryPointer(const State &state, const llvm::Value *v,
               const HeapRegionOracle *oracle = nullptr);

  State assumeCondition(const State &in, const llvm::Value *condition,
                        bool truthy = true) const;

  static std::vector<const llvm::Value *> trackedVariables(const State &state);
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

private:
  SplitWrappedIntervalDomain swDomain_;
  KnownBitsDomain kbDomain_;
};

} // namespace plasma
} // namespace lotus
