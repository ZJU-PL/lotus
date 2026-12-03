//===-- Verification/Plasma/Domain/Core/VarPackingDomain.h ------------------===//
//
// Generic Copy-on-Write variable-packing equivalence-class container modeled
// on IKOS VarPackingDomain / Crab numerical_packing_domain.
//
// Each connected equivalence class ("pack") of variables owns an independent
// relational domain instance behind std::shared_ptr<const PackDomainT>
// (PackPtr), indexed by persistent AVL trees (PersistentMap).
//
// Complexity properties:
//   - Copy of a VarPackMap: O(1) (shared_ptr refcount bumps on PersistentMap).
//   - Untouched packs across CFG edges: zero copies, shared PackPtr.
//   - operator==, leq, join, widen, meet, narrow: O(1) whole-map short-circuit
//     and O(1) per-pack pointer-equality short-circuit when
//     packA.get() == packB.get().
//   - mergePacks(idA, idB, mergeFn): union-by-size dynamic pack merging.
//   - forgetVar(v, forgetFn): removes variable and deletes/splits empty packs.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Verification/Plasma/Domain/Primitives/PersistentMap.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallVector.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace lotus {
namespace plasma {

namespace var_pack_detail {

inline std::uint64_t allocatePackId() noexcept {
  static std::atomic<std::uint64_t> counter{1};
  return counter.fetch_add(1, std::memory_order_relaxed);
}

template <typename T> struct IsSharedPtr : std::false_type {};
template <typename T>
struct IsSharedPtr<std::shared_ptr<T>> : std::true_type {};

template <typename T> struct IsOptional : std::false_type {};
template <typename T>
struct IsOptional<std::optional<T>> : std::true_type {};

} // namespace var_pack_detail

/// Copy-on-write equivalence-class container for variable-packed relational
/// abstract domains, with optional isolated unary fallback storage.
template <typename VarT, typename PackDomainT,
          typename UnaryT = std::monostate, typename Compare = std::less<VarT>>
class VarPackMap {
public:
  using VarType = VarT;
  using PackDomain = PackDomainT;
  using UnaryType = UnaryT;
  using PackId = std::uint64_t;
  using PackPtr = std::shared_ptr<const PackDomainT>;
  using VarList = std::vector<VarT>;
  using VarListPtr = std::shared_ptr<const VarList>;

  struct PackEntry {
    PackPtr domain;
    VarListPtr vars; // strictly sorted, unique variables in this pack

    bool sameIdentity(const PackEntry &other) const noexcept {
      if (domain.get() != other.domain.get())
        return false;
      if (vars.get() == other.vars.get())
        return true;
      return vars && other.vars && *vars == *other.vars;
    }

    bool operator==(const PackEntry &other) const {
      if (sameIdentity(other))
        return true;
      if (!vars || !other.vars || *vars != *other.vars)
        return false;
      if (!domain || !other.domain)
        return domain.get() == other.domain.get();
      return *domain == *other.domain;
    }
    bool operator!=(const PackEntry &other) const { return !(*this == other); }
  };

  using VarToPackMap = PersistentMap<VarT, PackId, Compare>;
  using PackTable = PersistentMap<PackId, PackEntry>;
  using UnaryMap = PersistentMap<VarT, UnaryT, Compare>;

  VarPackMap() = default;
  VarPackMap(const VarPackMap &) = default;
  VarPackMap(VarPackMap &&) noexcept = default;
  VarPackMap &operator=(const VarPackMap &) = default;
  VarPackMap &operator=(VarPackMap &&) noexcept = default;

  bool empty() const noexcept { return packs_.empty() && unary_.empty(); }
  bool packsEmpty() const noexcept { return packs_.empty(); }
  std::size_t packCount() const noexcept { return packs_.size(); }
  std::size_t packedVarCount() const noexcept { return varToPack_.size(); }
  std::size_t unaryVarCount() const noexcept { return unary_.size(); }
  std::size_t totalVarCount() const noexcept {
    return varToPack_.size() + unary_.size();
  }

  /// True iff both containers share identical persistent tree roots (O(1)).
  bool sameStructure(const VarPackMap &other) const noexcept {
    return packs_.sameRoot(other.packs_) &&
           varToPack_.sameRoot(other.varToPack_) &&
           unary_.sameRoot(other.unary_);
  }

