//===-- Verification/Plasma/Domain/Numeric/KnownBitsDomain.h ----------------===//
//
// Bit-level KnownBits / tristate-number (tnum) abstract domain for Plasma.
//
// Wraps llvm::KnownBits (arbitrary-bitwidth APInt known-zero and known-one
// masks) with a persistent map state (PersistentMap) and region memory for
// O(1) state copy, pointer-identity short-circuiting, exact bitwise/arithmetic
// transfers, and bitmask condition refinement (e.g. (x & mask) == val).
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/ConstantRange.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/Value.h"
#include "llvm/Support/KnownBits.h"

#include "Verification/Plasma/Support/BlockTransferPolicy.h"
#include "Verification/Plasma/Support/Transition.h"
#include "Verification/Plasma/Domain/Core/AbstractDomain.h"
#include "Verification/Plasma/Domain/Core/DomainTransform.h"
#include "Verification/Plasma/Domain/Primitives/IntervalValue.h"
#include "Verification/Plasma/Domain/Primitives/MachineInt.h"
#include "Verification/Plasma/Domain/Primitives/PersistentMap.h"
#include "Verification/Plasma/Memory/HeapRegionOracle.h"
#include "Verification/Plasma/Memory/RegionMemoryMap.h"

#include <atomic>
#include <cstdint>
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

namespace reduced_product_detail {
inline std::uint64_t nextCowStateVersion() noexcept {
  static std::atomic<std::uint64_t> counter{2};
  return counter.fetch_add(1, std::memory_order_relaxed);
}

struct VarTouchScope {
  llvm::SmallVector<const llvm::Value *, 16> touched;
  VarTouchScope *prev = nullptr;
  static VarTouchScope *&current() noexcept {
    thread_local VarTouchScope *slot = nullptr;
    return slot;
  }
  VarTouchScope() noexcept : prev(current()) { current() = this; }
  ~VarTouchScope() noexcept { current() = prev; }
  VarTouchScope(const VarTouchScope &) = delete;
  VarTouchScope &operator=(const VarTouchScope &) = delete;
};

inline void recordTouchedVar(const llvm::Value *v) noexcept {
  if (auto *scope = VarTouchScope::current())
    scope->touched.push_back(v);
}
} // namespace reduced_product_detail

/// Arbitrary-bitwidth bit-level abstract value (tnum / KnownBits).
///
/// Each bit position is one of four lattice elements:
/// - Bottom (conflict: both known 0 and known 1 -> whole value is bottom)
/// - Known 0 (Zero[i] == 1, One[i] == 0)
/// - Known 1 (Zero[i] == 0, One[i] == 1)
/// - Unknown / Top (Zero[i] == 0, One[i] == 0)
///
/// Height is finite (2 * bitWidth + 1), so widening == join always terminates.
class KnownBitsValue {
public:
  KnownBitsValue() : bits_(64), isBottom_(false) {}

  explicit KnownBitsValue(unsigned width, bool isBot = false)
      : bits_(normalizeWidth(width)), isBottom_(isBot) {}

  static KnownBitsValue top(unsigned width = 64) {
    return KnownBitsValue(width, false);
  }

  static KnownBitsValue bottom(unsigned width = 64) {
    return KnownBitsValue(width, true);
  }

  static KnownBitsValue constant(const llvm::APInt &c) {
    KnownBitsValue v(c.getBitWidth(), false);
    v.bits_ = llvm::KnownBits::makeConstant(c);
    return v;
  }

  static KnownBitsValue constant(uint64_t val, unsigned width) {
    return constant(llvm::APInt(normalizeWidth(width), val, false));
  }

  static KnownBitsValue fromMachineInt(const MachineInt &m) {
    return constant(m.toAPInt());
  }

  static KnownBitsValue fromKnownBits(llvm::KnownBits kb) {
    const unsigned w = kb.getBitWidth();
    if (w == 0)
      return top(64);
    if (kb.hasConflict())
      return bottom(w);
    KnownBitsValue v(w, false);
    v.bits_ = std::move(kb);
    return v;
  }

