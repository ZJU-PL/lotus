//===-- Verification/Sifa/Domain/ExplicitValueDomain.h --------------------===//
//
// Domain of explicit variable valuations
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Value.h"
#include "llvm/Support/Casting.h"

#include "Verification/Sifa/BlockTransferPolicy.h"
#include "Verification/Sifa/Cfg/Transition.h"
#include "Verification/Sifa/Domain/Core/AbstractDomain.h"
#include "Verification/Sifa/Domain/Primitives/MemoryEffects.h"
#include "Verification/Sifa/HeapRegionOracle.h"
#include "Verification/Sifa/RegionMemory.h"
#include "Verification/Sifa/RegionMemoryMap.h"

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
namespace sifa {

struct ExplicitValue {
  std::optional<int64_t> value;

  static ExplicitValue top() { return {std::nullopt}; }
  static ExplicitValue constant(int64_t c) { return {c}; }
  bool isTop() const { return !value.has_value(); }
  bool isBottom() const {
    return false;
  } // no explicit bottom in constant domain

  ExplicitValue join(const ExplicitValue &rhs) const {
    if (isTop() || rhs.isTop())
      return top();
    if (*value == *rhs.value)
      return *this;
    return top();
  }
  ExplicitValue widen(const ExplicitValue &rhs) const { return join(rhs); }

  bool operator==(const ExplicitValue &rhs) const { return value == rhs.value; }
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
    if (b.isTop())
      return true;
    return !a.isTop() && *a.value == *b.value;
  }
  static bool equals(const ExplicitValue &a, const ExplicitValue &b) {
    return a == b;
  }
};

/// State: map Value* -> optional constant + optional region memory (when AA is
/// set).
struct ExplicitValueState {
  using RegionMap = RegionMemoryMap<ExplicitValue, ExplicitRegionOps>;
  bool isBottom_ = false;
  std::unordered_map<const llvm::Value *, ExplicitValue> map_;
  std::unordered_map<const llvm::Value *, ExplicitValue> memory_;
  RegionMap regionMemory_;
  std::set<uint32_t> zeroInitRegions_;

  ExplicitValueState() = default;
  explicit ExplicitValueState(bool isBottom) : isBottom_(isBottom) {}

  bool isBottom() const { return isBottom_; }
  void setBottom(bool b);
  static ExplicitValue literalValue(const llvm::Value *v);
  std::optional<ExplicitValue> get(const llvm::Value *v) const;
  void set(const llvm::Value *v, ExplicitValue val);
  std::optional<ExplicitValue> getMemory(const llvm::Value *region) const;
  void setMemory(const llvm::Value *region, ExplicitValue val);
  void clearMemory() { memory_.clear(); }
  RegionMap &regionMemory() { return regionMemory_; }
  const RegionMap &regionMemory() const { return regionMemory_; }
  std::set<uint32_t> &zeroInitRegions() { return zeroInitRegions_; }
  const std::set<uint32_t> &zeroInitRegions() const {
    return zeroInitRegions_;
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
  void project(const std::set<const llvm::Value *> &keep);
  void rename(const std::map<const llvm::Value *, const llvm::Value *> &names);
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
  State project(State s, const std::set<const llvm::Value *> &keep) const {
    s.project(keep);
    return s;
  }
  State rename(
      State s,
      const std::map<const llvm::Value *, const llvm::Value *> &names) const;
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

  static State setValue(State out, const llvm::Value *value,
                        ExplicitValue explicitValue);

  static State refineForPredicate(State out, const llvm::ICmpInst &cmp,
                                  bool truthy);

  static State refineForCondition(State out, const llvm::Value *condition,
                                  bool truthy);

  static State refineForSwitch(const Transition &t, State out,
                               const llvm::SwitchInst &switchInst);

  static State refineForTakenEdge(const Transition &t, State out);

  static ExplicitValue returnedValue(const llvm::Function &callee,
                                     const State &calleeSummary);

  static ExplicitValue transferInstruction(const llvm::Instruction &I,
                                           const State &state);

private:
  const HeapRegionOracle *resolveOracle(const llvm::Module *M) const;

  const BlockTransferPolicy *blockTransferPolicy_ = nullptr;
  lotus::AliasAnalysisWrapper *aliasAnalysis_ = nullptr;
  const HeapRegionOracle *oracle_ = nullptr;
  mutable std::shared_ptr<const HeapRegionOracle> ownedOracle_;
  mutable const llvm::Module *ownedOracleModule_ = nullptr;
};

} // namespace sifa
} // namespace lotus