  bool samePacksRoot(const VarPackMap &other) const noexcept {
    return packs_.sameRoot(other.packs_) &&
           varToPack_.sameRoot(other.varToPack_);
  }

  void clear() {
    varToPack_ = VarToPackMap();
    packs_ = PackTable();
    unary_ = UnaryMap();
  }

  //===--------------------------------------------------------------------===//
  // Queries
  //===--------------------------------------------------------------------===//

  bool containsPackedVar(const VarT &v) const { return varToPack_.contains(v); }

  std::optional<PackId> findPackId(const VarT &v) const {
    if (const PackId *id = varToPack_.find(v))
      return *id;
    return std::nullopt;
  }

  PackPtr findPack(const VarT &v) const {
    const PackId *id = varToPack_.find(v);
    if (!id)
      return nullptr;
    const PackEntry *entry = packs_.find(*id);
    return entry ? entry->domain : nullptr;
  }

  PackPtr getPack(PackId id) const {
    const PackEntry *entry = packs_.find(id);
    return entry ? entry->domain : nullptr;
  }

  const PackEntry *getPackEntry(PackId id) const { return packs_.find(id); }

  VarListPtr packVars(PackId id) const {
    const PackEntry *entry = packs_.find(id);
    return entry ? entry->vars : nullptr;
  }

  const UnaryT *findUnary(const VarT &v) const { return unary_.find(v); }
  bool containsUnary(const VarT &v) const { return unary_.contains(v); }
  const UnaryMap &unaryMap() const noexcept { return unary_; }
  UnaryMap &unaryMap() noexcept { return unary_; }

  const PackTable &packTable() const noexcept { return packs_; }
  const VarToPackMap &varToPackMap() const noexcept { return varToPack_; }

  template <typename Fn> void forEachPack(Fn &&fn) const {
    packs_.forEach([&](const PackId &id, const PackEntry &entry) {
      fn(id, entry);
    });
  }

  template <typename Fn> bool forEachPackWhile(Fn &&fn) const {
    return packs_.forEachWhile([&](const PackId &id, const PackEntry &entry) {
      return fn(id, entry);
    });
  }

  template <typename Fn> void forEachPackedVar(Fn &&fn) const {
    varToPack_.forEach(
        [&](const VarT &v, const PackId &id) { fn(v, id); });
  }

  template <typename Fn> void forEachUnary(Fn &&fn) const {
    unary_.forEach([&](const VarT &v, const UnaryT &u) { fn(v, u); });
  }

  template <typename Fn> bool forEachUnaryWhile(Fn &&fn) const {
    return unary_.forEachWhile(
        [&](const VarT &v, const UnaryT &u) { return fn(v, u); });
  }

  std::vector<VarT> trackedVariables() const {
    std::vector<VarT> out;
    out.reserve(varToPack_.size() + unary_.size());
    varToPack_.forEach([&](const VarT &v, const PackId &) { out.push_back(v); });
    unary_.forEach([&](const VarT &v, const UnaryT &) {
      if (!varToPack_.contains(v))
        out.push_back(v);
    });
    return out;
  }

  //===--------------------------------------------------------------------===//
  // Copy-on-Write Mutations (O(log P) / O(log V), untouched packs shared O(1))
  //===--------------------------------------------------------------------===//

  void setUnary(const VarT &v, UnaryT value) {
    unary_ = unary_.set(v, std::move(value));
  }

  void eraseUnary(const VarT &v) { unary_ = unary_.erase(v); }

  /// Create a new pack for `vars` with `domain`. Any existing unary entries
  /// for variables in `vars` are cleared. Returns the fresh PackId (0 if empty).
  PackId createPack(VarList vars, PackPtr domain) {
    sortUniqueVars(vars);
    if (vars.empty() || !domain)
      return 0;
    const PackId id = var_pack_detail::allocatePackId();
    for (const VarT &v : vars) {
      unary_ = unary_.erase(v);
      varToPack_ = varToPack_.set(v, id);
    }
    auto varsPtr = std::make_shared<const VarList>(std::move(vars));
    packs_ = packs_.set(id, PackEntry{std::move(domain), std::move(varsPtr)});
    return id;
  }

