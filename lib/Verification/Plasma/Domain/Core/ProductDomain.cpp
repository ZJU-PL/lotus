//===-- Verification/Plasma/Domain/Core/ProductDomain.cpp -------------------===//
//
// Out-of-line implementations and explicit instantiations for
// ReducedNumericCongruenceDomain<NumDomainT>.
//
//===----------------------------------------------------------------------===//

#include "Verification/Plasma/Domain/Core/ProductDomain.h"

#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/Hashing.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallSet.h"
#include "llvm/ADT/SmallVector.h"

#include <deque>

namespace lotus {
namespace plasma {

namespace {

template <typename ItemT> struct ReductionItemDenseInfo {
  static inline ItemT getEmptyKey() {
    ItemT k;
    k.kind = static_cast<typename ItemT::Kind>(-1);
    return k;
  }
  static inline ItemT getTombstoneKey() {
    ItemT k;
    k.kind = static_cast<typename ItemT::Kind>(-2);
    return k;
  }
  static unsigned getHashValue(const ItemT &item) {
    if (item.kind == ItemT::Scalar)
      return llvm::hash_combine(static_cast<int>(item.kind), item.variable);
    return llvm::hash_combine(static_cast<int>(item.kind), item.key.regionId,
                              item.key.offset, item.key.size,
                              item.key.isSummary);
  }
  static bool isEqual(const ItemT &lhs, const ItemT &rhs) {
    return lhs == rhs;
  }
};

} // namespace

template <typename NumDomainT>
typename ReducedNumericCongruenceDomain<NumDomainT>::State
ReducedNumericCongruenceDomain<NumDomainT>::post(const Transition &t, const State &in) const {
  if (isBottom(in))
    return bottom();
  State out = reduce(in);
  if (isBottom(out))
    return bottom();
  if (t.kind != TransitionKind::Edge || !t.source)
    return reduce({numDom_.post(t, out.first), congDom_.post(t, out.second)});

  auto collectChangedMemorySeeds = [&](const State &before, const State &after,
                                       std::vector<ReductionItem> &seeds) {
    auto diffMap = [&](const auto &oldMap, const auto &newMap) {
      for (const auto &entry : newMap.entries()) {
        auto it = oldMap.entries().find(entry.first);
        if (it == oldMap.entries().end() || !(it->second == entry.second))
          seeds.push_back(ReductionItem::cell(entry.first));
      }
      for (const auto &entry : newMap.smashedEntries()) {
        const auto oldVal =
            oldMap.lookupSmashed(entry.first, entry.second.elemBytes);
        if (!(oldVal == entry.second.val))
          seeds.push_back(
              ReductionItem::summary(entry.first, entry.second.elemBytes));
      }
    };
    diffMap(before.first.regionMemory(), after.first.regionMemory());
    diffMap(before.second.regionMemory(), after.second.regionMemory());
    if constexpr (std::is_same<NumState, OctagonState>::value ||
                  std::is_same<NumState, ZoneState>::value) {
      for (const auto &kv : after.first.regionToIndex()) {
        if (!before.first.regionToIndex().count(kv.first) ||
            !(NumDomainT::queryRegionMemory(before.first, kv.first) ==
              NumDomainT::queryRegionMemory(after.first, kv.first))) {
          seeds.push_back(ReductionItem::cell(kv.first));
        }
      }
    }
  };

  auto collectEdgeConditionSeeds =
      [&](const llvm::Value *expr, std::vector<ReductionItem> &outSeeds,
          llvm::SmallPtrSetImpl<const llvm::Value *> &seen, unsigned depth,
          auto &self) -> void {
    if (!expr || depth > 8 || llvm::isa<llvm::Constant>(expr))
      return;
    if (!seen.insert(expr).second)
      return;
    if (expr->getType()->isIntegerTy())
      outSeeds.push_back(ReductionItem::scalar(expr));
    if (const auto *I = llvm::dyn_cast<llvm::Instruction>(expr)) {
      if (llvm::isa<llvm::ICmpInst>(I) || llvm::isa<llvm::BinaryOperator>(I) ||
          llvm::isa<llvm::CastInst>(I) || llvm::isa<llvm::SelectInst>(I)) {
        for (const llvm::Value *op : I->operands())
          self(op, outSeeds, seen, depth + 1, self);
      }
    }
  };

  std::vector<ReductionItem> seeds;
  auto it =
      t.segmentStart ? t.segmentStart->getIterator() : t.source->begin();
  for (; it != t.source->end() && &*it != t.stopBefore && !it->isTerminator();
       ++it) {
    if (llvm::isa<llvm::PHINode>(*it))
      continue;
    const llvm::Instruction &I = *it;
    Transition step = t;
    step.segmentStart = &I;
    step.stopBefore = I.getNextNode();
    step.target = nullptr;
    State next{numDom_.post(step, out.first), congDom_.post(step, out.second)};
    if (isBottom(next))
      return bottom();
    if (llvm::isa<llvm::CallBase>(I) && I.mayWriteToMemory()) {
      out = reduce(std::move(next));
    } else {
      seeds.clear();
      if (I.getType()->isIntegerTy())
        seeds.push_back(ReductionItem::scalar(&I));
      for (const llvm::Use &U : I.operands()) {
        const llvm::Value *op = U.get();
        if (op && op->getType()->isIntegerTy() && !llvm::isa<llvm::Constant>(op))
          seeds.push_back(ReductionItem::scalar(op));
      }
      if (I.mayWriteToMemory())
        collectChangedMemorySeeds(out, next, seeds);
      out = seeds.empty()
                ? std::move(next)
                : reduceWithStatus(std::move(next), kDefaultReductionBudget,
                                   &seeds)
                      .state;
    }
    if (isBottom(out))
      return bottom();
  }
  if (!t.stopBefore && it != t.source->end()) {
    Transition edge = t;
    edge.segmentStart = &*it;
    State next{numDom_.post(edge, out.first), congDom_.post(edge, out.second)};
    if (isBottom(next))
      return bottom();
    if (t.landsAtBlockEntry()) {
      seeds.clear();
      llvm::SmallPtrSet<const llvm::Value *, 16> seen;
      const llvm::Instruction *term = t.source->getTerminator();
      if (const auto *br = llvm::dyn_cast_or_null<llvm::BranchInst>(term);
          br && br->isConditional() &&
          br->getSuccessor(0) != br->getSuccessor(1)) {
        collectEdgeConditionSeeds(br->getCondition(), seeds, seen, 0,
                                  collectEdgeConditionSeeds);
      } else if (const auto *sw = llvm::dyn_cast_or_null<llvm::SwitchInst>(term)) {
        if (const llvm::Value *cond = sw->getCondition()) {
          if (cond->getType()->isIntegerTy())
            seeds.push_back(ReductionItem::scalar(cond));
        }
      }
      if (t.target) {
        for (const llvm::Instruction &PI : *t.target) {
          if (!llvm::isa<llvm::PHINode>(&PI))
            break;
          if (PI.getType()->isIntegerTy())
            seeds.push_back(ReductionItem::scalar(&PI));
        }
      } else if (t.targetOrdinal == 0) {
        const llvm::Function &F = *t.source->getParent();
        if (!F.empty()) {
          if (const auto *ret = llvm::dyn_cast_or_null<llvm::ReturnInst>(term);
              ret && ret->getNumOperands() > 0 &&
              ret->getReturnValue()->getType()->isIntegerTy()) {
            seeds.push_back(ReductionItem::scalar(&F.getEntryBlock()));
          }
        }
      }
      out = seeds.empty()
                ? std::move(next)
                : reduceWithStatus(std::move(next), kDefaultReductionBudget,
                                   &seeds)
                      .state;
    } else {
      out = reduce(std::move(next));
    }
  }
  return out;
}

template <typename NumDomainT>
typename ReducedNumericCongruenceDomain<NumDomainT>::ReductionResult
ReducedNumericCongruenceDomain<NumDomainT>::reduceWithStatus(
    State s, std::size_t maxSteps,
    const std::vector<ReductionItem> *seeds) const {
  if (isBottom(s))
    return {bottom(), ReductionStatus::Bottom, 0};
  const bool seeded = (seeds != nullptr);
  using ItemSet =
      llvm::DenseSet<ReductionItem, ReductionItemDenseInfo<ReductionItem>>;
  ItemSet known, pending;
  llvm::SmallVector<ReductionItem, 16> worklist;
  std::map<uintptr_t, Congruence> gaugeCounterCongs;

  auto enqueue = [&](const ReductionItem &item) {
    known.insert(item);
    if (pending.insert(item).second)
      worklist.push_back(item);
  };
  auto discover = [&]() {
    auto add = [&](const ReductionItem &item) {
      if (known.insert(item).second)
        enqueue(item);
    };
    if constexpr (std::is_same<NumState, IntervalState>::value) {
      // Non-relational IntervalDomain only interacts with Congruence on a scalar
      // when either Congruence has a constraint for it or Interval is a point/bottom.
      for (const auto &entry : s.first.intervals()) {
        if (entry.second.isPoint() || entry.second.isBottom())
          add(ReductionItem::scalar(entry.first));
      }
    } else {
      for (auto *v : NumDomainT::trackedVariables(s.first))
        add(ReductionItem::scalar(v));
    }
    for (const auto &entry : s.second.values())
      add(ReductionItem::scalar(entry.first));
    if constexpr (std::is_same<NumState, WrappedIntervalState>::value) {
      // A relation can track an otherwise unconstrained operand. Refining
      // its result can materialize that operand during this reduction.
      for (const auto &entry : s.first.origins()) {
        add(ReductionItem::scalar(entry.first));
        add(ReductionItem::scalar(entry.second.base));
        if (entry.second.other)
          add(ReductionItem::scalar(entry.second.other));
      }
    }
    auto memory = [&](const auto &map) {
      for (const auto &entry : map.entries())
        add(ReductionItem::cell(entry.first));
      for (const auto &entry : map.smashedEntries())
        add(ReductionItem::summary(entry.first, entry.second.elemBytes));
    };
    memory(s.first.regionMemory());
    memory(s.second.regionMemory());
    if constexpr (std::is_same<NumState, OctagonState>::value ||
                  std::is_same<NumState, ZoneState>::value)
      for (const auto &key : NumDomainT::trackedRegionMemory(s.first))
        add(ReductionItem::cell(key));
  };

  if (!seeded) {
    discover();
  } else {
    for (const auto &seed : *seeds) {
      if (seed.kind == ReductionItem::Scalar &&
          (!seed.variable || llvm::isa<llvm::Constant>(seed.variable)))
        continue;
      enqueue(seed);
      if constexpr (std::is_same<NumState, WrappedIntervalState>::value) {
        if (seed.kind == ReductionItem::Scalar) {
          auto it = s.first.origins().find(seed.variable);
          if (it != s.first.origins().end()) {
            if (it->second.base && !llvm::isa<llvm::Constant>(it->second.base))
              enqueue(ReductionItem::scalar(it->second.base));
            if (it->second.other &&
                !llvm::isa<llvm::Constant>(it->second.other))
              enqueue(ReductionItem::scalar(it->second.other));
          }
          for (const llvm::Value *user : s.first.originUsers(seed.variable)) {
            if (user && !llvm::isa<llvm::Constant>(user))
              enqueue(ReductionItem::scalar(user));
          }
        }
      } else if constexpr (std::is_same<NumState, ZoneState>::value) {
        if (seed.kind != ReductionItem::Summary) {
          if (auto idx = zoneVarIndex(s.first, seed)) {
            const auto &m = s.first.closedMatrix();
            const std::size_t nVars = m.numVars();
            if (*idx < nVars) {
              std::set<std::size_t> neighbors;
              m.forEachRowEdge(*idx, [&](std::size_t col, int64_t) {
                if (col < nVars && col != *idx)
                  neighbors.insert(col);
              });
              for (std::size_t r : m.preds(*idx)) {
                if (r < nVars && r != *idx)
                  neighbors.insert(r);
              }
              if (!neighbors.empty()) {
                for (const auto &kv : s.first.varToIndex())
                  if (neighbors.count(kv.second))
                    enqueue(ReductionItem::scalar(kv.first));
                for (const auto &kv : s.first.regionToIndex())
                  if (neighbors.count(kv.second))
                    enqueue(ReductionItem::cell(kv.first));
              }
            }
          }
        }
      } else if constexpr (std::is_same<NumState, OctagonState>::value) {
        if (seed.kind != ReductionItem::Summary) {
          if (auto idx = octagonVarIndex(s.first, seed)) {
            const auto &m = s.first.closedMatrix();
            const std::size_t nVars = m.numVars();
            if (*idx < nVars) {
              std::set<std::size_t> neighbors;
              for (int su = 0; su < 2; ++su) {
                m.forEachRowEntry(2 * (*idx) + su,
                                  [&](std::size_t col, int64_t) {
                                    const std::size_t v = col / 2;
                                    if (v < nVars && v != *idx)
                                      neighbors.insert(v);
                                  });
              }
              if (!neighbors.empty()) {
                for (const auto &kv : s.first.varToIndex())
                  if (neighbors.count(kv.second))
                    enqueue(ReductionItem::scalar(kv.first));
                for (const auto &kv : s.first.regionToIndex())
                  if (neighbors.count(kv.second))
                    enqueue(ReductionItem::cell(kv.first));
              }
            }
          }
        }
      }
    }
  }

  auto scheduleDependents = [&](const ReductionItem &sourceItem,
                                bool numericalChanged, bool memoryChanged,
                                bool congruenceChanged,
                                const std::set<uintptr_t> &changedCounters,
                                const std::vector<ReductionItem> &extraQueue) {
    if (!seeded) {
      discover();
      for (const auto &extra : extraQueue)
        if (known.count(extra))
          enqueue(extra);
    } else {
      for (const auto &extra : extraQueue)
        enqueue(extra);
    }

    if (memoryChanged && sourceItem.kind != ReductionItem::Scalar) {
      const uint32_t regionId = sourceItem.key.regionId;
      if (!seeded) {
        for (const auto &dep : known) {
          if (dep.kind != ReductionItem::Scalar &&
              dep.key.regionId == regionId)
            enqueue(dep);
        }
      } else {
        auto enqueueRegion = [&](const auto &map) {
          for (const auto &entry : map.entries())
            if (entry.first.regionId == regionId)
              enqueue(ReductionItem::cell(entry.first));
          for (const auto &entry : map.smashedEntries())
            if (entry.first == regionId)
              enqueue(
                  ReductionItem::summary(entry.first, entry.second.elemBytes));
        };
        enqueueRegion(s.first.regionMemory());
        enqueueRegion(s.second.regionMemory());
        if constexpr (std::is_same<NumState, OctagonState>::value ||
                      std::is_same<NumState, ZoneState>::value) {
          for (const auto &kv : s.first.regionToIndex())
            if (kv.first.regionId == regionId)
              enqueue(ReductionItem::cell(kv.first));
        }
      }
    }

    if constexpr (std::is_same<NumState, ZoneState>::value) {
      if (numericalChanged || congruenceChanged) {
        std::optional<std::size_t> startIdx = zoneVarIndex(s.first, sourceItem);
        if (startIdx) {
          const auto &m = s.first.closedMatrix();
          const std::size_t nVars = m.numVars();
          if (*startIdx < nVars) {
            std::vector<std::uint8_t> visited(nVars, 0);
            std::vector<std::size_t> queue;
            visited[*startIdx] = 1;
            queue.push_back(*startIdx);
            for (std::size_t head = 0; head < queue.size(); ++head) {
              const std::size_t u = queue[head];
              m.forEachRowEdge(u, [&](std::size_t col, int64_t) {
                if (col < nVars && !visited[col]) {
                  visited[col] = 1;
                  queue.push_back(col);
                }
              });
              for (std::size_t r : m.preds(u)) {
                if (r < nVars && !visited[r]) {
                  visited[r] = 1;
                  queue.push_back(r);
                }
              }
            }
            for (const auto &kv : s.first.varToIndex())
              if (kv.second < nVars && visited[kv.second])
                enqueue(ReductionItem::scalar(kv.first));
            for (const auto &kv : s.first.regionToIndex())
              if (kv.second < nVars && visited[kv.second])
                enqueue(ReductionItem::cell(kv.first));
          }
        }
      }
    } else if constexpr (std::is_same<NumState, OctagonState>::value) {
      if (numericalChanged || congruenceChanged) {
        std::optional<std::size_t> startIdx = octagonVarIndex(s.first, sourceItem);
        if (startIdx) {
          const auto &m = s.first.closedMatrix();
          const std::size_t nVars = m.numVars();
          if (*startIdx < nVars) {
            std::vector<std::uint8_t> visited(nVars, 0);
            std::vector<std::size_t> queue;
            visited[*startIdx] = 1;
            queue.push_back(*startIdx);
            for (std::size_t head = 0; head < queue.size(); ++head) {
              const std::size_t u = queue[head];
              for (int su = 0; su < 2; ++su) {
                m.forEachRowEntry(2 * u + su, [&](std::size_t col, int64_t) {
                  const std::size_t v = col / 2;
                  if (v < nVars && !visited[v]) {
                    visited[v] = 1;
                    queue.push_back(v);
                  }
                });
              }
            }
            for (const auto &kv : s.first.varToIndex())
              if (kv.second < nVars && visited[kv.second])
                enqueue(ReductionItem::scalar(kv.first));
            for (const auto &kv : s.first.regionToIndex())
              if (kv.second < nVars && visited[kv.second])
                enqueue(ReductionItem::cell(kv.first));
          }
        }
      }
    } else if constexpr (std::is_same<NumState, GaugeState>::value) {
      if (!changedCounters.empty()) {
        auto usesChanged = [&](const GaugeValue &gv) -> bool {
          for (const auto &t : gv.lb.coeffs)
            if (changedCounters.count(t.first))
              return true;
          for (const auto &t : gv.ub.coeffs)
            if (changedCounters.count(t.first))
              return true;
          return false;
        };
        for (const auto &kv : s.first.values())
          if (usesChanged(kv.second))
            enqueue(ReductionItem::scalar(kv.first));
        for (const auto &kv : s.first.regionMemory().entries())
          if (usesChanged(kv.second))
            enqueue(ReductionItem::cell(kv.first));
        for (const auto &kv : s.first.regionMemory().smashedEntries())
          if (usesChanged(kv.second.val))
            enqueue(ReductionItem::summary(kv.first, kv.second.elemBytes));
      }
    } else if constexpr (std::is_same<NumState, WrappedIntervalState>::value) {
      if ((numericalChanged || congruenceChanged) &&
          sourceItem.kind == ReductionItem::Scalar) {
        enqueue(sourceItem);
        auto it = s.first.origins().find(sourceItem.variable);
        if (it != s.first.origins().end()) {
          if (it->second.base)
            enqueue(ReductionItem::scalar(it->second.base));
          if (it->second.other)
            enqueue(ReductionItem::scalar(it->second.other));
        }
        for (const llvm::Value *user :
             s.first.originUsers(sourceItem.variable)) {
          if (user)
            enqueue(ReductionItem::scalar(user));
        }
      }
    } else {
      // Non-relational IntervalDomain: scalar changes affect only the scalar
      // itself; memory changes are already scoped by regionId above.
      if (numericalChanged && sourceItem.kind == ReductionItem::Scalar)
        enqueue(sourceItem);
    }
  };

  std::size_t steps = 0;
  std::size_t head = 0;
  std::set<uintptr_t> changedCounters;
  std::vector<ReductionItem> extraQueue;
  while (head < worklist.size() && steps < maxSteps) {
    const auto item = worklist[head++];
    pending.erase(item);
    ++steps;
    bool numericalChanged = false, memoryChanged = false,
         congruenceChanged = false;
    changedCounters.clear();
    extraQueue.clear();

    if (item.kind == ReductionItem::Scalar) {
      const auto oldCongruence =
          CongruenceDomain::queryCongruence(s.second, item.variable);
      auto c = oldCongruence;
      if constexpr (std::is_same<NumState, WrappedIntervalState>::value) {
        if (item.variable && item.variable->getType()->isIntegerTy() &&
            item.variable->getType()->getIntegerBitWidth() <= 64) {
          const unsigned w = item.variable->getType()->getIntegerBitWidth();
          const WrappedInterval wi =
              WrappedIntervalDomain::queryWrapped(s.first, item.variable);
          if (wi.isBottom())
            return {bottom(), ReductionStatus::Bottom, steps};
          if (wi.isPoint()) {
            const int64_t pt =
                (w == 1) ? static_cast<int64_t>(wi.lo() & 1)
                         : WrappedInterval::signExtend(wi.lo(), w);
            c = c.meet(Congruence::constant(pt));
            if (c.isBottom())
              return {bottom(), ReductionStatus::Bottom, steps};
          } else if (w > 1 && !wi.isTop() && wi.crossesSouthPole()) {
            // Split South-Pole-crossing arc into two disjoint signed pieces:
            // [signExtend(lo), maxSigned] and [minSigned, signExtend(hi)].
            const Interval p1{WrappedInterval::signExtend(wi.lo(), w),
                              WrappedInterval::maxSigned(w), false};
            const Interval p2{WrappedInterval::minSigned(w),
                              WrappedInterval::signExtend(wi.hi(), w), false};
            const Interval r1 = c.refineInterval(p1);
            const Interval r2 = c.refineInterval(p2);
            if (r1.isBottom() && r2.isBottom())
              return {bottom(), ReductionStatus::Bottom, steps};
            if (!r1.isBottom() && r2.isBottom()) {
              const NumState before = s.first;
              WrappedIntervalDomain::refineInterval(s.first, item.variable, r1);
              numericalChanged = !(before == s.first);
              if (r1.isPoint()) {
                c = c.meet(Congruence::constant(*r1.lo));
                if (c.isBottom())
                  return {bottom(), ReductionStatus::Bottom, steps};
              }
            } else if (r1.isBottom() && !r2.isBottom()) {
              const NumState before = s.first;
              WrappedIntervalDomain::refineInterval(s.first, item.variable, r2);
              numericalChanged = !(before == s.first);
              if (r2.isPoint()) {
                c = c.meet(Congruence::constant(*r2.lo));
                if (c.isBottom())
                  return {bottom(), ReductionStatus::Bottom, steps};
              }
            } else {
              const WrappedInterval w1 = WrappedInterval::makeRange(
                  static_cast<uint64_t>(*r1.lo), static_cast<uint64_t>(*r1.hi),
                  w);
              const WrappedInterval w2 = WrappedInterval::makeRange(
                  static_cast<uint64_t>(*r2.lo), static_cast<uint64_t>(*r2.hi),
                  w);
              const WrappedInterval refinedWi =
                  WrappedInterval::makeRange(w1.lo(), w2.hi(), w);
              if (refinedWi != wi) {
                if (!refinedWi.crossesSouthPole()) {
                  const NumState before = s.first;
                  WrappedIntervalDomain::refineInterval(
                      s.first, item.variable, refinedWi.toSignedInterval());
                  numericalChanged = !(before == s.first);
                } else if (!llvm::isa<llvm::Constant>(item.variable)) {
                  s.first.set(item.variable, refinedWi);
                  numericalChanged = true;
                }
              }
            }
          } else {
            const Interval iv = wi.toSignedInterval();
            const Interval refined = c.refineInterval(iv);
            if (refined.isBottom())
              return {bottom(), ReductionStatus::Bottom, steps};
            if (!(refined == iv)) {
              const NumState before = s.first;
              WrappedIntervalDomain::refineInterval(s.first, item.variable,
                                                    refined);
              numericalChanged = !(before == s.first);
            }
            if (refined.isPoint()) {
              c = c.meet(Congruence::constant(*refined.lo));
              if (c.isBottom())
                return {bottom(), ReductionStatus::Bottom, steps};
            }
          }
          if (c != oldCongruence && !llvm::isa<llvm::Constant>(item.variable)) {
            s.second.set(item.variable, c);
            congruenceChanged = true;
          }
        }
      } else {
        const auto iv = NumDomainT::queryInterval(s.first, item.variable);
        if constexpr (std::is_same<NumState, GaugeState>::value)
          c = c.meet(gaugeCongruence(s.first, s.first.get(item.variable),
                                     &gaugeCounterCongs));
        const auto refined = c.refineInterval(iv);
        if (refined.isBottom())
          return {bottom(), ReductionStatus::Bottom, steps};
        if (!(refined == iv)) {
          if constexpr (std::is_same<NumState, GaugeState>::value) {
            const auto countersBefore = s.first.counterBounds();
            const NumState before = s.first;
            NumDomainT::refineInterval(s.first, item.variable, refined);
            numericalChanged = !(before == s.first);
            collectChangedCounters(countersBefore, s.first.counterBounds(),
                                   changedCounters);
          } else if constexpr (std::is_same<NumState, IntervalState>::value) {
            const auto oldIv = s.first.get(item.variable);
            NumDomainT::refineInterval(s.first, item.variable, refined);
            numericalChanged =
                s.first.isBottom() || !(oldIv == s.first.get(item.variable));
          } else {
            const NumState before = s.first;
            NumDomainT::refineInterval(s.first, item.variable, refined);
            numericalChanged = !(before == s.first);
          }
        }
        if (refined.isPoint())
          c = c.meet(Congruence::constant(*refined.lo));
        if (c != oldCongruence && item.variable &&
            !llvm::isa<llvm::Constant>(item.variable)) {
          s.second.set(item.variable, c);
          congruenceChanged = true;
        }
        if constexpr (std::is_same<NumState, GaugeState>::value) {
          if (!isBottom(s)) {
            if (propagateGaugeCounterCongruence(
                    s.first, s.first.get(item.variable), c, gaugeCounterCongs,
                    changedCounters)) {
              numericalChanged = true;
            }
          }
        }
      }
    } else {
      const auto numericalBefore = s.first.regionMemory();
      const auto congruenceBefore = s.second.regionMemory();
      if constexpr (std::is_same<NumState, GaugeState>::value) {
        const auto countersBefore = s.first.counterBounds();
        const NumState before = s.first;
        reduceMemory(s, item, &gaugeCounterCongs, &changedCounters);
        numericalChanged = !(before == s.first);
        collectChangedCounters(countersBefore, s.first.counterBounds(),
                               changedCounters);
      } else if constexpr (std::is_same<NumState, OctagonState>::value ||
                           std::is_same<NumState, ZoneState>::value) {
        const NumState before = s.first;
        reduceMemory(s, item, nullptr, nullptr);
        numericalChanged = !(before == s.first);
      } else {
        reduceMemory(s, item, nullptr, nullptr);
      }
      memoryChanged = !(numericalBefore == s.first.regionMemory()) ||
                      !(congruenceBefore == s.second.regionMemory());
      congruenceChanged = !(congruenceBefore == s.second.regionMemory());
    }

    if (isBottom(s))
      return {bottom(), ReductionStatus::Bottom, steps};

    // Inter-variable equality / difference / sum propagation for relational DBMs.
    if constexpr (std::is_same<NumState, OctagonState>::value) {
      if (item.kind != ReductionItem::Summary) {
        bool octNumChanged = false, octCongChanged = false;
        propagateOctagonRelations(s, item, octNumChanged, octCongChanged,
                                  extraQueue);
        numericalChanged = numericalChanged || octNumChanged;
        congruenceChanged = congruenceChanged || octCongChanged;
        if (isBottom(s))
          return {bottom(), ReductionStatus::Bottom, steps};
      }
    } else if constexpr (std::is_same<NumState, ZoneState>::value) {
      if (item.kind != ReductionItem::Summary) {
        bool zoneNumChanged = false, zoneCongChanged = false;
        propagateZoneRelations(s, item, zoneNumChanged, zoneCongChanged,
                               extraQueue);
        numericalChanged = numericalChanged || zoneNumChanged;
        congruenceChanged = congruenceChanged || zoneCongChanged;
        if (isBottom(s))
          return {bottom(), ReductionStatus::Bottom, steps};
      }
    }

    if (numericalChanged || memoryChanged || congruenceChanged ||
        !changedCounters.empty() || !extraQueue.empty()) {
      scheduleDependents(item, numericalChanged, memoryChanged,
                         congruenceChanged, changedCounters, extraQueue);
    }
  }
  return {std::move(s),
          head >= worklist.size() ? ReductionStatus::FixedPoint
                                  : ReductionStatus::BudgetExhausted,
          steps};
}

template <typename NumDomainT>
Congruence ReducedNumericCongruenceDomain<NumDomainT>::gaugeCongruence(
    const GaugeState &state, const GaugeValue &value,
    const std::map<uintptr_t, Congruence> *counterCongs) {
  if (value.isBottom())
    return Congruence::bottom();
  // An affine enclosure is an equality only when its two finite forms
  // coincide. Different lower/upper forms do not imply a modular class.
  if (!value.lb.finite || !value.ub.finite ||
      value.lb.constant != value.ub.constant ||
      value.lb.coeffs != value.ub.coeffs)
    return Congruence::top();
  auto result = Congruence::constant(value.lb.constant);
  for (const auto &term : value.lb.coeffs) {
    const auto bound = state.getCounterBound(term.first);
    auto counter = bound.isPoint() ? Congruence::constant(*bound.lo)
                                   : Congruence::top();
    if (counterCongs) {
      auto it = counterCongs->find(term.first);
      if (it != counterCongs->end())
        counter = counter.meet(it->second);
    }
    // Congruence addition computes the coefficient gcd. Its unbounded
    // arithmetic also handles INT64_MIN and large singleton products.
    result = result.add(counter.scale(Integer(term.second)));
  }
  return result;
}

template <typename NumDomainT>
void ReducedNumericCongruenceDomain<NumDomainT>::collectChangedCounters(const std::map<uintptr_t, Interval> &before,
                                   const std::map<uintptr_t, Interval> &after,
                                   std::set<uintptr_t> &changed) {
  for (const auto &kv : after) {
    auto it = before.find(kv.first);
    if (it == before.end() || !(it->second == kv.second))
      changed.insert(kv.first);
  }
  for (const auto &kv : before) {
    if (!after.count(kv.first))
      changed.insert(kv.first);
  }
}

template <typename NumDomainT>
bool ReducedNumericCongruenceDomain<NumDomainT>::propagateGaugeCounterCongruence(
    GaugeState &state, const GaugeValue &value, const Congruence &itemCong,
    std::map<uintptr_t, Congruence> &counterCongs,
    std::set<uintptr_t> &changedCounters) {
  if (state.isBottom() || value.isBottom() || itemCong.isTop())
    return false;
  if (!value.lb.finite || !value.ub.finite ||
      value.lb.constant != value.ub.constant ||
      value.lb.coeffs != value.ub.coeffs || value.lb.coeffs.empty())
    return false;
  auto currentCounterCong = [&](uintptr_t cid) -> Congruence {
    const auto bound = state.getCounterBound(cid);
    Congruence c =
        bound.isPoint() ? Congruence::constant(*bound.lo) : Congruence::top();
    auto it = counterCongs.find(cid);
    if (it != counterCongs.end())
      c = c.meet(it->second);
    return c;
  };
  bool anyChanged = false;
  for (const auto &target : value.lb.coeffs) {
    if (target.second == 0)
      continue;
    const uintptr_t cid = target.first;
    // Solve coeff * k_cid = v - c_0 - sum_{j != cid} a_j * k_j.
    Congruence rhs = itemCong.sub(Congruence::constant(value.lb.constant));
    for (const auto &other : value.lb.coeffs) {
      if (other.first == cid || other.second == 0)
        continue;
      const Congruence cj = currentCounterCong(other.first);
      if (cj.isBottom()) {
        state.setBottom(true);
        return true;
      }
      rhs = rhs.sub(cj.scale(Integer(other.second)));
    }
    const Congruence derived = rhs.preimageMultiply(Integer(target.second));
    if (derived.isBottom()) {
      state.setBottom(true);
      return true;
    }
    auto it = counterCongs.find(cid);
    const Congruence oldC =
        (it == counterCongs.end()) ? Congruence::top() : it->second;
    const Congruence nextC = oldC.meet(derived);
    if (nextC.isBottom()) {
      state.setBottom(true);
      return true;
    }
    if (nextC != oldC) {
      counterCongs[cid] = nextC;
      changedCounters.insert(cid);
      anyChanged = true;
    }
    const Interval oldIv = state.getCounterBound(cid);
    const Interval refinedIv = nextC.refineInterval(oldIv);
    if (refinedIv.isBottom()) {
      state.setBottom(true);
      return true;
    }
    if (!(refinedIv == oldIv)) {
      state.setCounterBound(cid, refinedIv);
      changedCounters.insert(cid);
      anyChanged = true;
    }
  }
  return anyChanged;
}

template <typename NumDomainT>
std::optional<std::size_t>
ReducedNumericCongruenceDomain<NumDomainT>::octagonVarIndex(const OctagonState &state, const ReductionItem &item) {
  if (item.kind == ReductionItem::Scalar) {
    auto it = state.varToIndex().find(item.variable);
    if (it != state.varToIndex().end())
      return it->second;
  } else if (item.kind == ReductionItem::Cell) {
    auto it = state.regionToIndex().find(item.key);
    if (it != state.regionToIndex().end())
      return it->second;
  }
  return std::nullopt;
}

template <typename NumDomainT>
std::optional<std::size_t>
ReducedNumericCongruenceDomain<NumDomainT>::zoneVarIndex(const ZoneState &state, const ReductionItem &item) {
  if (item.kind == ReductionItem::Scalar) {
    auto it = state.varToIndex().find(item.variable);
    if (it != state.varToIndex().end())
      return it->second;
  } else if (item.kind == ReductionItem::Cell) {
    auto it = state.regionToIndex().find(item.key);
    if (it != state.regionToIndex().end())
      return it->second;
  }
  return std::nullopt;
}

template <typename NumDomainT>
Congruence ReducedNumericCongruenceDomain<NumDomainT>::itemCongruence(const CongruenceState &congState,
                                 const ReductionItem &item) {
  if (item.kind == ReductionItem::Scalar)
    return CongruenceDomain::queryCongruence(congState, item.variable);
  if (item.kind == ReductionItem::Cell)
    return congState.regionMemory().lookup(item.key);
  return Congruence::top();
}

template <typename NumDomainT>
bool ReducedNumericCongruenceDomain<NumDomainT>::setItemCongruence(CongruenceState &congState,
                              const ReductionItem &item,
                              const Congruence &c) {
  if (c.isBottom()) {
    congState.setBottom(true);
    return true;
  }
  const Congruence oldC = itemCongruence(congState, item);
  const Congruence nextC = oldC.meet(c);
  if (nextC.isBottom()) {
    congState.setBottom(true);
    return true;
  }
  if (nextC == oldC)
    return false;
  if (item.kind == ReductionItem::Scalar) {
    if (!item.variable || llvm::isa<llvm::Constant>(item.variable))
      return false;
    congState.set(item.variable, nextC);
    return true;
  }
  if (item.kind == ReductionItem::Cell) {
    congState.regionMemory().refineCellWithFn(
        item.key, nextC,
        [](const Congruence &a, const Congruence &b) { return a.meet(b); });
    return true;
  }
  return false;
}

template <typename NumDomainT>
void ReducedNumericCongruenceDomain<NumDomainT>::propagateOctagonRelations(State &s, const ReductionItem &item,
                                      bool &numericalChanged,
                                      bool &congruenceChanged,
                                      std::vector<ReductionItem> &extraQueue) {
  if constexpr (std::is_same<NumState, OctagonState>::value) {
    auto uOpt = octagonVarIndex(s.first, item);
    if (!uOpt)
      return;
    const std::size_t u = *uOpt;
    const auto &m = s.first.closedMatrix();
    const std::size_t nVars = m.numVars();
    if (u >= nVars)
      return;

    // Collect explicit neighbor variable indices of `u` in the sparse matrix.
    std::set<std::size_t> neighbors;
    for (int su = 0; su < 2; ++su) {
      m.forEachRowEntry(2 * u + su, [&](std::size_t col, int64_t) {
        const std::size_t v = col / 2;
        if (v < nVars && v != u)
          neighbors.insert(v);
      });
    }
    if (neighbors.empty())
      return;

    // Map neighbor indices to their corresponding ReductionItem.
    std::map<std::size_t, ReductionItem> idxToItem;
    for (const auto &kv : s.first.varToIndex())
      if (neighbors.count(kv.second))
        idxToItem.emplace(kv.second, ReductionItem::scalar(kv.first));
    for (const auto &kv : s.first.regionToIndex())
      if (neighbors.count(kv.second))
        idxToItem.emplace(kv.second, ReductionItem::cell(kv.first));
    if (idxToItem.empty())
      return;

    auto boundIntervalFromEdges = [](std::optional<int64_t> negLo,
                                     std::optional<int64_t> hi) -> Interval {
      std::optional<int64_t> lo;
      if (negLo) {
        int64_t v = 0;
        if (!__builtin_sub_overflow(int64_t{0}, *negLo, &v))
          lo = v;
      }
      if (lo && hi && *lo > *hi)
        return Interval::bottom();
      return Interval{lo, hi, false};
    };

    for (const auto &kv : idxToItem) {
      const std::size_t v = kv.first;
      const ReductionItem &vItem = kv.second;
      const auto &closed = s.first.closedMatrix();
      Congruence cU = itemCongruence(s.second, item);
      Congruence cV = itemCongruence(s.second, vItem);

      // 1) Difference relation: v - u in [-m(2v, 2u), m(2u, 2v)].
      const Interval diffIv =
          boundIntervalFromEdges(closed.get(2 * v, 2 * u),
                                 closed.get(2 * u, 2 * v));
      if (diffIv.isBottom()) {
        s.second.setBottom(true);
        return;
      }
      if (diffIv.isPoint() && diffIv.lo) {
        const Congruence k = Congruence::constant(*diffIv.lo);
        if (!cU.isTop() && setItemCongruence(s.second, vItem, cU.add(k))) {
          congruenceChanged = true;
          extraQueue.push_back(vItem);
          if (s.second.isBottom())
            return;
          cV = itemCongruence(s.second, vItem);
        }
        if (!cV.isTop() && setItemCongruence(s.second, item, cV.sub(k))) {
          congruenceChanged = true;
          extraQueue.push_back(item);
          if (s.second.isBottom())
            return;
          cU = itemCongruence(s.second, item);
        }
      }
      if (!cU.isTop() && !cV.isTop() && (diffIv.lo || diffIv.hi)) {
        const Interval refinedDiff = cV.sub(cU).refineInterval(diffIv);
        if (refinedDiff.isBottom()) {
          s.second.setBottom(true);
          return;
        }
        if (refinedDiff.hi && (!diffIv.hi || *refinedDiff.hi < *diffIv.hi)) {
          if (s.first.tightenEdge(2 * u, 2 * v, *refinedDiff.hi)) {
            numericalChanged = true;
            if (s.first.isBottom())
              return;
          }
        }
        if (refinedDiff.lo && (!diffIv.lo || *refinedDiff.lo > *diffIv.lo)) {
          int64_t negLo = 0;
          if (!__builtin_sub_overflow(int64_t{0}, *refinedDiff.lo, &negLo)) {
            if (s.first.tightenEdge(2 * v, 2 * u, negLo)) {
              numericalChanged = true;
              if (s.first.isBottom())
                return;
            }
          }
        }
      }

      // 2) Sum relation: u + v in [-m(2v, 2u+1), m(2u+1, 2v)].
      const auto &closedAfterDiff = s.first.closedMatrix();
      const Interval sumIv =
          boundIntervalFromEdges(closedAfterDiff.get(2 * v, 2 * u + 1),
                                 closedAfterDiff.get(2 * u + 1, 2 * v));
      if (sumIv.isBottom()) {
        s.second.setBottom(true);
        return;
      }
      if (sumIv.isPoint() && sumIv.lo) {
        const Congruence k = Congruence::constant(*sumIv.lo);
        if (!cU.isTop() && setItemCongruence(s.second, vItem, k.sub(cU))) {
          congruenceChanged = true;
          extraQueue.push_back(vItem);
          if (s.second.isBottom())
            return;
          cV = itemCongruence(s.second, vItem);
        }
        if (!cV.isTop() && setItemCongruence(s.second, item, k.sub(cV))) {
          congruenceChanged = true;
          extraQueue.push_back(item);
          if (s.second.isBottom())
            return;
          cU = itemCongruence(s.second, item);
        }
      }
      if (!cU.isTop() && !cV.isTop() && (sumIv.lo || sumIv.hi)) {
        const Interval refinedSum = cU.add(cV).refineInterval(sumIv);
        if (refinedSum.isBottom()) {
          s.second.setBottom(true);
          return;
        }
        if (refinedSum.hi && (!sumIv.hi || *refinedSum.hi < *sumIv.hi)) {
          if (s.first.tightenEdge(2 * u + 1, 2 * v, *refinedSum.hi)) {
            numericalChanged = true;
            if (s.first.isBottom())
              return;
          }
        }
        if (refinedSum.lo && (!sumIv.lo || *refinedSum.lo > *sumIv.lo)) {
          int64_t negLo = 0;
          if (!__builtin_sub_overflow(int64_t{0}, *refinedSum.lo, &negLo)) {
            if (s.first.tightenEdge(2 * v, 2 * u + 1, negLo)) {
              numericalChanged = true;
              if (s.first.isBottom())
                return;
            }
          }
        }
      }
    }
  }
}

template <typename NumDomainT>
void ReducedNumericCongruenceDomain<NumDomainT>::propagateZoneRelations(
    State &s, const ReductionItem &item, bool &numericalChanged,
    bool &congruenceChanged, std::vector<ReductionItem> &extraQueue) {
  if constexpr (std::is_same<NumState, ZoneState>::value) {
    auto uOpt = zoneVarIndex(s.first, item);
    if (!uOpt)
      return;
    const std::size_t u = *uOpt;
    const auto &m = s.first.closedMatrix();
    const std::size_t nVars = m.numVars();
    if (u >= nVars)
      return;

    std::set<std::size_t> neighbors;
    m.forEachRowEdge(u, [&](std::size_t col, int64_t) {
      if (col < nVars && col != u)
        neighbors.insert(col);
    });
    for (std::size_t r : m.preds(u)) {
      if (r < nVars && r != u)
        neighbors.insert(r);
    }
    if (neighbors.empty())
      return;

    std::map<std::size_t, ReductionItem> idxToItem;
    for (const auto &kv : s.first.varToIndex())
      if (neighbors.count(kv.second))
        idxToItem.emplace(kv.second, ReductionItem::scalar(kv.first));
    for (const auto &kv : s.first.regionToIndex())
      if (neighbors.count(kv.second))
        idxToItem.emplace(kv.second, ReductionItem::cell(kv.first));
    if (idxToItem.empty())
      return;

    auto boundIntervalFromDiffs = [](std::optional<int64_t> negLo,
                                     std::optional<int64_t> hi) -> Interval {
      std::optional<int64_t> lo;
      if (negLo) {
        int64_t v = 0;
        if (!__builtin_sub_overflow(int64_t{0}, *negLo, &v))
          lo = v;
      }
      if (lo && hi && *lo > *hi)
        return Interval::bottom();
      return Interval{lo, hi, false};
    };

    for (const auto &kv : idxToItem) {
      const std::size_t v = kv.first;
      const ReductionItem &vItem = kv.second;
      const auto &closed = s.first.closedMatrix();
      Congruence cU = itemCongruence(s.second, item);
      Congruence cV = itemCongruence(s.second, vItem);

      const Interval diffIv =
          boundIntervalFromDiffs(closed.getDiff(v, u), closed.getDiff(u, v));
      if (diffIv.isBottom()) {
        s.second.setBottom(true);
        return;
      }
      if (diffIv.isPoint() && diffIv.lo) {
        const Congruence k = Congruence::constant(*diffIv.lo);
        if (!cU.isTop() && setItemCongruence(s.second, vItem, cU.add(k))) {
          congruenceChanged = true;
          extraQueue.push_back(vItem);
          if (s.second.isBottom())
            return;
          cV = itemCongruence(s.second, vItem);
        }
        if (!cV.isTop() && setItemCongruence(s.second, item, cV.sub(k))) {
          congruenceChanged = true;
          extraQueue.push_back(item);
          if (s.second.isBottom())
            return;
          cU = itemCongruence(s.second, item);
        }
      }
      if (!cU.isTop() && !cV.isTop() && (diffIv.lo || diffIv.hi)) {
        const Interval refinedDiff = cV.sub(cU).refineInterval(diffIv);
        if (refinedDiff.isBottom()) {
          s.second.setBottom(true);
          return;
        }
        if (refinedDiff.hi && (!diffIv.hi || *refinedDiff.hi < *diffIv.hi)) {
          if (s.first.tightenDiffEdge(u, v, *refinedDiff.hi)) {
            numericalChanged = true;
            if (s.first.isBottom())
              return;
          }
        }
        if (refinedDiff.lo && (!diffIv.lo || *refinedDiff.lo > *diffIv.lo)) {
          int64_t negLo = 0;
          if (!__builtin_sub_overflow(int64_t{0}, *refinedDiff.lo, &negLo)) {
            if (s.first.tightenDiffEdge(v, u, negLo)) {
              numericalChanged = true;
              if (s.first.isBottom())
                return;
            }
          }
        }
      }
    }
  }
}

template <typename NumDomainT>
void ReducedNumericCongruenceDomain<NumDomainT>::reduceMemory(State &s, const ReductionItem &item,
                         std::map<uintptr_t, Congruence> *counterCongs,
                         std::set<uintptr_t> *changedCounters) {
  const bool summary = item.kind == ReductionItem::Summary;
  const auto &key = item.key;
  const auto &numericRO = std::as_const(s.first).regionMemory();
  const auto &modularRO = std::as_const(s.second).regionMemory();
  const auto value = summary ? numericRO.lookupSmashed(key.regionId, key.size)
                             : numericRO.lookup(key);
  const auto oldCongruence =
      summary ? modularRO.lookupSmashed(key.regionId, key.size)
              : modularRO.lookup(key);
  auto iv = memoryInterval(s.first, value);
  if constexpr (std::is_same<NumState, OctagonState>::value ||
                std::is_same<NumState, ZoneState>::value)
    if (!summary)
      iv = NumDomainT::queryRegionMemory(s.first, key);
  auto c = oldCongruence.meet(memoryCongruence(s.first, value, counterCongs));
  // Summary constraints are universal for matching accesses. A precise
  // cell can use a summary, but must never refine every cell in its region.
  auto compatible = [&](uint64_t width) {
    return width == 0 ||
           (width == key.size &&
            (summary || width == 1 ||
             (key.offset >= 0 &&
              static_cast<uint64_t>(key.offset) % width == 0)));
  };
  for (const auto &entry : numericRO.smashedEntries()) {
    if (entry.first == key.regionId && compatible(entry.second.elemBytes)) {
      iv = iv.intersect(memoryInterval(s.first, entry.second.val));
      c = c.meet(memoryCongruence(s.first, entry.second.val, counterCongs));
    }
  }
  for (const auto &entry : modularRO.smashedEntries())
    if (entry.first == key.regionId && compatible(entry.second.elemBytes))
      c = c.meet(entry.second.val);
  const auto refined = c.refineInterval(iv);
  if (refined.isBottom()) {
    s.second.setBottom(true);
    return;
  }
  if (refined.isPoint())
    c = c.meet(Congruence::constant(*refined.lo));
  if constexpr (std::is_same<NumState, GaugeState>::value) {
    const auto narrowed = GaugeDomain::refineValue(s.first, value, refined);
    if (!(narrowed == value)) {
      auto &numeric = s.first.regionMemory();
      auto meet = [&](const GaugeValue &a, const GaugeValue &b) {
        const auto both = a.toInterval(s.first.counterBounds())
                              .intersect(b.toInterval(s.first.counterBounds()));
        // Refine both sets of counters; retain the existing cell's affine
        // form. The other form is still represented by its summary fact.
        auto result = GaugeDomain::refineValue(s.first, a.isTop() ? b : a, both);
        (void)GaugeDomain::refineValue(s.first, b, both);
        return result;
      };
      if (summary)
        numeric.refineSmashedWithFn(key.regionId, key.size, narrowed, meet);
      else
        numeric.refineCellWithFn(key, narrowed, meet);
    }
    if (!s.first.isBottom() && counterCongs && changedCounters) {
      propagateGaugeCounterCongruence(s.first, narrowed, c, *counterCongs,
                                      *changedCounters);
    }
  } else if constexpr (std::is_same<NumState, OctagonState>::value ||
                       std::is_same<NumState, ZoneState>::value) {
    if (!summary) {
      // Even an unchanged effective interval may represent a sparse/summary
      // constraint not yet propagated through the relational DBM.
      NumDomainT::refineRegionMemory(s.first, key, refined);
    } else if (!(refined == value)) {
      s.first.regionMemory().refineSmashedWithFn(
          key.regionId, key.size, refined,
          [](const Interval &a, const Interval &b) { return a.intersect(b); });
    }
  } else if (!(refined == value)) {
    auto &numeric = s.first.regionMemory();
    auto meet = [](const Interval &a, const Interval &b) {
      return a.intersect(b);
    };
    if (summary)
      numeric.refineSmashedWithFn(key.regionId, key.size, refined, meet);
    else
      numeric.refineCellWithFn(key, refined, meet);
  }
  if (c != oldCongruence) {
    auto &modular = s.second.regionMemory();
    auto meet = [](const Congruence &a, const Congruence &b) {
      return a.meet(b);
    };
    if (summary)
      modular.refineSmashedWithFn(key.regionId, key.size, c, meet);
    else
      modular.refineCellWithFn(key, c, meet);
  }
}

template class ReducedNumericCongruenceDomain<IntervalDomain>;
template class ReducedNumericCongruenceDomain<WrappedIntervalDomain>;
template class ReducedNumericCongruenceDomain<OctagonDomain>;
template class ReducedNumericCongruenceDomain<ZoneDomain>;
template class ReducedNumericCongruenceDomain<GaugeDomain>;

} // namespace plasma
} // namespace lotus
