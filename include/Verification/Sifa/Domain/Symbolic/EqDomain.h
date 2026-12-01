//===-- Verification/Sifa/Domain/EqDomain.h -------------------------------===//
//
// Equality domain.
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

#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace llvm {
class Module;
} // namespace llvm

namespace lotus {
class AliasAnalysisWrapper;
namespace sifa {

class EqState {
public:
  EqState() = default;
  explicit EqState(bool isBottom) : isBottom_(isBottom) {}

  bool isBottom() const { return isBottom_; }
  void setBottom(bool b);

  /// Representative of \p v (path compression). If \p v not seen, returns v.
  const llvm::Value *find(const llvm::Value *v) const;

  /// Union-find link: make \p a and \p b equivalent.
  void unite(const llvm::Value *a, const llvm::Value *b);

  /// Ensure \p v is in the map (self-loop).
  void ensure(const llvm::Value *v);

  /// Integer value of a class, independent of union-find representative choice.
  /// Only constants of the queried width are used; pointer constants are never
  /// assumed distinct merely because LLVM gives them different Value objects.
  const llvm::ConstantInt *knownInteger(const llvm::Value *v) const;

  /// Remove \p v from its equivalence class while preserving equivalences among
  /// all other members and memory regions. Singletons do not need an explicit
  /// entry in `parent_` since find() already returns `v` for unseen keys.
  void isolate(const llvm::Value *v);

  /// All keys (values that have been seen).
  std::unordered_set<const llvm::Value *> keys() const;

  /// Existentially remove scalar names; constants and memory cells remain.
  void project(const std::set<const llvm::Value *> &keep) {
    *this = transformNames([&](const llvm::Value *v) {
      return llvm::isa<llvm::Constant>(v) || keep.count(v) ? v : nullptr;
    });
  }

  /// Simultaneous substitution. A destination's old value is discarded unless
  /// that destination is also a source, which makes cycles well-defined.
  void rename(const std::map<const llvm::Value *, const llvm::Value *> &names);

  void assignCopy(const llvm::Value *destination, const llvm::Value *source);

  /// Region memory: content of region is equivalent to representative.
  const llvm::Value *getMemory(const llvm::Value *region) const;
  void setMemory(const llvm::Value *region, const llvm::Value *rep);
  const std::unordered_map<const llvm::Value *, const llvm::Value *> &
  memory() const {
    return memory_;
  }
  void clearMemory() { memory_.clear(); }

  const llvm::Value *getRegionMemory(const RegionKey &k) const;
  void setRegionMemory(const RegionKey &k, const llvm::Value *rep);
  /// Conjoin a cell equality without treating it as a write. Different
  /// overlapping accesses can both be constrained after a meet or frame copy.
  void constrainRegionMemory(const RegionKey &k, const llvm::Value *rep);
  void havocRegionKey(const RegionKey &k);
  void havocRegionId(uint32_t rid);
  template <typename Pred> void eraseRegionMemoryIf(Pred pred) {
    for (auto it = regionMemory_.begin(); it != regionMemory_.end();) {
      if (pred(it->first))
        it = regionMemory_.erase(it);
      else
        ++it;
    }
  }
  const std::map<RegionKey, const llvm::Value *> &regionMemory() const {
    return regionMemory_;
  }
  void clearRegionMemory() { regionMemory_.clear(); }

  EqState join(const EqState &other) const;

  EqState widen(const EqState &other) const { return join(other); }

  /// Conjunction of scalar equalities and exact memory-cell equalities. Unlike
  /// a store, conjunction must retain facts on distinct overlapping byte ranges.
  EqState meet(const EqState &other) const;

  // For the fixed set of LLVM names and memory cells, equality conjunction
  // forms a finite descending chain, so meet is also a terminating narrowing.
  EqState narrow(const EqState &other) const { return meet(other); }

  bool isContainedIn(const EqState &b) const;

  bool operator==(const EqState &o) const;

private:
  static void requireVariable(const llvm::Value *v) {
    if (!v || llvm::isa<llvm::Constant>(v) ||
        (!v->getType()->isIntegerTy() && !v->getType()->isPointerTy()))
      throw std::invalid_argument("Expected an integer or pointer variable");
  }

  void rebuildIntegerConstants();

  template <typename Transform> EqState transformNames(Transform transform) const {
    if (isBottom_)
      return EqState(true);
    EqState out;
    std::unordered_map<const llvm::Value *, const llvm::Value *> surviving;
    for (const llvm::Value *v : keys()) {
      const llvm::Value *replacement = transform(v);
      if (!replacement)
        continue;
      auto result = surviving.emplace(find(v), replacement);
      if (!result.second)
        out.unite(replacement, result.first->second);
      else
        out.ensure(replacement);
    }
    for (const auto &entry : memory_) {
      auto it = surviving.find(find(entry.second));
      if (it != surviving.end())
        out.memory_[entry.first] = out.find(it->second);
    }
    for (const auto &entry : regionMemory_) {
      auto it = surviving.find(find(entry.second));
      if (it != surviving.end())
        out.regionMemory_[entry.first] = out.find(it->second);
    }
    return out;
  }