  PackId createPack(VarList vars, PackDomainT domain) {
    return createPack(std::move(vars),
                      std::make_shared<const PackDomainT>(std::move(domain)));
  }

  PackId createSingletonPack(const VarT &v, PackPtr domain) {
    return createPack(VarList{v}, std::move(domain));
  }

  PackId createSingletonPack(const VarT &v, PackDomainT domain) {
    return createPack(VarList{v},
                      std::make_shared<const PackDomainT>(std::move(domain)));
  }

  /// Replace the domain pointer of an existing pack while sharing its variable
  /// list pointer untouched.
  void setPack(PackId id, PackPtr domain) {
    const PackEntry *existing = packs_.find(id);
    if (!existing)
      return;
    if (!domain) {
      erasePack(id);
      return;
    }
    if (existing->domain.get() == domain.get())
      return;
    packs_ = packs_.set(id, PackEntry{std::move(domain), existing->vars});
  }

  void setPack(PackId id, PackDomainT domain) {
    setPack(id, std::make_shared<const PackDomainT>(std::move(domain)));
  }

  /// Add variable `v` (not currently in another pack) to pack `id` with
  /// updated domain `newDomain`.
  void addVarToPack(const VarT &v, PackId id, PackPtr newDomain) {
    const PackEntry *existing = packs_.find(id);
    if (!existing || !newDomain)
      return;
    unary_ = unary_.erase(v);
    varToPack_ = varToPack_.set(v, id);
    VarList nextVars = *existing->vars;
    auto it = std::lower_bound(nextVars.begin(), nextVars.end(), v, comp_);
    if (it == nextVars.end() || comp_(v, *it))
      nextVars.insert(it, v);
    packs_ = packs_.set(
        id, PackEntry{std::move(newDomain),
                      std::make_shared<const VarList>(std::move(nextVars))});
  }

  /// Remove pack `id` and unbind all of its variables from `varToPack_`.
  void erasePack(PackId id) {
    const PackEntry *existing = packs_.find(id);
    if (!existing)
      return;
    if (existing->vars) {
      for (const VarT &v : *existing->vars)
        varToPack_ = varToPack_.erase(v);
    }
    packs_ = packs_.erase(id);
  }

  /// Replace pack `id` with 0, 1, or more disjoint sub-packs. Reuses `id` for
  /// the first component when non-empty. Variables of the old pack not present
  /// in any component are removed from `varToPack_`.
  void replacePackWithComponents(
      PackId id, std::vector<std::pair<VarList, PackPtr>> components) {
    const PackEntry *existing = packs_.find(id);
    if (components.size() == 1) {
      auto &comp = components[0];
      sortUniqueVars(comp.first);
      if (comp.first.empty() || !comp.second) {
        erasePack(id);
        return;
      }
      if (id != 0 && existing && existing->vars) {
        if (comp.first == *existing->vars) {
          // Wait-free O(log P) update: same variable set, no varToPack_ churn.
          packs_ = packs_.set(id, PackEntry{std::move(comp.second), existing->vars});
          return;
        }
        // Two-pointer sorted diff: only update vars added/removed cleanly.
        const VarList &oldVars = *existing->vars;
        const VarList &newVars = comp.first;
        std::size_t i = 0, j = 0;
        while (i < oldVars.size() && j < newVars.size()) {
          if (comp_(oldVars[i], newVars[j])) {
            varToPack_ = varToPack_.erase(oldVars[i++]);
          } else if (comp_(newVars[j], oldVars[i])) {
            unary_ = unary_.erase(newVars[j]);
            varToPack_ = varToPack_.set(newVars[j++], id);
          } else {
            ++i;
            ++j;
          }
        }
        while (i < oldVars.size())
          varToPack_ = varToPack_.erase(oldVars[i++]);
        while (j < newVars.size()) {
          unary_ = unary_.erase(newVars[j]);
          varToPack_ = varToPack_.set(newVars[j++], id);
        }
        packs_ = packs_.set(
            id, PackEntry{std::move(comp.second),
                          std::make_shared<const VarList>(std::move(comp.first))});
        return;
      }
    }
    if (existing && existing->vars) {
      for (const VarT &v : *existing->vars)
        varToPack_ = varToPack_.erase(v);
    }
    packs_ = packs_.erase(id);
    bool reusedId = false;
    for (auto &comp : components) {
      sortUniqueVars(comp.first);
      if (comp.first.empty() || !comp.second)
        continue;
      const PackId targetId =
          (!reusedId && id != 0) ? (reusedId = true, id)
                                 : var_pack_detail::allocatePackId();
      for (const VarT &v : comp.first) {
        unary_ = unary_.erase(v);
        varToPack_ = varToPack_.set(v, targetId);
      }
      packs_ = packs_.set(
          targetId,
          PackEntry{std::move(comp.second),
                    std::make_shared<const VarList>(std::move(comp.first))});
    }
  }

