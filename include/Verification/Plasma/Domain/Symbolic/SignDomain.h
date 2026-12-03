//===-- Verification/Plasma/Domain/Symbolic/SignDomain.h --------------------===//
//
// Crab-style 8-element extended Sign abstract domain (`SignDomain`) and its
// reduced product with ExplicitValueDomain (`ReducedSignExplicitValueDomain`,
// analogous to Crab's `sign_constant_domain`).
//
// Uses a 3-bit bitmask lattice {Neg=1, Zero=2, Pos=4} giving exact O(1)
// join (bitwise OR), meet (bitwise AND), and partial order ((a & ~b) == 0),
// with sound machine-integer transfer functions respecting WrapPolicy and
// exact signed/unsigned ICmp evaluation and refinement.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/ADT/APInt.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Value.h"

#include "Verification/Plasma/Support/BlockTransferPolicy.h"
#include "Verification/Plasma/Support/Transition.h"
#include "Verification/Plasma/Domain/Core/AbstractDomain.h"
#include "Verification/Plasma/Domain/Core/DomainTransform.h"
#include "Verification/Plasma/Domain/Primitives/IntervalValue.h"
#include "Verification/Plasma/Domain/Primitives/MachineInt.h"
#include "Verification/Plasma/Domain/Primitives/MemoryEffects.h"
#include "Verification/Plasma/Domain/Primitives/PersistentMap.h"
#include "Verification/Plasma/Domain/Symbolic/ExplicitValueDomain.h"
#include "Verification/Plasma/Memory/HeapRegionOracle.h"
#include "Verification/Plasma/Memory/RegionMemoryMap.h"

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <utility>
#include <vector>

namespace llvm {
class Module;
class raw_ostream;
} // namespace llvm

namespace lotus {
class AliasAnalysisWrapper;
namespace plasma {

/// 8-element extended sign abstract value modeled on Crab's `sign` lattice:
///
///          Top (7 = {-, 0, +})
///         /   |   \
///     LEZ(3) NEZ(5) GEZ(6)
///       |\  /   \  /|
///       | \/     \/ |
///       | /\ EQZ /\ |
///     LTZ(1) (2) GTZ(4)
///         \   |   /
///         Bottom (0)
class SignValue {
public:
  static constexpr uint8_t kNegBit = 1u << 0;  // 1 (< 0)
  static constexpr uint8_t kZeroBit = 1u << 1; // 2 (== 0)
  static constexpr uint8_t kPosBit = 1u << 2;  // 4 (> 0)
  static constexpr uint8_t kAllBits = kNegBit | kZeroBit | kPosBit;

  enum class Kind : uint8_t {
    Bottom = 0,
    LTZ = kNegBit,
    EQZ = kZeroBit,
    LEZ = kNegBit | kZeroBit,
    GTZ = kPosBit,
    NEZ = kNegBit | kPosBit,
    GEZ = kZeroBit | kPosBit,
    Top = kAllBits,
  };

  constexpr SignValue() noexcept : mask_(kAllBits) {}
  constexpr explicit SignValue(Kind k) noexcept
      : mask_(static_cast<uint8_t>(k) & kAllBits) {}

  static constexpr SignValue fromMask(uint8_t mask) noexcept {
    return SignValue(static_cast<Kind>(mask & kAllBits));
  }

  static constexpr SignValue bottom() noexcept {
    return SignValue(Kind::Bottom);
  }
  static constexpr SignValue top() noexcept { return SignValue(Kind::Top); }
  static constexpr SignValue ltz() noexcept { return SignValue(Kind::LTZ); }
  static constexpr SignValue eqz() noexcept { return SignValue(Kind::EQZ); }
  static constexpr SignValue lez() noexcept { return SignValue(Kind::LEZ); }
  static constexpr SignValue gtz() noexcept { return SignValue(Kind::GTZ); }
  static constexpr SignValue nez() noexcept { return SignValue(Kind::NEZ); }
  static constexpr SignValue gez() noexcept { return SignValue(Kind::GEZ); }

  static constexpr SignValue fromConstant(int64_t c) noexcept {
    if (c < 0)
      return ltz();
    if (c > 0)
      return gtz();
    return eqz();
  }

  static SignValue fromAPInt(const llvm::APInt &ap) {
    if (ap.isZero())
      return eqz();
    if (ap.getBitWidth() == 1)
      return gtz();
    return ap.isNegative() ? ltz() : gtz();
  }

