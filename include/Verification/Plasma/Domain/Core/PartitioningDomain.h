//===-- Verification/Plasma/Domain/Core/PartitioningDomain.h ----------------===//
//
// Header-only C++17 trace/flag partitioning functor
// `lotus::plasma::PartitioningDomain<LabelT, BaseDomainT>` modeled on IKOS
// `memory::PartitioningDomain`.
//
// Preserves disjunctive invariants correlated with boolean guards, switch
// discriminants, and explicit flag variables (e.g.
// `(flag == 1 => p != null) \/ (flag == 0 => p == null)`) while bounding the
// partition count to `kMaxPartitions` and collapsing gracefully on widening to
// guarantee fixpoint termination.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Value.h"
#include "llvm/Support/Casting.h"
#include "llvm/Support/raw_ostream.h"

#include "Verification/Plasma/Support/Transition.h"
#include "Verification/Plasma/Domain/Core/AbstractDomain.h"
#include "Verification/Plasma/Domain/Core/DomainTransform.h"
#include "Verification/Plasma/Domain/Primitives/IntervalValue.h"
#include "Verification/Plasma/Domain/Primitives/PointerAbstractValue.h"
#include "Verification/Plasma/Memory/HeapRegionOracle.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <type_traits>
#include <utility>
#include <vector>

namespace lotus {
namespace plasma {

namespace partitioning_detail {

template <typename D, typename = void>
struct HasQueryInterval : std::false_type {};
template <typename D>
struct HasQueryInterval<
    D, std::void_t<decltype(D::queryInterval(
           std::declval<const typename D::State &>(),
           std::declval<const llvm::Value *>()))>> : std::true_type {};

template <typename D, typename = void>
struct HasQueryPointer : std::false_type {};
template <typename D>
struct HasQueryPointer<
    D, std::void_t<decltype(D::queryPointer(
           std::declval<const typename D::State &>(),
           std::declval<const llvm::Value *>(),
           std::declval<const HeapRegionOracle *>()))>> : std::true_type {};

template <typename D, typename = void>
struct HasAssumeCondition : std::false_type {};
template <typename D>
struct HasAssumeCondition<
    D, std::void_t<decltype(std::declval<const D &>().assumeCondition(
           std::declval<const typename D::State &>(),
           std::declval<const llvm::Value *>(), std::declval<bool>()))>>
    : std::true_type {};

template <typename S, typename = void> struct HasPrint : std::false_type {};
template <typename S>
struct HasPrint<S, std::void_t<decltype(std::declval<const S &>().print(
                       std::declval<llvm::raw_ostream &>()))>>
    : std::true_type {};

inline bool isFunctionLocalValue(const llvm::Function *F,
                                 const llvm::Value *V) {
  if (!F || !V)
    return false;
  if (const auto *I = llvm::dyn_cast<llvm::Instruction>(V))
    return I->getFunction() == F;
  if (const auto *A = llvm::dyn_cast<llvm::Argument>(V))
    return A->getParent() == F;
  if (const auto *BB = llvm::dyn_cast<llvm::BasicBlock>(V))
    return BB->getParent() == F;
  return false;
}

inline bool intervalContains(const Interval &iv, int64_t val) {
  if (iv.isBottom())
    return false;
  return (!iv.lo || *iv.lo <= val) && (!iv.hi || *iv.hi >= val);
}

} // namespace partitioning_detail

/// Compact sorted key of `(flagVar, concreteVal)` pairs identifying a trace
/// partition. The empty key `{}` represents the unpartitioned / merged slice.
struct PartitionKey {
  using Entry = std::pair<const llvm::Value *, int64_t>;

  static constexpr std::size_t kDefaultMaxVars = 8;

  /// Strictly sorted by `first` with unique `first` pointers.
  llvm::SmallVector<Entry, 8> bindings;

  PartitionKey() = default;
  explicit PartitionKey(llvm::ArrayRef<Entry> entries)
      : bindings(entries.begin(), entries.end()) {
    std::sort(bindings.begin(), bindings.end(),
              [](const Entry &a, const Entry &b) { return a.first < b.first; });
    bindings.erase(
        std::unique(bindings.begin(), bindings.end(),
                    [](const Entry &a, const Entry &b) {
                      return a.first == b.first;
                    }),
        bindings.end());
  }

  static PartitionKey emptyKey() { return PartitionKey{}; }
  static PartitionKey singleton(const llvm::Value *v, int64_t val) {
    PartitionKey k;
    if (v)
      k.bindings.emplace_back(v, val);
    return k;
  }

  bool empty() const noexcept { return bindings.empty(); }
  std::size_t size() const noexcept { return bindings.size(); }

  std::optional<int64_t> get(const llvm::Value *v) const {
    if (!v)
      return std::nullopt;
    const auto *it = std::lower_bound(
        bindings.begin(), bindings.end(), v,
        [](const Entry &e, const llvm::Value *k) { return e.first < k; });
    if (it != bindings.end() && it->first == v)
      return it->second;
    return std::nullopt;
  }

  bool contains(const llvm::Value *v) const { return get(v).has_value(); }

  PartitionKey withBinding(const llvm::Value *v, int64_t val,
                           std::size_t maxVars = kDefaultMaxVars) const {
    if (!v || maxVars == 0)
      return *this;
    PartitionKey out = *this;
    auto *it = std::lower_bound(
        out.bindings.begin(), out.bindings.end(), v,
        [](const Entry &e, const llvm::Value *k) { return e.first < k; });
    if (it != out.bindings.end() && it->first == v) {
      it->second = val;
      return out;
    }
    if (out.bindings.size() >= maxVars) {
      // Drop the first binding to keep tuple dimensionality bounded (sound).
      out.bindings.erase(out.bindings.begin());
      it = std::lower_bound(
          out.bindings.begin(), out.bindings.end(), v,
          [](const Entry &e, const llvm::Value *k) { return e.first < k; });
    }
    out.bindings.insert(it, Entry{v, val});
    return out;
  }

  /// Insert/update `(v, val)` while preferring to retain explicit
  /// `preferredVars` over auto-inferred guard variables when dropping down to
  /// `maxVars`.
  PartitionKey
  withBindingPreferring(const llvm::Value *v, int64_t val, std::size_t maxVars,
                        const std::set<const llvm::Value *> &preferredVars) const {
    if (!v || maxVars == 0)
      return *this;
    PartitionKey out = *this;
    auto *it = std::lower_bound(
        out.bindings.begin(), out.bindings.end(), v,
        [](const Entry &e, const llvm::Value *k) { return e.first < k; });
    if (it != out.bindings.end() && it->first == v) {
      it->second = val;
      return out;
    }
    if (out.bindings.size() >= maxVars) {
      auto *victim = out.bindings.end();
      for (auto *b = out.bindings.begin(); b != out.bindings.end(); ++b) {
        if (preferredVars.count(b->first) == 0) {
          victim = b;
          break;
        }
      }
      if (victim == out.bindings.end()) {
        // Every existing binding is an explicit partition var: if the incoming
        // variable is NOT explicit, keep the explicit vars intact soundly.
        if (!preferredVars.empty() && preferredVars.count(v) == 0)
          return out;
        victim = out.bindings.begin();
      }
      out.bindings.erase(victim);
      it = std::lower_bound(
          out.bindings.begin(), out.bindings.end(), v,
          [](const Entry &e, const llvm::Value *k) { return e.first < k; });
    }
    out.bindings.insert(it, Entry{v, val});
    return out;
  }