  /// Dynamically merge two packs `packIdA` and `packIdB` using `mergeFn`.
  /// Uses union-by-size so only the smaller pack's variables are re-mapped.
  /// `mergeFn(const PackDomainT &a, const PackDomainT &b)` may return either
  /// `PackPtr` or `PackDomainT`. Returns the surviving merged `PackId`.
  template <typename MergeFn>
  PackId mergePacks(PackId packIdA, PackId packIdB, MergeFn &&mergeFn) {
    if (packIdA == packIdB)
      return packIdA;
    const PackEntry *entryA = packs_.find(packIdA);
    const PackEntry *entryB = packs_.find(packIdB);
    if (!entryA)
      return packIdB;
    if (!entryB)
      return packIdA;

    PackPtr mergedDomain = invokeToPackPtr(mergeFn, *entryA->domain,
                                           *entryB->domain);
    if (!mergedDomain) {
      erasePack(packIdA);
      erasePack(packIdB);
      return 0;
    }

    const bool keepA = entryA->vars->size() >= entryB->vars->size();
    const PackId keepId = keepA ? packIdA : packIdB;
    const PackId dropId = keepA ? packIdB : packIdA;
    const VarList &dropVars = keepA ? *entryB->vars : *entryA->vars;

    VarList mergedVars;
    mergedVars.reserve(entryA->vars->size() + entryB->vars->size());
    std::merge(entryA->vars->begin(), entryA->vars->end(),
               entryB->vars->begin(), entryB->vars->end(),
               std::back_inserter(mergedVars), comp_);
    mergedVars.erase(std::unique(mergedVars.begin(), mergedVars.end(),
                                 [&](const VarT &x, const VarT &y) {
                                   return !comp_(x, y) && !comp_(y, x);
                                 }),
                     mergedVars.end());

    for (const VarT &v : dropVars)
      varToPack_ = varToPack_.set(v, keepId);
    packs_ = packs_.erase(dropId);
    packs_ = packs_.set(
        keepId,
        PackEntry{std::move(mergedDomain),
                  std::make_shared<const VarList>(std::move(mergedVars))});
    return keepId;
  }

  /// Remove variable `v` from its pack (and from unary fallback if present).
  /// Deletes empty packs automatically. `forgetFn(const PackDomainT &, const
  /// VarT &)` may return:
  ///   - `PackPtr` (nullptr deletes the pack),
  ///   - `std::optional<PackDomainT>` (nullopt deletes the pack),
  ///   - `PackDomainT`, or
  ///   - `std::vector<std::pair<VarList, PackPtr>>` (replaces pack with split
  ///     connected components).
  template <typename ForgetFn>
  bool forgetVar(const VarT &v, ForgetFn &&forgetFn) {
    bool removed = false;
    if (unary_.contains(v)) {
      unary_ = unary_.erase(v);
      removed = true;
    }
    const PackId *idPtr = varToPack_.find(v);
    if (!idPtr)
      return removed;
    const PackId id = *idPtr;
    const PackEntry *entry = packs_.find(id);
    if (!entry) {
      varToPack_ = varToPack_.erase(v);
      return true;
    }
    if (!entry->vars || entry->vars->size() <= 1) {
      erasePack(id);
      return true;
    }

    using Ret = std::decay_t<decltype(forgetFn(*entry->domain, v))>;
    if constexpr (std::is_same_v<Ret,
                                 std::vector<std::pair<VarList, PackPtr>>>) {
      auto comps = forgetFn(*entry->domain, v);
      replacePackWithComponents(id, std::move(comps));
      return true;
    } else {
      PackPtr nextDomain = invokeForgetToPackPtr(forgetFn, *entry->domain, v);
      if (!nextDomain) {
        erasePack(id);
        return true;
      }
      VarList remaining;
      remaining.reserve(entry->vars->size() - 1);
      for (const VarT &w : *entry->vars) {
        if (comp_(w, v) || comp_(v, w))
          remaining.push_back(w);
      }
      varToPack_ = varToPack_.erase(v);
      if (remaining.empty()) {
        packs_ = packs_.erase(id);
      } else {
        packs_ = packs_.set(
            id, PackEntry{std::move(nextDomain),
                          std::make_shared<const VarList>(std::move(remaining))});
      }
      return true;
    }
  }

