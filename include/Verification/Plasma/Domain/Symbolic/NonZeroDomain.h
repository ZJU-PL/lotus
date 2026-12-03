//===-- Verification/Plasma/Domain/NonZeroDomain.h --------------------------===//
//
// Lightweight flat domain tracking definitely-zero/null and definitely-non-zero/
// non-null scalar and pointer values (client support for NullDeref,
// DivisionByZero, and Assertion checking).
//
// Lattice per Value*: Bottom < {Zero, NonZero} < Top (omitted from map).
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/ADT/DenseMap.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalValue.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Operator.h"
#include "llvm/IR/Value.h"
#include "llvm/Support/Casting.h"

#include "Verification/Plasma/Support/BlockTransferPolicy.h"
#include "Verification/Plasma/Support/Transition.h"
#include "Verification/Plasma/Domain/Core/AbstractDomain.h"
#include "Verification/Plasma/Domain/Core/DomainTransform.h"
#include "Verification/Plasma/Domain/Primitives/MemoryEffects.h"
#include "Verification/Plasma/Memory/HeapRegionOracle.h"
#include "Verification/Plasma/Memory/RegionMemoryMap.h"

#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <vector>

namespace llvm {
class Module;
} // namespace llvm

namespace lotus {
class AliasAnalysisWrapper;
namespace plasma {

enum class NonZeroFact : std::uint8_t {
  Zero = 0,
  NonZero = 1,
  Top = 2,
};

struct NonZeroRegionOps {
  static NonZeroFact top() { return NonZeroFact::Top; }
  static bool isTop(NonZeroFact f) { return f == NonZeroFact::Top; }
  static NonZeroFact join(NonZeroFact a, NonZeroFact b) {
    return (a == b) ? a : NonZeroFact::Top;
  }
  static NonZeroFact widen(NonZeroFact a, NonZeroFact b) { return join(a, b); }
  static bool leq(NonZeroFact a, NonZeroFact b) {
    return b == NonZeroFact::Top || a == b;
  }
  static bool equals(NonZeroFact a, NonZeroFact b) { return a == b; }
  static std::optional<uint64_t> asConstantBytes(NonZeroFact f,
                                                 uint64_t numBytes) {
    if (f != NonZeroFact::Zero || numBytes == 0 || numBytes > 8)
      return std::nullopt;
    return uint64_t{0};
  }
  static NonZeroFact fromConstantBytes(uint64_t rawBits, uint64_t numBytes) {
    if (numBytes == 0 || numBytes > 8)
      return NonZeroFact::Top;
    const uint64_t mask =
        (numBytes >= 8) ? ~uint64_t{0} : ((uint64_t{1} << (numBytes * 8)) - 1);
    return (rawBits & mask) == 0 ? NonZeroFact::Zero : NonZeroFact::NonZero;
  }
};

class NonZeroState {
public:
  using Map = llvm::DenseMap<const llvm::Value *, NonZeroFact>;
  using RegionMap = RegionMemoryMap<NonZeroFact, NonZeroRegionOps>;

  NonZeroState() = default;
  explicit NonZeroState(bool isBottom) : isBottom_(isBottom) {}

  bool isBottom() const { return isBottom_; }
  void setBottom(bool b);

  static NonZeroFact literalFact(const llvm::Value *v);

  NonZeroFact get(const llvm::Value *v) const;

  void set(const llvm::Value *v, NonZeroFact f);

  const Map &facts() const { return facts_.read(); }
  RegionMap &regionMemory() { return regionMemory_.write(); }
  const RegionMap &regionMemory() const { return regionMemory_.read(); }
  std::set<uint32_t> &zeroInitRegions() { return zeroInitRegions_.write(); }
  const std::set<uint32_t> &zeroInitRegions() const {
    return zeroInitRegions_.read();
  }

  bool operator==(const NonZeroState &rhs) const;

  NonZeroState meet(const NonZeroState &other) const;
  // Conjunction adds at most one flat-domain fact per name/cell before bottom.
  NonZeroState narrow(const NonZeroState &other) const { return meet(other); }