  PartitionKey withoutVar(const llvm::Value *v) const {
    if (!v || bindings.empty())
      return *this;
    const auto *it = std::lower_bound(
        bindings.begin(), bindings.end(), v,
        [](const Entry &e, const llvm::Value *k) { return e.first < k; });
    if (it == bindings.end() || it->first != v)
      return *this;
    PartitionKey out;
    out.bindings.reserve(bindings.size() - 1);
    out.bindings.insert(out.bindings.end(), bindings.begin(), it);
    out.bindings.insert(out.bindings.end(), std::next(it), bindings.end());
    return out;
  }

  template <typename Pred> PartitionKey eraseIf(Pred &&pred) const {
    PartitionKey out;
    out.bindings.reserve(bindings.size());
    for (const auto &e : bindings) {
      if (!pred(e.first))
        out.bindings.push_back(e);
    }
    return out;
  }

  /// True iff no variable appears in both keys with conflicting values.
  bool isCompatibleWith(const PartitionKey &other) const {
    std::size_t i = 0;
    std::size_t j = 0;
    while (i < bindings.size() && j < other.bindings.size()) {
      if (bindings[i].first < other.bindings[j].first) {
        ++i;
      } else if (other.bindings[j].first < bindings[i].first) {
        ++j;
      } else {
        if (bindings[i].second != other.bindings[j].second)
          return false;
        ++i;
        ++j;
      }
    }
    return true;
  }

  /// True iff every `(var, val)` binding in \p general also holds in `*this`.
  /// In particular, every key is more specific than `emptyKey()`.
  bool isMoreSpecificThan(const PartitionKey &general) const {
    if (general.bindings.size() > bindings.size())
      return false;
    std::size_t i = 0;
    std::size_t j = 0;
    while (i < bindings.size() && j < general.bindings.size()) {
      if (bindings[i].first < general.bindings[j].first) {
        ++i;
      } else if (general.bindings[j].first < bindings[i].first) {
        return false;
      } else {
        if (bindings[i].second != general.bindings[j].second)
          return false;
        ++i;
        ++j;
      }
    }
    return j == general.bindings.size();
  }

  /// Zero-allocation count of identical `(var, val)` bindings.
  std::size_t commonBindingCount(const PartitionKey &other) const noexcept {
    std::size_t count = 0;
    std::size_t i = 0;
    std::size_t j = 0;
    while (i < bindings.size() && j < other.bindings.size()) {
      if (bindings[i].first < other.bindings[j].first) {
        ++i;
      } else if (other.bindings[j].first < bindings[i].first) {
        ++j;
      } else {
        if (bindings[i].second == other.bindings[j].second)
          ++count;
        ++i;
        ++j;
      }
    }
    return count;
  }

  /// Intersection of identical `(var, val)` bindings (used when coalescing).
  PartitionKey commonBindings(const PartitionKey &other) const {
    PartitionKey out;
    std::size_t i = 0;
    std::size_t j = 0;
    while (i < bindings.size() && j < other.bindings.size()) {
      if (bindings[i].first < other.bindings[j].first) {
        ++i;
      } else if (other.bindings[j].first < bindings[i].first) {
        ++j;
      } else {
        if (bindings[i].second == other.bindings[j].second)
          out.bindings.push_back(bindings[i]);
        ++i;
        ++j;
      }
    }
    return out;
  }

  /// Union of bindings of two compatible keys, capped at \p maxVars.
  PartitionKey mergeCompatible(const PartitionKey &other,
                               std::size_t maxVars = kDefaultMaxVars) const {
    PartitionKey out;
    std::size_t i = 0;
    std::size_t j = 0;
    while ((i < bindings.size() || j < other.bindings.size()) &&
           out.bindings.size() < maxVars) {
      if (j >= other.bindings.size() ||
          (i < bindings.size() && bindings[i].first < other.bindings[j].first)) {
        out.bindings.push_back(bindings[i++]);
      } else if (i >= bindings.size() ||
                 other.bindings[j].first < bindings[i].first) {
        out.bindings.push_back(other.bindings[j++]);
      } else {
        out.bindings.push_back(bindings[i]);
        ++i;
        ++j;
      }
    }
    return out;
  }

  bool operator==(const PartitionKey &other) const noexcept {
    return bindings == other.bindings;
  }
  bool operator!=(const PartitionKey &other) const noexcept {
    return bindings != other.bindings;
  }
  bool operator<(const PartitionKey &other) const noexcept {
    return bindings < other.bindings;
  }

