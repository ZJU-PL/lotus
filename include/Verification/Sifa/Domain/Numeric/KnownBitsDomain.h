//===-- Verification/Sifa/Domain/Numeric/KnownBitsDomain.h ----------------===//
//
// Bit-level KnownBits / tristate-number (tnum) abstract domain for Sifa.
//
// Wraps llvm::KnownBits (arbitrary-bitwidth APInt known-zero and known-one
// masks) with a persistent map state (PersistentMap) and region memory for
// O(1) state copy, pointer-identity short-circuiting, exact bitwise/arithmetic
// transfers, and bitmask condition refinement (e.g. (x & mask) == val).
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/ADT/APInt.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/ConstantRange.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/Value.h"
#include "llvm/Support/KnownBits.h"

#include "Verification/Sifa/BlockTransferPolicy.h"
#include "Verification/Sifa/Cfg/Transition.h"
#include "Verification/Sifa/Domain/Core/AbstractDomain.h"
#include "Verification/Sifa/Domain/Primitives/IntervalValue.h"
#include "Verification/Sifa/Domain/Primitives/MachineInt.h"
#include "Verification/Sifa/Domain/Primitives/PersistentMap.h"
#include "Verification/Sifa/HeapRegionOracle.h"
#include "Verification/Sifa/RegionMemoryMap.h"

#include <cstdint>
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
namespace sifa {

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

  static KnownBitsValue fromConstantRange(const llvm::ConstantRange &cr);

  unsigned bitWidth() const { return bits_.getBitWidth(); }
  const llvm::KnownBits &raw() const { return bits_; }
  const llvm::APInt &knownZero() const { return bits_.Zero; }
  const llvm::APInt &knownOne() const { return bits_.One; }
  llvm::APInt unknownMask() const { return ~(bits_.Zero | bits_.One); }

  bool isBottom() const { return isBottom_ || bits_.hasConflict(); }
  bool isTop() const { return !isBottom() && bits_.isUnknown(); }
  bool hasConflict() const { return isBottom_ || bits_.hasConflict(); }
  bool isConstant() const { return !isBottom() && bits_.isConstant(); }
  bool isZero() const { return !isBottom() && bits_.isZero(); }
  bool isAllOnes() const { return !isBottom() && bits_.isAllOnes(); }
  bool isNonZero() const { return !isBottom() && bits_.isNonZero(); }
  bool isNegative() const { return !isBottom() && bits_.isNegative(); }
  bool isNonNegative() const { return !isBottom() && bits_.isNonNegative(); }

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
    if (isBottom() || other.isBottom())
      return isBottom() == other.isBottom();
    if (isTop() && other.isTop())
      return true;
    return bitWidth() == other.bitWidth() && bits_.Zero == other.bits_.Zero &&
           bits_.One == other.bits_.One;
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
};

/// Functional state for KnownBitsDomain backed by PersistentMap (O(1) copy +
/// pointer-identity short-circuiting) and sparse region memory.
class KnownBitsState {
public:
  using ValueMap = PersistentMap<const llvm::Value *, KnownBitsValue>;
  using RegionMap = RegionMemoryMap<KnownBitsValue, KnownBitsRegionOps>;

  KnownBitsState() = default;
  explicit KnownBitsState(bool isBot) : isBottom_(isBot) {}

  bool isBottom() const { return isBottom_; }
  void setBottom(bool b) {
    isBottom_ = b;
    if (isBottom_) {
      values_ = ValueMap{};
      regionMemory_.clear();
      zeroInitRegions_.clear();
    }
  }

  std::optional<KnownBitsValue> get(const llvm::Value *v) const {
    if (isBottom_ || !v)
      return std::nullopt;
    const KnownBitsValue *found = values_.find(v);
    if (!found)
      return std::nullopt;
    return *found;
  }

  void set(const llvm::Value *v, KnownBitsValue kb) {
    if (!v || isBottom_)
      return;
    if (kb.isBottom()) {
      setBottom(true);
      return;
    }
    if (kb.isTop())
      values_ = values_.erase(v);
    else
      values_ = values_.set(v, std::move(kb));
  }

  const ValueMap &values() const { return values_; }
  ValueMap &values() { return values_; }

  RegionMap &regionMemory() { return regionMemory_; }
  const RegionMap &regionMemory() const { return regionMemory_; }

  std::set<uint32_t> &zeroInitRegions() { return zeroInitRegions_; }
  const std::set<uint32_t> &zeroInitRegions() const { return zeroInitRegions_; }

  void clearRegionMemory() {
    regionMemory_.clear();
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
  bool isBottom_ = false;
  ValueMap values_;
  RegionMap regionMemory_;
  std::set<uint32_t> zeroInitRegions_;
};

/// Bit-level KnownBits (tnum) abstract domain for Sifa.
class KnownBitsDomain final
    : public AbstractDomain<Transition, KnownBitsState> {
public:
  using State = KnownBitsState;

  static std::vector<const llvm::Value *> trackedVariables(const State &state) {
    std::vector<const llvm::Value *> result;
    state.values().forEach([&](const llvm::Value *v, const KnownBitsValue &) {
      result.push_back(v);
    });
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

  State post(const Transition &t, const State &in) const override;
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

} // namespace sifa
} // namespace lotus