  void forget(const llvm::Value *v) {
    requireVariable(v);
    const auto &m = facts_.read();
    if (m.find(v) == m.end())
      return;
    if (m.size() == 1) {
      facts_.clear();
      return;
    }
    facts_.write().erase(v);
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
  friend class NonZeroDomain;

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

  static void requireVariable(const llvm::Value *v) {
    if (!v || llvm::isa<llvm::Constant>(v) ||
        (!v->getType()->isIntegerTy() && !v->getType()->isPointerTy()))
      throw std::invalid_argument("Expected an integer or pointer variable");
  }
  bool isBottom_ = false;
  CowStorage<Map> facts_;
  CowStorage<RegionMap> regionMemory_;
  CowStorage<std::set<uint32_t>> zeroInitRegions_;
};

class NonZeroDomain final : public AbstractDomain<Transition, NonZeroState> {
public:
  using State = NonZeroState;

  NonZeroDomain() = default;
  explicit NonZeroDomain(const BlockTransferPolicy *policy)
      : blockTransferPolicy_(policy) {}
  NonZeroDomain(const BlockTransferPolicy *policy,
                lotus::AliasAnalysisWrapper *aliasAnalysis)
      : blockTransferPolicy_(policy), aliasAnalysis_(aliasAnalysis) {}
  NonZeroDomain(const BlockTransferPolicy *policy,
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
  void setRefineOnDereference(bool enable) { refineOnDereference_ = enable; }
  bool getRefineOnDereference() const { return refineOnDereference_; }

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

  static NonZeroFact queryFact(const State &state, const llvm::Value *v);

  /// Narrow \p in by assuming \p condition evaluates to \p truthy.
  State assumeCondition(const State &in, const llvm::Value *condition,
                        bool truthy = true) const {
    return refineForCondition(in, condition, truthy);
  }

  State applyBlockWiseHavoc(llvm::BasicBlock *bb, const State &in) const;
  State applyBlockWiseHavoc(llvm::BasicBlock *bb, const State &in,
                            const llvm::Instruction *segmentStart,
                            const llvm::Instruction *stopBefore) const;

  State post(const Transition &t, const State &in) const override;

  State postCall(const Transition &t,
                 const State &callerState) const override;

  State postReturn(const Transition &t, const State &callerState,
                   const State &calleeSummary) const override;

private:
  static NonZeroFact intrinsicFact(const llvm::Value *v);

  static NonZeroFact joinFacts(NonZeroFact a, NonZeroFact b) {
    return (a == b) ? a : NonZeroFact::Top;
  }

  static bool isFunctionLocalValue(const llvm::Function *F,
                                   const llvm::Value *V);

  static NonZeroFact transferInstruction(const llvm::Instruction &I,
                                         const State &state);

  static State refineFact(State out, const llvm::Value *v, NonZeroFact req);

  static void refineDereferencedPointer(State &out, const llvm::Value *ptr,
                                        const llvm::Function &F);

  static State refineForPredicate(State out, const llvm::ICmpInst &cmp,
                                  bool truthy);

  static State refineForCondition(State out, const llvm::Value *cond,
                                  bool truthy, unsigned depth = 0);

  static State refineForTakenEdge(const Transition &t, State out);

  static State applyIncomingPhis(const Transition &t, State out);

  static NonZeroFact returnedFact(const llvm::Function &callee,
                                  const State &calleeSummary);

  const HeapRegionOracle *resolveOracle(const llvm::Module *M) const;

  const BlockTransferPolicy *blockTransferPolicy_ = nullptr;
  lotus::AliasAnalysisWrapper *aliasAnalysis_ = nullptr;
  const HeapRegionOracle *oracle_ = nullptr;
  bool refineOnDereference_ = true;
  mutable std::shared_ptr<const HeapRegionOracle> ownedOracle_;
  mutable const llvm::Module *ownedOracleModule_ = nullptr;
};

} // namespace plasma
} // namespace lotus
