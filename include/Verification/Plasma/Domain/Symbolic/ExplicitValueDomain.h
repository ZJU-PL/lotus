//===-- Verification/Plasma/Domain/ExplicitValueDomain.h --------------------===//
//
// Domain of explicit variable valuations
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/ADT/APInt.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Value.h"
#include "llvm/Support/Casting.h"

#include "Verification/Plasma/Support/BlockTransferPolicy.h"
#include "Verification/Plasma/Support/Transition.h"
#include "Verification/Plasma/Domain/Core/AbstractDomain.h"
#include "Verification/Plasma/Domain/Core/DomainTransform.h"
#include "Verification/Plasma/Domain/Primitives/MemoryEffects.h"
#include "Verification/Plasma/Memory/HeapRegionOracle.h"
#include "Verification/Plasma/Memory/RegionMemory.h"
#include "Verification/Plasma/Memory/RegionMemoryMap.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <vector>

namespace llvm {
class Module;
} // namespace llvm

namespace lotus {
class AliasAnalysisWrapper;
namespace plasma {

struct ExplicitValue {
  std::optional<int64_t> value;
  std::optional<llvm::APInt> apValue_;
  bool isBottom_ = false;

  static ExplicitValue top() { return ExplicitValue{}; }
  static ExplicitValue bottom() {
    ExplicitValue v;
    v.isBottom_ = true;
    return v;
  }
  static ExplicitValue constant(int64_t c) {
    ExplicitValue v;
    v.value = c;
    return v;
  }
  static ExplicitValue constant(const llvm::APInt &ap) {
    ExplicitValue v;
    v.apValue_ = ap;
    if (ap.getBitWidth() == 1)
      v.value = ap.isZero() ? int64_t{0} : int64_t{1};
    else if (ap.getSignificantBits() <= 64)
      v.value = ap.getSExtValue();
    return v;
  }

  bool isTop() const {
    return !isBottom_ && !value.has_value() && !apValue_.has_value();
  }
  bool isBottom() const { return isBottom_; }
  bool isConstant() const {
    return !isBottom_ && (value.has_value() || apValue_.has_value());
  }

  std::optional<llvm::APInt> apValue() const {
    if (isBottom_)
      return std::nullopt;
    if (apValue_.has_value())
      return apValue_;
    if (value.has_value())
      return llvm::APInt(64, static_cast<uint64_t>(*value), /*isSigned=*/true);
    return std::nullopt;
  }

  unsigned bitWidth() const {
    if (isBottom_)
      return 0;
    if (apValue_.has_value())
      return apValue_->getBitWidth();
    if (value.has_value())
      return 64;
    return 0;
  }

  std::optional<llvm::APInt> toAPInt(unsigned targetWidth) const {
    if (isBottom_ || isTop() || targetWidth == 0)
      return std::nullopt;
    if (apValue_.has_value()) {
      const unsigned w = apValue_->getBitWidth();
      if (w == targetWidth)
        return *apValue_;
      if (w > targetWidth)
        return apValue_->trunc(targetWidth);
      if (w == 1)
        return apValue_->zext(targetWidth);
      return apValue_->sext(targetWidth);
    }
    if (value.has_value()) {
      if (targetWidth == 1)
        return llvm::APInt(1, (*value != 0) ? 1u : 0u);
      if (targetWidth <= 64)
        return llvm::APInt(targetWidth, static_cast<uint64_t>(*value),
                           /*isSigned=*/true);
      return llvm::APInt(64, static_cast<uint64_t>(*value), /*isSigned=*/true)
          .sext(targetWidth);
    }
    return std::nullopt;
  }

  bool isZero() const {
    if (isBottom_ || isTop())
      return false;
    if (value.has_value())
      return *value == 0;
    return apValue_.has_value() && apValue_->isZero();
  }

  ExplicitValue join(const ExplicitValue &rhs) const {
    if (isBottom_)
      return rhs;
    if (rhs.isBottom_)
      return *this;
    if (isTop() || rhs.isTop())
      return top();
    if (*this == rhs)
      return apValue_.has_value() ? *this : rhs;
    return top();
  }
  ExplicitValue widen(const ExplicitValue &rhs) const { return join(rhs); }
  ExplicitValue meet(const ExplicitValue &rhs) const {
    if (isBottom_ || rhs.isBottom_)
      return bottom();
    if (isTop())
      return rhs;
    if (rhs.isTop())
      return *this;
    if (*this == rhs)
      return apValue_.has_value() ? *this : rhs;
    return bottom();
  }

