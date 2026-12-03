//===-- Verification/Plasma/Domain/IntervalDomain.h
//--------------------------===//
//
// Interval domain for Plasma
//
// State: map from LLVM Value* to [lo, hi]. Join = interval hull, widen =
// standard. post(Edge): applies instruction-level transfer over the source
// block (sound over-approximation). Implementation in IntervalDomain.cpp.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Verification/Plasma/Support/BlockTransferPolicy.h"
#include "Verification/Plasma/Support/Transition.h"
#include "Verification/Plasma/Domain/Core/AbstractDomain.h"
#include "Verification/Plasma/Domain/Core/DomainTransform.h"
#include "Verification/Plasma/Domain/Primitives/IntervalValue.h"
#include "Verification/Plasma/Domain/Primitives/PointerAbstractValue.h"
#include "Verification/Plasma/Memory/HeapRegionOracle.h"
#include "Verification/Plasma/Memory/RegionMemoryMap.h"

namespace llvm {
class Module;
class raw_ostream;
} // namespace llvm
namespace lotus {
class AliasAnalysisWrapper;
} // namespace lotus
#include "llvm/ADT/DenseMap.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Value.h"

#include <algorithm>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <vector>

namespace lotus {
namespace plasma {

/// Interval state: map from Value* to Interval (registers) + optional region
/// memory (region -> Interval for Load/Store) + first-class pointer tracking.
class IntervalState {
public:
  using Map = llvm::DenseMap<const llvm::Value *, Interval>;
  using PointerMap = llvm::DenseMap<const llvm::Value *, PointerAbstractValue>;
  using RegionMap = RegionMemoryMap<Interval, IntervalRegionOps>;
  using PointerRegionMap =
      RegionMemoryMap<PointerAbstractValue, PointerRegionOps>;

  IntervalState() = default;
  explicit IntervalState(bool isBot) : isBottom_(isBot) {}

  bool isBottom() const { return isBottom_; }
  void setBottom(bool b) {
    isBottom_ = b;
    if (isBottom_) {
      intervals_.clear();
      memory_.clear();
      regionMemory_.clear();
      pointers_.clear();
      pointerRegionMemory_.clear();
      zeroInitRegions_.clear();
      foldedRecentRegions_.clear();
    }
  }

  std::optional<Interval> get(const llvm::Value *v) const {
    const auto &m = intervals_.read();
    auto it = m.find(v);
    if (it == m.end())
      return std::nullopt;
    return it->second;
  }
  void set(const llvm::Value *v, Interval i) {
    if (!v || isBottom_)
      return;
    if (i.isBottom()) {
      setBottom(true);
      return;
    }
    if (i.isTop()) {
      const auto &m = intervals_.read();
      if (m.find(v) == m.end())
        return;
      if (m.size() == 1) {
        intervals_.clear();
        return;
      }
      intervals_.write().erase(v);
    } else {
      const auto &m = intervals_.read();
      auto it = m.find(v);
      if (it != m.end() && it->second == i)
        return;
      intervals_.write()[v] = std::move(i);
    }
  }
  Map &intervalsWrite() { return intervals_.write(); }
  const Map &intervals() const { return intervals_.read(); }

  /// Region memory (allocas, globals). Used when alias analysis is set.
  std::optional<Interval> getMemory(const llvm::Value *region) const {
    const auto &m = memory_.read();
    auto it = m.find(region);
    if (it == m.end())
      return std::nullopt;
    return it->second;
  }
  void setMemory(const llvm::Value *region, Interval i) {
    if (!region || isBottom_)
      return;
    if (i.isBottom()) {
      setBottom(true);
      return;
    }
    if (i.isTop()) {
      const auto &m = memory_.read();
      if (m.find(region) == m.end())
        return;
      if (m.size() == 1) {
        memory_.clear();
        return;
      }
      memory_.write().erase(region);
    } else {
      const auto &m = memory_.read();
      auto it = m.find(region);
      if (it != m.end() && it->second == i)
        return;
      memory_.write()[region] = std::move(i);
    }
  }
  const Map &memory() const { return memory_.read(); }
  void clearMemory() { memory_.clear(); }