  void print(llvm::raw_ostream &os) const {
    os << "{";
    for (std::size_t i = 0; i < bindings.size(); ++i) {
      if (i > 0)
        os << ", ";
      const llvm::Value *v = bindings[i].first;
      if (v && v->hasName())
        os << v->getName();
      else if (v)
        v->printAsOperand(os, false);
      else
        os << "<null>";
      os << "=" << bindings[i].second;
    }
    os << "}";
  }
};

/// Partitioned abstract state mapping PartitionKey -> BaseState.
/// An empty map represents canonical Bottom.
template <typename BaseStateT> class PartitioningState {
public:
  using BaseState = BaseStateT;
  using PartitionMap = std::map<PartitionKey, BaseState>;

  PartitioningState() = default;
  explicit PartitioningState(PartitionMap parts, bool collapsed = false)
      : partitions_(std::move(parts)), widenedCollapsed_(collapsed) {}

  static PartitioningState bottom() { return PartitioningState{}; }

  bool isBottom() const noexcept { return partitions_.empty(); }
  bool empty() const noexcept { return partitions_.empty(); }
  std::size_t size() const noexcept { return partitions_.size(); }

  const PartitionMap &partitions() const noexcept { return partitions_; }
  PartitionMap &partitions() noexcept { return partitions_; }

  bool isWidenedCollapsed() const noexcept { return widenedCollapsed_; }
  void setWidenedCollapsed(bool c) noexcept { widenedCollapsed_ = c; }

  bool operator==(const PartitioningState &other) const {
    return partitions_ == other.partitions_;
  }
  bool operator!=(const PartitioningState &other) const {
    return !(*this == other);
  }

  void print(llvm::raw_ostream &os) const {
    if (partitions_.empty()) {
      os << "  (bottom)\n";
      return;
    }
    for (const auto &kv : partitions_) {
      os << "  partition ";
      kv.first.print(os);
      os << ":\n";
      if constexpr (partitioning_detail::HasPrint<BaseState>::value) {
        kv.second.print(os);
      } else {
        os << "    <state>\n";
      }
    }
  }

private:
  PartitionMap partitions_;
  bool widenedCollapsed_ = false;
};

/// Trace/flag partitioning abstract domain functor.
template <typename LabelT, typename BaseDomainT>
class PartitioningDomain final
    : public AbstractDomain<LabelT,
                            PartitioningState<typename BaseDomainT::State>> {
public:
  using Label = LabelT;
  using BaseDomain = BaseDomainT;
  using BaseState = typename BaseDomainT::State;
  using State = PartitioningState<BaseState>;

  static constexpr std::size_t kMaxPartitions = 32;
  static constexpr std::size_t kMaxKeyVars = PartitionKey::kDefaultMaxVars;

  explicit PartitioningDomain(const BaseDomainT &base,
                              std::size_t maxPartitions = kMaxPartitions,
                              bool autoPartition = true,
                              std::size_t maxKeyVars = kMaxKeyVars)
      : base_(base), maxPartitions_(std::max<std::size_t>(1, maxPartitions)),
        maxKeyVars_(std::max<std::size_t>(1, maxKeyVars)),
        autoPartition_(autoPartition) {}

  const BaseDomainT &baseDomain() const noexcept { return base_; }

  void addPartitionVar(const llvm::Value *v) {
    if (v && !llvm::isa<llvm::Constant>(v))
      partitionVars_.insert(v);
  }
  void removePartitionVar(const llvm::Value *v) { partitionVars_.erase(v); }
  void clearPartitionVars() { partitionVars_.clear(); }
  const std::set<const llvm::Value *> &partitionVars() const noexcept {
    return partitionVars_;
  }

  void setAutoPartition(bool enable) noexcept { autoPartition_ = enable; }
  bool autoPartition() const noexcept { return autoPartition_; }

  void setMaxPartitions(std::size_t maxP) noexcept {
    maxPartitions_ = std::max<std::size_t>(1, maxP);
  }
  std::size_t maxPartitions() const noexcept { return maxPartitions_; }

  void setMaxKeyVars(std::size_t maxVars) noexcept {
    maxKeyVars_ = std::max<std::size_t>(1, maxVars);
  }
  std::size_t maxKeyVars() const noexcept { return maxKeyVars_; }

  /// Collapse all partitions into a single joined BaseState.
  BaseState collapse(const State &s) const {
    BaseState acc = base_.bottom();
    for (const auto &kv : s.partitions()) {
      if (!base_.isBottom(kv.second))
        acc = base_.join(acc, kv.second);
    }
    return acc;
  }

  /// Build a single-partition state from a BaseState.
  State lift(BaseState s, PartitionKey key = PartitionKey::emptyKey()) const {
    if (base_.isBottom(s))
      return bottom();
    State out;
    out.partitions().emplace(std::move(key), std::move(s));
    return out;
  }

  //===--- AbstractDomain interface ---------------------------------------===//

  State top() const override { return lift(base_.top()); }
  State bottom() const override { return State::bottom(); }

  bool isBottom(const State &s) const override {
    for (const auto &kv : s.partitions()) {
      if (!base_.isBottom(kv.second))
        return false;
    }
    return true;
  }

  bool isTop(const State &s) const override { return leq(top(), s); }

  bool leq(const State &a, const State &b) const override {
    if (&a == &b || isBottom(a))
      return true;
    if (isBottom(b))
      return false;
    const auto &aParts = a.partitions();
    const auto &bParts = b.partitions();
    if (aParts.size() == 1 && bParts.size() == 1) {
      const auto &pa = *aParts.begin();
      const auto &pb = *bParts.begin();
      if (pa.first.isMoreSpecificThan(pb.first))
        return base_.leq(pa.second, pb.second);
      return base_.isBottom(pa.second);
    }
    const auto emptyIt = bParts.begin();
    const bool bHasEmpty = (emptyIt != bParts.end() && emptyIt->first.empty() &&
                            !base_.isBottom(emptyIt->second));
    for (const auto &pa : aParts) {
      if (base_.isBottom(pa.second))
        continue;
      auto exact = bParts.find(pa.first);
      if (exact != bParts.end() && !base_.isBottom(exact->second) &&
          base_.leq(pa.second, exact->second))
        continue;
      if (bHasEmpty && base_.leq(pa.second, emptyIt->second))
        continue;
      BaseState covered = base_.bottom();
      bool satisfied = false;
      for (const auto &pb : bParts) {
        if (base_.isBottom(pb.second))
          continue;
        if (pa.first.isMoreSpecificThan(pb.first)) {
          covered = base_.join(covered, pb.second);
          if (base_.leq(pa.second, covered)) {
            satisfied = true;
            break;
          }
        }
      }
      if (!satisfied)
        return false;
    }
    return true;
  }

  State join(const State &a, const State &b) const override {
    if (&a == &b)
      return a;
    if (isBottom(a))
      return normalize(b);
    if (isBottom(b))
      return normalize(a);
    if (a.partitions().size() == 1 && b.partitions().size() == 1) {
      const auto &pa = *a.partitions().begin();
      const auto &pb = *b.partitions().begin();
      if (pa.first == pb.first)
        return lift(base_.join(pa.second, pb.second), pa.first);
    }
    State out = normalize(a);
    for (const auto &kv : b.partitions()) {
      if (base_.isBottom(kv.second))
        continue;
      insertOrJoin(out, kv.first, kv.second);
    }
    out.setWidenedCollapsed(false);
    coalesceToCapInPlace(out);
    return out;
  }

  State widen(const State &prev, const State &next) const override {
    return widenImpl(prev, next, [&](const BaseState &p, const BaseState &n) {
      return base_.widen(p, n);
    });
  }

  State widenWithThresholds(
      const State &prev, const State &next,
      const std::vector<int64_t> &thresholds) const override {
    return widenImpl(prev, next, [&](const BaseState &p, const BaseState &n) {
      return base_.widenWithThresholds(p, n, thresholds);
    });
  }

  State meet(const State &a, const State &b) const override {
    return intersectImpl(a, b, [&](const BaseState &x, const BaseState &y) {
      return base_.meet(x, y);
    });
  }

  bool supportsMeet() const override { return base_.supportsMeet(); }

  State narrow(const State &prev, const State &next) const override {
    return intersectImpl(prev, next,
                         [&](const BaseState &x, const BaseState &y) {
                           return base_.narrow(x, y);
                         });
  }

  State narrowWithThresholds(
      const State &prev, const State &next,
      const std::vector<int64_t> &thresholds) const override {
    return intersectImpl(prev, next,
                         [&](const BaseState &x, const BaseState &y) {
                           return base_.narrowWithThresholds(x, y, thresholds);
                         });
  }

  bool supportsNarrowing() const override { return base_.supportsNarrowing(); }
  bool prefersImmediateInterpolationWidening() const override {
    return base_.prefersImmediateInterpolationWidening();
  }
  bool supportsSplitBlockTransfer() const override {
    return base_.supportsSplitBlockTransfer();
  }
  bool supportsBackwardPost() const override {
    return base_.supportsBackwardPost();
  }

  State alpha(const State &s) const override {
    if (isBottom(s))
      return bottom();
    State out;
    for (const auto &kv : s.partitions()) {
      BaseState a = base_.alpha(kv.second);
      if (!base_.isBottom(a))
        insertOrJoin(out, kv.first, std::move(a));
    }
    out.setWidenedCollapsed(s.isWidenedCollapsed());
    return out;
  }

  State backwardPost(const Label &t, const State &preInvariant,
                     const State &postState) const override {
    if (isBottom(preInvariant) || isBottom(postState))
      return bottom();
    const BaseState collapsedPost = collapse(postState);
    State out;
    for (const auto &kv : preInvariant.partitions()) {
      if (base_.isBottom(kv.second))
        continue;
      BaseState targetPost = base_.bottom();
      for (const auto &pk : postState.partitions()) {
        if (!base_.isBottom(pk.second) && kv.first.isCompatibleWith(pk.first))
          targetPost = base_.join(targetPost, pk.second);
      }
      if (base_.isBottom(targetPost))
        targetPost = collapsedPost;
      BaseState refined = base_.backwardPost(t, kv.second, targetPost);
      if (!base_.isBottom(refined))
        insertOrJoin(out, kv.first, std::move(refined));
    }
    return coalesceToCap(std::move(out));
  }

  State post(const Label &t, const State &in) const override {
    if (isBottom(in))
      return bottom();
    State out;
    if constexpr (std::is_same_v<LabelT, Transition>) {
      const TransitionKeyPlan plan = buildTransitionKeyPlan(t, in);
      const bool keysUnchanged =
          plan.killedVars.empty() && plan.addedBindings.empty();
      for (const auto &kv : in.partitions()) {
        if (base_.isBottom(kv.second))
          continue;
        BaseState nextState = base_.post(t, kv.second);
        if (base_.isBottom(nextState))
          continue;
        if (keysUnchanged) {
          out.partitions().emplace_hint(out.partitions().end(), kv.first,
                                        std::move(nextState));
        } else {
          PartitionKey nextKey = applyTransitionKeyPlan(plan, kv.first, nextState);
          insertOrJoin(out, nextKey, std::move(nextState));
        }
      }
    } else {
      for (const auto &kv : in.partitions()) {
        if (base_.isBottom(kv.second))
          continue;
        BaseState nextState = base_.post(t, kv.second);
        if (base_.isBottom(nextState))
          continue;
        out.partitions().emplace_hint(out.partitions().end(), kv.first,
                                      std::move(nextState));
      }
    }
    if (out.size() > maxPartitions_)
      coalesceToCapInPlace(out);
    return out;
  }

  State postCall(const Label &t, const State &callerState) const override {
    if (isBottom(callerState))
      return bottom();
    State out;
    for (const auto &kv : callerState.partitions()) {
      if (base_.isBottom(kv.second))
        continue;
      BaseState calleeIn = base_.postCall(t, kv.second);
      if (base_.isBottom(calleeIn))
        continue;
      PartitionKey projectedKey = kv.first;
      if constexpr (std::is_same_v<LabelT, Transition>) {
        if (t.callee && !projectedKey.empty()) {
          projectedKey = projectedKey.eraseIf([&](const llvm::Value *v) {
            return partitioning_detail::isFunctionLocalValue(t.callee, v);
          });
        }
      }
      insertOrJoin(out, projectedKey, std::move(calleeIn));
    }
    if (out.size() > maxPartitions_)
      coalesceToCapInPlace(out);
    return out;
  }

  State postCall(const State &callerState) const override {
    if (isBottom(callerState))
      return bottom();
    State out;
    for (const auto &kv : callerState.partitions()) {
      if (base_.isBottom(kv.second))
        continue;
      BaseState calleeIn =
          static_cast<const AbstractDomain<LabelT, BaseState> &>(base_)
              .postCall(kv.second);
      if (!base_.isBottom(calleeIn))
        insertOrJoin(out, kv.first, std::move(calleeIn));
    }
    return out;
  }

  State postReturn(const Label &t, const State &callerState,
                   const State &calleeSummary) const override {
    if (isBottom(callerState) || isBottom(calleeSummary))
      return bottom();
    if (callerState.partitions().size() == 1 &&
        calleeSummary.partitions().size() == 1) {
      const auto &ck = *callerState.partitions().begin();
      const auto &sk = *calleeSummary.partitions().begin();
      PartitionKey cleanCalleeKey = sk.first;
      if constexpr (std::is_same_v<LabelT, Transition>) {
        if (t.callee && !cleanCalleeKey.empty()) {
          cleanCalleeKey = cleanCalleeKey.eraseIf([&](const llvm::Value *v) {
            return partitioning_detail::isFunctionLocalValue(t.callee, v);
          });
        }
      }
      BaseState retState = base_.postReturn(t, ck.second, sk.second);
      if (base_.isBottom(retState))
        return bottom();
      PartitionKey outKey = ck.first.isCompatibleWith(cleanCalleeKey)
                                ? ck.first.mergeCompatible(cleanCalleeKey,
                                                           maxKeyVars_)
                                : ck.first;
      return lift(std::move(retState), std::move(outKey));
    }
    State groupedCallee;
    for (const auto &sk : calleeSummary.partitions()) {
      if (base_.isBottom(sk.second))
        continue;
      PartitionKey cleanCalleeKey = sk.first;
      if constexpr (std::is_same_v<LabelT, Transition>) {
        if (t.callee && !cleanCalleeKey.empty()) {
          cleanCalleeKey = cleanCalleeKey.eraseIf([&](const llvm::Value *v) {
            return partitioning_detail::isFunctionLocalValue(t.callee, v);
          });
        }
      }
      insertOrJoin(groupedCallee, cleanCalleeKey, sk.second);
    }
    if (groupedCallee.empty())
      return bottom();
    if (callerState.partitions().size() * groupedCallee.partitions().size() >
        2 * maxPartitions_) {
      coalesceToCapInPlace(groupedCallee,
                           std::max<std::size_t>(1, maxPartitions_ / 8));
    }
    const BaseState collapsedSummary = collapse(groupedCallee);
    State out;
    for (const auto &ck : callerState.partitions()) {
      if (base_.isBottom(ck.second))
        continue;
      bool matchedAny = false;
      for (const auto &sk : groupedCallee.partitions()) {
        if (!ck.first.isCompatibleWith(sk.first))
          continue;
        matchedAny = true;
        BaseState retState = base_.postReturn(t, ck.second, sk.second);
        if (base_.isBottom(retState))
          continue;
        PartitionKey mergedKey =
            ck.first.mergeCompatible(sk.first, maxKeyVars_);
        insertOrJoin(out, mergedKey, std::move(retState));
      }
      if (!matchedAny) {
        BaseState retState = base_.postReturn(t, ck.second, collapsedSummary);
        if (!base_.isBottom(retState))
          insertOrJoin(out, ck.first, std::move(retState));
      }
    }
    if (out.size() > maxPartitions_)
      coalesceToCapInPlace(out);
    return out;
  }

  State postReturn(const State &callerState,
                   const State &calleeSummary) const override {
    if (isBottom(callerState) || isBottom(calleeSummary))
      return bottom();
    std::optional<State> coarsenedStorage;
    const State *summaryPtr = &calleeSummary;
    if (callerState.partitions().size() * calleeSummary.partitions().size() >
        2 * maxPartitions_) {
      coarsenedStorage.emplace(calleeSummary);
      coalesceToCapInPlace(*coarsenedStorage,
                           std::max<std::size_t>(1, maxPartitions_ / 8));
      summaryPtr = &*coarsenedStorage;
    }
    const BaseState collapsedSummary = collapse(*summaryPtr);
    State out;
    for (const auto &ck : callerState.partitions()) {
      if (base_.isBottom(ck.second))
        continue;
      bool matchedAny = false;
      for (const auto &sk : summaryPtr->partitions()) {
        if (base_.isBottom(sk.second) || !ck.first.isCompatibleWith(sk.first))
          continue;
        matchedAny = true;
        BaseState retState =
            static_cast<const AbstractDomain<LabelT, BaseState> &>(base_)
                .postReturn(ck.second, sk.second);
        if (!base_.isBottom(retState)) {
          insertOrJoin(out, ck.first.mergeCompatible(sk.first, maxKeyVars_),
                       std::move(retState));
        }
      }
      if (!matchedAny) {
        BaseState retState =
            static_cast<const AbstractDomain<LabelT, BaseState> &>(base_)
                .postReturn(ck.second, collapsedSummary);
        if (!base_.isBottom(retState))
          insertOrJoin(out, ck.first, std::move(retState));
      }
    }
    return coalesceToCap(std::move(out));
  }

  /// Refine each live partition by assuming \p condition evaluates to \p truthy,
  /// dropping partitions that become Bottom and tagging surviving partitions.
  State assumeCondition(const State &in, const llvm::Value *condition,
                        bool truthy = true) const {
    if (isBottom(in))
      return bottom();
    State out;
    for (const auto &kv : in.partitions()) {
      if (base_.isBottom(kv.second))
        continue;
      BaseState next = kv.second;
      if constexpr (partitioning_detail::HasAssumeCondition<
                        BaseDomainT>::value) {
        next = base_.assumeCondition(kv.second, condition, truthy);
        if (base_.isBottom(next))
          continue;
      }
      PartitionKey nextKey = kv.first;
      if (condition && shouldPartitionOn(condition, /*isBoolGuard=*/true)) {
        const int64_t val = truthy ? 1 : 0;
        if (auto existing = nextKey.get(condition)) {
          if (*existing != val)
            continue;
        } else {
          nextKey = nextKey.withBindingPreferring(condition, val, maxKeyVars_,
                                                  partitionVars_);
        }
      }
      insertOrJoin(out, nextKey, std::move(next));
    }
    return coalesceToCap(std::move(out));
  }

  template <typename B = BaseDomainT,
            std::enable_if_t<domain_transform::HasForgetVar<B>::value, int> = 0>
  State forget(State s, const llvm::Value *v) const {
    if (isBottom(s))
      return bottom();
    if (!v)
      return normalize(s);
    State out;
    out.setWidenedCollapsed(s.isWidenedCollapsed());
    for (const auto &kv : s.partitions()) {
      if (base_.isBottom(kv.second))
        continue;
      BaseState nextBase = base_.forget(kv.second, v);
      if (base_.isBottom(nextBase))
        continue;
      insertOrJoin(out, kv.first.withoutVar(v), std::move(nextBase));
    }
    return coalesceToCap(std::move(out));
  }

  template <typename B = BaseDomainT,
            std::enable_if_t<domain_transform::HasForgetVars<B>::value, int> = 0>
  State forget(State s, const std::vector<const llvm::Value *> &vars) const {
    if (isBottom(s))
      return bottom();
    std::set<const llvm::Value *> dropSet;
    for (const llvm::Value *v : vars) {
      if (v)
        dropSet.insert(v);
    }
    if (dropSet.empty())
      return normalize(s);
    State out;
    out.setWidenedCollapsed(s.isWidenedCollapsed());
    for (const auto &kv : s.partitions()) {
      if (base_.isBottom(kv.second))
        continue;
      BaseState nextBase = base_.forget(kv.second, vars);
      if (base_.isBottom(nextBase))
        continue;
      PartitionKey nextKey = kv.first.eraseIf([&](const llvm::Value *v) {
        return dropSet.count(v) != 0;
      });
      insertOrJoin(out, std::move(nextKey), std::move(nextBase));
    }
    return coalesceToCap(std::move(out));
  }

  template <typename B = BaseDomainT,
            std::enable_if_t<domain_transform::HasProject<B>::value, int> = 0>
  State project(State s, const std::set<const llvm::Value *> &keep) const {
    if (isBottom(s))
      return bottom();
    State out;
    out.setWidenedCollapsed(s.isWidenedCollapsed());
    for (const auto &kv : s.partitions()) {
      if (base_.isBottom(kv.second))
        continue;
      BaseState nextBase = base_.project(kv.second, keep);
      if (base_.isBottom(nextBase))
        continue;
      PartitionKey nextKey = kv.first.eraseIf([&](const llvm::Value *v) {
        return keep.count(v) == 0;
      });
      insertOrJoin(out, std::move(nextKey), std::move(nextBase));
    }
    return coalesceToCap(std::move(out));
  }

  template <typename B = BaseDomainT,
            std::enable_if_t<domain_transform::HasRename<B>::value, int> = 0>
  State rename(
      State s,
      const std::map<const llvm::Value *, const llvm::Value *> &names) const {
    domain_transform::validateVariableRenaming(names, true);
    if (isBottom(s))
      return bottom();
    if (names.empty())
      return normalize(s);
    std::set<const llvm::Value *> overwrittenTargets;
    for (const auto &entry : names) {
      if (!names.count(entry.second))
        overwrittenTargets.insert(entry.second);
    }
    State out;
    out.setWidenedCollapsed(s.isWidenedCollapsed());
    for (const auto &kv : s.partitions()) {
      if (base_.isBottom(kv.second))
        continue;
      BaseState nextBase = base_.rename(kv.second, names);
      if (base_.isBottom(nextBase))
        continue;
      llvm::SmallVector<PartitionKey::Entry, 8> nextBindings;
      nextBindings.reserve(kv.first.bindings.size());
      for (const auto &b : kv.first.bindings) {
        auto it = names.find(b.first);
        if (it != names.end())
          nextBindings.emplace_back(it->second, b.second);
        else if (overwrittenTargets.count(b.first) == 0)
          nextBindings.push_back(b);
      }
      insertOrJoin(out, PartitionKey(nextBindings), std::move(nextBase));
    }
    return coalesceToCap(std::move(out));
  }

  template <typename B = BaseDomainT,
            std::enable_if_t<domain_transform::HasExpand<B>::value, int> = 0>
  State expand(State s, const llvm::Value *var,
               const llvm::Value *newVar) const {
    domain_transform::validateExpandPair(var, newVar, true);
    if (isBottom(s))
      return bottom();
    if (var == newVar)
      return normalize(s);
    State out;
    out.setWidenedCollapsed(s.isWidenedCollapsed());
    for (const auto &kv : s.partitions()) {
      if (base_.isBottom(kv.second))
        continue;
      BaseState nextBase = base_.expand(kv.second, var, newVar);
      if (base_.isBottom(nextBase))
        continue;
      insertOrJoin(out, kv.first.withoutVar(newVar), std::move(nextBase));
    }
    return coalesceToCap(std::move(out));
  }

  template <typename B = BaseDomainT,
            std::enable_if_t<domain_transform::HasMinimize<B>::value, int> = 0>
  State minimize(State s) const {
    if (isBottom(s))
      return bottom();
    State out;
    out.setWidenedCollapsed(s.isWidenedCollapsed());
    for (const auto &kv : s.partitions()) {
      if (base_.isBottom(kv.second))
        continue;
      BaseState minBase = base_.minimize(kv.second);
      if (base_.isBottom(minBase))
        continue;
      insertOrJoin(out, kv.first, std::move(minBase));
    }
    coalesceToCapInPlace(out);
    return out;
  }

  bool supportsForget() const override { return base_.supportsForget(); }
  State forgetVars(State s,
                   const std::vector<const llvm::Value *> &vars) const override {
    if (!base_.supportsForget())
      return s;
    if (isBottom(s))
      return bottom();
    std::set<const llvm::Value *> dropSet;
    for (const llvm::Value *v : vars) {
      if (v)
        dropSet.insert(v);
    }
    if (dropSet.empty())
      return normalize(s);
    State out;
    out.setWidenedCollapsed(s.isWidenedCollapsed());
    for (const auto &kv : s.partitions()) {
      if (base_.isBottom(kv.second))
        continue;
      BaseState nextBase = base_.forgetVars(kv.second, vars);
      if (base_.isBottom(nextBase))
        continue;
      PartitionKey nextKey = kv.first.eraseIf([&](const llvm::Value *v) {
        return dropSet.count(v) != 0;
      });
      insertOrJoin(out, std::move(nextKey), std::move(nextBase));
    }
    return coalesceToCap(std::move(out));
  }

  bool supportsProject() const override { return base_.supportsProject(); }
  State projectVars(State s,
                    const std::set<const llvm::Value *> &keep) const override {
    if (!base_.supportsProject())
      return s;
    if (isBottom(s))
      return bottom();
    State out;
    out.setWidenedCollapsed(s.isWidenedCollapsed());
    for (const auto &kv : s.partitions()) {
      if (base_.isBottom(kv.second))
        continue;
      BaseState nextBase = base_.projectVars(kv.second, keep);
      if (base_.isBottom(nextBase))
        continue;
      PartitionKey nextKey = kv.first.eraseIf([&](const llvm::Value *v) {
        return keep.count(v) == 0;
      });
      insertOrJoin(out, std::move(nextKey), std::move(nextBase));
    }
    return coalesceToCap(std::move(out));
  }

  bool supportsRename() const override { return base_.supportsRename(); }
  State renameVars(
      State s,
      const std::map<const llvm::Value *, const llvm::Value *> &names)
      const override {
    if (!base_.supportsRename())
      return s;
    domain_transform::validateVariableRenaming(names, true);
    if (isBottom(s))
      return bottom();
    if (names.empty())
      return normalize(s);
    std::set<const llvm::Value *> overwrittenTargets;
    for (const auto &entry : names) {
      if (!names.count(entry.second))
        overwrittenTargets.insert(entry.second);
    }
    State out;
    out.setWidenedCollapsed(s.isWidenedCollapsed());
    for (const auto &kv : s.partitions()) {
      if (base_.isBottom(kv.second))
        continue;
      BaseState nextBase = base_.renameVars(kv.second, names);
      if (base_.isBottom(nextBase))
        continue;
      llvm::SmallVector<PartitionKey::Entry, 8> nextBindings;
      nextBindings.reserve(kv.first.bindings.size());
      for (const auto &b : kv.first.bindings) {
        auto it = names.find(b.first);
        if (it != names.end())
          nextBindings.emplace_back(it->second, b.second);
        else if (overwrittenTargets.count(b.first) == 0)
          nextBindings.push_back(b);
      }
      insertOrJoin(out, PartitionKey(nextBindings), std::move(nextBase));
    }
    return coalesceToCap(std::move(out));
  }

  bool supportsExpand() const override { return base_.supportsExpand(); }
  State expandVar(State s, const llvm::Value *var,
                  const llvm::Value *newVar) const override {
    if (!base_.supportsExpand())
      return s;
    domain_transform::validateExpandPair(var, newVar, true);
    if (isBottom(s))
      return bottom();
    if (var == newVar)
      return normalize(s);
    State out;
    out.setWidenedCollapsed(s.isWidenedCollapsed());
    for (const auto &kv : s.partitions()) {
      if (base_.isBottom(kv.second))
        continue;
      BaseState nextBase = base_.expandVar(kv.second, var, newVar);
      if (base_.isBottom(nextBase))
        continue;
      insertOrJoin(out, kv.first.withoutVar(newVar), std::move(nextBase));
    }
    return coalesceToCap(std::move(out));
  }

  bool supportsMinimize() const override { return base_.supportsMinimize(); }
  State minimizeState(State s) const override {
    if (!base_.supportsMinimize())
      return s;
    if (isBottom(s))
      return bottom();
    State out;
    out.setWidenedCollapsed(s.isWidenedCollapsed());
    for (const auto &kv : s.partitions()) {
      if (base_.isBottom(kv.second))
        continue;
      BaseState minBase = base_.minimizeState(kv.second);
      if (base_.isBottom(minBase))
        continue;
      insertOrJoin(out, kv.first, std::move(minBase));
    }
    coalesceToCapInPlace(out);
    return out;
  }

  //===--- Static query helpers (joining across all live partitions) ------===//

  static Interval queryInterval(const State &s, const llvm::Value *v) {
    if (s.isBottom())
      return Interval::bottom();
    if constexpr (partitioning_detail::HasQueryInterval<BaseDomainT>::value) {
      Interval acc = Interval::bottom();
      for (const auto &kv : s.partitions()) {
        acc = acc.join(BaseDomainT::queryInterval(kv.second, v));
        if (acc.isTop())
          return acc;
      }
      return acc;
    } else {
      (void)v;
      return Interval::top();
    }
  }

  static PointerAbstractValue
  queryPointer(const State &s, const llvm::Value *v,
               const HeapRegionOracle *oracle = nullptr) {
    if (s.isBottom())
      return PointerAbstractValue::bottom();
    if constexpr (partitioning_detail::HasQueryPointer<BaseDomainT>::value) {
      PointerAbstractValue acc = PointerAbstractValue::bottom();
      for (const auto &kv : s.partitions()) {
        acc = acc.join(BaseDomainT::queryPointer(kv.second, v, oracle));
        if (acc.isTop())
          return acc;
      }
      return acc;
    } else {
      (void)v;
      (void)oracle;
      return PointerAbstractValue::top();
    }
  }

private:
  bool shouldPartitionOn(const llvm::Value *v, bool isBoolGuard) const {
    if (!v || llvm::isa<llvm::Constant>(v))
      return false;
    if (partitionVars_.count(v) != 0)
      return true;
    if (!autoPartition_)
      return false;
    return isBoolGuard && v->getType()->isIntegerTy();
  }

  void insertOrJoin(State &out, const PartitionKey &key,
                    BaseState state) const {
    if (base_.isBottom(state))
      return;
    auto [it, inserted] = out.partitions().try_emplace(key, std::move(state));
    if (!inserted)
      it->second = base_.join(it->second, state);
  }

  bool hasAnyBottom(const State &s) const {
    for (const auto &kv : s.partitions()) {
      if (base_.isBottom(kv.second))
        return true;
    }
    return false;
  }

  State normalize(const State &s) const {
    if (!hasAnyBottom(s))
      return s;
    State out;
    out.setWidenedCollapsed(s.isWidenedCollapsed());
    for (const auto &kv : s.partitions()) {
      if (!base_.isBottom(kv.second))
        out.partitions().emplace(kv.first, kv.second);
    }
    return out;
  }

  std::pair<std::size_t, std::size_t>
  keyRetentionScore(const PartitionKey &k) const noexcept {
    std::size_t explicitCount = 0;
    if (!partitionVars_.empty()) {
      for (const auto &entry : k.bindings) {
        if (partitionVars_.count(entry.first) != 0)
          ++explicitCount;
      }
    }
    return {explicitCount, k.size()};
  }

  std::size_t commonExplicitBindingCount(const PartitionKey &a,
                                         const PartitionKey &b) const noexcept {
    if (partitionVars_.empty())
      return 0;
    std::size_t count = 0;
    std::size_t i = 0;
    std::size_t j = 0;
    while (i < a.bindings.size() && j < b.bindings.size()) {
      if (a.bindings[i].first < b.bindings[j].first) {
        ++i;
      } else if (b.bindings[j].first < a.bindings[i].first) {
        ++j;
      } else {
        if (a.bindings[i].second == b.bindings[j].second &&
            partitionVars_.count(a.bindings[i].first) != 0) {
          ++count;
        }
        ++i;
        ++j;
      }
    }
    return count;
  }

  void collapseLowestPriorityToEmpty(
      State &s, std::size_t targetNonEmptyCount) const {
    auto &parts = s.partitions();
    PartitionKey emptyKey = PartitionKey::emptyKey();
    auto emptyIt = parts.find(emptyKey);
    BaseState emptyState =
        (emptyIt != parts.end()) ? std::move(emptyIt->second) : base_.bottom();
    if (emptyIt != parts.end())
      parts.erase(emptyIt);

    if (parts.size() > targetNonEmptyCount) {
      using Iter = typename State::PartitionMap::iterator;
      struct RankedEntry {
        std::pair<std::size_t, std::size_t> score;
        Iter it;
      };
      std::vector<RankedEntry> ranked;
      ranked.reserve(parts.size());
      for (auto it = parts.begin(); it != parts.end(); ++it)
        ranked.push_back(RankedEntry{keyRetentionScore(it->first), it});
      const std::size_t toCollapse = parts.size() - targetNonEmptyCount;
      std::stable_sort(ranked.begin(), ranked.end(),
                       [](const RankedEntry &a, const RankedEntry &b) {
                         return a.score < b.score;
                       });
      for (std::size_t i = 0; i < toCollapse; ++i) {
        emptyState = base_.join(emptyState, ranked[i].it->second);
        parts.erase(ranked[i].it);
      }
    }
    if (!base_.isBottom(emptyState)) {
      auto [it, inserted] =
          parts.try_emplace(std::move(emptyKey), std::move(emptyState));
      if (!inserted)
        it->second = base_.join(it->second, emptyState);
    }
  }

  void coalesceToCapInPlace(
      State &s, std::optional<std::size_t> capOverride = std::nullopt) const {
    const std::size_t cap =
        std::max<std::size_t>(1, capOverride.value_or(maxPartitions_));
    auto &parts = s.partitions();
    if (parts.size() <= cap)
      return;
    if (cap == 1) {
      BaseState acc = collapse(s);
      parts.clear();
      if (!base_.isBottom(acc))
        parts.emplace(PartitionKey::emptyKey(), std::move(acc));
      return;
    }
    if (parts.size() > 2 * cap) {
      // Collapse excess lowest-priority entries into emptyKey() before
      // running prefix-preserving merges on the remaining bounded slice.
      collapseLowestPriorityToEmpty(s, 2 * cap - 1);
    }
    while (parts.size() > cap) {
      using Iter = typename State::PartitionMap::iterator;
      struct MergeRank {
        std::size_t identicalBase = 0;
        std::size_t commonBindings = 0;
        std::size_t commonExplicit = 0;
        bool operator>(const MergeRank &o) const noexcept {
          return std::tie(identicalBase, commonBindings, commonExplicit) >
                 std::tie(o.identicalBase, o.commonBindings, o.commonExplicit);
        }
      };
      auto rankPair = [&](const Iter &a, const Iter &b) -> MergeRank {
        const std::size_t same = (a->second == b->second) ? 1u : 0u;
        const std::size_t common = a->first.commonBindingCount(b->first);
        const std::size_t exp = common ? commonExplicitBindingCount(a->first, b->first) : 0u;
        return MergeRank{same, common, exp};
      };

      Iter bestA = parts.begin();
      Iter bestB = std::next(bestA);
      MergeRank bestRank = rankPair(bestA, bestB);

      const bool hasIdealAdjacent =
          bestRank.identicalBase > 0 && bestRank.commonBindings >= maxKeyVars_;
      if (!hasIdealAdjacent) {
        for (auto it = bestB; std::next(it) != parts.end(); ++it) {
          auto nxt = std::next(it);
          const MergeRank r = rankPair(it, nxt);
          if (r > bestRank) {
            bestRank = r;
            bestA = it;
            bestB = nxt;
            if (bestRank.identicalBase > 0 &&
                bestRank.commonBindings >= maxKeyVars_)
              break;
          }
        }
        const std::size_t fullScanLimit = std::max<std::size_t>(cap * 2, 64);
        if ((bestRank.commonBindings == 0 && bestRank.identicalBase == 0) &&
            parts.size() <= fullScanLimit) {
          for (auto itA = parts.begin(); itA != parts.end(); ++itA) {
            if (itA->first.empty())
              continue;
            for (auto itB = std::next(itA); itB != parts.end(); ++itB) {
              if (itB->first.empty())
                continue;
              const MergeRank r = rankPair(itA, itB);
              if (r > bestRank) {
                bestRank = r;
                bestA = itA;
                bestB = itB;
                if (bestRank.identicalBase > 0 &&
                    bestRank.commonBindings >= maxKeyVars_)
                  break;
              }
            }
            if (bestRank.identicalBase > 0 &&
                bestRank.commonBindings >= maxKeyVars_)
              break;
          }
        }
      }

      if (bestRank.commonBindings == 0 && bestRank.identicalBase == 0) {
        // When no pair shares any binding or equal base state, preserve the
        // `cap - 1` highest-priority partitions (explicit partitionVars_ and
        // deeper keys) and fold the lowest-priority remainder into emptyKey().
        collapseLowestPriorityToEmpty(s, cap - 1);
        break;
      }

      PartitionKey mergedKey = bestA->first.commonBindings(bestB->first);
      BaseState mergedState = base_.join(bestA->second, bestB->second);
      parts.erase(bestB);
      parts.erase(bestA);
      insertOrJoin(s, mergedKey, std::move(mergedState));
    }
  }

  /// Coalesce partitions until `size <= maxPartitions_`.
  /// Merging `(k1, s1)` and `(k2, s2)` under `k1.commonBindings(k2)` with
  /// `base_.join(s1, s2)` preserves soundness (`k1, k2` are both more specific
  /// than `k1.commonBindings(k2)`).
  State coalesceToCap(State s) const {
    coalesceToCapInPlace(s);
    return s;
  }

  template <typename WidenFn>
  State widenImpl(const State &prev, const State &next,
                  WidenFn &&widenFn) const {
    if (isBottom(prev))
      return normalize(next);
    if (isBottom(next))
      return normalize(prev);

    std::optional<State> pStorage;
    const State *pPtr = &prev;
    if (hasAnyBottom(prev)) {
      pStorage.emplace(normalize(prev));
      pPtr = &*pStorage;
    }
    std::optional<State> nStorage;
    const State *nPtr = &next;
    if (hasAnyBottom(next)) {
      nStorage.emplace(normalize(next));
      nPtr = &*nStorage;
    }
    const State &pNorm = *pPtr;
    const State &nNorm = *nPtr;

    // Once collapsed by widening, stay collapsed so widening is guaranteed to
    // converge in finitely many steps (no split/collapse oscillation).
    if (pNorm.isWidenedCollapsed()) {
      BaseState w = widenFn(collapse(pNorm), collapse(nNorm));
      State out = lift(std::move(w), PartitionKey::emptyKey());
      out.setWidenedCollapsed(true);
      return out;
    }

    // Count distinct sorted keys across pNorm and nNorm without allocations.
    const auto &pParts = pNorm.partitions();
    const auto &nParts = nNorm.partitions();
    std::size_t distinctCount = 0;
    {
      auto itP = pParts.begin();
      auto itN = nParts.begin();
      while (itP != pParts.end() && itN != nParts.end()) {
        ++distinctCount;
        if (itP->first < itN->first)
          ++itP;
        else if (itN->first < itP->first)
          ++itN;
        else {
          ++itP;
          ++itN;
        }
      }
      distinctCount += static_cast<std::size_t>(std::distance(itP, pParts.end()));
      distinctCount += static_cast<std::size_t>(std::distance(itN, nParts.end()));
    }

    if (distinctCount > maxPartitions_) {
      BaseState w = widenFn(collapse(pNorm), collapse(nNorm));
      State out = lift(std::move(w), PartitionKey::emptyKey());
      out.setWidenedCollapsed(true);
      return out;
    }

    State out;
    auto itP = pParts.begin();
    auto itN = nParts.begin();
    while (itP != pParts.end() && itN != nParts.end()) {
      if (itP->first < itN->first) {
        insertOrJoin(out, itP->first, itP->second);
        ++itP;
      } else if (itN->first < itP->first) {
        insertOrJoin(out, itN->first, itN->second);
        ++itN;
      } else {
        insertOrJoin(out, itP->first, widenFn(itP->second, itN->second));
        ++itP;
        ++itN;
      }
    }
    for (; itP != pParts.end(); ++itP)
      insertOrJoin(out, itP->first, itP->second);
    for (; itN != nParts.end(); ++itN)
      insertOrJoin(out, itN->first, itN->second);
    return out;
  }

  template <typename IntersectFn>
  State intersectImpl(const State &a, const State &b,
                      IntersectFn &&intersectFn) const {
    if (isBottom(a) || isBottom(b))
      return bottom();
    State out;
    for (const auto &pa : a.partitions()) {
      if (base_.isBottom(pa.second))
        continue;
      for (const auto &pb : b.partitions()) {
        if (base_.isBottom(pb.second))
          continue;
        if (!pa.first.isCompatibleWith(pb.first))
          continue;
        BaseState met = intersectFn(pa.second, pb.second);
        if (base_.isBottom(met))
          continue;
        PartitionKey mergedKey =
            pa.first.mergeCompatible(pb.first, maxKeyVars_);
        insertOrJoin(out, mergedKey, std::move(met));
      }
    }
    return coalesceToCap(std::move(out));
  }

  struct TransitionKeyPlan {
    bool validEdge = false;
    llvm::SmallVector<const llvm::Value *, 8> killedVars;
    llvm::SmallVector<PartitionKey::Entry, 2> addedBindings;
  };

  TransitionKeyPlan buildTransitionKeyPlan(const Transition &t,
                                           const State &in) const {
    TransitionKeyPlan plan;
    if (t.kind != TransitionKind::Edge || !t.source)
      return plan;
    plan.validEdge = true;

    bool anyNonEmptyKey = false;
    for (const auto &kv : in.partitions()) {
      if (!kv.first.empty()) {
        anyNonEmptyKey = true;
        break;
      }
    }
    if (anyNonEmptyKey) {
      auto it =
          t.segmentStart ? t.segmentStart->getIterator() : t.source->begin();
      while (it != t.source->end() && llvm::isa<llvm::PHINode>(&*it))
        ++it;
      for (; it != t.source->end(); ++it) {
        const llvm::Instruction &I = *it;
        if (&I == t.stopBefore || I.isTerminator())
          break;
        if (!I.getType()->isVoidTy())
          plan.killedVars.push_back(&I);
      }
      if (t.target && t.landsAtBlockEntry()) {
        for (const llvm::Instruction &I : *t.target) {
          if (!llvm::isa<llvm::PHINode>(&I))
            break;
          plan.killedVars.push_back(&I);
        }
      }
    }

    if (t.stopBefore == nullptr && t.landsAtBlockEntry()) {
      const llvm::Instruction *term = t.source->getTerminator();
      if (const auto *br = llvm::dyn_cast_or_null<llvm::BranchInst>(term)) {
        if (br->isConditional() && br->getSuccessor(0) != br->getSuccessor(1)) {
          const llvm::Value *cond = br->getCondition();
          const int64_t branchVal = (br->getSuccessor(0) == t.target) ? 1 : 0;
          if (shouldPartitionOn(cond, /*isBoolGuard=*/true))
            plan.addedBindings.emplace_back(cond, branchVal);

          if (const auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(cond)) {
            const llvm::Value *lhs = cmp->getOperand(0);
            const llvm::Value *rhs = cmp->getOperand(1);
            const auto *cLhs = llvm::dyn_cast<llvm::ConstantInt>(lhs);
            const auto *cRhs = llvm::dyn_cast<llvm::ConstantInt>(rhs);
            if ((cLhs != nullptr) != (cRhs != nullptr)) {
              const llvm::ConstantInt *ci = cLhs ? cLhs : cRhs;
              const llvm::Value *var = cLhs ? rhs : lhs;
              if (ci->getBitWidth() <= 64 && !llvm::isa<llvm::Constant>(var)) {
                const int64_t cVal = ci->getSExtValue();
                const llvm::CmpInst::Predicate pred =
                    branchVal == 1 ? cmp->getPredicate()
                                   : cmp->getInversePredicate();
                if (pred == llvm::CmpInst::ICMP_EQ &&
                    (partitionVars_.count(var) != 0 ||
                     (autoPartition_ && var->getType()->isIntegerTy(1)))) {
                  plan.addedBindings.emplace_back(var, cVal);
                } else if (pred == llvm::CmpInst::ICMP_NE && cVal == 0 &&
                           var->getType()->isIntegerTy(1) &&
                           shouldPartitionOn(var, /*isBoolGuard=*/true)) {
                  plan.addedBindings.emplace_back(var, 1);
                }
              }
            }
          }
        }
      } else if (const auto *sw = llvm::dyn_cast_or_null<llvm::SwitchInst>(term)) {
        const llvm::Value *disc = sw->getCondition();
        if (t.target && t.target != sw->getDefaultDest() &&
            shouldPartitionOn(disc, /*isBoolGuard=*/true)) {
          std::optional<int64_t> uniqueVal;
          bool multiple = false;
          for (const auto &ch : sw->cases()) {
            if (ch.getCaseSuccessor() != t.target)
              continue;
            const llvm::ConstantInt *cv = ch.getCaseValue();
            if (!cv || cv->getBitWidth() > 64) {
              multiple = true;
              break;
            }
            if (uniqueVal.has_value()) {
              multiple = true;
              break;
            }
            uniqueVal = cv->getSExtValue();
          }
          if (uniqueVal.has_value() && !multiple)
            plan.addedBindings.emplace_back(disc, *uniqueVal);
        }
      }
    }
    return plan;
  }

  PartitionKey applyTransitionKeyPlan(const TransitionKeyPlan &plan,
                                      const PartitionKey &inKey,
                                      const BaseState &nextState) const {
    if (!plan.validEdge)
      return inKey;
    PartitionKey key = inKey;
    if (!key.empty() && !plan.killedVars.empty()) {
      for (const llvm::Value *v : plan.killedVars) {
        if (key.contains(v))
          key = key.withoutVar(v);
      }
    }
    for (const auto &binding : plan.addedBindings)
      key = key.withBindingPreferring(binding.first, binding.second,
                                      maxKeyVars_, partitionVars_);

    if constexpr (partitioning_detail::HasQueryInterval<BaseDomainT>::value) {
      if (!partitionVars_.empty()) {
        for (const llvm::Value *pv : partitionVars_) {
          const Interval iv = BaseDomainT::queryInterval(nextState, pv);
          if (iv.isPoint() && iv.lo.has_value()) {
            key = key.withBindingPreferring(pv, *iv.lo, maxKeyVars_,
                                            partitionVars_);
          } else if (auto existing = key.get(pv)) {
            if (!partitioning_detail::intervalContains(iv, *existing))
              key = key.withoutVar(pv);
          }
        }
      }
    }
    return key;
  }

  const BaseDomainT &base_;
  std::size_t maxPartitions_ = kMaxPartitions;
  std::size_t maxKeyVars_ = kMaxKeyVars;
  bool autoPartition_ = true;
  std::set<const llvm::Value *> partitionVars_;
};

} // namespace plasma
} // namespace lotus
