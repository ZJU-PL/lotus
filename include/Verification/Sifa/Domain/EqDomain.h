//===-- Verification/Sifa/Domain/EqDomain.h -------------------------------===//
//
// Equality domain (ported from Ultimate Library-Sifa).
//
// Ultimate's EqDomain is StateBasedDomain<EqState> with EqConstraint<EqNode>.
// Lotus uses union-find over LLVM Value* for equality classes; join merges
// classes from both states; post(Edge) applies block transfer (copy/phi/select
// equality).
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
#include "Verification/Sifa/Domain/AbstractDomain.h"
#include "Verification/Sifa/Domain/MemoryEffects.h"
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

/// Equality state: union-find over Value* (Ultimate EqState wraps
/// EqConstraint).
class EqState {
public:
  EqState() = default;
  explicit EqState(bool isBottom) : isBottom_(isBottom) {}

  bool isBottom() const { return isBottom_; }
  void setBottom(bool b) {
    isBottom_ = b;
    if (b) {
      parent_.clear();
      integerConstants_.clear();
      memory_.clear();
      regionMemory_.clear();
    }
  }

  /// Representative of \p v (path compression). If \p v not seen, returns v.
  const llvm::Value *find(const llvm::Value *v) const {
    if (!v)
      return v;
    const llvm::Value *root = v;
    auto it = parent_.find(root);
    while (it != parent_.end() && it->second != root) {
      root = it->second;
      it = parent_.find(root);
    }
    // Iterative compression also handles long chains without recursive stack
    // growth when many equalities are conjoined.
    while (v != root) {
      auto current = parent_.find(v);
      const llvm::Value *next = current->second;
      current->second = root;
      v = next;
    }
    return root;
  }

  /// Union-find link: make \p a and \p b equivalent.
  void unite(const llvm::Value *a, const llvm::Value *b) {
    if (isBottom_ || !a || !b)
      return;
    const llvm::Value *ra = find(a);
    const llvm::Value *rb = find(b);
    if (ra == rb)
      return;
    ensure(ra);
    ensure(rb);
    auto ca = integerConstants_.find(ra);
    auto cb = integerConstants_.find(rb);
    if (ca != integerConstants_.end() && cb != integerConstants_.end()) {
      for (const auto &constant : ca->second) {
        auto other = cb->second.find(constant.first);
        if (other != cb->second.end() &&
            constant.second->getValue() != other->second->getValue()) {
          setBottom(true);
          return;
        }
      }
    }
    if (ca != integerConstants_.end()) {
      auto constants = std::move(ca->second);
      integerConstants_.erase(ca);
      auto &target = integerConstants_[rb];
      target.insert(constants.begin(), constants.end());
    }
    parent_[ra] = rb;
  }

  /// Ensure \p v is in the map (self-loop).
  void ensure(const llvm::Value *v) {
    if (!isBottom_ && v && parent_.find(v) == parent_.end()) {
      parent_[v] = v;
      if (const auto *constant = llvm::dyn_cast<llvm::ConstantInt>(v))
        integerConstants_[v][constant->getBitWidth()] = constant;
    }
  }

  /// Integer value of a class, independent of union-find representative choice.
  /// Only constants of the queried width are used; pointer constants are never
  /// assumed distinct merely because LLVM gives them different Value objects.
  const llvm::ConstantInt *knownInteger(const llvm::Value *v) const {
    if (isBottom_ || !v || !v->getType()->isIntegerTy())
      return nullptr;
    if (const auto *constant = llvm::dyn_cast<llvm::ConstantInt>(v))
      return constant;
    auto it = integerConstants_.find(find(v));
    if (it == integerConstants_.end())
      return nullptr;
    auto constant = it->second.find(v->getType()->getIntegerBitWidth());
    return constant == it->second.end() ? nullptr : constant->second;
  }

  /// Remove \p v from its equivalence class while preserving equivalences among
  /// all other members and memory regions. Singletons do not need an explicit
  /// entry in `parent_` since find() already returns `v` for unseen keys.
  void isolate(const llvm::Value *v) {
    if (!v)
      return;
    auto itV = parent_.find(v);
    if (itV == parent_.end()) {
      for (auto it = memory_.begin(); it != memory_.end();) {
        if (it->second == v)
          it = memory_.erase(it);
        else
          ++it;
      }
      for (auto it = regionMemory_.begin(); it != regionMemory_.end();) {
        if (it->second == v)
          it = regionMemory_.erase(it);
        else
          ++it;
      }
      return;
    }
    const llvm::Value *oldRoot = find(v);
    for (auto &kv : parent_) {
      find(kv.first);
    }
    const llvm::Value *newRoot = nullptr;
    for (const auto &kv : parent_) {
      if (kv.first != v && kv.second == oldRoot) {
        newRoot = kv.first;
        break;
      }
    }
    if (oldRoot == v) {
      if (newRoot) {
        parent_[newRoot] = newRoot;
        for (auto &kv : parent_) {
          if (kv.first != v && kv.second == v)
            kv.second = newRoot;
        }
        for (auto &kv : memory_) {
          if (kv.second == v)
            kv.second = newRoot;
        }
        for (auto &kv : regionMemory_) {
          if (kv.second == v)
            kv.second = newRoot;
        }
      } else {
        for (auto it = memory_.begin(); it != memory_.end();) {
          if (it->second == v)
            it = memory_.erase(it);
          else
            ++it;
        }
        for (auto it = regionMemory_.begin(); it != regionMemory_.end();) {
          if (it->second == v)
            it = regionMemory_.erase(it);
          else
            ++it;
        }
      }
    } else if (newRoot) {
      for (auto &kv : memory_) {
        if (kv.second == v)
          kv.second = oldRoot;
      }
      for (auto &kv : regionMemory_) {
        if (kv.second == v)
          kv.second = oldRoot;
      }
    }
    parent_.erase(v);
    rebuildIntegerConstants();
  }

  /// All keys (values that have been seen).
  std::unordered_set<const llvm::Value *> keys() const {
    std::unordered_set<const llvm::Value *> k;
    for (const auto &p : parent_)
      k.insert(p.first);
    for (const auto &p : memory_)
      k.insert(p.second);
    for (const auto &p : regionMemory_)
      k.insert(p.second);
    return k;
  }