  static SignValue fromInterval(const Interval &iv);

  constexpr Kind kind() const noexcept { return static_cast<Kind>(mask_); }
  constexpr uint8_t mask() const noexcept { return mask_; }

  constexpr bool isBottom() const noexcept { return mask_ == 0; }
  constexpr bool isTop() const noexcept { return mask_ == kAllBits; }
  constexpr bool isLTZ() const noexcept { return mask_ == kNegBit; }
  constexpr bool isEQZ() const noexcept { return mask_ == kZeroBit; }
  constexpr bool isLEZ() const noexcept {
    return mask_ == (kNegBit | kZeroBit);
  }
  constexpr bool isGTZ() const noexcept { return mask_ == kPosBit; }
  constexpr bool isNEZ() const noexcept {
    return mask_ == (kNegBit | kPosBit);
  }
  constexpr bool isGEZ() const noexcept {
    return mask_ == (kZeroBit | kPosBit);
  }

  constexpr bool containsNegative() const noexcept {
    return (mask_ & kNegBit) != 0;
  }
  constexpr bool containsZero() const noexcept {
    return (mask_ & kZeroBit) != 0;
  }
  constexpr bool containsPositive() const noexcept {
    return (mask_ & kPosBit) != 0;
  }

  constexpr bool isDefinitelyZero() const noexcept { return isEQZ(); }
  constexpr bool isDefinitelyNonZero() const noexcept {
    return !isBottom() && !containsZero();
  }
  constexpr bool isDefinitelyNegative() const noexcept { return isLTZ(); }
  constexpr bool isDefinitelyPositive() const noexcept { return isGTZ(); }
  constexpr bool isDefinitelyNonNegative() const noexcept {
    return !isBottom() && !containsNegative();
  }
  constexpr bool isDefinitelyNonPositive() const noexcept {
    return !isBottom() && !containsPositive();
  }

  //--- O(1) Bitmask Lattice Operations ---------------------------------------

  constexpr bool leq(const SignValue &other) const noexcept {
    return (mask_ & ~other.mask_) == 0;
  }
  constexpr SignValue join(const SignValue &other) const noexcept {
    return fromMask(mask_ | other.mask_);
  }
  constexpr SignValue meet(const SignValue &other) const noexcept {
    return fromMask(mask_ & other.mask_);
  }
  constexpr SignValue widen(const SignValue &next) const noexcept {
    return join(next);
  }
  constexpr SignValue narrow(const SignValue &next) const noexcept {
    return meet(next);
  }

  constexpr bool operator==(const SignValue &other) const noexcept {
    return mask_ == other.mask_;
  }
  constexpr bool operator!=(const SignValue &other) const noexcept {
    return mask_ != other.mask_;
  }

  Interval toInterval(unsigned bitWidth = 64) const;

  //--- Machine-Integer Transfer Functions ------------------------------------

  SignValue negate(unsigned bitWidth = 64, bool nsw = false,
                   WrapPolicy policy = WrapPolicy::AssumeNoUB) const;
  SignValue add(const SignValue &rhs, unsigned bitWidth = 64, bool nsw = false,
                WrapPolicy policy = WrapPolicy::AssumeNoUB) const;
  SignValue sub(const SignValue &rhs, unsigned bitWidth = 64, bool nsw = false,
                WrapPolicy policy = WrapPolicy::AssumeNoUB) const;
  SignValue mul(const SignValue &rhs, unsigned bitWidth = 64, bool nsw = false,
                bool nuw = false,
                WrapPolicy policy = WrapPolicy::AssumeNoUB) const;
  SignValue sdiv(const SignValue &rhs, unsigned bitWidth = 64,
                 WrapPolicy policy = WrapPolicy::AssumeNoUB) const;
  SignValue udiv(const SignValue &rhs, unsigned bitWidth = 64) const;
  SignValue srem(const SignValue &rhs, unsigned bitWidth = 64) const;
  SignValue urem(const SignValue &rhs, unsigned bitWidth = 64) const;

  SignValue bitAnd(const SignValue &rhs) const;
  SignValue bitOr(const SignValue &rhs) const;
  SignValue bitXor(const SignValue &rhs) const;
  SignValue bitNot(unsigned bitWidth = 64) const;

  SignValue shl(const SignValue &rhs, unsigned bitWidth = 64, bool nsw = false,
                WrapPolicy policy = WrapPolicy::AssumeNoUB) const;
  SignValue lshr(const SignValue &rhs, unsigned bitWidth = 64) const;
  SignValue ashr(const SignValue &rhs, unsigned bitWidth = 64) const;