  //===--------------------------------------------------------------------===//
  // Diff Discovery & Pointer-Identity Short-Circuiting
  //===--------------------------------------------------------------------===//

  /// Partition pack IDs into those that are pointer-identical in both maps
  /// (skipped in O(1)) and those that differ (`diffA` from `*this`, `diffB`
  /// from `other`).
  void findDifferingPacks(const VarPackMap &other, std::vector<PackId> &diffA,
                          std::vector<PackId> &diffB) const {
    diffA.clear();
    diffB.clear();
    if (samePacksRoot(other))
      return;
    packs_.forEachDiff(
        other.packs_,
        [&](const PackId &id, const PackEntry &) { diffA.push_back(id); },
        [&](const PackId &id, const PackEntry &) { diffB.push_back(id); },
        [&](const PackId &id, const PackEntry &pa, const PackEntry &pb) {
          if (!pa.sameIdentity(pb)) {
            diffA.push_back(id);
            diffB.push_back(id);
          }
        });
  }

  //===--------------------------------------------------------------------===//
  // Lattice Operations with O(1) Pointer-Equality Short-Circuiting
  //===--------------------------------------------------------------------===//

  /// Structural equality with O(1) root and per-pack pointer short-circuiting.
  bool operator==(const VarPackMap &other) const {
    if (sameStructure(other))
      return true;
    if (unary_ != other.unary_)
      return false;
    if (packs_.size() != other.packs_.size() ||
        varToPack_.size() != other.varToPack_.size())
      return false;
    if (samePacksRoot(other))
      return true;

    return packs_.forEachWhile([&](const PackId &id, const PackEntry &pa) {
      if (const PackEntry *pbSameId = other.packs_.find(id)) {
        if (pa.sameIdentity(*pbSameId))
          return true;
      }
      if (!pa.vars || pa.vars->empty())
        return true;
      const PackId *otherId = other.varToPack_.find(pa.vars->front());
      if (!otherId)
        return false;
      const PackEntry *pb = other.packs_.find(*otherId);
      return pb && (pa == *pb);
    });
  }

  bool operator!=(const VarPackMap &other) const { return !(*this == other); }

  /// Lattice inclusion `this <= other` across arbitrary pack partitionings,
  /// with O(1) root and per-pack pointer-equality short-circuiting.
  template <typename DomainLeq, typename MergeFn, typename IsTopFn>
  bool leq(const VarPackMap &other, DomainLeq &&domainLeq, MergeFn &&mergeFn,
           IsTopFn &&isTopFn) const {
    if (samePacksRoot(other) || other.packs_.empty())
      return true;

    return other.packs_.forEachWhile([&](const PackId &idB, const PackEntry &pb) {
      if (const PackEntry *paSameId = packs_.find(idB)) {
        if (paSameId->sameIdentity(pb))
          return true; // O(1) pointer-equality short-circuit
      }
      if (!pb.domain || isTopFn(*pb.domain))
        return true;

      llvm::SmallVector<PackId, 8> touchingA;
      for (const VarT &v : *pb.vars) {
        if (const PackId *idA = varToPack_.find(v))
          touchingA.push_back(*idA);
      }
      if (touchingA.empty())
        return false;
      std::sort(touchingA.begin(), touchingA.end());
      touchingA.erase(std::unique(touchingA.begin(), touchingA.end()),
                      touchingA.end());

      PackPtr mergedA = getPack(touchingA[0]);
      if (touchingA.size() == 1 && mergedA.get() == pb.domain.get())
        return true; // O(1) pointer-equality short-circuit across different PackIds
      for (std::size_t k = 1; k < touchingA.size(); ++k) {
        PackPtr nextA = getPack(touchingA[k]);
        if (nextA)
          mergedA = invokeToPackPtr(mergeFn, *mergedA, *nextA);
      }
      return mergedA && domainLeq(*mergedA, *pb.domain);
    });
  }