  /// Existentially remove scalar names; constants and memory cells remain.
  void project(const std::set<const llvm::Value *> &keep) {
    *this = transformNames([&](const llvm::Value *v) {
      return llvm::isa<llvm::Constant>(v) || keep.count(v) ? v : nullptr;
    });
  }

  /// Simultaneous substitution. A destination's old value is discarded unless
  /// that destination is also a source, which makes cycles well-defined.
  void rename(const std::map<const llvm::Value *, const llvm::Value *> &names) {
    std::unordered_set<const llvm::Value *> targets;
    for (const auto &entry : names) {
      requireVariable(entry.first);
      requireVariable(entry.second);
      if (entry.first->getType() != entry.second->getType() ||
          !targets.insert(entry.second).second)
        throw std::invalid_argument(
            "Equality renaming must be injective and preserve types");
    }
    *this = transformNames([&](const llvm::Value *v) {
      auto it = names.find(v);
      return it != names.end() ? it->second : (targets.count(v) ? nullptr : v);
    });
  }

  void assignCopy(const llvm::Value *destination, const llvm::Value *source) {
    requireVariable(destination);
    if (!source || destination->getType() != source->getType())
      throw std::invalid_argument("Equality copy must preserve types");
    if (isBottom_ || destination == source)
      return;
    isolate(destination);
    if (!llvm::isa<llvm::UndefValue>(source) &&
        !llvm::isa<llvm::PoisonValue>(source))
      unite(destination, source);
  }

  /// Region memory: content of region is equivalent to representative.
  const llvm::Value *getMemory(const llvm::Value *region) const {
    auto it = memory_.find(region);
    if (it == memory_.end())
      return nullptr;
    return find(it->second);
  }
  void setMemory(const llvm::Value *region, const llvm::Value *rep) {
    if (isBottom_)
      return;
    if (rep)
      memory_[region] = find(rep);
    else
      memory_.erase(region);
  }
  const std::unordered_map<const llvm::Value *, const llvm::Value *> &
  memory() const {
    return memory_;
  }
  void clearMemory() { memory_.clear(); }

  const llvm::Value *getRegionMemory(const RegionKey &k) const {
    if (!k.isValid())
      return nullptr;
    auto it = regionMemory_.find(k);
    if (it == regionMemory_.end())
      return nullptr;
    return find(it->second);
  }
  void setRegionMemory(const RegionKey &k, const llvm::Value *rep) {
    if (isBottom_ || !k.isValid())
      return;
    for (auto it = regionMemory_.begin(); it != regionMemory_.end();) {
      if (k.overlaps(it->first))
        it = regionMemory_.erase(it);
      else
        ++it;
    }
    if (rep)
      regionMemory_[k] = find(rep);
  }
  /// Conjoin a cell equality without treating it as a write. Different
  /// overlapping accesses can both be constrained after a meet or frame copy.
  void constrainRegionMemory(const RegionKey &k, const llvm::Value *rep) {
    if (isBottom_ || !k.isValid() || !rep)
      return;
    ensure(rep);
    if (const llvm::Value *previous = getRegionMemory(k))
      unite(previous, rep);
    if (!isBottom_)
      regionMemory_[k] = find(rep);
  }
  void havocRegionKey(const RegionKey &k) {
    if (!k.isValid())
      return;
    for (auto it = regionMemory_.begin(); it != regionMemory_.end();) {
      if (k.overlaps(it->first))
        it = regionMemory_.erase(it);
      else
        ++it;
    }
  }
  void havocRegionId(uint32_t rid) {
    for (auto it = regionMemory_.begin(); it != regionMemory_.end();) {
      if (it->first.regionId == rid)
        it = regionMemory_.erase(it);
      else
        ++it;
    }
  }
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

  EqState join(const EqState &other) const {
    if (isBottom_)
      return other;
    if (other.isBottom_)
      return *this;
    EqState out;
    struct PairHash {
      std::size_t operator()(
          const std::pair<const llvm::Value *, const llvm::Value *> &p) const {
        return std::hash<const llvm::Value *>()(p.first) ^
               (std::hash<const llvm::Value *>()(p.second) << 1);
      }
    };
    std::unordered_map<std::pair<const llvm::Value *, const llvm::Value *>,
                       const llvm::Value *, PairHash>
        repByPair;
    auto allKeys = keys();
    const auto otherKeys = other.keys();
    allKeys.insert(otherKeys.begin(), otherKeys.end());
    for (const llvm::Value *v : allKeys) {
      if (!v)
        continue;
      auto key = std::make_pair(find(v), other.find(v));
      auto it = repByPair.find(key);
      if (it == repByPair.end()) {
        repByPair.emplace(key, v);
      } else {
        out.ensure(it->second);
        out.ensure(v);
        out.unite(v, it->second);
      }
    }
    for (const auto &kv : memory_) {
      auto itO = other.memory_.find(kv.first);
      if (itO == other.memory_.end())
        continue;
      auto key = std::make_pair(find(kv.second), other.find(itO->second));
      auto repIt = repByPair.find(key);
      if (repIt != repByPair.end()) {
        out.setMemory(kv.first, repIt->second);
      } else if (key.first == key.second && key.first) {
        out.setMemory(kv.first, key.first);
      }
    }
    for (const auto &kv : regionMemory_) {
      auto itO = other.regionMemory_.find(kv.first);
      if (itO == other.regionMemory_.end())
        continue;
      auto key = std::make_pair(find(kv.second), other.find(itO->second));
      auto repIt = repByPair.find(key);
      if (repIt != repByPair.end()) {
        out.regionMemory_[kv.first] = out.find(repIt->second);
      } else if (key.first == key.second && key.first) {
        out.regionMemory_[kv.first] = out.find(key.first);
      }
    }
    return out;
  }

  EqState widen(const EqState &other) const { return join(other); }

  /// Conjunction of scalar equalities and exact memory-cell equalities. Unlike
  /// a store, conjunction must retain facts on distinct overlapping byte ranges.
  EqState meet(const EqState &other) const {
    if (isBottom_ || other.isBottom_)
      return EqState(true);
    EqState out = *this;
    for (const auto &kv : other.parent_)
      out.unite(kv.first, other.find(kv.first));
    for (const auto &kv : other.memory_) {
      if (const llvm::Value *previous = out.getMemory(kv.first))
        out.unite(previous, kv.second);
      if (out.isBottom_)
        return out;
      out.memory_[kv.first] = out.find(kv.second);
    }
    for (const auto &kv : other.regionMemory_) {
      if (const llvm::Value *previous = out.getRegionMemory(kv.first))
        out.unite(previous, kv.second);
      if (out.isBottom_)
        return out;
      out.regionMemory_[kv.first] = out.find(kv.second);
    }
    return out;
  }