  bool operator==(const ExplicitValue &rhs) const {
    if (isBottom_ || rhs.isBottom_)
      return isBottom_ == rhs.isBottom_;
    if (isTop() || rhs.isTop())
      return isTop() == rhs.isTop();
    if (value.has_value() && rhs.value.has_value())
      return *value == *rhs.value;
    if (value.has_value() != rhs.value.has_value())
      return false;
    const llvm::APInt &a = *apValue_;
    const llvm::APInt &b = *rhs.apValue_;
    if (a.getBitWidth() == b.getBitWidth())
      return a.eq(b);
    const unsigned w = std::max(a.getBitWidth(), b.getBitWidth());
    const llvm::APInt ea =
        a.getBitWidth() == w
            ? a
            : (a.getBitWidth() == 1 ? a.zext(w) : a.sext(w));
    const llvm::APInt eb =
        b.getBitWidth() == w
            ? b
            : (b.getBitWidth() == 1 ? b.zext(w) : b.sext(w));
    return ea.eq(eb);
  }
  bool operator!=(const ExplicitValue &rhs) const { return !(*this == rhs); }
};

struct ExplicitRegionOps {
  static ExplicitValue top() { return ExplicitValue::top(); }
  static bool isTop(const ExplicitValue &v) { return v.isTop(); }
  static ExplicitValue join(const ExplicitValue &a, const ExplicitValue &b) {
    return a.join(b);
  }
  static ExplicitValue widen(const ExplicitValue &a, const ExplicitValue &b) {
    return a.widen(b);
  }
  static bool leq(const ExplicitValue &a, const ExplicitValue &b) {
    if (a.isBottom() || b.isTop())
      return true;
    if (b.isBottom())
      return false;
    return !a.isTop() && a == b;
  }
  static bool equals(const ExplicitValue &a, const ExplicitValue &b) {
    return a == b;
  }
  static std::optional<uint64_t> asConstantBytes(const ExplicitValue &v,
                                                 uint64_t numBytes) {
    if (!v.isConstant() || numBytes == 0 || numBytes > 8)
      return std::nullopt;
    const unsigned targetBits = static_cast<unsigned>(numBytes * 8);
    auto ap = v.apValue();
    if (!ap || ap->getBitWidth() > 64)
      return std::nullopt;
    if (ap->getBitWidth() != targetBits && ap->getBitWidth() != 64 &&
        !(numBytes == 1 && ap->getBitWidth() == 1 && ap->isZero()))
      return std::nullopt;
    const uint64_t mask =
        (numBytes >= 8) ? ~uint64_t{0} : ((uint64_t{1} << targetBits) - 1);
    return ap->getZExtValue() & mask;
  }
  static ExplicitValue fromConstantBytes(uint64_t rawBits, uint64_t numBytes) {
    if (numBytes == 0 || numBytes > 8)
      return ExplicitValue::top();
    return ExplicitValue::constant(
        llvm::APInt(static_cast<unsigned>(numBytes * 8), rawBits));
  }
};

/// State: map Value* -> optional constant + optional region memory (when AA is
/// set).
struct ExplicitValueState {
  using Map = std::unordered_map<const llvm::Value *, ExplicitValue>;
  using RegionMap = RegionMemoryMap<ExplicitValue, ExplicitRegionOps>;

  class CowMap {
  public:
    using key_type = typename Map::key_type;
    using mapped_type = typename Map::mapped_type;
    using value_type = typename Map::value_type;
    using size_type = typename Map::size_type;
    using iterator = typename Map::iterator;
    using const_iterator = typename Map::const_iterator;

    CowMap() : ptr_(emptyShared()) {}
    CowMap(const CowMap &) = default;
    CowMap &operator=(const CowMap &) = default;
    CowMap(CowMap &&other) noexcept : ptr_(std::move(other.ptr_)) {
      other.ptr_ = emptyShared();
    }
    CowMap &operator=(CowMap &&other) noexcept {
      if (this != &other) {
        ptr_ = std::move(other.ptr_);
        other.ptr_ = emptyShared();
      }
      return *this;
    }

    const Map &raw() const { return *ptr_; }
    Map &rawMut() {
      ensureUnique();
      return *ptr_;
    }
    operator const Map &() const { return *ptr_; }

    bool sameBacking(const CowMap &other) const { return ptr_ == other.ptr_; }
    bool empty() const { return ptr_->empty(); }
    size_type size() const { return ptr_->size(); }
    size_type count(const key_type &k) const { return ptr_->count(k); }

    const_iterator find(const key_type &k) const { return ptr_->find(k); }
    const_iterator begin() const { return ptr_->begin(); }
    const_iterator end() const { return ptr_->end(); }
    const_iterator cbegin() const { return ptr_->cbegin(); }
    const_iterator cend() const { return ptr_->cend(); }