  /// Union-style pack combinator (join / widen) with O(1) short-circuiting for
  /// identical packs. Only packs that differ between `*this` and `other` are
  /// combined per connected component of shared variables.
  template <typename CombineFn, typename MergeFn, typename IsTopFn>
  VarPackMap join(const VarPackMap &other, CombineFn &&combineFn,
                  MergeFn &&mergeFn, IsTopFn &&isTopFn) const {
    return unionCombine(other, std::forward<CombineFn>(combineFn),
                        std::forward<MergeFn>(mergeFn),
                        std::forward<IsTopFn>(isTopFn));
  }

  template <typename WidenFn, typename MergeFn, typename IsTopFn>
  VarPackMap widen(const VarPackMap &other, WidenFn &&widenFn,
                   MergeFn &&mergeFn, IsTopFn &&isTopFn) const {
    return unionCombine(other, std::forward<WidenFn>(widenFn),
                        std::forward<MergeFn>(mergeFn),
                        std::forward<IsTopFn>(isTopFn));
  }

  /// Intersection-style pack combinator (meet / narrow) with O(1)
  /// short-circuiting for identical packs and disjoint packs.
  template <typename MeetFn, typename MergeFn, typename IsBottomFn>
  VarPackMap meet(const VarPackMap &other, MeetFn &&meetFn, MergeFn &&mergeFn,
                  IsBottomFn &&isBottomFn, bool &hitBottom) const {
    return meetCombine(other, std::forward<MeetFn>(meetFn),
                       std::forward<MergeFn>(mergeFn),
                       std::forward<IsBottomFn>(isBottomFn), hitBottom);
  }

  template <typename NarrowFn, typename MergeFn, typename IsBottomFn>
  VarPackMap narrow(const VarPackMap &other, NarrowFn &&narrowFn,
                    MergeFn &&mergeFn, IsBottomFn &&isBottomFn,
                    bool &hitBottom) const {
    return meetCombine(other, std::forward<NarrowFn>(narrowFn),
                       std::forward<MergeFn>(mergeFn),
                       std::forward<IsBottomFn>(isBottomFn), hitBottom);
  }

private:
  void sortUniqueVars(VarList &vars) const {
    std::sort(vars.begin(), vars.end(), comp_);
    vars.erase(std::unique(vars.begin(), vars.end(),
                           [&](const VarT &a, const VarT &b) {
                             return !comp_(a, b) && !comp_(b, a);
                           }),
               vars.end());
  }

  template <typename Fn>
  static PackPtr invokeToPackPtr(Fn &fn, const PackDomainT &a,
                                 const PackDomainT &b) {
    using Ret = std::decay_t<decltype(fn(a, b))>;
    if constexpr (var_pack_detail::IsSharedPtr<Ret>::value) {
      return fn(a, b);
    } else if constexpr (var_pack_detail::IsOptional<Ret>::value) {
      auto opt = fn(a, b);
      if (!opt)
        return nullptr;
      return std::make_shared<const PackDomainT>(std::move(*opt));
    } else {
      return std::make_shared<const PackDomainT>(fn(a, b));
    }
  }

  template <typename Fn>
  static PackPtr invokeForgetToPackPtr(Fn &fn, const PackDomainT &a,
                                       const VarT &v) {
    using Ret = std::decay_t<decltype(fn(a, v))>;
    if constexpr (var_pack_detail::IsSharedPtr<Ret>::value) {
      return fn(a, v);
    } else if constexpr (var_pack_detail::IsOptional<Ret>::value) {
      auto opt = fn(a, v);
      if (!opt)
        return nullptr;
      return std::make_shared<const PackDomainT>(std::move(*opt));
    } else {
      return std::make_shared<const PackDomainT>(fn(a, v));
    }
  }

