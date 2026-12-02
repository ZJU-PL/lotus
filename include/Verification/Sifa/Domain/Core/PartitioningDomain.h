//===-- Verification/Sifa/Domain/Core/PartitioningDomain.h ----------------===//
//
// Header-only C++17 trace/flag partitioning functor
// `lotus::sifa::PartitioningDomain<LabelT, BaseDomainT>` modeled on IKOS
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

#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Value.h"
#include "llvm/Support/Casting.h"
#include "llvm/Support/raw_ostream.h"

#include "Verification/Sifa/Cfg/Transition.h"
#include "Verification/Sifa/Domain/Core/AbstractDomain.h"
#include "Verification/Sifa/Domain/Primitives/IntervalValue.h"
#include "Verification/Sifa/Domain/Primitives/PointerAbstractValue.h"
#include "Verification/Sifa/HeapRegionOracle.h"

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
namespace sifa {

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

  static constexpr std::size_t kDefaultMaxVars = 4;

  /// Strictly sorted by `first` with unique `first` pointers.
  std::vector<Entry> bindings;

  PartitionKey() = default;
  explicit PartitionKey(std::vector<Entry> entries)
      : bindings(std::move(entries)) {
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
    auto it = std::lower_bound(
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
    auto it = std::lower_bound(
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

  PartitionKey withoutVar(const llvm::Value *v) const {
    if (!v || bindings.empty())
      return *this;
    auto it = std::lower_bound(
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

  static constexpr std::size_t kMaxPartitions = 16;
  static constexpr std::size_t kMaxKeyVars = PartitionKey::kDefaultMaxVars;

  explicit PartitioningDomain(const BaseDomainT &base,
                              std::size_t maxPartitions = kMaxPartitions,
                              bool autoPartition = true)
      : base_(base), maxPartitions_(std::max<std::size_t>(1, maxPartitions)),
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
    if (isBottom(a))
      return true;
    if (isBottom(b))
      return false;
    for (const auto &pa : a.partitions()) {
      if (base_.isBottom(pa.second))
        continue;
      BaseState covered = base_.bottom();
      for (const auto &pb : b.partitions()) {
        if (base_.isBottom(pb.second))
          continue;
        if (pa.first.isMoreSpecificThan(pb.first))
          covered = base_.join(covered, pb.second);
      }
      if (!base_.leq(pa.second, covered))
        return false;
    }
    return true;
  }

  State join(const State &a, const State &b) const override {
    if (isBottom(a))
      return normalize(b);
    if (isBottom(b))
      return normalize(a);
    State out = normalize(a);
    for (const auto &kv : b.partitions()) {
      if (base_.isBottom(kv.second))
        continue;
      insertOrJoin(out, kv.first, kv.second);
    }
    out.setWidenedCollapsed(false);
    return coalesceToCap(std::move(out));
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
    for (const auto &kv : in.partitions()) {
      if (base_.isBottom(kv.second))
        continue;
      BaseState nextState = base_.post(t, kv.second);
      if (base_.isBottom(nextState))
        continue;
      PartitionKey nextKey = updateKeyForTransition(t, kv.first, nextState);
      insertOrJoin(out, nextKey, std::move(nextState));
    }
    return coalesceToCap(std::move(out));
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
        if (t.callee) {
          projectedKey = projectedKey.eraseIf([&](const llvm::Value *v) {
            return partitioning_detail::isFunctionLocalValue(t.callee, v);
          });
        }
      }
      insertOrJoin(out, projectedKey, std::move(calleeIn));
    }
    return coalesceToCap(std::move(out));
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
    return coalesceToCap(std::move(out));
  }

  State postReturn(const Label &t, const State &callerState,
                   const State &calleeSummary) const override {
    if (isBottom(callerState) || isBottom(calleeSummary))
      return bottom();
    const BaseState collapsedSummary = collapse(calleeSummary);
    State out;
    for (const auto &ck : callerState.partitions()) {
      if (base_.isBottom(ck.second))
        continue;
      bool matchedAny = false;
      for (const auto &sk : calleeSummary.partitions()) {
        if (base_.isBottom(sk.second))
          continue;
        PartitionKey cleanCalleeKey = sk.first;
        if constexpr (std::is_same_v<LabelT, Transition>) {
          if (t.callee) {
            cleanCalleeKey = cleanCalleeKey.eraseIf([&](const llvm::Value *v) {
              return partitioning_detail::isFunctionLocalValue(t.callee, v);
            });
          }
        }
        if (!ck.first.isCompatibleWith(cleanCalleeKey))
          continue;
        matchedAny = true;
        BaseState retState = base_.postReturn(t, ck.second, sk.second);
        if (base_.isBottom(retState))
          continue;
        PartitionKey mergedKey =
            ck.first.mergeCompatible(cleanCalleeKey, maxKeyVars_);
        insertOrJoin(out, mergedKey, std::move(retState));
      }
      if (!matchedAny) {
        BaseState retState = base_.postReturn(t, ck.second, collapsedSummary);
        if (!base_.isBottom(retState))
          insertOrJoin(out, ck.first, std::move(retState));
      }
    }
    return coalesceToCap(std::move(out));
  }

  State postReturn(const State &callerState,
                   const State &calleeSummary) const override {
    if (isBottom(callerState) || isBottom(calleeSummary))
      return bottom();
    const BaseState collapsedSummary = collapse(calleeSummary);
    State out;
    for (const auto &ck : callerState.partitions()) {
      if (base_.isBottom(ck.second))
        continue;
      bool matchedAny = false;
      for (const auto &sk : calleeSummary.partitions()) {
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
          nextKey = nextKey.withBinding(condition, val, maxKeyVars_);
        }
      }
      insertOrJoin(out, nextKey, std::move(next));
    }
    return coalesceToCap(std::move(out));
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
    auto it = out.partitions().find(key);
    if (it == out.partitions().end())
      out.partitions().emplace(key, std::move(state));
    else
      it->second = base_.join(it->second, state);
  }

  State normalize(const State &s) const {
    State out;
    out.setWidenedCollapsed(s.isWidenedCollapsed());
    for (const auto &kv : s.partitions()) {
      if (!base_.isBottom(kv.second))
        out.partitions().emplace(kv.first, kv.second);
    }
    return out;
  }

  /// Coalesce partitions until `size <= maxPartitions_`.
  /// Merging `(k1, s1)` and `(k2, s2)` under `k1.commonBindings(k2)` with
  /// `base_.join(s1, s2)` preserves soundness (`k1, k2` are both more specific
  /// than `k1.commonBindings(k2)`).
  State coalesceToCap(State s) const {
    while (s.partitions().size() > maxPartitions_) {
      auto &parts = s.partitions();
      // Prefer merging a pair sharing the longest common key prefix to
      // minimize precision loss; ties break by oldest/smallest keys.
      auto bestA = parts.begin();
      auto bestB = std::next(bestA);
      std::size_t bestCommon = bestA->first.commonBindings(bestB->first).size();

      for (auto itA = parts.begin(); itA != parts.end(); ++itA) {
        for (auto itB = std::next(itA); itB != parts.end(); ++itB) {
          const std::size_t c = itA->first.commonBindings(itB->first).size();
          if (c > bestCommon) {
            bestCommon = c;
            bestA = itA;
            bestB = itB;
          }
        }
      }

      PartitionKey mergedKey = bestA->first.commonBindings(bestB->first);
      BaseState mergedState = base_.join(bestA->second, bestB->second);
      parts.erase(bestB);
      parts.erase(bestA);
      insertOrJoin(s, mergedKey, std::move(mergedState));
    }
    return s;
  }

  template <typename WidenFn>
  State widenImpl(const State &prev, const State &next,
                  WidenFn &&widenFn) const {
    if (isBottom(prev))
      return normalize(next);
    if (isBottom(next))
      return normalize(prev);

    const State pNorm = normalize(prev);
    const State nNorm = normalize(next);

    // Once collapsed by widening, stay collapsed so widening is guaranteed to
    // converge in finitely many steps (no split/collapse oscillation).
    if (pNorm.isWidenedCollapsed()) {
      BaseState w = widenFn(collapse(pNorm), collapse(nNorm));
      State out = lift(std::move(w), PartitionKey::emptyKey());
      out.setWidenedCollapsed(true);
      return out;
    }

    // Count distinct keys across prev and next.
    std::set<PartitionKey> allKeys;
    for (const auto &kv : pNorm.partitions())
      allKeys.insert(kv.first);
    for (const auto &kv : nNorm.partitions())
      allKeys.insert(kv.first);

    if (allKeys.size() > maxPartitions_) {
      BaseState w = widenFn(collapse(pNorm), collapse(nNorm));
      State out = lift(std::move(w), PartitionKey::emptyKey());
      out.setWidenedCollapsed(true);
      return out;
    }

    State out;
    for (const PartitionKey &k : allKeys) {
      auto itP = pNorm.partitions().find(k);
      auto itN = nNorm.partitions().find(k);
      if (itP != pNorm.partitions().end() && itN != nNorm.partitions().end()) {
        insertOrJoin(out, k, widenFn(itP->second, itN->second));
      } else if (itP != pNorm.partitions().end()) {
        insertOrJoin(out, k, itP->second);
      } else {
        insertOrJoin(out, k, itN->second);
      }
    }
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

  PartitionKey updateKeyForTransition(const Label &t,
                                      const PartitionKey &inKey,
                                      const BaseState &nextState) const {
    PartitionKey key = inKey;
    if constexpr (std::is_same_v<LabelT, Transition>) {
      if (t.kind != TransitionKind::Edge || !t.source)
        return key;

      // Drop stale bindings for SSA definitions re-executed in this segment
      // (e.g., across loop backedges) or incoming PHIs at t.target.
      if (!key.empty()) {
        auto it =
            t.segmentStart ? t.segmentStart->getIterator() : t.source->begin();
        while (it != t.source->end() && llvm::isa<llvm::PHINode>(&*it))
          ++it;
        for (; it != t.source->end(); ++it) {
          const llvm::Instruction &I = *it;
          if (&I == t.stopBefore || I.isTerminator())
            break;
          if (key.contains(&I))
            key = key.withoutVar(&I);
        }
        if (t.target && t.landsAtBlockEntry()) {
          for (const llvm::Instruction &I : *t.target) {
            if (!llvm::isa<llvm::PHINode>(&I))
              break;
            if (key.contains(&I))
              key = key.withoutVar(&I);
          }
        }
      }

      // Tag branch guards and switch discriminants on terminator edges.
      if (t.stopBefore == nullptr && t.landsAtBlockEntry()) {
        const llvm::Instruction *term = t.source->getTerminator();
        if (const auto *br = llvm::dyn_cast_or_null<llvm::BranchInst>(term)) {
          if (br->isConditional() &&
              br->getSuccessor(0) != br->getSuccessor(1)) {
            const llvm::Value *cond = br->getCondition();
            const int64_t branchVal = (br->getSuccessor(0) == t.target) ? 1 : 0;
            if (shouldPartitionOn(cond, /*isBoolGuard=*/true))
              key = key.withBinding(cond, branchVal, maxKeyVars_);

            // Also recognize `icmp eq/ne %flag, C` patterns for flag variables.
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
                    key = key.withBinding(var, cVal, maxKeyVars_);
                  } else if (pred == llvm::CmpInst::ICMP_NE && cVal == 0 &&
                             var->getType()->isIntegerTy(1) &&
                             shouldPartitionOn(var, /*isBoolGuard=*/true)) {
                    key = key.withBinding(var, 1, maxKeyVars_);
                  }
                }
              }
            }
          }
        } else if (const auto *sw =
                       llvm::dyn_cast_or_null<llvm::SwitchInst>(term)) {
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
              key = key.withBinding(disc, *uniqueVal, maxKeyVars_);
          }
        }
      }

      // Synchronize explicit partition variables with singleton base intervals.
      if constexpr (partitioning_detail::HasQueryInterval<BaseDomainT>::value) {
        for (const llvm::Value *pv : partitionVars_) {
          const Interval iv = BaseDomainT::queryInterval(nextState, pv);
          if (iv.isPoint() && iv.lo.has_value()) {
            key = key.withBinding(pv, *iv.lo, maxKeyVars_);
          } else if (auto existing = key.get(pv)) {
            if (!partitioning_detail::intervalContains(iv, *existing))
              key = key.withoutVar(pv);
          }
        }
      }
    } else {
      (void)t;
      (void)nextState;
    }
    return key;
  }

  const BaseDomainT &base_;
  std::size_t maxPartitions_ = kMaxPartitions;
  std::size_t maxKeyVars_ = kMaxKeyVars;
  bool autoPartition_ = true;
  std::set<const llvm::Value *> partitionVars_;
};

} // namespace sifa
} // namespace lotus