  SignValue trunc(unsigned srcWidth, unsigned dstWidth) const;
  SignValue zext(unsigned srcWidth, unsigned dstWidth) const;
  SignValue sext(unsigned srcWidth, unsigned dstWidth) const;

  //--- Signed & Unsigned Comparisons & Refinement ----------------------------

  std::optional<bool> evaluatePredicate(llvm::CmpInst::Predicate pred,
                                        const SignValue &rhs,
                                        unsigned bitWidth = 64) const;

  static std::pair<SignValue, SignValue>
  refineComparison(llvm::CmpInst::Predicate pred, const SignValue &lhs,
                   const SignValue &rhs, unsigned bitWidth = 64);

  void print(llvm::raw_ostream &out) const;

private:
  uint8_t mask_ = kAllBits;
};

struct SignRegionOps {
  static SignValue top() { return SignValue::top(); }
  static bool isTop(const SignValue &v) { return v.isTop(); }
  static SignValue join(const SignValue &a, const SignValue &b) {
    return a.join(b);
  }
  static SignValue widen(const SignValue &a, const SignValue &b) {
    return a.widen(b);
  }
  static SignValue meet(const SignValue &a, const SignValue &b) {
    return a.meet(b);
  }
  static bool leq(const SignValue &a, const SignValue &b) { return a.leq(b); }
  static bool equals(const SignValue &a, const SignValue &b) { return a == b; }
  static std::optional<uint64_t> asConstantBytes(const SignValue &v,
                                                 uint64_t numBytes) {
    if (!v.isDefinitelyZero() || numBytes == 0 || numBytes > 8)
      return std::nullopt;
    return uint64_t{0};
  }
  static SignValue fromConstantBytes(uint64_t rawBits, uint64_t numBytes) {
    if (numBytes == 0 || numBytes > 8)
      return SignValue::top();
    const uint64_t mask =
        (numBytes >= 8) ? ~uint64_t{0} : ((uint64_t{1} << (numBytes * 8)) - 1);
    const uint64_t v = rawBits & mask;
    if (v == 0)
      return SignValue::eqz();
    const unsigned bits = static_cast<unsigned>(numBytes * 8);
    return (v & (uint64_t{1} << (bits - 1))) ? SignValue::ltz()
                                              : SignValue::gtz();
  }
};

/// Functional state for SignDomain backed by PersistentMap (O(1) copy +
/// pointer-identity short-circuiting) and sparse region memory.
class SignState {
public:
  using ValueMap = PersistentMap<const llvm::Value *, SignValue>;
  using RegionMap = RegionMemoryMap<SignValue, SignRegionOps>;

  SignState() = default;
  explicit SignState(bool isBot) : isBottom_(isBot) {}

  bool isBottom() const { return isBottom_; }
  void setBottom(bool b);

  static SignValue literalSign(const llvm::Value *v);

  SignValue get(const llvm::Value *v) const;
  void set(const llvm::Value *v, SignValue sv);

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

  bool operator==(const SignState &o) const {
    if (isBottom_ != o.isBottom_)
      return false;
    if (isBottom_)
      return true;
    return values_ == o.values_ && regionMemory_ == o.regionMemory_ &&
           zeroInitRegions_ == o.zeroInitRegions_;
  }
  bool operator!=(const SignState &o) const { return !(*this == o); }

  SignState meet(const SignState &other) const;
  SignState narrow(const SignState &other) const { return meet(other); }

  void forget(const llvm::Value *v);
  void forget(const std::vector<const llvm::Value *> &vars);
  void project(const std::set<const llvm::Value *> &keep);
  void rename(const std::map<const llvm::Value *, const llvm::Value *> &names);
  void expand(const llvm::Value *var, const llvm::Value *newVar);
  void minimize();
  void assignCopy(const llvm::Value *destination, const llvm::Value *source);

  void print(llvm::raw_ostream &out) const;

private:
  static void requireVariable(const llvm::Value *v) {
    if (!v || llvm::isa<llvm::Constant>(v) ||
        (!v->getType()->isIntegerTy() && !v->getType()->isPointerTy()))
      throw std::invalid_argument("Expected an integer or pointer variable");
  }