  struct DiffComponent {
    std::vector<std::size_t> compA;
    std::vector<std::size_t> compB;
    VarList sharedVars;
    VarList unionVars;
  };

  std::vector<DiffComponent>
  buildDiffComponents(const VarPackMap &other,
                      const std::vector<PackId> &diffA,
                      const std::vector<PackId> &diffB) const {
    const std::size_t nA = diffA.size();
    const std::size_t nB = diffB.size();
    const std::size_t total = nA + nB;
    std::vector<std::size_t> parent(total);
    for (std::size_t i = 0; i < total; ++i)
      parent[i] = i;
    auto findRoot = [&](std::size_t x) {
      while (parent[x] != x) {
        parent[x] = parent[parent[x]];
        x = parent[x];
      }
      return x;
    };
    auto unite = [&](std::size_t a, std::size_t b) {
      a = findRoot(a);
      b = findRoot(b);
      if (a != b) {
        if (a < b)
          parent[b] = a;
        else
          parent[a] = b;
      }
    };

    std::map<VarT, std::size_t, Compare> varToIdxA(comp_);
    for (std::size_t i = 0; i < nA; ++i) {
      const PackEntry *ea = packs_.find(diffA[i]);
      if (!ea || !ea->vars)
        continue;
      for (const VarT &v : *ea->vars)
        varToIdxA[v] = i;
    }
    for (std::size_t j = 0; j < nB; ++j) {
      const PackEntry *eb = other.packs_.find(diffB[j]);
      if (!eb || !eb->vars)
        continue;
      for (const VarT &v : *eb->vars) {
        auto it = varToIdxA.find(v);
        if (it != varToIdxA.end())
          unite(it->second, nA + j);
      }
    }

    std::unordered_map<std::size_t, std::size_t> rootToComp;
    std::vector<DiffComponent> comps;
    for (std::size_t i = 0; i < nA; ++i) {
      const std::size_t r = findRoot(i);
      auto it = rootToComp.find(r);
      if (it == rootToComp.end()) {
        it = rootToComp.emplace(r, comps.size()).first;
        comps.emplace_back();
      }
      comps[it->second].compA.push_back(i);
    }
    for (std::size_t j = 0; j < nB; ++j) {
      const std::size_t r = findRoot(nA + j);
      auto it = rootToComp.find(r);
      if (it == rootToComp.end()) {
        it = rootToComp.emplace(r, comps.size()).first;
        comps.emplace_back();
      }
      comps[it->second].compB.push_back(j);
    }

    for (auto &comp : comps) {
      VarList varsA, varsB;
      for (std::size_t ia : comp.compA) {
        const PackEntry *ea = packs_.find(diffA[ia]);
        if (ea && ea->vars)
          varsA.insert(varsA.end(), ea->vars->begin(), ea->vars->end());
      }
      for (std::size_t ib : comp.compB) {
        const PackEntry *eb = other.packs_.find(diffB[ib]);
        if (eb && eb->vars)
          varsB.insert(varsB.end(), eb->vars->begin(), eb->vars->end());
      }
      sortUniqueVars(varsA);
      sortUniqueVars(varsB);
      std::set_intersection(varsA.begin(), varsA.end(), varsB.begin(),
                            varsB.end(), std::back_inserter(comp.sharedVars),
                            comp_);
      std::set_union(varsA.begin(), varsA.end(), varsB.begin(), varsB.end(),
                     std::back_inserter(comp.unionVars), comp_);
    }
    return comps;
  }