  RegionMap &regionMemory() { return regionMemory_.write(); }
  const RegionMap &regionMemory() const { return regionMemory_.read(); }
  PointerRegionMap &pointerRegionMemory() {
    return pointerRegionMemory_.write();
  }
  const PointerRegionMap &pointerRegionMemory() const {
    return pointerRegionMemory_.read();
  }
  std::optional<PointerAbstractValue> getPointer(const llvm::Value *v) const {
    const auto &m = pointers_.read();
    auto it = m.find(v);
    if (it == m.end())
      return std::nullopt;
    return it->second;
  }
  void setPointer(const llvm::Value *v, PointerAbstractValue p) {
    if (!v || isBottom_)
      return;
    if (p.isBottom()) {
      setBottom(true);
      return;
    }
    if (p.isTop()) {
      const auto &m = pointers_.read();
      if (m.find(v) == m.end())
        return;
      if (m.size() == 1) {
        pointers_.clear();
        return;
      }
      pointers_.write().erase(v);
    } else {
      const auto &m = pointers_.read();
      auto it = m.find(v);
      if (it != m.end() && it->second == p)
        return;
      pointers_.write()[v] = std::move(p);
    }
  }
  PointerMap &pointers() { return pointers_.write(); }
  const PointerMap &pointers() const { return pointers_.read(); }
  std::set<uint32_t> &zeroInitRegions() { return zeroInitRegions_.write(); }
  const std::set<uint32_t> &zeroInitRegions() const {
    return zeroInitRegions_.read();
  }
  std::set<uint32_t> &foldedRecentRegions() {
    return foldedRecentRegions_.write();
  }
  const std::set<uint32_t> &foldedRecentRegions() const {
    return foldedRecentRegions_.read();
  }
  void clearFoldedRecentRegions() { foldedRecentRegions_.clear(); }
  void clearRegionMemory() {
    regionMemory_.clear();
    pointerRegionMemory_.clear();
    zeroInitRegions_.clear();
  }
  void shareRegionStateFrom(const IntervalState &other) {
    regionMemory_ = other.regionMemory_;
    pointerRegionMemory_ = other.pointerRegionMemory_;
    zeroInitRegions_ = other.zeroInitRegions_;
  }
  void shareMemoryFrom(const IntervalState &other) { memory_ = other.memory_; }

  bool operator==(const IntervalState &o) const {
    if (isBottom_ != o.isBottom_)
      return false;
    if (isBottom_)
      return true;
    return intervals_ == o.intervals_ && memory_ == o.memory_ &&
           regionMemory_ == o.regionMemory_ && pointers_ == o.pointers_ &&
           pointerRegionMemory_ == o.pointerRegionMemory_ &&
           zeroInitRegions_ == o.zeroInitRegions_ &&
           foldedRecentRegions_ == o.foldedRecentRegions_;
  }

  /// Print the state to an output stream.
  void print(llvm::raw_ostream &out) const;

private:
  friend class IntervalDomain;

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
  CowStorage<Map> intervals_;
  CowStorage<Map> memory_;
  CowStorage<RegionMap> regionMemory_;
  CowStorage<PointerMap> pointers_;
  CowStorage<PointerRegionMap> pointerRegionMemory_;
  CowStorage<std::set<uint32_t>> zeroInitRegions_;
  CowStorage<std::set<uint32_t>> foldedRecentRegions_;
};

/// Interval domain implementing AbstractDomain<Transition, IntervalState>.
/// post(Edge) applies real block transfer (instruction semantics) for
/// soundness. When BlockTransferPolicy is set and marks a block as block-wise,
/// post(Edge) uses a fast havoc transfer for that block (less precise, faster).
class IntervalDomain final : public AbstractDomain<Transition, IntervalState> {
public:
  using State = IntervalState;
  static std::vector<const llvm::Value *> trackedVariables(const State &state) {
    std::vector<const llvm::Value *> result;
    for (const auto &entry : state.intervals())
      result.push_back(entry.first);
    return result;
  }