  bool isBottom_ = false;
  ValueMap values_;
  RegionMap regionMemory_;
  std::set<uint32_t> zeroInitRegions_;
};

/// Crab-style 8-element Sign abstract domain for Plasma.
class SignDomain final : public AbstractDomain<Transition, SignState> {
public:
  using State = SignState;

  static std::vector<const llvm::Value *> trackedVariables(const State &state);

  SignDomain() = default;
  explicit SignDomain(const BlockTransferPolicy *policy)
      : blockTransferPolicy_(policy) {}
  SignDomain(const BlockTransferPolicy *policy,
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
  State meet(const State &a, const State &b) const override {
    return a.meet(b);
  }
  bool supportsMeet() const override { return true; }
  State narrow(const State &previous, const State &next) const override {
    return previous.narrow(next);
  }
  bool supportsNarrowing() const override { return true; }

  State forget(State s, const llvm::Value *v) const {
    s.forget(v);
    return s;
  }
  State forget(State s, const std::vector<const llvm::Value *> &vars) const {
    s.forget(vars);
    return s;
  }
  State project(State s, const std::set<const llvm::Value *> &keep) const {
    s.project(keep);
    return s;
  }
  State rename(
      State s,
      const std::map<const llvm::Value *, const llvm::Value *> &names) const {
    s.rename(names);
    return s;
  }
  State expand(State s, const llvm::Value *var,
               const llvm::Value *newVar) const {
    s.expand(var, newVar);
    return s;
  }
  State minimize(State s) const {
    s.minimize();
    return s;
  }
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
  State assignCopy(State s, const llvm::Value *destination,
                   const llvm::Value *source) const {
    s.assignCopy(destination, source);
    return s;
  }

  State applyBlockWiseHavoc(llvm::BasicBlock *bb, const State &in) const;
  State applyBlockWiseHavoc(llvm::BasicBlock *bb, const State &in,
                            const llvm::Instruction *segmentStart,
                            const llvm::Instruction *stopBefore) const;

  State post(const Transition &t, const State &in) const override;
  State postCall(const Transition &t, const State &callerState) const override;
  State postReturn(const Transition &t, const State &callerState,
                   const State &calleeSummary) const override;

  static SignValue querySign(const State &state, const llvm::Value *v);
  static Interval queryInterval(const State &state, const llvm::Value *v);
  static void refineSign(State &state, const llvm::Value *v,
                         const SignValue &sv);
  static void refineInterval(State &state, const llvm::Value *v,
                             const Interval &iv);

  State assumeCondition(const State &in, const llvm::Value *condition,
                        bool truthy = true) const {
    return refineForCondition(in, condition, truthy);
  }

private:
  static SignValue intrinsicSign(const llvm::Value *v);
  static bool isFunctionLocalValue(const llvm::Function *F,
                                   const llvm::Value *V);
  SignValue transferInstruction(const llvm::Instruction &I,
                                const State &state) const;
  static State refineForPredicate(State out, const llvm::ICmpInst &cmp,
                                  bool truthy);
  static State refineForCondition(State out, const llvm::Value *cond,
                                  bool truthy, unsigned depth = 0);
  static State refineForSwitch(const Transition &t, State out,
                               const llvm::SwitchInst &sw);
  static State refineForTakenEdge(const Transition &t, State out);
  static State applyIncomingPhis(const Transition &t, State out);
  static SignValue returnedSign(const llvm::Function &callee,
                                const State &calleeSummary);

  const BlockTransferPolicy *blockTransferPolicy_ = nullptr;
  lotus::AliasAnalysisWrapper *aliasAnalysis_ = nullptr;
  const HeapRegionOracle *oracle_ = nullptr;
  WrapPolicy wrapPolicy_ = WrapPolicy::AssumeNoUB;
  mutable std::shared_ptr<const HeapRegionOracle> ownedOracle_;
  mutable const llvm::Module *ownedOracleModule_ = nullptr;
};

//===----------------------------------------------------------------------===//
// ReducedSignExplicitValueDomain (Crab sign_constant_domain analogue)
//===----------------------------------------------------------------------===//

struct ReducedSignExplicitValueState {
  SignState sign;
  ExplicitValueState explicitVal;

  ReducedSignExplicitValueState() = default;
  explicit ReducedSignExplicitValueState(bool isBot)
      : sign(isBot), explicitVal(isBot) {}
  ReducedSignExplicitValueState(SignState s, ExplicitValueState e)
      : sign(std::move(s)), explicitVal(std::move(e)) {
    if (sign.isBottom() || explicitVal.isBottom()) {
      sign.setBottom(true);
      explicitVal.setBottom(true);
    }
  }