    iterator find(const key_type &k) {
      ensureUnique();
      return ptr_->find(k);
    }
    iterator begin() {
      ensureUnique();
      return ptr_->begin();
    }
    iterator end() {
      ensureUnique();
      return ptr_->end();
    }

    mapped_type &operator[](const key_type &k) {
      ensureUnique();
      return (*ptr_)[k];
    }

    size_type erase(const key_type &k) {
      if (ptr_->find(k) == ptr_->end())
        return 0;
      if (ptr_->size() == 1) {
        ptr_ = emptyShared();
        return 1;
      }
      ensureUnique();
      return ptr_->erase(k);
    }
    iterator erase(const_iterator pos) {
      ensureUnique();
      return ptr_->erase(pos);
    }
    iterator erase(iterator pos) {
      ensureUnique();
      return ptr_->erase(pos);
    }

    void clear() { ptr_ = emptyShared(); }

    bool operator==(const CowMap &other) const {
      return ptr_ == other.ptr_ || *ptr_ == *other.ptr_;
    }
    bool operator!=(const CowMap &other) const { return !(*this == other); }

  private:
    static const std::shared_ptr<Map> &emptyShared() {
      static const std::shared_ptr<Map> kEmpty = std::make_shared<Map>();
      return kEmpty;
    }
    void ensureUnique() {
      if (ptr_.use_count() != 1)
        ptr_ = std::make_shared<Map>(*ptr_);
    }
    std::shared_ptr<Map> ptr_;
  };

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
  CowMap map_;
  CowMap memory_;
  CowStorage<RegionMap> regionMemory_;
  CowStorage<std::set<uint32_t>> zeroInitRegions_;

  ExplicitValueState() = default;
  explicit ExplicitValueState(bool isBottom) : isBottom_(isBottom) {}

  bool isBottom() const { return isBottom_; }
  void setBottom(bool b);
  static ExplicitValue literalValue(const llvm::Value *v);
  std::optional<ExplicitValue> get(const llvm::Value *v) const;
  void set(const llvm::Value *v, ExplicitValue val);
  const Map &values() const { return map_.raw(); }
  std::optional<ExplicitValue> getMemory(const llvm::Value *region) const;
  void setMemory(const llvm::Value *region, ExplicitValue val);
  const Map &memory() const { return memory_.raw(); }
  void clearMemory() { memory_.clear(); }
  RegionMap &regionMemory() { return regionMemory_.write(); }
  const RegionMap &regionMemory() const { return regionMemory_.read(); }
  std::set<uint32_t> &zeroInitRegions() { return zeroInitRegions_.write(); }
  const std::set<uint32_t> &zeroInitRegions() const {
    return zeroInitRegions_.read();
  }

  bool operator==(const ExplicitValueState &rhs) const;

  ExplicitValueState meet(const ExplicitValueState &other) const;
  ExplicitValueState narrow(const ExplicitValueState &other) const {
    // Conjunction can only add a flat-domain fact per tracked name/cell.
    return meet(other);
  }