  // For the fixed set of LLVM names and memory cells, equality conjunction
  // forms a finite descending chain, so meet is also a terminating narrowing.
  EqState narrow(const EqState &other) const { return meet(other); }

  bool isContainedIn(const EqState &b) const {
    if (isBottom_)
      return true;
    if (b.isBottom_)
      return false;
    for (const auto &kv : b.parent_) {
      const llvm::Value *v = kv.first;
      const llvm::Value *rb = b.find(v);
      if (rb != v && find(v) != find(rb))
        return false;
    }
    for (const auto &kv : b.memory_) {
      const llvm::Value *ma = getMemory(kv.first);
      if (!ma)
        return false;
      const llvm::Value *mb = b.find(kv.second);
      if (find(ma) != find(mb))
        return false;
    }
    for (const auto &kv : b.regionMemory_) {
      const llvm::Value *ma = getRegionMemory(kv.first);
      if (!ma)
        return false;
      const llvm::Value *mb = b.find(kv.second);
      if (find(ma) != find(mb))
        return false;
    }
    return true;
  }

  bool operator==(const EqState &o) const {
    if (isBottom_ != o.isBottom_)
      return false;
    if (isBottom_)
      return true;
    return isContainedIn(o) && o.isContainedIn(*this);
  }

private:
  static void requireVariable(const llvm::Value *v) {
    if (!v || llvm::isa<llvm::Constant>(v) ||
        (!v->getType()->isIntegerTy() && !v->getType()->isPointerTy()))
      throw std::invalid_argument("Expected an integer or pointer variable");
  }

  void rebuildIntegerConstants() {
    integerConstants_.clear();
    for (const auto &entry : parent_)
      if (const auto *constant =
              llvm::dyn_cast<llvm::ConstantInt>(entry.first))
        integerConstants_[find(constant)][constant->getBitWidth()] = constant;
  }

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