  bool isBottom() const { return sign.isBottom() || explicitVal.isBottom(); }
  void setBottom(bool b) {
    sign.setBottom(b);
    explicitVal.setBottom(b);
  }

  bool operator==(const ReducedSignExplicitValueState &o) const {
    if (isBottom() != o.isBottom())
      return false;
    if (isBottom())
      return true;
    return sign == o.sign && explicitVal == o.explicitVal;
  }
  bool operator!=(const ReducedSignExplicitValueState &o) const {
    return !(*this == o);
  }

  void print(llvm::raw_ostream &out) const;
};

/// Reduced product of SignDomain x ExplicitValueDomain (Crab
/// `sign_constant_domain`).
///
/// Exchanges:
/// - Explicit constant -> exact sign (contradiction -> Bottom)
/// - Sign EQZ -> explicit constant 0 (contradiction -> Bottom)
class ReducedSignExplicitValueDomain final
    : public AbstractDomain<Transition, ReducedSignExplicitValueState> {
public:
  using State = ReducedSignExplicitValueState;

  ReducedSignExplicitValueDomain() = default;
  explicit ReducedSignExplicitValueDomain(const BlockTransferPolicy *policy)
      : signDomain_(policy), explicitDomain_(policy) {}
  ReducedSignExplicitValueDomain(const BlockTransferPolicy *policy,
                                 lotus::AliasAnalysisWrapper *aa,
                                 const HeapRegionOracle *oracle = nullptr)
      : signDomain_(policy, aa, oracle), explicitDomain_(policy, aa, oracle) {}

  void setBlockTransferPolicy(const BlockTransferPolicy *policy) {
    signDomain_.setBlockTransferPolicy(policy);
    explicitDomain_.setBlockTransferPolicy(policy);
  }
  void setWrapPolicy(WrapPolicy policy) { signDomain_.setWrapPolicy(policy); }
  WrapPolicy getWrapPolicy() const { return signDomain_.getWrapPolicy(); }
  void setPruneOnUB(bool prune) { explicitDomain_.setPruneOnUB(prune); }
  bool getPruneOnUB() const { return explicitDomain_.getPruneOnUB(); }
  void setAliasAnalysis(lotus::AliasAnalysisWrapper *aa) {
    signDomain_.setAliasAnalysis(aa);
    explicitDomain_.setAliasAnalysis(aa);
  }
  void setRegionOracle(const HeapRegionOracle *oracle) {
    signDomain_.setRegionOracle(oracle);
    explicitDomain_.setRegionOracle(oracle);
  }

  SignDomain &signDomain() { return signDomain_; }
  const SignDomain &signDomain() const { return signDomain_; }
  ExplicitValueDomain &explicitDomain() { return explicitDomain_; }
  const ExplicitValueDomain &explicitDomain() const { return explicitDomain_; }

  static void reduceVariable(State &state, const llvm::Value *v);
  static void reduce(State &state);

  State top() const override { return State(false); }
  State bottom() const override { return State(true); }
  bool isBottom(const State &s) const override { return s.isBottom(); }

  bool leq(const State &a, const State &b) const override;
  State join(const State &a, const State &b) const override;
  State meet(const State &a, const State &b) const override;
  bool supportsMeet() const override { return true; }
  State widen(const State &previous, const State &next) const override {
    return join(previous, next);
  }
  State narrow(const State &previous, const State &next) const override {
    return meet(previous, next);
  }
  bool supportsNarrowing() const override { return true; }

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

  State post(const Transition &t, const State &in) const override;
  State postCall(const Transition &t, const State &callerState) const override;
  State postReturn(const Transition &t, const State &callerState,
                   const State &calleeSummary) const override;

  static SignValue querySign(const State &state, const llvm::Value *v);
  static std::optional<int64_t> queryConstant(const State &state,
                                              const llvm::Value *v);
  static std::optional<llvm::APInt> queryAPIntConstant(const State &state,
                                                       const llvm::Value *v);
  static Interval queryInterval(const State &state, const llvm::Value *v);

  State assumeCondition(const State &in, const llvm::Value *condition,
                        bool truthy = true) const;

private:
  SignDomain signDomain_;
  ExplicitValueDomain explicitDomain_;
};

} // namespace plasma
} // namespace lotus