  bool isBottom_ = false;
  mutable std::unordered_map<const llvm::Value *, const llvm::Value *>
      parent_; // path compression in find()
  std::unordered_map<const llvm::Value *,
                     std::map<unsigned, const llvm::ConstantInt *>>
      integerConstants_; // representative -> constants, indexed by bit width
  std::unordered_map<const llvm::Value *, const llvm::Value *>
      memory_; // region -> representative
  std::map<RegionKey, const llvm::Value *> regionMemory_;
};

/// Equality domain implementing AbstractDomain<Transition, EqState>.
/// When BlockTransferPolicy marks a block as block-wise, post(Edge) uses
/// applyBlockWiseHavoc (ensure all defined values, no new equalities).
class EqDomain final : public AbstractDomain<Transition, EqState> {
public:
  EqDomain() = default;
  explicit EqDomain(const BlockTransferPolicy *policy)
      : blockTransferPolicy_(policy) {}
  EqDomain(const BlockTransferPolicy *policy,
           lotus::AliasAnalysisWrapper *aliasAnalysis)
      : blockTransferPolicy_(policy), aliasAnalysis_(aliasAnalysis) {}
  EqDomain(const BlockTransferPolicy *policy,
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

  EqState top() const override { return EqState(false); }
  EqState bottom() const override { return EqState(true); }
  bool isBottom(const EqState &s) const override { return s.isBottom(); }
  bool leq(const EqState &a, const EqState &b) const override {
    return a.isContainedIn(b);
  }
  EqState join(const EqState &a, const EqState &b) const override {
    return a.join(b);
  }
  EqState widen(const EqState &prev, const EqState &next) const override {
    return prev.widen(next);
  }
  EqState meet(const EqState &a, const EqState &b) const override {
    return a.meet(b);
  }
  bool supportsMeet() const override { return true; }
  EqState narrow(const EqState &prev, const EqState &next) const override {
    return prev.narrow(next);
  }
  bool supportsNarrowing() const override { return true; }

  static std::vector<const llvm::Value *> trackedVariables(const EqState &s);
  EqState forget(EqState s, const llvm::Value *v) const;
  EqState project(EqState s, const std::set<const llvm::Value *> &keep) const {
    s.project(keep);
    return s;
  }
  EqState rename(
      EqState s,
      const std::map<const llvm::Value *, const llvm::Value *> &renaming) const;
  EqState assignCopy(EqState s, const llvm::Value *destination,
                     const llvm::Value *source) const {
    s.assignCopy(destination, source);
    return s;
  }
  EqState applyBlockWiseHavoc(llvm::BasicBlock *bb, const EqState &in) const;
  EqState post(const Transition &t, const EqState &in) const override;
  EqState postCall(const Transition &t,
                   const EqState &callerState) const override;
  EqState postReturn(const Transition &t, const EqState &callerState,
                     const EqState &calleeSummary) const override;

  /// Query a known constant integer or null pointer value for \p v in \p state.
  static std::optional<int64_t> queryConstant(const EqState &state,
                                              const llvm::Value *v);

  /// Narrow \p in by assuming \p condition evaluates to \p truthy.
  EqState assumeCondition(const EqState &in, const llvm::Value *condition,
                          bool truthy = true) const {
    return refineForCondition(in, condition, truthy);
  }

private:
  static bool isFunctionLocalValue(const llvm::Function *F,
                                   const llvm::Value *V);

  static void copyEquality(EqState &out, const EqState &in,
                           const llvm::Value *value);

  static EqState bottomState() { return EqState(true); }

  static const llvm::ConstantInt *knownConstant(const EqState &state,
                                                const llvm::Value *value) {
    return state.knownInteger(value);
  }

  static bool evaluateAPIntPredicate(llvm::CmpInst::Predicate predicate,
                                       const llvm::APInt &lhs,
                                       const llvm::APInt &rhs);

  static EqState refineForPredicate(EqState out, const llvm::ICmpInst &cmp,
                                    bool truthy);

  static EqState refineForCondition(EqState out, const llvm::Value *condition,
                                    bool truthy, unsigned depth = 0);

  static EqState refineForSwitch(const Transition &t, EqState out,
                                 const llvm::SwitchInst &switchInst);

  static EqState refineForTakenEdge(const Transition &t, EqState out);

  static const llvm::Value *returnedRepresentative(
      const llvm::Function &callee, const EqState &summary,
      const std::unordered_map<const llvm::Value *, const llvm::Value *>
          &canonByRoot);

  static const llvm::Value *
  incomingValueForPredecessor(const llvm::PHINode &phi,
                              const llvm::BasicBlock *pred);

  static EqState applyIncomingPhis(const Transition &t, EqState out);

  const HeapRegionOracle *resolveOracle(const llvm::Module *M) const;

  const BlockTransferPolicy *blockTransferPolicy_ = nullptr;
  lotus::AliasAnalysisWrapper *aliasAnalysis_ = nullptr;
  const HeapRegionOracle *oracle_ = nullptr;
  mutable std::shared_ptr<const HeapRegionOracle> ownedOracle_;
  mutable const llvm::Module *ownedOracleModule_ = nullptr;
};

} // namespace sifa
} // namespace lotus