  void forget(const llvm::Value *v) {
    requireVariable(v);
    map_.erase(v);
  }
  void forget(const std::vector<const llvm::Value *> &vars) {
    for (const llvm::Value *v : vars)
      forget(v);
  }
  void project(const std::set<const llvm::Value *> &keep);
  void rename(const std::map<const llvm::Value *, const llvm::Value *> &names);
  void expand(const llvm::Value *var, const llvm::Value *newVar);
  void minimize();
  void assignCopy(const llvm::Value *destination, const llvm::Value *source);

private:
  static void requireVariable(const llvm::Value *v) {
    if (!v || llvm::isa<llvm::Constant>(v) ||
        (!v->getType()->isIntegerTy() && !v->getType()->isPointerTy()))
      throw std::invalid_argument("Expected an integer or pointer variable");
  }
};

/// Explicit value domain (constant propagation style). post(Edge): applies
/// block transfer (constant propagation). When BlockTransferPolicy marks a
/// block as block-wise, post(Edge) uses applyBlockWiseHavoc (no new constants).
class ExplicitValueDomain final
    : public AbstractDomain<Transition, ExplicitValueState> {
public:
  using State = ExplicitValueState;

  ExplicitValueDomain() = default;
  explicit ExplicitValueDomain(const BlockTransferPolicy *policy)
      : blockTransferPolicy_(policy) {}
  ExplicitValueDomain(const BlockTransferPolicy *policy,
                      lotus::AliasAnalysisWrapper *aliasAnalysis)
      : blockTransferPolicy_(policy), aliasAnalysis_(aliasAnalysis) {}
  ExplicitValueDomain(const BlockTransferPolicy *policy,
                      lotus::AliasAnalysisWrapper *aliasAnalysis,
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
  void setPruneOnUB(bool prune) { pruneOnUB_ = prune; }
  bool getPruneOnUB() const { return pruneOnUB_; }

  State top() const override { return State(false); }
  State bottom() const override { return State(true); }
  bool isBottom(const State &s) const override { return s.isBottom(); }

  bool leq(const State &a, const State &b) const override;
  State join(const State &a, const State &b) const override;
  State widen(const State &prev, const State &next) const override {
    return join(prev, next);
  }
  State meet(const State &a, const State &b) const override { return a.meet(b); }
  bool supportsMeet() const override { return true; }
  State narrow(const State &a, const State &b) const override {
    return a.narrow(b);
  }
  bool supportsNarrowing() const override { return true; }

  static std::vector<const llvm::Value *> trackedVariables(const State &s);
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
      const std::map<const llvm::Value *, const llvm::Value *> &names) const;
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

  /// Block-wise fast path: do not track constants for this block (sound, less
  /// precise).
  State applyBlockWiseHavoc(llvm::BasicBlock *bb, const State &in) const {
    (void)bb;
    return in; // Leave state unchanged; values defined in bb are unknown (top).
  }
  State post(const Transition &t, const State &in) const override;
  State postCall(const Transition &t, const State &callerState) const override;
  State postCall(const State &callerState) const override {
    return callerState;
  }
  State postReturn(const Transition &t, const State &callerState,
                   const State &calleeSummary) const override;
  State postReturn(const State &callerState,
                   const State &calleeSummary) const override {
    return join(callerState, calleeSummary);
  }

  /// Query the known constant value for \p v in \p state if available.
  static std::optional<int64_t> queryConstant(const State &state,
                                              const llvm::Value *v);
  /// Query the known arbitrary-width constant value for \p v in \p state.
  static std::optional<llvm::APInt> queryAPIntConstant(const State &state,
                                                       const llvm::Value *v);
  /// Return a known constant interpreted as an unsigned bit-pattern.
  static std::optional<uint64_t>
  queryUnsignedConstant(const State &state, const llvm::Value *v);

  /// Narrow \p in by assuming \p condition evaluates to \p truthy.
  State assumeCondition(const State &in, const llvm::Value *condition,
                        bool truthy = true) const {
    return refineForCondition(in, condition, truthy);
  }

private:
  static bool isFunctionLocalValue(const llvm::Function *F,
                                   const llvm::Value *V);

  static const llvm::Value *
  incomingValueForPredecessor(const llvm::PHINode &phi,
                              const llvm::BasicBlock *pred);

  static State applyIncomingPhis(const Transition &t, State out);

  static std::optional<int64_t> constantIntValue(const llvm::ConstantInt *C);

  static int64_t normalizeForBitWidth(int64_t val, unsigned bits);

  static ExplicitValue getConst(const State &s, const llvm::Value *V);
  static State bottomState() { return State(true); }

  static bool evaluatePredicate(llvm::CmpInst::Predicate predicate, int64_t lhs,
                                int64_t rhs);
  static bool evaluateAPIntPredicate(llvm::CmpInst::Predicate predicate,
                                     const llvm::APInt &lhs,
                                     const llvm::APInt &rhs);

  static State setValue(State out, const llvm::Value *value,
                        ExplicitValue explicitValue);

  static State refineLinearEquality(State out, const llvm::Value *expr,
                                    const llvm::APInt &targetVal);

  static State refineForPredicate(State out, const llvm::ICmpInst &cmp,
                                  bool truthy);

  static State refineForCondition(State out, const llvm::Value *condition,
                                  bool truthy, unsigned depth = 0);

  static State refineForSwitch(const Transition &t, State out,
                               const llvm::SwitchInst &switchInst);

  static State refineForTakenEdge(const Transition &t, State out);

  static ExplicitValue returnedValue(const llvm::Function &callee,
                                     const State &calleeSummary);

  static ExplicitValue transferInstruction(const llvm::Instruction &I,
                                           const State &state,
                                           bool pruneOnUB = false);

private:
  const HeapRegionOracle *resolveOracle(const llvm::Module *M) const;

  const BlockTransferPolicy *blockTransferPolicy_ = nullptr;
  lotus::AliasAnalysisWrapper *aliasAnalysis_ = nullptr;
  const HeapRegionOracle *oracle_ = nullptr;
  bool pruneOnUB_ = false;
  mutable std::shared_ptr<const HeapRegionOracle> ownedOracle_;
  mutable const llvm::Module *ownedOracleModule_ = nullptr;
};

} // namespace plasma
} // namespace lotus