  static KnownBitsValue fromWords(unsigned width, uint64_t zero, uint64_t one) {
    const unsigned w = normalizeWidth(width);
    if (w <= 64) {
      const uint64_t m = (w == 64) ? ~uint64_t{0} : ((uint64_t{1} << w) - 1);
      zero &= m;
      one &= m;
      if ((zero & one) != 0)
        return bottom(w);
      return fromWordsKnownValid(w, zero, one);
    }
    llvm::KnownBits kb(w);
    kb.Zero = llvm::APInt(w, zero);
    kb.One = llvm::APInt(w, one);
    if (kb.hasConflict())
      return bottom(w);
    return fromKnownBits(std::move(kb));
  }

  static KnownBitsValue fromWordsKnownValid(unsigned width, uint64_t zero,
                                            uint64_t one) {
    const unsigned w = normalizeWidth(width);
    KnownBitsValue v(w, false);
    if (zero != 0)
      v.bits_.Zero = zero;
    if (one != 0)
      v.bits_.One = one;
    return v;
  }

  static KnownBitsValue fromConstantRange(const llvm::ConstantRange &cr);

  unsigned bitWidth() const { return bits_.getBitWidth(); }
  uint64_t zeroWord64() const { return *bits_.Zero.getRawData(); }
  uint64_t oneWord64() const { return *bits_.One.getRawData(); }
  const llvm::KnownBits &raw() const { return bits_; }
  const llvm::APInt &knownZero() const { return bits_.Zero; }
  const llvm::APInt &knownOne() const { return bits_.One; }
  llvm::APInt unknownMask() const { return ~(bits_.Zero | bits_.One); }

  bool isBottom() const { return isBottom_; }
  bool isTop() const {
    if (isBottom_)
      return false;
    if (bits_.getBitWidth() <= 64)
      return *bits_.Zero.getRawData() == 0 && *bits_.One.getRawData() == 0;
    return bits_.isUnknown();
  }
  bool hasConflict() const { return isBottom_; }
  bool isConstant() const { return !isBottom_ && bits_.isConstant(); }
  bool isZero() const { return !isBottom_ && bits_.isZero(); }
  bool isAllOnes() const { return !isBottom_ && bits_.isAllOnes(); }
  bool isNonZero() const { return !isBottom_ && bits_.isNonZero(); }
  bool isNegative() const { return !isBottom_ && bits_.isNegative(); }
  bool isNonNegative() const { return !isBottom_ && bits_.isNonNegative(); }

  const llvm::APInt &constantValue() const { return bits_.getConstant(); }

  bool contains(const llvm::APInt &v) const {
    if (isBottom() || v.getBitWidth() != bitWidth())
      return false;
    return (v & bits_.Zero).isZero() && ((~v) & bits_.One).isZero();
  }

  bool contains(uint64_t v) const {
    return contains(llvm::APInt(bitWidth(), v, false));
  }

  //--- Lattice operations ----------------------------------------------------

  bool leq(const KnownBitsValue &other) const;
  KnownBitsValue join(const KnownBitsValue &other) const;
  KnownBitsValue meet(const KnownBitsValue &other) const;
  KnownBitsValue widen(const KnownBitsValue &next) const { return join(next); }
  KnownBitsValue narrow(const KnownBitsValue &next) const { return meet(next); }

  //--- Arithmetic, bitwise, shift, and cast transfers ------------------------

  KnownBitsValue add(const KnownBitsValue &rhs, bool nsw = false,
                     bool nuw = false) const;
  KnownBitsValue sub(const KnownBitsValue &rhs, bool nsw = false,
                     bool nuw = false) const;
  KnownBitsValue mul(const KnownBitsValue &rhs, bool selfMul = false) const;
  KnownBitsValue udiv(const KnownBitsValue &rhs) const;
  KnownBitsValue sdiv(const KnownBitsValue &rhs) const;
  KnownBitsValue urem(const KnownBitsValue &rhs) const;
  KnownBitsValue srem(const KnownBitsValue &rhs) const;
  KnownBitsValue and_(const KnownBitsValue &rhs) const;
  KnownBitsValue or_(const KnownBitsValue &rhs) const;
  KnownBitsValue xor_(const KnownBitsValue &rhs) const;
  KnownBitsValue bitNot() const;
  KnownBitsValue negate() const;
  KnownBitsValue shl(const KnownBitsValue &rhs) const;
  KnownBitsValue lshr(const KnownBitsValue &rhs) const;
  KnownBitsValue ashr(const KnownBitsValue &rhs) const;

