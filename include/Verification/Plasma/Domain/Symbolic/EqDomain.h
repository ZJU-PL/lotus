//===-- Verification/Plasma/Domain/EqDomain.h -------------------------------===//
//
// Equality domain.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Value.h"
#include "llvm/Support/Casting.h"

#include "Verification/Plasma/Support/BlockTransferPolicy.h"
#include "Verification/Plasma/Support/Transition.h"
#include "Verification/Plasma/Domain/Core/AbstractDomain.h"
#include "Verification/Plasma/Domain/Primitives/MemoryEffects.h"
#include "Verification/Plasma/Memory/HeapRegionOracle.h"
#include "Verification/Plasma/Memory/RegionMemory.h"
#include "Verification/Plasma/Memory/RegionMemoryMap.h"

#include <cstdint>
#include <functional>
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
namespace plasma {

/// Pure or memory-versioned Herbrand term for congruence closure in EqState.
struct HerbrandTerm {
  static constexpr unsigned kArraySelectKind = 0xFFFF0001u;

  unsigned kind = 0;       // LLVM opcode or kArraySelectKind
  unsigned bitWidth = 0;   // Integer result bit width (0 for pointers)
  uint64_t memVersion = 0; // Memory version for kArraySelectKind (0 for pure)
  uint64_t extraTag = 0;   // Disambiguating type/element tag
  llvm::SmallVector<const llvm::Value *, 2>
      args; // Canonicalized operand roots

  bool isArraySelect() const { return kind == kArraySelectKind; }

  bool operator<(const HerbrandTerm &o) const {
    if (kind != o.kind)
      return kind < o.kind;
    if (bitWidth != o.bitWidth)
      return bitWidth < o.bitWidth;
    if (memVersion != o.memVersion)
      return memVersion < o.memVersion;
    if (extraTag != o.extraTag)
      return extraTag < o.extraTag;
    if (args.size() != o.args.size())
      return args.size() < o.args.size();
    std::less<const llvm::Value *> ptrLess;
    for (std::size_t i = 0; i < args.size(); ++i) {
      if (args[i] != o.args[i])
        return ptrLess(args[i], o.args[i]);
    }
    return false;
  }

  bool operator==(const HerbrandTerm &o) const {
    return kind == o.kind && bitWidth == o.bitWidth &&
           memVersion == o.memVersion && extraTag == o.extraTag &&
           args == o.args;
  }
  bool operator!=(const HerbrandTerm &o) const { return !(*this == o); }
};

class EqState {
public:
  static constexpr std::size_t kMaxHerbrandTerms = 256;
  using DisequalityPair = std::pair<const llvm::Value *, const llvm::Value *>;

  EqState() = default;
  explicit EqState(bool isBottom) : isBottom_(isBottom) {}

  bool isBottom() const { return isBottom_; }
  void setBottom(bool b);

  /// Representative of \p v (path compression). If \p v not seen, returns v.
  const llvm::Value *find(const llvm::Value *v) const;

  /// Union-find link: make \p a and \p b equivalent (with congruence closure and
  /// disequality contradiction checks).
  void unite(const llvm::Value *a, const llvm::Value *b);

  /// Ensure \p v is in the map (self-loop).
  void ensure(const llvm::Value *v);

  /// Record disequality find(a) != find(b); sets Bottom on contradiction.
  void addDisequality(const llvm::Value *a, const llvm::Value *b);

  /// True iff \p a and \p b are provably distinct (stored disequality or
  /// distinct same-width known integer constants).
  bool areDefinitelyNotEqual(const llvm::Value *a, const llvm::Value *b) const;

  /// Stored canonicalized disequality pairs (r1 < r2).
  const std::set<DisequalityPair> &disequalities() const {
    return disequalities_.read();
  }

  /// Register a Herbrand term for \p v; if an equivalent term already exists,
  /// unites \p v with its representative and runs congruence closure.
  void registerTerm(HerbrandTerm term, const llvm::Value *v);

  /// Stored canonicalized Herbrand terms.
  const std::map<HerbrandTerm, const llvm::Value *> &terms() const {
    return terms_.read();
  }

  /// Current memory version tag for array-select Herbrand terms.
  uint64_t memVersion() const { return memVersion_; }
  void bumpMemVersion() { ++memVersion_; }
  void clearArrayTerms();
  void clearTerms() {
    if (!terms_.empty())
      terms_.clear();
  }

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
  const llvm::DenseMap<const llvm::Value *, const llvm::Value *> &
  memory() const {
    return memory_.read();
  }
  void clearMemory() {
    if (!memory_.empty())
      memory_.clear();
  }

  const llvm::Value *getRegionMemory(const RegionKey &k) const;
  void setRegionMemory(const RegionKey &k, const llvm::Value *rep);
  /// Conjoin a cell equality without treating it as a write. Different
  /// overlapping accesses can both be constrained after a meet or frame copy.
  void constrainRegionMemory(const RegionKey &k, const llvm::Value *rep);
  void havocRegionKey(const RegionKey &k);
  void havocRegionId(uint32_t rid);
  template <typename Pred> void eraseRegionMemoryIf(Pred pred) {
    const auto &ro = regionMemory_.read();
    if (ro.empty())
      return;
    bool any = false;
    for (const auto &kv : ro) {
      if (pred(kv.first)) {
        any = true;
        break;
      }
    }
    if (!any)
      return;
    auto &rm = regionMemory_.write();
    for (auto it = rm.begin(); it != rm.end();) {
      if (pred(it->first))
        it = rm.erase(it);
      else
        ++it;
    }
    if (rm.empty())
      regionMemory_.clear();
  }
  const std::map<RegionKey, const llvm::Value *> &regionMemory() const {
    return regionMemory_.read();
  }
  void clearRegionMemory() {
    if (!regionMemory_.empty())
      regionMemory_.clear();
  }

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