  IntervalDomain() = default;
  explicit IntervalDomain(const BlockTransferPolicy *policy)
      : blockTransferPolicy_(policy) {}
  /// When \p aliasAnalysis is non-null, Load/Store use region-based memory
  /// (IKOS/CLAM style).
  IntervalDomain(const BlockTransferPolicy *policy,
                 class lotus::AliasAnalysisWrapper *aliasAnalysis)
      : blockTransferPolicy_(policy), aliasAnalysis_(aliasAnalysis) {}
  IntervalDomain(const BlockTransferPolicy *policy,
                 class lotus::AliasAnalysisWrapper *aliasAnalysis,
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
  const HeapRegionOracle *resolveOracle(const llvm::Module *M) const;

  /// Apply transfer for all non-terminator instructions in \p bb (sound
  /// over-approximation). Implemented in IntervalDomain.cpp.
  State applyBlockTransfer(llvm::BasicBlock *bb, const State &in) const;
  State applyBlockTransfer(llvm::BasicBlock *bb, const State &in,
                           const llvm::Instruction *segmentStart,
                           const llvm::Instruction *stopBefore) const;
  /// Block-wise fast path: havoc all values defined in \p bb (sound, less
  /// precise).
  State applyBlockWiseHavoc(llvm::BasicBlock *bb, const State &in) const;
  State applyBlockWiseHavoc(llvm::BasicBlock *bb, const State &in,
                            const llvm::Instruction *segmentStart,
                            const llvm::Instruction *stopBefore) const;

  State top() const override { return State(false); }
  State bottom() const override {
    State s(true);
    return s;
  }
  bool isBottom(const State &s) const override { return s.isBottom(); }

  static bool intervalLeq(const Interval &ia, const Interval &ib) {
    if (ia.isBottom())
      return true;
    if (ib.isBottom())
      return false;
    if (ib.lo.has_value() && (!ia.lo.has_value() || *ia.lo < *ib.lo))
      return false;
    if (ib.hi.has_value() && (!ia.hi.has_value() || *ia.hi > *ib.hi))
      return false;
    return true;
  }

  bool leq(const State &a, const State &b) const override {
    if (a.isBottom())
      return true;
    if (b.isBottom())
      return false;
    if (!a.intervals_.sameBacking(b.intervals_)) {
      const State::Map &am = a.intervals();
      const State::Map &bm = b.intervals();
      if (am.size() < bm.size())
        return false;
      for (const auto &kv : bm) {
        auto it = am.find(kv.first);
        if (it == am.end() || !intervalLeq(it->second, kv.second))
          return false;
      }
    }
    if (!a.memory_.sameBacking(b.memory_)) {
      const State::Map &am = a.memory();
      const State::Map &bm = b.memory();
      if (am.size() < bm.size())
        return false;
      for (const auto &kv : bm) {
        auto it = am.find(kv.first);
        if (it == am.end() || !intervalLeq(it->second, kv.second))
          return false;
      }
    }
    if (!a.regionMemory_.sameBacking(b.regionMemory_) &&
        !a.regionMemory().leq(b.regionMemory()))
      return false;
    if (!a.pointerRegionMemory_.sameBacking(b.pointerRegionMemory_) &&
        !a.pointerRegionMemory().leq(b.pointerRegionMemory()))
      return false;
    if (!a.pointers_.sameBacking(b.pointers_)) {
      const State::PointerMap &ap = a.pointers();
      const State::PointerMap &bp = b.pointers();
      for (const auto &kv : bp) {
        if (kv.second.isTop())
          continue;
        auto it = ap.find(kv.first);
        if (it == ap.end() || !it->second.leq(kv.second))
          return false;
      }
    }
    if (!a.zeroInitRegions_.sameBacking(b.zeroInitRegions_)) {
      for (uint32_t z : b.zeroInitRegions()) {
        if (a.zeroInitRegions().count(z) == 0)
          return false;
      }
    }
    if (!a.foldedRecentRegions_.sameBacking(b.foldedRecentRegions_)) {
      for (uint32_t f : a.foldedRecentRegions()) {
        if (b.foldedRecentRegions().count(f) == 0)
          return false;
      }
    }
    return true;
  }

  State join(const State &a, const State &b) const override {
    if (a.isBottom())
      return b;
    if (b.isBottom())
      return a;
    if (a.intervals_.sameBacking(b.intervals_) &&
        a.memory_.sameBacking(b.memory_) &&
        a.regionMemory_.sameBacking(b.regionMemory_) &&
        a.pointers_.sameBacking(b.pointers_) &&
        a.pointerRegionMemory_.sameBacking(b.pointerRegionMemory_) &&
        a.zeroInitRegions_.sameBacking(b.zeroInitRegions_) &&
        a.foldedRecentRegions_.sameBacking(b.foldedRecentRegions_))
      return a;
    State r(false);
    // Absent key denotes top ([-inf, +inf]); join with top stays top (omitted).
    if (a.intervals_.sameBacking(b.intervals_)) {
      r.intervals_ = a.intervals_;
    } else if (!a.intervals_.empty() && !b.intervals_.empty()) {
      const State::Map &am = a.intervals();
      const State::Map &bm = b.intervals();
      const State::Map &smallM = (am.size() <= bm.size()) ? am : bm;
      const State::Map &largeM = (&smallM == &am) ? bm : am;
      State::Map *rm = nullptr;
      for (const auto &kv : smallM) {
        auto it = largeM.find(kv.first);
        if (it == largeM.end())
          continue;
        Interval j = kv.second.join(it->second);
        if (!j.isTop()) {
          if (!rm) {
            rm = &r.intervals_.write();
            rm->reserve(smallM.size());
          }
          rm->try_emplace(kv.first, std::move(j));
        }
      }
    }
    if (a.memory_.sameBacking(b.memory_)) {
      r.memory_ = a.memory_;
    } else if (!a.memory_.empty() && !b.memory_.empty()) {
      const State::Map &am = a.memory();
      const State::Map &bm = b.memory();
      const State::Map &smallM = (am.size() <= bm.size()) ? am : bm;
      const State::Map &largeM = (&smallM == &am) ? bm : am;
      State::Map *rm = nullptr;
      for (const auto &kv : smallM) {
        auto it = largeM.find(kv.first);
        if (it == largeM.end())
          continue;
        Interval j = kv.second.join(it->second);
        if (!j.isTop()) {
          if (!rm) {
            rm = &r.memory_.write();
            rm->reserve(smallM.size());
          }
          rm->try_emplace(kv.first, std::move(j));
        }
      }
    }
    if (a.regionMemory_.sameBacking(b.regionMemory_)) {
      r.regionMemory_ = a.regionMemory_;
    } else if (!a.regionMemory_.empty() && !b.regionMemory_.empty()) {
      r.regionMemory_ = a.regionMemory_;
      r.regionMemory().joinWith(b.regionMemory());
    }
    if (a.pointerRegionMemory_.sameBacking(b.pointerRegionMemory_)) {
      r.pointerRegionMemory_ = a.pointerRegionMemory_;
    } else if (!a.pointerRegionMemory_.empty() &&
               !b.pointerRegionMemory_.empty()) {
      r.pointerRegionMemory_ = a.pointerRegionMemory_;
      r.pointerRegionMemory().joinWith(b.pointerRegionMemory());
    }
    if (a.pointers_.sameBacking(b.pointers_)) {
      r.pointers_ = a.pointers_;
    } else if (!a.pointers_.empty() && !b.pointers_.empty()) {
      const State::PointerMap &ap = a.pointers();
      const State::PointerMap &bp = b.pointers();
      const State::PointerMap &smallP = (ap.size() <= bp.size()) ? ap : bp;
      const State::PointerMap &largeP = (&smallP == &ap) ? bp : ap;
      State::PointerMap *rp = nullptr;
      for (const auto &kv : smallP) {
        auto it = largeP.find(kv.first);
        if (it == largeP.end())
          continue;
        PointerAbstractValue j = kv.second.join(it->second);
        if (!j.isTop()) {
          if (!rp) {
            rp = &r.pointers_.write();
            rp->reserve(smallP.size());
          }
          rp->try_emplace(kv.first, std::move(j));
        }
      }
    }
    if (a.zeroInitRegions_.sameBacking(b.zeroInitRegions_)) {
      r.zeroInitRegions_ = a.zeroInitRegions_;
    } else if (!a.zeroInitRegions_.empty() && !b.zeroInitRegions_.empty()) {
      for (uint32_t z : a.zeroInitRegions()) {
        if (b.zeroInitRegions().count(z) != 0)
          r.zeroInitRegions().insert(z);
      }
    }
    if (a.foldedRecentRegions_.sameBacking(b.foldedRecentRegions_)) {
      r.foldedRecentRegions_ = a.foldedRecentRegions_;
    } else if (a.foldedRecentRegions_.empty()) {
      r.foldedRecentRegions_ = b.foldedRecentRegions_;
    } else if (b.foldedRecentRegions_.empty()) {
      r.foldedRecentRegions_ = a.foldedRecentRegions_;
    } else {
      r.foldedRecentRegions_ = a.foldedRecentRegions_;
      r.foldedRecentRegions().insert(b.foldedRecentRegions().begin(),
                                     b.foldedRecentRegions().end());
    }
    return r;
  }

  State widen(const State &previous, const State &next) const override {
    if (next.isBottom())
      return previous;
    if (previous.isBottom())
      return next;
    if (previous.intervals_.sameBacking(next.intervals_) &&
        previous.memory_.sameBacking(next.memory_) &&
        previous.regionMemory_.sameBacking(next.regionMemory_) &&
        previous.pointers_.sameBacking(next.pointers_) &&
        previous.pointerRegionMemory_.sameBacking(next.pointerRegionMemory_) &&
        previous.zeroInitRegions_.sameBacking(next.zeroInitRegions_) &&
        previous.foldedRecentRegions_.sameBacking(next.foldedRecentRegions_))
      return previous;
    State r(false);
    if (previous.intervals_.sameBacking(next.intervals_)) {
      r.intervals_ = previous.intervals_;
    } else if (!previous.intervals_.empty() && !next.intervals_.empty()) {
      const State::Map &pm = previous.intervals();
      const State::Map &nm = next.intervals();
      State::Map *rm = nullptr;
      if (pm.size() <= nm.size()) {
        for (const auto &kv : pm) {
          auto it = nm.find(kv.first);
          if (it == nm.end())
            continue;
          Interval w = kv.second.widen(it->second);
          if (!w.isTop()) {
            if (!rm) {
              rm = &r.intervals_.write();
              rm->reserve(pm.size());
            }
            rm->try_emplace(kv.first, std::move(w));
          }
        }
      } else {
        for (const auto &kv : nm) {
          auto it = pm.find(kv.first);
          if (it == pm.end())
            continue;
          Interval w = it->second.widen(kv.second);
          if (!w.isTop()) {
            if (!rm) {
              rm = &r.intervals_.write();
              rm->reserve(nm.size());
            }
            rm->try_emplace(kv.first, std::move(w));
          }
        }
      }
    }
    if (previous.memory_.sameBacking(next.memory_)) {
      r.memory_ = previous.memory_;
    } else if (!previous.memory_.empty() && !next.memory_.empty()) {
      const State::Map &pm = previous.memory();
      const State::Map &nm = next.memory();
      State::Map *rm = nullptr;
      for (const auto &kv : nm) {
        auto it = pm.find(kv.first);
        if (it == pm.end())
          continue;
        Interval w = it->second.widen(kv.second);
        if (!w.isTop()) {
          if (!rm) {
            rm = &r.memory_.write();
            rm->reserve(nm.size());
          }
          rm->try_emplace(kv.first, std::move(w));
        }
      }
    }
    if (previous.regionMemory_.sameBacking(next.regionMemory_)) {
      r.regionMemory_ = previous.regionMemory_;
    } else if (!previous.regionMemory_.empty() && !next.regionMemory_.empty()) {
      r.regionMemory_ = previous.regionMemory_;
      r.regionMemory().widenWith(next.regionMemory());
    }
    if (previous.pointerRegionMemory_.sameBacking(next.pointerRegionMemory_)) {
      r.pointerRegionMemory_ = previous.pointerRegionMemory_;
    } else if (!previous.pointerRegionMemory_.empty() &&
               !next.pointerRegionMemory_.empty()) {
      r.pointerRegionMemory_ = previous.pointerRegionMemory_;
      r.pointerRegionMemory().widenWith(next.pointerRegionMemory());
    }
    if (previous.pointers_.sameBacking(next.pointers_)) {
      r.pointers_ = previous.pointers_;
    } else if (!previous.pointers_.empty() && !next.pointers_.empty()) {
      const State::PointerMap &pp = previous.pointers();
      const State::PointerMap &np = next.pointers();
      State::PointerMap *rp = nullptr;
      if (pp.size() <= np.size()) {
        for (const auto &kv : pp) {
          auto it = np.find(kv.first);
          if (it == np.end())
            continue;
          PointerAbstractValue w = kv.second.widen(it->second);
          if (!w.isTop()) {
            if (!rp) {
              rp = &r.pointers_.write();
              rp->reserve(pp.size());
            }
            rp->try_emplace(kv.first, std::move(w));
          }
        }
      } else {
        for (const auto &kv : np) {
          auto it = pp.find(kv.first);
          if (it == pp.end())
            continue;
          PointerAbstractValue w = it->second.widen(kv.second);
          if (!w.isTop()) {
            if (!rp) {
              rp = &r.pointers_.write();
              rp->reserve(np.size());
            }
            rp->try_emplace(kv.first, std::move(w));
          }
        }
      }
    }
    if (previous.zeroInitRegions_.sameBacking(next.zeroInitRegions_)) {
      r.zeroInitRegions_ = previous.zeroInitRegions_;
    } else if (!previous.zeroInitRegions_.empty() &&
               !next.zeroInitRegions_.empty()) {
      for (uint32_t z : previous.zeroInitRegions()) {
        if (next.zeroInitRegions().count(z) != 0)
          r.zeroInitRegions().insert(z);
      }
    }
    if (previous.foldedRecentRegions_.sameBacking(next.foldedRecentRegions_)) {
      r.foldedRecentRegions_ = previous.foldedRecentRegions_;
    } else if (previous.foldedRecentRegions_.empty()) {
      r.foldedRecentRegions_ = next.foldedRecentRegions_;
    } else if (next.foldedRecentRegions_.empty()) {
      r.foldedRecentRegions_ = previous.foldedRecentRegions_;
    } else {
      r.foldedRecentRegions_ = previous.foldedRecentRegions_;
      r.foldedRecentRegions().insert(next.foldedRecentRegions().begin(),
                                     next.foldedRecentRegions().end());
    }
    return r;
  }

  State
  widenWithThresholds(const State &previous, const State &next,
                      const std::vector<int64_t> &thresholds) const override {
    if (next.isBottom())
      return previous;
    if (previous.isBottom())
      return next;
    if (thresholds.empty())
      return widen(previous, next);
    if (previous.intervals_.sameBacking(next.intervals_) &&
        previous.memory_.sameBacking(next.memory_) &&
        previous.regionMemory_.sameBacking(next.regionMemory_) &&
        previous.pointers_.sameBacking(next.pointers_) &&
        previous.pointerRegionMemory_.sameBacking(next.pointerRegionMemory_) &&
        previous.zeroInitRegions_.sameBacking(next.zeroInitRegions_) &&
        previous.foldedRecentRegions_.sameBacking(next.foldedRecentRegions_))
      return previous;
    State r(false);
    if (previous.intervals_.sameBacking(next.intervals_)) {
      r.intervals_ = previous.intervals_;
    } else if (!previous.intervals_.empty() && !next.intervals_.empty()) {
      for (const auto &kv : next.intervals()) {
        auto op = previous.get(kv.first);
        if (!op)
          continue;
        r.set(kv.first, op->widenWithThresholds(kv.second, thresholds));
      }
    }
    if (previous.memory_.sameBacking(next.memory_)) {
      r.memory_ = previous.memory_;
    } else if (!previous.memory_.empty() && !next.memory_.empty()) {
      for (const auto &kv : next.memory()) {
        auto op = previous.getMemory(kv.first);
        if (!op)
          continue;
        r.setMemory(kv.first, op->widenWithThresholds(kv.second, thresholds));
      }
    }
    if (previous.regionMemory_.sameBacking(next.regionMemory_)) {
      r.regionMemory_ = previous.regionMemory_;
    } else if (!previous.regionMemory_.empty() && !next.regionMemory_.empty()) {
      r.regionMemory_ = previous.regionMemory_;
      r.regionMemory().widenWithFn(next.regionMemory(),
                                   [&](const Interval &a, const Interval &b) {
                                     return a.widenWithThresholds(b, thresholds);
                                   });
    }
    if (previous.pointerRegionMemory_.sameBacking(next.pointerRegionMemory_)) {
      r.pointerRegionMemory_ = previous.pointerRegionMemory_;
    } else if (!previous.pointerRegionMemory_.empty() &&
               !next.pointerRegionMemory_.empty()) {
      r.pointerRegionMemory_ = previous.pointerRegionMemory_;
      r.pointerRegionMemory().widenWithFn(
          next.pointerRegionMemory(),
          [&](const PointerAbstractValue &a, const PointerAbstractValue &b) {
            return a.widenWithThresholds(b, thresholds);
          });
    }
    if (previous.pointers_.sameBacking(next.pointers_)) {
      r.pointers_ = previous.pointers_;
    } else if (!previous.pointers_.empty() && !next.pointers_.empty()) {
      for (const auto &kv : next.pointers()) {
        auto op = previous.getPointer(kv.first);
        if (!op)
          continue;
        r.setPointer(kv.first, op->widenWithThresholds(kv.second, thresholds));
      }
    }
    if (previous.zeroInitRegions_.sameBacking(next.zeroInitRegions_)) {
      r.zeroInitRegions_ = previous.zeroInitRegions_;
    } else if (!previous.zeroInitRegions_.empty() &&
               !next.zeroInitRegions_.empty()) {
      for (uint32_t z : previous.zeroInitRegions()) {
        if (next.zeroInitRegions().count(z) != 0)
          r.zeroInitRegions().insert(z);
      }
    }
    if (previous.foldedRecentRegions_.sameBacking(next.foldedRecentRegions_)) {
      r.foldedRecentRegions_ = previous.foldedRecentRegions_;
    } else if (previous.foldedRecentRegions_.empty()) {
      r.foldedRecentRegions_ = next.foldedRecentRegions_;
    } else if (next.foldedRecentRegions_.empty()) {
      r.foldedRecentRegions_ = previous.foldedRecentRegions_;
    } else {
      r.foldedRecentRegions_ = previous.foldedRecentRegions_;
      r.foldedRecentRegions().insert(next.foldedRecentRegions().begin(),
                                     next.foldedRecentRegions().end());
    }
    return r;
  }

  State narrow(const State &previous, const State &next) const override {
    if (previous.isBottom() || next.isBottom())
      return bottom();
    if (previous.intervals_.sameBacking(next.intervals_) &&
        previous.memory_.sameBacking(next.memory_) &&
        previous.regionMemory_.sameBacking(next.regionMemory_) &&
        previous.pointers_.sameBacking(next.pointers_) &&
        previous.pointerRegionMemory_.sameBacking(next.pointerRegionMemory_) &&
        previous.zeroInitRegions_.sameBacking(next.zeroInitRegions_) &&
        previous.foldedRecentRegions_.sameBacking(next.foldedRecentRegions_))
      return previous;
    State r(false);
    if (previous.intervals_.sameBacking(next.intervals_)) {
      r.intervals_ = previous.intervals_;
    } else if (previous.intervals_.empty()) {
      r.intervals_ = next.intervals_;
    } else if (next.intervals_.empty()) {
      r.intervals_ = previous.intervals_;
    } else {
      for (const auto &kv : previous.intervals()) {
        auto on = next.get(kv.first);
        Interval iv = on ? kv.second.narrow(*on) : kv.second;
        if (iv.isBottom())
          return bottom();
        r.set(kv.first, iv);
      }
      for (const auto &kv : next.intervals()) {
        if (!previous.get(kv.first).has_value())
          r.set(kv.first, kv.second);
      }
    }
    if (previous.memory_.sameBacking(next.memory_)) {
      r.memory_ = previous.memory_;
    } else if (previous.memory_.empty()) {
      r.memory_ = next.memory_;
    } else if (next.memory_.empty()) {
      r.memory_ = previous.memory_;
    } else {
      for (const auto &kv : previous.memory()) {
        auto on = next.getMemory(kv.first);
        Interval iv = on ? kv.second.narrow(*on) : kv.second;
        if (iv.isBottom())
          return bottom();
        r.setMemory(kv.first, iv);
      }
      for (const auto &kv : next.memory()) {
        if (!previous.getMemory(kv.first).has_value())
          r.setMemory(kv.first, kv.second);
      }
    }
    bool hitBottom = false;
    if (previous.regionMemory_.sameBacking(next.regionMemory_)) {
      r.regionMemory_ = previous.regionMemory_;
    } else if (previous.regionMemory_.empty()) {
      r.regionMemory_ = next.regionMemory_;
    } else if (next.regionMemory_.empty()) {
      r.regionMemory_ = previous.regionMemory_;
    } else {
      r.regionMemory_ = previous.regionMemory_;
      r.regionMemory().narrowWithFn(next.regionMemory(),
                                    [&](const Interval &a, const Interval &b) {
                                      Interval n = a.narrow(b);
                                      if (n.isBottom())
                                        hitBottom = true;
                                      return n;
                                    });
      if (hitBottom)
        return bottom();
    }
    if (previous.pointerRegionMemory_.sameBacking(next.pointerRegionMemory_)) {
      r.pointerRegionMemory_ = previous.pointerRegionMemory_;
    } else if (previous.pointerRegionMemory_.empty()) {
      r.pointerRegionMemory_ = next.pointerRegionMemory_;
    } else if (next.pointerRegionMemory_.empty()) {
      r.pointerRegionMemory_ = previous.pointerRegionMemory_;
    } else {
      r.pointerRegionMemory_ = previous.pointerRegionMemory_;
      r.pointerRegionMemory().narrowWithFn(
          next.pointerRegionMemory(),
          [&](const PointerAbstractValue &a, const PointerAbstractValue &b) {
            PointerAbstractValue n = a.narrow(b);
            if (n.isBottom())
              hitBottom = true;
            return n;
          });
      if (hitBottom)
        return bottom();
    }
    if (previous.pointers_.sameBacking(next.pointers_)) {
      r.pointers_ = previous.pointers_;
    } else if (previous.pointers_.empty()) {
      r.pointers_ = next.pointers_;
    } else if (next.pointers_.empty()) {
      r.pointers_ = previous.pointers_;
    } else {
      for (const auto &kv : previous.pointers()) {
        auto on = next.getPointer(kv.first);
        PointerAbstractValue pv = on ? kv.second.narrow(*on) : kv.second;
        if (pv.isBottom())
          return bottom();
        r.setPointer(kv.first, pv);
      }
      for (const auto &kv : next.pointers()) {
        if (!previous.getPointer(kv.first).has_value())
          r.setPointer(kv.first, kv.second);
      }
    }
    if (previous.zeroInitRegions_.sameBacking(next.zeroInitRegions_)) {
      r.zeroInitRegions_ = previous.zeroInitRegions_;
    } else if (previous.zeroInitRegions_.empty()) {
      r.zeroInitRegions_ = next.zeroInitRegions_;
    } else if (next.zeroInitRegions_.empty()) {
      r.zeroInitRegions_ = previous.zeroInitRegions_;
    } else {
      r.zeroInitRegions_ = previous.zeroInitRegions_;
      r.zeroInitRegions().insert(next.zeroInitRegions().begin(),
                                 next.zeroInitRegions().end());
    }
    if (previous.foldedRecentRegions_.sameBacking(next.foldedRecentRegions_)) {
      r.foldedRecentRegions_ = previous.foldedRecentRegions_;
    } else if (previous.foldedRecentRegions_.empty()) {
      r.foldedRecentRegions_ = next.foldedRecentRegions_;
    } else if (next.foldedRecentRegions_.empty()) {
      r.foldedRecentRegions_ = previous.foldedRecentRegions_;
    } else {
      r.foldedRecentRegions_ = previous.foldedRecentRegions_;
      r.foldedRecentRegions().insert(next.foldedRecentRegions().begin(),
                                     next.foldedRecentRegions().end());
    }
    return r;
  }

  State
  narrowWithThresholds(const State &previous, const State &next,
                       const std::vector<int64_t> &thresholds) const override {
    if (thresholds.empty())
      return narrow(previous, next);
    if (previous.isBottom() || next.isBottom())
      return bottom();
    if (previous.intervals_.sameBacking(next.intervals_) &&
        previous.memory_.sameBacking(next.memory_) &&
        previous.regionMemory_.sameBacking(next.regionMemory_) &&
        previous.pointers_.sameBacking(next.pointers_) &&
        previous.pointerRegionMemory_.sameBacking(next.pointerRegionMemory_) &&
        previous.zeroInitRegions_.sameBacking(next.zeroInitRegions_) &&
        previous.foldedRecentRegions_.sameBacking(next.foldedRecentRegions_))
      return previous;
    State r(false);
    if (previous.intervals_.sameBacking(next.intervals_)) {
      r.intervals_ = previous.intervals_;
    } else if (previous.intervals_.empty()) {
      r.intervals_ = next.intervals_;
    } else if (next.intervals_.empty()) {
      r.intervals_ = previous.intervals_;
    } else {
      for (const auto &kv : previous.intervals()) {
        auto on = next.get(kv.first);
        Interval iv =
            on ? kv.second.narrowWithThresholds(*on, thresholds) : kv.second;
        if (iv.isBottom())
          return bottom();
        r.set(kv.first, iv);
      }
      for (const auto &kv : next.intervals()) {
        if (!previous.get(kv.first).has_value())
          r.set(kv.first, kv.second);
      }
    }
    if (previous.memory_.sameBacking(next.memory_)) {
      r.memory_ = previous.memory_;
    } else if (previous.memory_.empty()) {
      r.memory_ = next.memory_;
    } else if (next.memory_.empty()) {
      r.memory_ = previous.memory_;
    } else {
      for (const auto &kv : previous.memory()) {
        auto on = next.getMemory(kv.first);
        Interval iv =
            on ? kv.second.narrowWithThresholds(*on, thresholds) : kv.second;
        if (iv.isBottom())
          return bottom();
        r.setMemory(kv.first, iv);
      }
      for (const auto &kv : next.memory()) {
        if (!previous.getMemory(kv.first).has_value())
          r.setMemory(kv.first, kv.second);
      }
    }
    bool hitBottom = false;
    if (previous.regionMemory_.sameBacking(next.regionMemory_)) {
      r.regionMemory_ = previous.regionMemory_;
    } else if (previous.regionMemory_.empty()) {
      r.regionMemory_ = next.regionMemory_;
    } else if (next.regionMemory_.empty()) {
      r.regionMemory_ = previous.regionMemory_;
    } else {
      r.regionMemory_ = previous.regionMemory_;
      r.regionMemory().narrowWithFn(
          next.regionMemory(), [&](const Interval &a, const Interval &b) {
            Interval n = a.narrowWithThresholds(b, thresholds);
            if (n.isBottom())
              hitBottom = true;
            return n;
          });
      if (hitBottom)
        return bottom();
    }
    if (previous.pointerRegionMemory_.sameBacking(next.pointerRegionMemory_)) {
      r.pointerRegionMemory_ = previous.pointerRegionMemory_;
    } else if (previous.pointerRegionMemory_.empty()) {
      r.pointerRegionMemory_ = next.pointerRegionMemory_;
    } else if (next.pointerRegionMemory_.empty()) {
      r.pointerRegionMemory_ = previous.pointerRegionMemory_;
    } else {
      r.pointerRegionMemory_ = previous.pointerRegionMemory_;
      r.pointerRegionMemory().narrowWithFn(
          next.pointerRegionMemory(),
          [&](const PointerAbstractValue &a, const PointerAbstractValue &b) {
            PointerAbstractValue n = a.narrow(b);
            if (n.isBottom())
              hitBottom = true;
            return n;
          });
      if (hitBottom)
        return bottom();
    }
    if (previous.pointers_.sameBacking(next.pointers_)) {
      r.pointers_ = previous.pointers_;
    } else if (previous.pointers_.empty()) {
      r.pointers_ = next.pointers_;
    } else if (next.pointers_.empty()) {
      r.pointers_ = previous.pointers_;
    } else {
      for (const auto &kv : previous.pointers()) {
        auto on = next.getPointer(kv.first);
        PointerAbstractValue pv = on ? kv.second.narrow(*on) : kv.second;
        if (pv.isBottom())
          return bottom();
        r.setPointer(kv.first, pv);
      }
      for (const auto &kv : next.pointers()) {
        if (!previous.getPointer(kv.first).has_value())
          r.setPointer(kv.first, kv.second);
      }
    }
    if (previous.zeroInitRegions_.sameBacking(next.zeroInitRegions_)) {
      r.zeroInitRegions_ = previous.zeroInitRegions_;
    } else if (previous.zeroInitRegions_.empty()) {
      r.zeroInitRegions_ = next.zeroInitRegions_;
    } else if (next.zeroInitRegions_.empty()) {
      r.zeroInitRegions_ = previous.zeroInitRegions_;
    } else {
      r.zeroInitRegions_ = previous.zeroInitRegions_;
      r.zeroInitRegions().insert(next.zeroInitRegions().begin(),
                                 next.zeroInitRegions().end());
    }
    if (previous.foldedRecentRegions_.sameBacking(next.foldedRecentRegions_)) {
      r.foldedRecentRegions_ = previous.foldedRecentRegions_;
    } else if (previous.foldedRecentRegions_.empty()) {
      r.foldedRecentRegions_ = next.foldedRecentRegions_;
    } else if (next.foldedRecentRegions_.empty()) {
      r.foldedRecentRegions_ = previous.foldedRecentRegions_;
    } else {
      r.foldedRecentRegions_ = previous.foldedRecentRegions_;
      r.foldedRecentRegions().insert(next.foldedRecentRegions().begin(),
                                     next.foldedRecentRegions().end());
    }
    return r;
  }

  bool supportsNarrowing() const override { return true; }
  State meet(const State &a, const State &b) const override {
    return narrow(a, b);
  }
  bool supportsMeet() const override { return true; }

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
  static void refineInterval(State &state, const llvm::Value *v,
                             const Interval &iv) {
    Interval refined = queryInterval(state, v).intersect(iv);
    if (refined.isBottom())
      state.setBottom(true);
    else if (v && !llvm::isa<llvm::Constant>(v))
      state.set(v, refined);
  }

  State post(const Transition &t, const State &in) const override;
  bool supportsBackwardPost() const override { return true; }
  State backwardPost(const Transition &t, const State &preInvariant,
                     const State &postState) const override;
  State postCall(const Transition &t, const State &callerState) const override;
  State postReturn(const Transition &t, const State &callerState,
                   const State &calleeSummary) const override;

  State postCall(const State &callerState) const override {
    return callerState;
  }
  State postReturn(const State &callerState,
                   const State &calleeSummary) const override {
    return join(callerState, calleeSummary);
  }

  /// Query the sound interval for \p v in \p state (evaluating constants
  /// cleanly).
  static Interval queryInterval(const State &state, const llvm::Value *v);

  /// Query abstract pointer (bases, nullability, offset, allocBytes) for \p v.
  static PointerAbstractValue
  queryPointer(const State &state, const llvm::Value *v,
               const HeapRegionOracle *oracle = nullptr);

  /// Narrow \p in by assuming \p condition evaluates to \p truthy.
  State assumeCondition(const State &in, const llvm::Value *condition,
                        bool truthy = true) const;

private:
  const BlockTransferPolicy *blockTransferPolicy_ = nullptr;
  lotus::AliasAnalysisWrapper *aliasAnalysis_ = nullptr;
  const HeapRegionOracle *oracle_ = nullptr;
  mutable std::shared_ptr<const HeapRegionOracle> ownedOracle_;
  mutable const llvm::Module *ownedOracleModule_ = nullptr;
};

} // namespace plasma
} // namespace lotus