  KnownBitsValue trunc(unsigned dstWidth) const;
  KnownBitsValue zext(unsigned dstWidth) const;
  KnownBitsValue sext(unsigned dstWidth) const;

  //--- Comparison predicates -------------------------------------------------

  std::optional<bool> eq(const KnownBitsValue &rhs) const;
  std::optional<bool> ne(const KnownBitsValue &rhs) const;
  std::optional<bool> ult(const KnownBitsValue &rhs) const;
  std::optional<bool> ule(const KnownBitsValue &rhs) const;
  std::optional<bool> ugt(const KnownBitsValue &rhs) const;
  std::optional<bool> uge(const KnownBitsValue &rhs) const;
  std::optional<bool> slt(const KnownBitsValue &rhs) const;
  std::optional<bool> sle(const KnownBitsValue &rhs) const;
  std::optional<bool> sgt(const KnownBitsValue &rhs) const;
  std::optional<bool> sge(const KnownBitsValue &rhs) const;
  std::optional<bool> icmp(llvm::CmpInst::Predicate pred,
                           const KnownBitsValue &rhs) const;

  //--- Conversions & reductions ----------------------------------------------

  llvm::ConstantRange toConstantRange(bool isSigned = false) const;
  Interval toSignedInterval() const;
  Interval toUnsignedInterval() const;

  bool operator==(const KnownBitsValue &other) const {
    if (isBottom_ || other.isBottom_)
      return isBottom_ == other.isBottom_;
    const unsigned w = bitWidth();
    if (w != other.bitWidth())
      return isTop() && other.isTop();
    if (w <= 64) {
      return *bits_.Zero.getRawData() == *other.bits_.Zero.getRawData() &&
             *bits_.One.getRawData() == *other.bits_.One.getRawData();
    }
    return bits_.Zero == other.bits_.Zero && bits_.One == other.bits_.One;
  }
  bool operator!=(const KnownBitsValue &other) const {
    return !(*this == other);
  }

  void print(llvm::raw_ostream &out) const;

private:
  static unsigned normalizeWidth(unsigned w) { return w == 0 ? 1 : w; }

  llvm::KnownBits bits_;
  bool isBottom_ = false;
};

struct KnownBitsRegionOps {
  static KnownBitsValue top() { return KnownBitsValue::top(64); }
  static bool isTop(const KnownBitsValue &v) { return v.isTop(); }
  static KnownBitsValue join(const KnownBitsValue &a, const KnownBitsValue &b) {
    return a.join(b);
  }
  static KnownBitsValue widen(const KnownBitsValue &a,
                              const KnownBitsValue &b) {
    return a.widen(b);
  }
  static KnownBitsValue meet(const KnownBitsValue &a, const KnownBitsValue &b) {
    return a.meet(b);
  }
  static bool leq(const KnownBitsValue &a, const KnownBitsValue &b) {
    return a.leq(b);
  }
  static bool equals(const KnownBitsValue &a, const KnownBitsValue &b) {
    return a == b;
  }
  static std::optional<uint64_t> asConstantBytes(const KnownBitsValue &v,
                                                 uint64_t numBytes) {
    if (!v.isConstant() || numBytes == 0 || numBytes > 8)
      return std::nullopt;
    const unsigned targetBits = static_cast<unsigned>(numBytes * 8);
    if (v.bitWidth() != targetBits &&
        !(numBytes == 1 && v.bitWidth() == 1 && v.isZero()))
      return std::nullopt;
    const uint64_t mask =
        (numBytes >= 8) ? ~uint64_t{0} : ((uint64_t{1} << targetBits) - 1);
    return v.constantValue().getZExtValue() & mask;
  }
  static KnownBitsValue fromConstantBytes(uint64_t rawBits, uint64_t numBytes) {
    if (numBytes == 0 || numBytes > 8)
      return top();
    return KnownBitsValue::constant(rawBits,
                                    static_cast<unsigned>(numBytes * 8));
  }
};