  static DisequalityPair makeCanonicalPair(const llvm::Value *a,
                                           const llvm::Value *b) {
    if (std::less<const llvm::Value *>()(a, b))
      return {a, b};
    return {b, a};
  }

  static bool isCommutativeOpcode(unsigned kind);
  HerbrandTerm canonicalizeTerm(HerbrandTerm term) const;
  bool hasDistinctKnownConstants(const llvm::Value *ra,
                                 const llvm::Value *rb) const;
  bool impliesTerm(const HerbrandTerm &term, const llvm::Value *rep) const;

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
    for (const auto &entry : memory_.read()) {
      auto it = surviving.find(find(entry.second));
      if (it != surviving.end())
        out.memory_.write()[entry.first] = out.find(it->second);
    }
    for (const auto &entry : regionMemory_.read()) {
      auto it = surviving.find(find(entry.second));
      if (it != surviving.end())
        out.regionMemory_.write()[entry.first] = out.find(it->second);
    }
    auto mapValue = [&](const llvm::Value *v) -> const llvm::Value * {
      if (!v)
        return nullptr;
      auto it = surviving.find(find(v));
      if (it != surviving.end())
        return it->second;
      return transform(v);
    };
    for (const auto &dq : disequalities_.read()) {
      const llvm::Value *r1 = mapValue(dq.first);
      const llvm::Value *r2 = mapValue(dq.second);
      if (r1 && r2) {
        out.addDisequality(r1, r2);
        if (out.isBottom_)
          return out;
      }
    }
    out.memVersion_ = memVersion_;
    for (const auto &entry : terms_.read()) {
      const llvm::Value *rep = mapValue(entry.second);
      if (!rep)
        continue;
      HerbrandTerm mapped = entry.first;
      bool ok = true;
      for (const llvm::Value *&arg : mapped.args) {
        const llvm::Value *mArg = mapValue(arg);
        if (!mArg) {
          ok = false;
          break;
        }
        arg = mArg;
      }
      if (ok) {
        out.registerTerm(std::move(mapped), rep);
        if (out.isBottom_)
          return out;
      }
    }
    return out;
  }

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
    void replaceWith(T val) { ptr_ = std::make_shared<T>(std::move(val)); }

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

  using IntegerConstantMap = llvm::DenseMap<
      const llvm::Value *,
      llvm::SmallDenseMap<unsigned, const llvm::ConstantInt *, 2>>;
  using MemoryMap = llvm::DenseMap<const llvm::Value *, const llvm::Value *>;
  using RegionMemoryStdMap = std::map<RegionKey, const llvm::Value *>;
  using DisequalitySet = std::set<DisequalityPair>;
  using TermMap = std::map<HerbrandTerm, const llvm::Value *>;

  bool isBottom_ = false;
  mutable llvm::DenseMap<const llvm::Value *, const llvm::Value *>
      parent_; // path compression in find()
  CowStorage<IntegerConstantMap>
      integerConstants_; // representative -> constants, indexed by bit width
  CowStorage<MemoryMap> memory_; // region -> representative
  CowStorage<RegionMemoryStdMap> regionMemory_;
  CowStorage<DisequalitySet> disequalities_; // canonical pairs r1 < r2
  CowStorage<TermMap> terms_;
  uint64_t memVersion_ = 0;
  bool hasNullPointer_ = false;

  friend class EqDomain;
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
  EqState forget(EqState s, const std::vector<const llvm::Value *> &vars) const;
  EqState project(EqState s, const std::set<const llvm::Value *> &keep) const {
    s.project(keep);
    return s;
  }
  EqState rename(
      EqState s,
      const std::map<const llvm::Value *, const llvm::Value *> &renaming) const;
  EqState expand(EqState s, const llvm::Value *var,
                 const llvm::Value *newVar) const;
  EqState minimize(EqState s) const;
  bool supportsForget() const override { return true; }
  EqState forgetVars(
      EqState s,
      const std::vector<const llvm::Value *> &vars) const override {
    return forget(std::move(s), vars);
  }
  bool supportsProject() const override { return true; }
  EqState projectVars(EqState s,
                      const std::set<const llvm::Value *> &keep) const override {
    return project(std::move(s), keep);
  }
  bool supportsRename() const override { return true; }
  EqState renameVars(
      EqState s,
      const std::map<const llvm::Value *, const llvm::Value *> &names)
      const override {
    return rename(std::move(s), names);
  }
  bool supportsExpand() const override { return true; }
  EqState expandVar(EqState s, const llvm::Value *var,
                    const llvm::Value *newVar) const override {
    return expand(std::move(s), var, newVar);
  }
  bool supportsMinimize() const override { return true; }
  EqState minimizeState(EqState s) const override {
    return minimize(std::move(s));
  }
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
      const llvm::DenseMap<const llvm::Value *, const llvm::Value *>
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

} // namespace plasma
} // namespace lotus