  static std::vector<const llvm::Value *> trackedVariables(const EqState &s) {
    std::vector<const llvm::Value *> variables;
    for (const llvm::Value *v : s.keys())
      if (!llvm::isa<llvm::Constant>(v))
        variables.push_back(v);
    return variables;
  }
  EqState forget(EqState s, const llvm::Value *v) const {
    if (!v || llvm::isa<llvm::Constant>(v))
      throw std::invalid_argument("Expected an equality variable");
    s.isolate(v);
    return s;
  }
  EqState project(EqState s, const std::set<const llvm::Value *> &keep) const {
    s.project(keep);
    return s;
  }
  EqState rename(
      EqState s,
      const std::map<const llvm::Value *, const llvm::Value *> &renaming) const {
    s.rename(renaming);
    return s;
  }
  EqState assignCopy(EqState s, const llvm::Value *destination,
                     const llvm::Value *source) const {
    s.assignCopy(destination, source);
    return s;
  }
  EqState applyBlockWiseHavoc(llvm::BasicBlock *bb, const EqState &in) const {
    if (in.isBottom())
      return in;
    EqState out = in;
    for (llvm::Instruction &I : *bb) {
      if (I.isTerminator())
        break;
      if (I.getType()->isVoidTy())
        continue;
      out.ensure(&I);
    }
    return out;
  }
  EqState post(const Transition &t, const EqState &in) const override {
    if (in.isBottom())
      return in;
    if (t.kind != TransitionKind::Edge || !t.source)
      return in;
    auto begin =
        t.segmentStart ? t.segmentStart->getIterator() : t.source->begin();
    while (begin != t.source->end() && llvm::isa<llvm::PHINode>(*begin))
      ++begin;
    if (blockTransferPolicy_ && blockTransferPolicy_->useBlockWise(t.source)) {
      EqState out = in;
      const llvm::Function &F = *t.source->getParent();
      const HeapRegionOracle *O = resolveOracle(F.getParent());
      const llvm::DataLayout &dl = F.getParent()->getDataLayout();
      for (auto it = begin; it != t.source->end(); ++it) {
        const llvm::Instruction &I = *it;
        if (&I == t.stopBefore || I.isTerminator())
          break;
        if (needsConservativeMemoryHavoc(I, O != nullptr)) {
          out.clearMemory();
          out.clearRegionMemory();
        }
        if (O) {
          if (const auto *SI = llvm::dyn_cast<llvm::StoreInst>(&I)) {
            const auto ts = dl.getTypeStoreSize(SI->getValueOperand()->getType());
            if (ts.isScalable()) {
              out.eraseRegionMemoryIf([&](const RegionKey &k) {
                return !O->isStrictlyLocalTo(k.regionId, F);
              });
            } else {
              ResolvedAccess ra = O->resolveAccess(
                  F, &I, SI->getPointerOperand(), ts.getFixedSize(),
                  SI->getValueOperand()->getType());
              if (ra.kind == AccessResolutionKind::ExactTargets) {
                for (const RegionKey &rk : ra.targets)
                  out.havocRegionKey(rk);
              } else if (ra.kind == AccessResolutionKind::Unknown) {
                out.eraseRegionMemoryIf([&](const RegionKey &k) {
                  return !O->isStrictlyLocalTo(k.regionId, F);
                });
              }
            }
          } else if (llvm::isa<llvm::AllocaInst>(&I)) {
            ResolvedAccess ra = O->resolveAccess(F, &I, &I, 0, nullptr);
            if (ra.kind == AccessResolutionKind::ExactTargets &&
                !ra.targets.empty()) {
              out.havocRegionId(ra.targets.front().regionId);
            }
          } else if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
            const CallModRefEffect eff = O->resolveModRef(*CB);
            if (eff.modifiesUnknownMemory) {
              out.eraseRegionMemoryIf([&](const RegionKey &k) {
                return !O->isStrictlyLocalTo(k.regionId, F);
              });
            } else {
              for (const RegionKey &mk : eff.modifiedRegions)
                out.havocRegionKey(mk);
            }
          }
        }
        if (I.getType()->isVoidTy())
          continue;
        out.isolate(&I);
      }
      out = refineForTakenEdge(t, std::move(out));
      return applyIncomingPhis(t, std::move(out));
    }
    EqState out = in;
    const llvm::Function &F = *t.source->getParent();
    const HeapRegionOracle *O = resolveOracle(F.getParent());
    const llvm::DataLayout &dl = F.getParent()->getDataLayout();
    auto applyCallEffect = [&](const llvm::CallBase &CB) {
      if (!O)
        return;
      const CallModRefEffect eff = O->resolveModRef(CB);
      if (eff.modifiesUnknownMemory) {
        out.eraseRegionMemoryIf([&](const RegionKey &k) {
          return !O->isStrictlyLocalTo(k.regionId, F);
        });
      } else {
        for (const RegionKey &mk : eff.modifiedRegions)
          out.havocRegionKey(mk);
      }
    };
    for (auto it = begin; it != t.source->end(); ++it) {
      const llvm::Instruction &I = *it;
      if (&I == t.stopBefore || I.isTerminator())
        break;
      if (needsConservativeMemoryHavoc(I, O != nullptr)) {
        out.clearMemory();
        out.clearRegionMemory();
      }
      if (I.getType()->isVoidTy()) {
        if (O && llvm::isa<llvm::StoreInst>(&I)) {
          auto *SI = llvm::cast<llvm::StoreInst>(&I);
          const llvm::Value *ptr = SI->getPointerOperand();
          const llvm::Value *val = SI->getValueOperand();
          const auto ts = dl.getTypeStoreSize(val->getType());
          if (!ts.isScalable()) {
            ResolvedAccess ra =
                O->resolveAccess(F, &I, ptr, ts.getFixedSize(), val->getType());
            if (!SI->isVolatile() && ra.canStrongUpdate()) {
              out.setRegionMemory(ra.targets.front(), val);
            } else if (ra.kind == AccessResolutionKind::ExactTargets) {
              for (const RegionKey &rk : ra.targets) {
                if (SI->isVolatile()) {
                  out.havocRegionKey(rk);
                } else {
                  const llvm::Value *cur = out.getRegionMemory(rk);
                  if (!cur || out.find(cur) != out.find(val))
                    out.havocRegionKey(rk);
                }
              }
            } else if (ra.kind == AccessResolutionKind::Unknown) {
              out.eraseRegionMemoryIf([&](const RegionKey &k) {
                return !O->isStrictlyLocalTo(k.regionId, F);
              });
            }
          }
        } else if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
          bool isAssume = false;
          const llvm::Value *calleeOp =
              CB->getCalledOperand()
                  ? CB->getCalledOperand()->stripPointerCasts()
                  : nullptr;
          if (const auto *callee =
                  llvm::dyn_cast_or_null<llvm::Function>(calleeOp)) {
            llvm::StringRef cname = callee->getName();
            if ((cname == "llvm.assume" || cname == "__VERIFIER_assume" ||
                 cname == "__CPROVER_assume") &&
                CB->arg_size() >= 1) {
              isAssume = true;
              out = refineForCondition(std::move(out), CB->getArgOperand(0), true);
              if (out.isBottom())
                return out;
            }
          }
          if (!isAssume)
            applyCallEffect(*CB);
        }
        continue;
      }
      if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
        applyCallEffect(*CB);
      }
      if (I.getType()->isIntegerTy() || I.getType()->isPointerTy()) {
        if (O && llvm::isa<llvm::AllocaInst>(&I)) {
          out.isolate(&I);
          ResolvedAccess ra = O->resolveAccess(F, &I, &I, 0, nullptr);
          if (ra.kind == AccessResolutionKind::ExactTargets &&
              !ra.targets.empty()) {
            out.havocRegionId(ra.targets.front().regionId);
          }
        } else if (O && llvm::isa<llvm::LoadInst>(&I)) {
          const auto *LI = llvm::cast<llvm::LoadInst>(&I);
          const auto ts = dl.getTypeStoreSize(LI->getType());
          const llvm::Value *agreedRep = nullptr;
          bool ok = !LI->isVolatile() && !ts.isScalable();
          if (ok) {
            ResolvedAccess ra = O->resolveAccess(
                F, &I, LI->getPointerOperand(), ts.getFixedSize(),
                LI->getType());
            if (ra.kind != AccessResolutionKind::ExactTargets ||
                ra.targets.empty()) {
              ok = false;
            } else {
              for (const RegionKey &r : ra.targets) {
                const llvm::Value *rep = out.getRegionMemory(r);
                if (!rep) {
                  ok = false;
                  break;
                }
                const llvm::Value *canon = out.find(rep);
                if (!agreedRep)
                  agreedRep = canon;
                else if (agreedRep != canon) {
                  ok = false;
                  break;
                }
              }
            }
          }
          out.isolate(&I);
          if (ok && agreedRep && agreedRep != &I) {
            out.ensure(agreedRep);
            out.unite(&I, agreedRep);
          }
        } else if (O && llvm::isa<llvm::GetElementPtrInst>(&I)) {
          out.isolate(&I);
        } else if (auto *Cast = llvm::dyn_cast<llvm::CastInst>(&I)) {
          const llvm::Value *src = Cast->getOperand(0);
          out.isolate(&I);
          if (llvm::isa<llvm::BitCastInst>(Cast) &&
              ((src->getType()->isPointerTy() && I.getType()->isPointerTy()) ||
               (src->getType()->isIntegerTy() && I.getType()->isIntegerTy() &&
                src->getType()->getIntegerBitWidth() ==
                    I.getType()->getIntegerBitWidth()))) {
            out.unite(&I, src);
          } else if (const auto *CI = knownConstant(out, src)) {
            if (I.getType()->isIntegerTy() &&
                CI->getBitWidth() <= 64 &&
                I.getType()->getIntegerBitWidth() <= 64) {
              const unsigned dstW = I.getType()->getIntegerBitWidth();
              llvm::Constant *dstConst = nullptr;
              if (llvm::isa<llvm::ZExtInst>(Cast)) {
                dstConst = llvm::ConstantInt::get(
                    I.getType(), CI->getValue().zext(dstW));
              } else if (llvm::isa<llvm::SExtInst>(Cast)) {
                dstConst = llvm::ConstantInt::get(
                    I.getType(), CI->getValue().sext(dstW));
              } else if (llvm::isa<llvm::TruncInst>(Cast)) {
                dstConst = llvm::ConstantInt::get(
                    I.getType(), CI->getValue().trunc(dstW));
              }
              if (dstConst)
                out.unite(&I, dstConst);
            }
          }
        } else if (auto *Sel = llvm::dyn_cast<llvm::SelectInst>(&I)) {
          const llvm::ConstantInt *condC =
              knownConstant(out, Sel->getCondition());
          const llvm::Value *rt = out.find(Sel->getTrueValue());
          const llvm::Value *rf = out.find(Sel->getFalseValue());
          out.isolate(&I);
          if (condC)
            out.unite(&I, condC->isZero() ? Sel->getFalseValue()
                                          : Sel->getTrueValue());
          else if (rt && rt == rf)
            out.unite(&I, rt);
        } else if (auto *Cmp = llvm::dyn_cast<llvm::ICmpInst>(&I)) {
          const llvm::Value *op0 = Cmp->getOperand(0);
          const llvm::Value *op1 = Cmp->getOperand(1);
          const llvm::ConstantInt *lc = knownConstant(out, op0);
          const llvm::ConstantInt *rc = knownConstant(out, op1);
          const llvm::Value *r0 = out.find(op0);
          const llvm::Value *r1 = out.find(op1);
          const llvm::CmpInst::Predicate pred = Cmp->getPredicate();
          out.isolate(&I);
          if (I.getType()->isIntegerTy(1)) {
            if (lc && rc && lc->getBitWidth() == rc->getBitWidth()) {
              const bool res = evaluateAPIntPredicate(pred, lc->getValue(),
                                                      rc->getValue());
              out.unite(&I, llvm::ConstantInt::get(I.getType(), res ? 1 : 0));
            } else if (r0 && r0 == r1 &&
                       (op0->getType()->isIntegerTy() ||
                        op0->getType()->isPointerTy())) {
              switch (pred) {
              case llvm::CmpInst::ICMP_EQ:
              case llvm::CmpInst::ICMP_SLE:
              case llvm::CmpInst::ICMP_SGE:
              case llvm::CmpInst::ICMP_ULE:
              case llvm::CmpInst::ICMP_UGE:
                out.unite(&I, llvm::ConstantInt::get(I.getType(), 1));
                break;
              case llvm::CmpInst::ICMP_NE:
              case llvm::CmpInst::ICMP_SLT:
              case llvm::CmpInst::ICMP_SGT:
              case llvm::CmpInst::ICMP_ULT:
              case llvm::CmpInst::ICMP_UGT:
                out.unite(&I, llvm::ConstantInt::get(I.getType(), 0));
                break;
              default:
                break;
              }
            }
          }
        } else if (auto *BO = llvm::dyn_cast<llvm::BinaryOperator>(&I)) {
          const llvm::Value *op0 = BO->getOperand(0);
          const llvm::Value *op1 = BO->getOperand(1);
          const llvm::ConstantInt *lc = knownConstant(out, op0);
          const llvm::ConstantInt *rc = knownConstant(out, op1);
          const llvm::Value *r0 = out.find(op0);
          const llvm::Value *r1 = out.find(op1);
          out.isolate(&I);
          if (BO->getType()->isIntegerTy() &&
              BO->getType()->getIntegerBitWidth() <= 64) {
            const unsigned op = BO->getOpcode();
            if (lc && rc && lc->getBitWidth() == rc->getBitWidth()) {
              const llvm::APInt &a = lc->getValue();
              const llvm::APInt &b = rc->getValue();
              if (op == llvm::Instruction::Add)
                out.unite(&I, llvm::ConstantInt::get(I.getType(), a + b));
              else if (op == llvm::Instruction::Sub)
                out.unite(&I, llvm::ConstantInt::get(I.getType(), a - b));
              else if (op == llvm::Instruction::Mul)
                out.unite(&I, llvm::ConstantInt::get(I.getType(), a * b));
              else if (op == llvm::Instruction::And)
                out.unite(&I, llvm::ConstantInt::get(I.getType(), a & b));
              else if (op == llvm::Instruction::Or)
                out.unite(&I, llvm::ConstantInt::get(I.getType(), a | b));
              else if (op == llvm::Instruction::Xor)
                out.unite(&I, llvm::ConstantInt::get(I.getType(), a ^ b));
            } else if (op == llvm::Instruction::And &&
                       ((lc && lc->isZero()) || (rc && rc->isZero()))) {
              out.unite(&I, llvm::ConstantInt::get(I.getType(), 0));
            } else if (op == llvm::Instruction::Or &&
                       ((lc && lc->isAllOnesValue()) ||
                        (rc && rc->isAllOnesValue()))) {
              out.unite(&I, llvm::ConstantInt::getAllOnesValue(I.getType()));
            } else if ((op == llvm::Instruction::Xor ||
                        op == llvm::Instruction::Sub) &&
                       r0 && r0 == r1) {
              out.unite(&I, llvm::ConstantInt::get(I.getType(), 0));
            }
          }
        } else {
          out.isolate(&I);
        }
      }
    }
    out = refineForTakenEdge(t, std::move(out));
    return applyIncomingPhis(t, std::move(out));
  }
  EqState postCall(const Transition &t,
                   const EqState &callerState) const override {
    if (callerState.isBottom() || !t.call || !t.callee)
      return callerState;
    EqState projected;
    const llvm::Function *caller =
        t.source ? t.source->getParent() : t.call->getFunction();
    std::unordered_map<const llvm::Value *, const llvm::Value *> canonByRoot;
    auto bindNonLocal = [&](const llvm::Value *value) {
      if (!value || isFunctionLocalValue(caller, value))
        return;
      const llvm::Value *root = callerState.find(value);
      auto it = canonByRoot.find(root);
      if (it == canonByRoot.end()) {
        canonByRoot.emplace(root, value);
      } else {
        projected.ensure(it->second);
        projected.ensure(value);
        projected.unite(value, it->second);
      }
    };
    for (const llvm::Value *value : callerState.keys())
      bindNonLocal(value);
    for (const auto &kv : callerState.memory()) {
      const llvm::Value *root = callerState.find(kv.second);
      auto it = canonByRoot.find(root);
      const llvm::Value *rep =
          (it != canonByRoot.end())
              ? it->second
              : (!isFunctionLocalValue(caller, root) ? root : nullptr);
      if (rep) {
        projected.ensure(rep);
        projected.setMemory(kv.first, rep);
        canonByRoot.emplace(root, rep);
      }
    }
    const HeapRegionOracle *O =
        t.callee ? resolveOracle(t.callee->getParent())
                 : (caller ? resolveOracle(caller->getParent()) : oracle_);
    for (const auto &kv : callerState.regionMemory()) {
      if (O && ((caller && O->isStrictlyLocalTo(kv.first.regionId, *caller)) ||
                O->isLocalAllocaOf(kv.first.regionId, *t.callee)))
        continue;
      const llvm::Value *root = callerState.find(kv.second);
      auto it = canonByRoot.find(root);
      const llvm::Value *rep =
          (it != canonByRoot.end())
              ? it->second
              : (!isFunctionLocalValue(caller, root) ? root : nullptr);
      if (rep) {
        projected.ensure(rep);
        projected.constrainRegionMemory(kv.first, rep);
        canonByRoot.emplace(root, rep);
      }
    }
    unsigned actualIndex = 0;
    for (const llvm::Argument &formal : t.callee->args()) {
      if (actualIndex >= t.call->arg_size())
        break;
      const llvm::Value *actual = t.call->getArgOperand(actualIndex);
      if (actual && !isFunctionLocalValue(caller, actual))
        bindNonLocal(actual);
      const llvm::Value *root = callerState.find(actual);
      auto it = canonByRoot.find(root);
      if (it != canonByRoot.end()) {
        projected.ensure(&formal);
        projected.ensure(it->second);
        projected.unite(&formal, it->second);
      } else {
        canonByRoot.emplace(root, &formal);
      }
      ++actualIndex;
    }
    return projected;
  }
  EqState postReturn(const Transition &t, const EqState &callerState,
                     const EqState &calleeSummary) const override {
    if (callerState.isBottom() || calleeSummary.isBottom())
      return bottom();
    EqState out = callerState;
    const llvm::Function *caller =
        t.source ? t.source->getParent()
                 : (t.call ? t.call->getFunction() : nullptr);
    const llvm::Function *callee = t.callee;
    std::unordered_map<const llvm::Value *, const llvm::Value *> canonByRoot;
    for (const llvm::Value *value : calleeSummary.keys()) {
      if (!value || isFunctionLocalValue(callee, value))
        continue;
      const llvm::Value *root = calleeSummary.find(value);
      auto it = canonByRoot.find(root);
      if (it == canonByRoot.end()) {
        canonByRoot.emplace(root, value);
      } else {
        out.ensure(it->second);
        out.ensure(value);
        out.unite(value, it->second);
      }
    }
    out.clearMemory();
    for (const auto &kv : calleeSummary.memory()) {
      if (isFunctionLocalValue(callee, kv.first))
        continue;
      const llvm::Value *root = calleeSummary.find(kv.second);
      auto it = canonByRoot.find(root);
      const llvm::Value *rep =
          (it != canonByRoot.end())
              ? it->second
              : (!isFunctionLocalValue(callee, root) ? root : nullptr);
      if (rep) {
        out.ensure(rep);
        out.setMemory(kv.first, rep);
      }
    }
    out.clearRegionMemory();
    const HeapRegionOracle *O =
        callee ? resolveOracle(callee->getParent()) : oracle_;
    for (const auto &kv : calleeSummary.regionMemory()) {
      if (O && ((callee && O->isLocalAllocaOf(kv.first.regionId, *callee)) ||
                (caller && O->isStrictlyLocalTo(kv.first.regionId, *caller))))
        continue;
      const llvm::Value *root = calleeSummary.find(kv.second);
      auto it = canonByRoot.find(root);
      const llvm::Value *rep =
          (it != canonByRoot.end())
              ? it->second
              : (!isFunctionLocalValue(callee, root) ? root : nullptr);
      if (rep) {
        out.ensure(rep);
        out.constrainRegionMemory(kv.first, rep);
      }
    }
    if (O && caller) {
      for (const auto &kv : callerState.regionMemory()) {
        if (O->isStrictlyLocalTo(kv.first.regionId, *caller)) {
          const llvm::Value *rep = callerState.find(kv.second);
          if (rep) {
            out.ensure(rep);
            out.constrainRegionMemory(kv.first, rep);
          }
        }
      }
    }
    if (t.call && !t.call->getType()->isVoidTy())
      out.isolate(t.call);
    if (t.call && callee && !t.call->getType()->isVoidTy()) {
      out.ensure(t.call);
      if (const llvm::Value *rep =
              returnedRepresentative(*callee, calleeSummary, canonByRoot)) {
        out.ensure(rep);
        out.unite(t.call, rep);
      }
    }
    return out;
  }

  /// Query a known constant integer or null pointer value for \p v in \p state.
  static std::optional<int64_t> queryConstant(const EqState &state,
                                              const llvm::Value *v) {
    if (state.isBottom() || !v)
      return std::nullopt;
    if (const auto *CPN = llvm::dyn_cast<llvm::ConstantPointerNull>(v)) {
      return CPN->getType()->getPointerAddressSpace() == 0
                 ? std::optional<int64_t>(0)
                 : std::nullopt;
    }
    const llvm::Value *rep = state.find(v);
    if (const auto *CPN = llvm::dyn_cast_or_null<llvm::ConstantPointerNull>(rep)) {
      return CPN->getType()->getPointerAddressSpace() == 0
                 ? std::optional<int64_t>(0)
                 : std::nullopt;
    }
    if (v->getType()->isPointerTy() &&
        v->getType()->getPointerAddressSpace() == 0) {
      for (const llvm::Value *member : state.keys())
        if (const auto *null = llvm::dyn_cast<llvm::ConstantPointerNull>(member))
          if (null->getType()->getPointerAddressSpace() == 0 &&
              state.find(member) == rep)
            return int64_t{0};
    }
    const llvm::ConstantInt *ci = state.knownInteger(v);
    if (!ci || ci->getBitWidth() > 64)
      return std::nullopt;
    if (ci->getBitWidth() == 1)
      return ci->isZero() ? int64_t{0} : int64_t{1};
    return ci->getSExtValue();
  }

  /// Narrow \p in by assuming \p condition evaluates to \p truthy.
  EqState assumeCondition(const EqState &in, const llvm::Value *condition,
                          bool truthy = true) const {
    return refineForCondition(in, condition, truthy);
  }