  template <typename CombineFn, typename MergeFn, typename IsTopFn>
  VarPackMap unionCombine(const VarPackMap &other, CombineFn &&combineFn,
                          MergeFn &&mergeFn, IsTopFn &&isTopFn) const {
    if (samePacksRoot(other))
      return *this;
    if (packs_.empty() || other.packs_.empty()) {
      VarPackMap emptyRes;
      emptyRes.unary_ = unary_;
      return emptyRes;
    }

    std::vector<PackId> diffA, diffB;
    findDifferingPacks(other, diffA, diffB);
    if (diffA.empty() && diffB.empty())
      return *this;

    // Start from *this (O(1) copy) so all untouched identical packs stay shared.
    VarPackMap out = *this;
    for (PackId idA : diffA)
      out.erasePack(idA);

    auto comps = buildDiffComponents(other, diffA, diffB);
    for (auto &comp : comps) {
      if (comp.compA.empty() || comp.compB.empty() || comp.sharedVars.empty())
        continue;
      PackPtr mergedA = getPack(diffA[comp.compA[0]]);
      for (std::size_t k = 1; k < comp.compA.size(); ++k)
        mergedA = invokeToPackPtr(mergeFn, *mergedA, *getPack(diffA[comp.compA[k]]));

      PackPtr mergedB = other.getPack(diffB[comp.compB[0]]);
      for (std::size_t k = 1; k < comp.compB.size(); ++k)
        mergedB = invokeToPackPtr(mergeFn, *mergedB,
                                  *other.getPack(diffB[comp.compB[k]]));

      if (mergedA.get() == mergedB.get()) {
        out.createPack(std::move(comp.sharedVars), std::move(mergedA));
        continue;
      }

      PackPtr combined = invokeToPackPtr(combineFn, *mergedA, *mergedB);
      if (combined && !isTopFn(*combined))
        out.createPack(std::move(comp.sharedVars), std::move(combined));
    }
    return out;
  }

  template <typename CombineFn, typename MergeFn, typename IsBottomFn>
  VarPackMap meetCombine(const VarPackMap &other, CombineFn &&combineFn,
                         MergeFn &&mergeFn, IsBottomFn &&isBottomFn,
                         bool &hitBottom) const {
    hitBottom = false;
    if (samePacksRoot(other))
      return *this;
    if (packs_.empty())
      return other;
    if (other.packs_.empty())
      return *this;

    std::vector<PackId> diffA, diffB;
    findDifferingPacks(other, diffA, diffB);
    if (diffA.empty() && diffB.empty())
      return *this;

    VarPackMap out = *this;
    for (PackId idA : diffA)
      out.erasePack(idA);

    auto comps = buildDiffComponents(other, diffA, diffB);
    for (auto &comp : comps) {
      if (comp.compB.empty()) {
        // Pack only in A, completely disjoint from B: keep unchanged (O(1)).
        const PackId idA = diffA[comp.compA[0]];
        const PackEntry *ea = packs_.find(idA);
        if (ea && ea->domain && ea->vars) {
          for (const VarT &v : *ea->vars)
            out.varToPack_ = out.varToPack_.set(v, idA);
          out.packs_ = out.packs_.set(idA, *ea);
        }
        continue;
      }
      if (comp.compA.empty()) {
        // Pack only in B, completely disjoint from A: reuse PackPtr (O(1)).
        const PackId idB = diffB[comp.compB[0]];
        const PackEntry *eb = other.packs_.find(idB);
        if (eb && eb->domain && eb->vars) {
          const PackId targetId =
              out.packs_.contains(idB) ? var_pack_detail::allocatePackId() : idB;
          for (const VarT &v : *eb->vars) {
            out.unary_ = out.unary_.erase(v);
            out.varToPack_ = out.varToPack_.set(v, targetId);
          }
          out.packs_ = out.packs_.set(targetId, *eb);
        }
        continue;
      }

      PackPtr mergedA = getPack(diffA[comp.compA[0]]);
      for (std::size_t k = 1; k < comp.compA.size(); ++k)
        mergedA = invokeToPackPtr(mergeFn, *mergedA, *getPack(diffA[comp.compA[k]]));

      PackPtr mergedB = other.getPack(diffB[comp.compB[0]]);
      for (std::size_t k = 1; k < comp.compB.size(); ++k)
        mergedB = invokeToPackPtr(mergeFn, *mergedB,
                                  *other.getPack(diffB[comp.compB[k]]));

      if (mergedA.get() == mergedB.get()) {
        out.createPack(std::move(comp.unionVars), std::move(mergedA));
        continue;
      }

      PackPtr combined = invokeToPackPtr(combineFn, *mergedA, *mergedB);
      if (!combined || isBottomFn(*combined)) {
        hitBottom = true;
        return VarPackMap();
      }
      out.createPack(std::move(comp.unionVars), std::move(combined));
    }
    return out;
  }

  VarToPackMap varToPack_;
  PackTable packs_;
  UnaryMap unary_;
  Compare comp_{};
};

} // namespace plasma
} // namespace lotus