/// State for KnownBitsDomain backed by copy-on-write DenseMap (O(1) copy +
/// in-place mutation) and sparse region memory.
class KnownBitsState {
public:
  using ValueMap = llvm::DenseMap<const llvm::Value *, KnownBitsValue>;
  using RegionMap = RegionMemoryMap<KnownBitsValue, KnownBitsRegionOps>;

  KnownBitsState() = default;
  explicit KnownBitsState(bool isBot) : isBottom_(isBot) {}

  bool isBottom() const { return isBottom_; }
  void setBottom(bool b) {
    isBottom_ = b;
    if (isBottom_) {
      values_.clear();
      regionMemory_.clear();
      zeroInitRegions_.clear();
    }
  }

  std::optional<KnownBitsValue> get(const llvm::Value *v) const {
    if (isBottom_ || !v)
      return std::nullopt;
    const auto &m = values_.read();
    auto it = m.find(v);
    if (it == m.end())
      return std::nullopt;
    return it->second;
  }

  void set(const llvm::Value *v, KnownBitsValue kb) {
    if (!v || isBottom_)
      return;
    if (kb.isBottom()) {
      setBottom(true);
      return;
    }
    if (kb.isTop()) {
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
      if (it != m.end() && it->second == kb)
        return;
      reduced_product_detail::recordTouchedVar(v);
      values_.write()[v] = std::move(kb);
    }
  }

  const ValueMap &values() const { return values_.read(); }
  ValueMap &values() { return values_.write(); }
  std::uint64_t valuesVersion() const noexcept {
    return isBottom_ ? 0 : values_.version();
  }
  bool sameValuesBacking(const KnownBitsState &o) const {
    return values_.sameBacking(o.values_);
  }

  RegionMap &regionMemory() { return regionMemory_.write(); }
  const RegionMap &regionMemory() const { return regionMemory_.read(); }
  const RegionMap &regionMemoryRead() const { return regionMemory_.read(); }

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
    if (!zeroInitRegions_.empty())
      zeroInitRegions_.clear();
  }

  bool operator==(const KnownBitsState &o) const {
    if (isBottom_ != o.isBottom_)
      return false;
    if (isBottom_)
      return true;
    return values_ == o.values_ && regionMemory_ == o.regionMemory_ &&
           zeroInitRegions_ == o.zeroInitRegions_;
  }
  bool operator!=(const KnownBitsState &o) const { return !(*this == o); }

  void print(llvm::raw_ostream &out) const;

private:
  friend class KnownBitsDomain;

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
      if (ptr_.use_count() != 1)
        ptr_ = std::make_shared<T>(*ptr_);
    }
    std::shared_ptr<T> ptr_;
    std::uint64_t version_ = 1;
  };

  bool isBottom_ = false;
  CowStorage<ValueMap> values_;
  CowStorage<RegionMap> regionMemory_;
  CowStorage<std::set<uint32_t>> zeroInitRegions_;
};

/// Bit-level KnownBits (tnum) abstract domain for Plasma.
class KnownBitsDomain final
    : public AbstractDomain<Transition, KnownBitsState> {
public:
  using State = KnownBitsState;

  static std::vector<const llvm::Value *> trackedVariables(const State &state) {
    std::vector<const llvm::Value *> result;
    result.reserve(state.values().size());
    for (const auto &kv : state.values())
      result.push_back(kv.first);
    return result;
  }

  KnownBitsDomain() = default;
  explicit KnownBitsDomain(const BlockTransferPolicy *policy)
      : blockTransferPolicy_(policy) {}
  KnownBitsDomain(const BlockTransferPolicy *policy,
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
  State widen(const State &previous, const State &next) const override {
    return join(previous, next);
  }
  State meet(const State &a, const State &b) const override;
  bool supportsMeet() const override { return true; }
  State narrow(const State &previous, const State &next) const override {
    return meet(previous, next);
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

  static KnownBitsValue queryKnownBits(const State &state,
                                       const llvm::Value *v);
  static Interval queryInterval(const State &state, const llvm::Value *v);
  static void refineKnownBits(State &state, const llvm::Value *v,
                              const KnownBitsValue &kb);
  static void refineInterval(State &state, const llvm::Value *v,
                             const Interval &iv);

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