private:
  static bool isFunctionLocalValue(const llvm::Function *F,
                                   const llvm::Value *V) {
    if (!F || !V)
      return false;
    if (const auto *I = llvm::dyn_cast<llvm::Instruction>(V))
      return I->getFunction() == F;
    if (const auto *A = llvm::dyn_cast<llvm::Argument>(V))
      return A->getParent() == F;
    return false;
  }

  static void copyEquality(EqState &out, const EqState &in,
                           const llvm::Value *value) {
    if (!value)
      return;
    const llvm::Value *rep = in.find(value);
    if (rep == value)
      return;
    out.ensure(value);
    out.ensure(rep);
    out.unite(value, rep);
  }

  static EqState bottomState() { return EqState(true); }

  static const llvm::ConstantInt *knownConstant(const EqState &state,
                                                const llvm::Value *value) {
    return state.knownInteger(value);
  }

  static bool evaluateAPIntPredicate(llvm::CmpInst::Predicate predicate,
                                       const llvm::APInt &lhs,
                                       const llvm::APInt &rhs) {
    switch (predicate) {
    case llvm::CmpInst::ICMP_EQ:
      return lhs.eq(rhs);
    case llvm::CmpInst::ICMP_NE:
      return lhs.ne(rhs);
    case llvm::CmpInst::ICMP_SLT:
      return lhs.slt(rhs);
    case llvm::CmpInst::ICMP_SLE:
      return lhs.sle(rhs);
    case llvm::CmpInst::ICMP_SGT:
      return lhs.sgt(rhs);
    case llvm::CmpInst::ICMP_SGE:
      return lhs.sge(rhs);
    case llvm::CmpInst::ICMP_ULT:
      return lhs.ult(rhs);
    case llvm::CmpInst::ICMP_ULE:
      return lhs.ule(rhs);
    case llvm::CmpInst::ICMP_UGT:
      return lhs.ugt(rhs);
    case llvm::CmpInst::ICMP_UGE:
      return lhs.uge(rhs);
    default:
      return false;
    }
  }

  static EqState refineForPredicate(EqState out, const llvm::ICmpInst &cmp,
                                    bool truthy) {
    const llvm::Value *lhsValue = cmp.getOperand(0);
    const llvm::Value *rhsValue = cmp.getOperand(1);
    const auto *lhsConst = knownConstant(out, lhsValue);
    const auto *rhsConst = knownConstant(out, rhsValue);
    llvm::CmpInst::Predicate predicate = cmp.getPredicate();
    if (!truthy)
      predicate = cmp.getInversePredicate();

    if (lhsConst && rhsConst) {
      if (lhsConst->getBitWidth() != rhsConst->getBitWidth())
        return out;
      return evaluateAPIntPredicate(predicate, lhsConst->getValue(),
                                    rhsConst->getValue())
                 ? out
                 : bottomState();
    }

    switch (predicate) {
    case llvm::CmpInst::ICMP_EQ:
      out.ensure(lhsValue);
      out.ensure(rhsValue);
      out.unite(lhsValue, rhsValue);
      return out;
    case llvm::CmpInst::ICMP_NE:
      if (out.find(lhsValue) == out.find(rhsValue))
        return bottomState();
      return out;
    default:
      return out;
    }
  }

  static EqState refineForCondition(EqState out, const llvm::Value *condition,
                                    bool truthy) {
    if (out.isBottom() || !condition)
      return out;
    if (const auto *constant = llvm::dyn_cast<llvm::ConstantInt>(condition))
      return (!constant->isZero() == truthy) ? out : bottomState();
    if (const auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(condition)) {
      out = refineForPredicate(std::move(out), *cmp, truthy);
      if (out.isBottom())
        return out;
    } else if (const auto *zext = llvm::dyn_cast<llvm::ZExtInst>(condition)) {
      if (zext->getSrcTy()->isIntegerTy(1)) {
        out = refineForCondition(std::move(out), zext->getOperand(0), truthy);
        if (out.isBottom())
          return out;
        if (const auto *known = knownConstant(out, condition)) {
          return (!known->isZero() == truthy) ? out : bottomState();
        }
        out.ensure(condition);
        out.unite(condition,
                  llvm::ConstantInt::get(condition->getType(),
                                         truthy ? uint64_t{1} : uint64_t{0}));
        return out;
      }
    } else if (const auto *sext = llvm::dyn_cast<llvm::SExtInst>(condition)) {
      if (sext->getSrcTy()->isIntegerTy(1)) {
        out = refineForCondition(std::move(out), sext->getOperand(0), truthy);
        if (out.isBottom())
          return out;
        if (const auto *known = knownConstant(out, condition)) {
          return (!known->isZero() == truthy) ? out : bottomState();
        }
        out.ensure(condition);
        out.unite(condition, llvm::ConstantInt::get(
                                 condition->getType(),
                                 truthy ? static_cast<uint64_t>(-1) : 0,
                                 /*isSigned=*/true));
        return out;
      }
    }

    if (const auto c = queryConstant(out, condition))
      return ((*c != 0) == truthy) ? out : bottomState();

    if (!truthy) {
      if (condition->getType()->isIntegerTy()) {
        out.ensure(condition);
        out.unite(condition, llvm::ConstantInt::get(condition->getType(), 0));
      } else if (auto *pt = llvm::dyn_cast<llvm::PointerType>(
                     condition->getType())) {
        if (pt->getAddressSpace() == 0) {
          out.ensure(condition);
          out.unite(condition, llvm::ConstantPointerNull::get(
                                   const_cast<llvm::PointerType *>(pt)));
        }
      }
      return out;
    }

    if (condition->getType()->isIntegerTy(1)) {
      out.ensure(condition);
      out.unite(condition, llvm::ConstantInt::getTrue(condition->getContext()));
    }
    return out;
  }

  static EqState refineForSwitch(const Transition &t, EqState out,
                                 const llvm::SwitchInst &switchInst) {
    const llvm::BasicBlock *target = t.target;
    if (!target)
      return out;
    const llvm::ConstantInt *known =
        knownConstant(out, switchInst.getCondition());

    if (switchInst.getDefaultDest() == target) {
      if (known) {
        for (const auto &caseHandle : switchInst.cases()) {
          if (caseHandle.getCaseSuccessor() == target)
            continue;
          const llvm::ConstantInt *caseVal = caseHandle.getCaseValue();
          if (known->getBitWidth() == caseVal->getBitWidth() &&
              known->getValue().eq(caseVal->getValue()))
            return bottomState();
        }
      }
      return out;
    }

    std::vector<const llvm::ConstantInt *> matchedCases;
    for (const auto &caseHandle : switchInst.cases()) {
      if (caseHandle.getCaseSuccessor() != target)
        continue;
      matchedCases.push_back(caseHandle.getCaseValue());
    }

    if (matchedCases.empty())
      return out;
    if (known) {
      for (const llvm::ConstantInt *caseVal : matchedCases) {
        if (known->getBitWidth() == caseVal->getBitWidth() &&
            known->getValue().eq(caseVal->getValue()))
          return out;
      }
      if (known->getBitWidth() == matchedCases.front()->getBitWidth())
        return bottomState();
      return out;
    }
    if (matchedCases.size() == 1) {
      out.ensure(switchInst.getCondition());
      out.unite(switchInst.getCondition(), matchedCases.front());
    }
    return out;
  }

  static EqState refineForTakenEdge(const Transition &t, EqState out) {
    if (out.isBottom() || !t.source || t.stopBefore != nullptr ||
        !t.landsAtBlockEntry())
      return out;
    const llvm::Instruction *terminator = t.source->getTerminator();
    if (const auto *branch = llvm::dyn_cast<llvm::BranchInst>(terminator)) {
      if (!branch->isConditional())
        return out;
      if (branch->getSuccessor(0) == branch->getSuccessor(1))
        return branch->getSuccessor(0) == t.target ? out : bottomState();
      if (branch->getSuccessor(0) == t.target)
        return refineForCondition(std::move(out), branch->getCondition(), true);
      if (branch->getSuccessor(1) == t.target)
        return refineForCondition(std::move(out), branch->getCondition(),
                                  false);
      return bottomState();
    }
    if (const auto *switchInst = llvm::dyn_cast<llvm::SwitchInst>(terminator))
      return refineForSwitch(t, std::move(out), *switchInst);
    return out;
  }

  static const llvm::Value *returnedRepresentative(
      const llvm::Function &callee, const EqState &summary,
      const std::unordered_map<const llvm::Value *, const llvm::Value *>
          &canonByRoot) {
    const llvm::Value *commonRoot = nullptr;
    const llvm::Value *fallbackNonLocal = nullptr;
    bool sawReturn = false;
    for (const llvm::BasicBlock &bb : callee) {
      const auto *ret = llvm::dyn_cast<llvm::ReturnInst>(bb.getTerminator());
      if (!ret || ret->getNumOperands() == 0)
        continue;
      const llvm::Value *rv = ret->getReturnValue();
      const llvm::Value *root = summary.find(rv);
      if (!sawReturn) {
        commonRoot = root;
        if (!isFunctionLocalValue(&callee, rv))
          fallbackNonLocal = rv;
        sawReturn = true;
        continue;
      }
      if (commonRoot != root)
        return nullptr;
    }
    if (!sawReturn)
      return nullptr;
    auto it = canonByRoot.find(commonRoot);
    if (it != canonByRoot.end())
      return it->second;
    if (!isFunctionLocalValue(&callee, commonRoot))
      return commonRoot;
    return fallbackNonLocal;
  }

  static const llvm::Value *
  incomingValueForPredecessor(const llvm::PHINode &phi,
                              const llvm::BasicBlock *pred) {
    if (!pred)
      return nullptr;
    const int index =
        phi.getBasicBlockIndex(const_cast<llvm::BasicBlock *>(pred));
    if (index < 0)
      return nullptr;
    return phi.getIncomingValue(static_cast<unsigned>(index));
  }

  static EqState applyIncomingPhis(const Transition &t, EqState out) {
    if (out.isBottom())
      return out;
    if (!t.source || !t.target || !t.landsAtBlockEntry())
      return out;
    std::vector<std::pair<const llvm::PHINode *, const llvm::Value *>> phis;
    std::unordered_set<const llvm::Value *> targetPhiSet;
    for (const llvm::Instruction &I : *t.target) {
      const auto *phi = llvm::dyn_cast<llvm::PHINode>(&I);
      if (!phi)
        break;
      phis.emplace_back(phi, incomingValueForPredecessor(*phi, t.source));
      targetPhiSet.insert(phi);
    }
    if (phis.empty())
      return out;
    std::vector<std::pair<const llvm::PHINode *, const llvm::Value *>>
        assignments;
    assignments.reserve(phis.size());
    std::unordered_map<const llvm::Value *, const llvm::Value *> nonPhiRep;
    for (const auto &entry : phis) {
      if (!entry.second) {
        assignments.emplace_back(entry.first, nullptr);
        continue;
      }
      const llvm::Value *oldRoot = out.find(entry.second);
      assignments.emplace_back(entry.first, oldRoot);
      if (!targetPhiSet.count(oldRoot)) {
        nonPhiRep.emplace(oldRoot, oldRoot);
      }
    }
    for (const llvm::Value *k : out.keys()) {
      if (targetPhiSet.count(k))
        continue;
      const llvm::Value *r = out.find(k);
      if (!nonPhiRep.count(r))
        nonPhiRep.emplace(r, k);
    }
    for (const auto &entry : phis)
      out.isolate(entry.first);
    for (const auto &kv : assignments) {
      if (!kv.second)
        continue;
      auto repIt = nonPhiRep.find(kv.second);
      if (repIt != nonPhiRep.end()) {
        out.ensure(kv.first);
        out.ensure(repIt->second);
        out.unite(kv.first, repIt->second);
      } else {
        nonPhiRep.emplace(kv.second, kv.first);
      }
    }
    return out;
  }

  const HeapRegionOracle *resolveOracle(const llvm::Module *M) const {
    if (oracle_)
      return oracle_;
    if (!aliasAnalysis_ || !M)
      return nullptr;
    if (!ownedOracle_ || ownedOracleModule_ != M) {
      ownedOracle_ = std::make_shared<HeapRegionOracle>(*M, aliasAnalysis_);
      ownedOracleModule_ = M;
    }
    return ownedOracle_.get();
  }

  const BlockTransferPolicy *blockTransferPolicy_ = nullptr;
  lotus::AliasAnalysisWrapper *aliasAnalysis_ = nullptr;
  const HeapRegionOracle *oracle_ = nullptr;
  mutable std::shared_ptr<const HeapRegionOracle> ownedOracle_;
  mutable const llvm::Module *ownedOracleModule_ = nullptr;
};

} // namespace sifa
} // namespace lotus

