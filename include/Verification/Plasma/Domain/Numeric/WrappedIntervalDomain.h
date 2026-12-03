//===-- Verification/Plasma/Domain/WrappedIntervalDomain.h ------------------===//
//
// Signedness-agnostic Wrapped Interval domain (Navas et al.
// VMCAI 2012) over modular bitvector circles Z / 2^w Z (w in [1, 64]) with
// first-class pointer tracking, region memory, threshold widening, narrowing,
// and affine sub/add backward refinement for unsigned range checks.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Value.h"

#include "Verification/Plasma/Support/BlockTransferPolicy.h"
#include "Verification/Plasma/Support/Transition.h"
#include "Verification/Plasma/Domain/Core/AbstractDomain.h"
#include "Verification/Plasma/Domain/Core/DomainTransform.h"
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
#include <vector>

namespace llvm {
class Module;
class raw_ostream;
} // namespace llvm

namespace lotus {
class AliasAnalysisWrapper;
namespace plasma {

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
    bool operator!=(const AffineOrigin &o) const { return !(*this == o); }
  };

  using ValueMap = llvm::DenseMap<const llvm::Value *, WrappedInterval>;
  using OriginMap = llvm::DenseMap<const llvm::Value *, AffineOrigin>;
  struct OriginUserSet : llvm::SmallVector<const llvm::Value *, 2> {
    using llvm::SmallVector<const llvm::Value *, 2>::SmallVector;
    std::size_t count(const llvm::Value *v) const {
      for (const llvm::Value *e : *this) {
        if (e == v)
          return 1u;
      }
      return 0u;
    }
  };
  using OriginUserMap = llvm::DenseMap<const llvm::Value *, OriginUserSet>;
  using PointerMap = llvm::DenseMap<const llvm::Value *, PointerAbstractValue>;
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
    const auto &m = values_.read();
    auto it = m.find(v);
    if (it == m.end())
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
    if (wv.isTop()) {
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
      if (it != m.end() && it->second == wv)
        return;
      values_.write()[v] = std::move(wv);
    }
  }
  ValueMap &valuesWrite() { return values_.write(); }
  const ValueMap &values() const { return values_.read(); }

  std::optional<AffineOrigin> getOrigin(const llvm::Value *v) const {
    const auto &m = origins_.read();
    auto it = m.find(v);
    if (it == m.end())
      return std::nullopt;
    return it->second;
  }
  void setOrigin(const llvm::Value *v, AffineOrigin origin) {
    if (isBottom_)
      return;
    if (!v || !origin.base || origin.base == v ||
        llvm::isa<llvm::Constant>(origin.base) ||
        !v->getType()->isIntegerTy() ||
        !origin.base->getType()->isIntegerTy() ||
        v->getType()->getIntegerBitWidth() > 64 ||
        origin.base->getType()->getIntegerBitWidth() > 64 ||
        (origin.sign != 1 && origin.sign != -1) ||
        (origin.other &&
         (origin.other == v || !origin.other->getType()->isIntegerTy() ||
          origin.other->getType()->getIntegerBitWidth() > 64))) {
      clearOrigin(v);
      return;
    }
    const auto &oRead = origins_.read();
    auto existing = oRead.find(v);
    if (existing != oRead.end() && existing->second == origin)
      return;
    clearOrigin(v);
    origins_.write()[v] = origin;
    auto &uMap = originUsers_.write();
    auto addUniqueUser = [](OriginUserSet &vec, const llvm::Value *u) {
      for (const llvm::Value *e : vec) {
        if (e == u)
          return;
      }
      vec.push_back(u);
    };
    addUniqueUser(uMap[origin.base], v);
    if (origin.other)
      addUniqueUser(uMap[origin.other], v);
  }
  void clearOrigin(const llvm::Value *v) {
    if (origins_.empty())
      return;
    const auto &oRead = origins_.read();
    auto foundRead = oRead.find(v);
    if (foundRead == oRead.end())
      return;
    const AffineOrigin oldOrigin = foundRead->second;
    if (oRead.size() == 1) {
      origins_.clear();
      originUsers_.clear();
      return;
    }
    origins_.write().erase(v);
    auto &uMap = originUsers_.write();
    for (const auto *source : {oldOrigin.base, oldOrigin.other}) {
      if (!source)
        continue;
      auto users = uMap.find(source);
      if (users != uMap.end()) {
        auto &vec = users->second;
        for (std::size_t i = 0; i < vec.size(); ++i) {
          if (vec[i] == v) {
            vec[i] = vec.back();
            vec.pop_back();
            break;
          }
        }
        if (vec.empty())
          uMap.erase(users);
      }
    }
  }
  void forgetOriginRelations(const llvm::Value *v) {
    if (origins_.empty())
      return;
    const auto &uRead = originUsers_.read();
    auto users = uRead.find(v);
    if (users != uRead.end()) {
      const OriginUserSet dependents = users->second;
      for (const auto *dependent : dependents)
        clearOrigin(dependent);
    }
    clearOrigin(v);
  }
  const OriginUserSet &originUsers(const llvm::Value *v) const {
    static const OriginUserSet empty;
    const auto &uMap = originUsers_.read();
    auto found = uMap.find(v);
    return found == uMap.end() ? empty : found->second;
  }
  const OriginMap &origins() const { return origins_.read(); }
  bool hasAnyOriginRelation(const llvm::Value *v) const {
    if (!v)
      return false;
    return origins_.read().count(v) != 0 || originUsers_.read().count(v) != 0;
  }

  RegionMap &regionMemory() { return regionMemory_.write(); }
  const RegionMap &regionMemory() const { return regionMemory_.read(); }
  const RegionMap &regionMemoryRead() const { return regionMemory_.read(); }
  WrappedRegionMap &wrappedRegionMemory() {
    return wrappedRegionMemory_.write();
  }
  const WrappedRegionMap &wrappedRegionMemory() const {
    return wrappedRegionMemory_.read();
  }
  const WrappedRegionMap &wrappedRegionMemoryRead() const {
    return wrappedRegionMemory_.read();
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
  std::optional<PointerAbstractValue> getPointer(const llvm::Value *v) const {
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
  PointerMap &pointers() { return pointers_.write(); }
  const PointerMap &pointers() const { return pointers_.read(); }
  std::set<uint32_t> &zeroInitRegions() { return zeroInitRegions_.write(); }
  const std::set<uint32_t> &zeroInitRegions() const {
    return zeroInitRegions_.read();
  }
  const std::set<uint32_t> &zeroInitRegionsRead() const {
    return zeroInitRegions_.read();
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
    if (!wrappedRegionMemory_.empty())
      wrappedRegionMemory_.clear();
    if (!pointerRegionMemory_.empty())
      pointerRegionMemory_.clear();
    if (!zeroInitRegions_.empty())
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
  bool operator!=(const WrappedIntervalState &o) const {
    return !(*this == o);
  }

  void print(llvm::raw_ostream &out) const;

private:
  friend class WrappedIntervalDomain;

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
      static const std::shared_ptr<T> empty = std::make_shared<T>();
      return empty;
    }
    void ensureUnique() {
      if (ptr_.use_count() > 1)
        ptr_ = std::make_shared<T>(*ptr_);
    }

    std::shared_ptr<T> ptr_;
  };

  bool isBottom_ = false;
  CowStorage<ValueMap> values_;
  CowStorage<OriginMap> origins_;
  CowStorage<OriginUserMap> originUsers_;
  CowStorage<RegionMap> regionMemory_;
  CowStorage<WrappedRegionMap> wrappedRegionMemory_;
  CowStorage<PointerMap> pointers_;
  CowStorage<PointerRegionMap> pointerRegionMemory_;
  CowStorage<std::set<uint32_t>> zeroInitRegions_;
};

class WrappedIntervalDomain final
    : public AbstractDomain<Transition, WrappedIntervalState> {
public:
  using State = WrappedIntervalState;
  static std::vector<const llvm::Value *> trackedVariables(const State &state) {
    std::vector<const llvm::Value *> result;
    result.reserve(state.values().size());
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
  static void refineInterval(State &state, const llvm::Value *v,
                             const Interval &iv);

  State post(const Transition &t, const State &in) const override;
  bool supportsBackwardPost() const override { return true; }
  State backwardPost(const Transition &t, const State &preInvariant,
                     const State &postState) const override;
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
  unsigned wideningGrowthFactor_ = 8;
  mutable std::shared_ptr<const HeapRegionOracle> ownedOracle_;
  mutable const llvm::Module *ownedOracleModule_ = nullptr;
};

} // namespace plasma
} // namespace lotus
