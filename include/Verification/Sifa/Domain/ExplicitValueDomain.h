//===-- Verification/Sifa/Domain/ExplicitValueDomain.h --------------------===//
//
// Domain of explicit variable valuations (Ultimate
// ExplicitValueDomain-aligned).
//
// Ultimate's ExplicitValueDomain(SymbolicTools, maxDisjuncts) represents
// states as DNF of variable = constant; join limits disjuncts. In lotus we
// use a single map Value* -> optional constant (constant propagation style);
// join: same constant => keep, different => top (drop binding).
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

/// Single explicit value: constant or top (no info). Ultimate
/// INonrelationalValue for constants.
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
  void setBottom(bool b) {
    isBottom_ = b;
    if (b) {
      map_.clear();
      memory_.clear();
      regionMemory_.clear();
      zeroInitRegions_.clear();
    }
  }
  static ExplicitValue literalValue(const llvm::Value *v) {
    if (const auto *constant = llvm::dyn_cast_or_null<llvm::ConstantInt>(v)) {
      if (constant->getBitWidth() <= 64)
        return ExplicitValue::constant(constant->getBitWidth() == 1
                                           ? !constant->isZero()
                                           : constant->getSExtValue());
    }
    if (const auto *null = llvm::dyn_cast_or_null<llvm::ConstantPointerNull>(v))
      if (null->getType()->getPointerAddressSpace() == 0)
        return ExplicitValue::constant(0);
    return ExplicitValue::top();
  }
  std::optional<ExplicitValue> get(const llvm::Value *v) const {
    if (isBottom_)
      return ExplicitValue::top();
    auto it = map_.find(v);
    if (it == map_.end())
      return ExplicitValue::top();
    return it->second;
  }
  void set(const llvm::Value *v, ExplicitValue val) {
    if (!v || isBottom_)
      return;
    if (val.isTop())
      map_.erase(v);
    else
      map_[v] = std::move(val);
  }
  std::optional<ExplicitValue> getMemory(const llvm::Value *region) const {
    auto it = memory_.find(region);
    if (it == memory_.end())
      return ExplicitValue::top();
    return it->second;
  }
  void setMemory(const llvm::Value *region, ExplicitValue val) {
    if (isBottom_)
      return;
    if (val.isTop())
      memory_.erase(region);
    else
      memory_[region] = std::move(val);
  }
  void clearMemory() { memory_.clear(); }
  RegionMap &regionMemory() { return regionMemory_; }
  const RegionMap &regionMemory() const { return regionMemory_; }
  std::set<uint32_t> &zeroInitRegions() { return zeroInitRegions_; }
  const std::set<uint32_t> &zeroInitRegions() const {
    return zeroInitRegions_;
  }

  bool operator==(const ExplicitValueState &rhs) const {
    if (isBottom_ || rhs.isBottom_)
      return isBottom_ == rhs.isBottom_;
    return isBottom_ == rhs.isBottom_ && map_ == rhs.map_ &&
           memory_ == rhs.memory_ && regionMemory_ == rhs.regionMemory_ &&
           zeroInitRegions_ == rhs.zeroInitRegions_;
  }

  ExplicitValueState meet(const ExplicitValueState &other) const {
    if (isBottom_ || other.isBottom_)
      return ExplicitValueState(true);
    bool conflict = false;
    auto intersect = [&](const ExplicitValue &a, const ExplicitValue &b) {
      if (a.isTop())
        return b;
      if (b.isTop() || a == b)
        return a;
      conflict = true;
      return ExplicitValue::top();
    };
    ExplicitValueState out;
    for (const auto *state : {this, &other}) {
      for (const auto &entry : state->map_) {
        out.set(entry.first, intersect(*out.get(entry.first), entry.second));
        if (out.isBottom_ || conflict)
          return ExplicitValueState(true);
      }
      for (const auto &entry : state->memory_)
        out.setMemory(entry.first,
                      intersect(*out.getMemory(entry.first), entry.second));
      out.zeroInitRegions_.insert(state->zeroInitRegions_.begin(),
                                  state->zeroInitRegions_.end());
    }
    out.regionMemory_ = regionMemory_;
    out.regionMemory_.meetWithFn(other.regionMemory_, intersect);
    // A zero-initialized object is a constraint on every access width, even
    // when its zero fact is not materialized as a smashed-memory entry.
    for (const auto &entry : out.regionMemory_.entries())
      if (out.zeroInitRegions_.count(entry.first.regionId))
        intersect(entry.second, ExplicitValue::constant(0));
    for (const auto &entry : out.regionMemory_.smashedEntries())
      if (out.zeroInitRegions_.count(entry.first))
        intersect(entry.second.val, ExplicitValue::constant(0));
    return conflict ? ExplicitValueState(true) : out;
  }
  ExplicitValueState narrow(const ExplicitValueState &other) const {
    // Conjunction can only add a flat-domain fact per tracked name/cell.
    return meet(other);
  }

  void forget(const llvm::Value *v) {
    requireVariable(v);
    map_.erase(v);
  }
  void project(const std::set<const llvm::Value *> &keep) {
    for (auto it = map_.begin(); it != map_.end();)
      if (!llvm::isa<llvm::Constant>(it->first) && !keep.count(it->first))
        it = map_.erase(it);
      else
        ++it;
  }
  void rename(const std::map<const llvm::Value *, const llvm::Value *> &names) {
    std::set<const llvm::Value *> targets;
    for (const auto &entry : names) {
      requireVariable(entry.first);
      requireVariable(entry.second);
      if (entry.first->getType() != entry.second->getType() ||
          !targets.insert(entry.second).second)
        throw std::invalid_argument(
            "Explicit-value renaming must be injective and preserve types");
    }
    if (isBottom_)
      return;
    const auto before = map_;
    for (const auto &entry : names) {
      map_.erase(entry.first);
      map_.erase(entry.second);
    }
    for (const auto &entry : names) {
      const auto value = before.find(entry.first);
      set(entry.second,
          value == before.end() ? ExplicitValue::top() : value->second);
    }
  }
  void assignCopy(const llvm::Value *destination, const llvm::Value *source) {
    requireVariable(destination);
    if (!source || destination->getType() != source->getType())
      throw std::invalid_argument("Explicit-value copy must preserve types");
    if (!isBottom_) {
      // LLVM definitions/attributes do not constrain mutable abstract names.
      // Literal constants are immutable and can be interpreted directly.
      if (llvm::isa<llvm::UndefValue>(source) ||
          llvm::isa<llvm::PoisonValue>(source)) {
        set(destination, ExplicitValue::top());
        return;
      }
      const bool literal = llvm::isa<llvm::ConstantInt>(source) ||
                           llvm::isa<llvm::ConstantPointerNull>(source);
      const auto value = literal ? literalValue(source) : *get(source);
      set(destination, value);
    }
  }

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

  bool leq(const State &a, const State &b) const override {
    if (a.isBottom())
      return true;
    if (b.isBottom())
      return false;
    for (const auto &kv : b.map_) {
      if (!ExplicitRegionOps::leq(*a.get(kv.first), kv.second))
        return false;
    }
    for (const auto &kv : b.memory_) {
      if (!ExplicitRegionOps::leq(*a.getMemory(kv.first), kv.second))
        return false;
    }
    if (!a.regionMemory().leq(b.regionMemory()))
      return false;
    for (uint32_t z : b.zeroInitRegions()) {
      if (a.zeroInitRegions().count(z) == 0)
        return false;
    }
    return true;
  }
  State join(const State &a, const State &b) const override {
    if (a.isBottom())
      return b;
    if (b.isBottom())
      return a;
    State r;
    for (const auto &kv : a.map_) {
      auto ob = b.get(kv.first);
      if (ob.has_value() && !ob->isTop() && *ob == kv.second)
        r.set(kv.first, kv.second);
    }
    for (const auto &kv : a.memory_) {
      auto ob = b.getMemory(kv.first);
      if (ob.has_value() && !ob->isTop() && *ob == kv.second)
        r.setMemory(kv.first, kv.second);
    }
    r.regionMemory() = a.regionMemory();
    r.regionMemory().joinWith(b.regionMemory());
    for (uint32_t z : a.zeroInitRegions()) {
      if (b.zeroInitRegions().count(z) != 0)
        r.zeroInitRegions().insert(z);
    }
    return r;
  }
  State widen(const State &prev, const State &next) const override {
    return join(prev, next);
  }
  State meet(const State &a, const State &b) const override { return a.meet(b); }
  bool supportsMeet() const override { return true; }
  State narrow(const State &a, const State &b) const override {
    return a.narrow(b);
  }
  bool supportsNarrowing() const override { return true; }

  static std::vector<const llvm::Value *> trackedVariables(const State &s) {
    std::vector<const llvm::Value *> variables;
    for (const auto &entry : s.map_)
      if (!llvm::isa<llvm::Constant>(entry.first))
        variables.push_back(entry.first);
    return variables;
  }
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
      const std::map<const llvm::Value *, const llvm::Value *> &names) const {
    s.rename(names);
    return s;
  }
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
  State post(const Transition &t, const State &in) const override {
    if (in.isBottom())
      return in;
    if (t.kind != TransitionKind::Edge || !t.source)
      return in;
    auto begin =
        t.segmentStart ? t.segmentStart->getIterator() : t.source->begin();
    while (begin != t.source->end() && llvm::isa<llvm::PHINode>(*begin))
      ++begin;
    if (blockTransferPolicy_ && blockTransferPolicy_->useBlockWise(t.source)) {
      State out = in;
      const llvm::Function &F = *t.source->getParent();
      const HeapRegionOracle *O = resolveOracle(F.getParent());
      const llvm::DataLayout &dl = F.getParent()->getDataLayout();
      auto havocNonConfined = [&]() {
        out.regionMemory().eraseIf([&](const RegionKey &k) {
          return !O->isStrictlyLocalTo(k.regionId, F);
        });
        for (auto zit = out.zeroInitRegions().begin();
             zit != out.zeroInitRegions().end();) {
          if (!O->isStrictlyLocalTo(*zit, F))
            zit = out.zeroInitRegions().erase(zit);
          else
            ++zit;
        }
      };
      for (auto it = begin; it != t.source->end(); ++it) {
        const llvm::Instruction &I = *it;
        if (&I == t.stopBefore || I.isTerminator())
          break;
        if (needsConservativeMemoryHavoc(I, O != nullptr)) {
          out.clearMemory();
          out.regionMemory().clear();
          out.zeroInitRegions().clear();
        }
        if (O) {
          if (const auto *SI = llvm::dyn_cast<llvm::StoreInst>(&I)) {
            const auto ts = dl.getTypeStoreSize(SI->getValueOperand()->getType());
            if (ts.isScalable()) {
              havocNonConfined();
            } else {
              ResolvedAccess ra = O->resolveAccess(
                  F, &I, SI->getPointerOperand(), ts.getFixedSize(),
                  SI->getValueOperand()->getType());
              if (ra.kind == AccessResolutionKind::ExactTargets) {
                for (const RegionKey &rk : ra.targets)
                  out.zeroInitRegions().erase(rk.regionId);
                out.regionMemory().havocRegions(ra.targets);
              } else if (ra.kind == AccessResolutionKind::Unknown) {
                havocNonConfined();
              }
            }
          } else if (llvm::isa<llvm::AllocaInst>(&I)) {
            ResolvedAccess ra = O->resolveAccess(F, &I, &I, 0, nullptr);
            if (ra.kind == AccessResolutionKind::ExactTargets &&
                !ra.targets.empty()) {
              out.regionMemory().havocRegionId(ra.targets.front().regionId);
              out.zeroInitRegions().erase(ra.targets.front().regionId);
            }
          } else if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
            const CallModRefEffect eff = O->resolveModRef(*CB);
            if (eff.modifiesUnknownMemory) {
              havocNonConfined();
            } else if (!eff.modifiedRegions.empty()) {
              out.regionMemory().havocRegions(eff.modifiedRegions);
              for (const RegionKey &mk : eff.modifiedRegions)
                out.zeroInitRegions().erase(mk.regionId);
            }
          }
        }
        if (I.getType()->isVoidTy())
          continue;
        if (I.getType()->isIntegerTy() || I.getType()->isPointerTy())
          out.set(&I, ExplicitValue::top());
      }
      out = refineForTakenEdge(t, std::move(out));
      return applyIncomingPhis(t, std::move(out));
    }
    State out = in;
    const llvm::Function &F = *t.source->getParent();
    const HeapRegionOracle *O = resolveOracle(F.getParent());
    const llvm::DataLayout &dl = F.getParent()->getDataLayout();
    auto applyCallEffect = [&](const llvm::CallBase &CB) {
      if (!O)
        return;
      const CallModRefEffect eff = O->resolveModRef(CB);
      if (eff.modifiesUnknownMemory) {
        out.regionMemory().eraseIf(
            [&](const RegionKey &k) { return !O->isStrictlyLocalTo(k.regionId, F); });
        for (auto zit = out.zeroInitRegions().begin();
             zit != out.zeroInitRegions().end();) {
          if (!O->isStrictlyLocalTo(*zit, F))
            zit = out.zeroInitRegions().erase(zit);
          else
            ++zit;
        }
      } else if (!eff.modifiedRegions.empty()) {
        out.regionMemory().havocRegions(eff.modifiedRegions);
        for (const RegionKey &mk : eff.modifiedRegions)
          out.zeroInitRegions().erase(mk.regionId);
      }
      if (eff.returnsZeroInitialized && CB.getType()->isPointerTy()) {
        ResolvedAccess ra = O->resolveAccess(F, &CB, &CB, 0, nullptr);
        if (ra.kind == AccessResolutionKind::ExactTargets &&
            ra.targets.size() == 1 && !ra.targets.front().isSummary)
          out.zeroInitRegions().insert(ra.targets.front().regionId);
      }
    };
    for (auto it = begin; it != t.source->end(); ++it) {
      const llvm::Instruction &I = *it;
      if (&I == t.stopBefore || I.isTerminator())
        break;
      if (needsConservativeMemoryHavoc(I, O != nullptr)) {
        out.clearMemory();
        out.regionMemory().clear();
        out.zeroInitRegions().clear();
      }
      if (I.getType()->isVoidTy()) {
        if (O && llvm::isa<llvm::StoreInst>(&I)) {
          auto *SI = llvm::cast<llvm::StoreInst>(&I);
          const llvm::Value *ptr = SI->getPointerOperand();
          llvm::Type *valTy = SI->getValueOperand()->getType();
          const auto ts = dl.getTypeStoreSize(valTy);
          if (!ts.isScalable()) {
            ExplicitValue val = SI->isVolatile()
                                    ? ExplicitValue::top()
                                    : getConst(out, SI->getValueOperand());
            ResolvedAccess ra =
                O->resolveAccess(F, &I, ptr, ts.getFixedSize(), valTy);
            if (ra.kind == AccessResolutionKind::ExactTargets) {
              for (const RegionKey &rk : ra.targets)
                out.zeroInitRegions().erase(rk.regionId);
              out.regionMemory().store(ra.targets, val);
            } else if (ra.kind == AccessResolutionKind::Unknown) {
              out.regionMemory().eraseIf([&](const RegionKey &k) {
                return !O->isStrictlyLocalTo(k.regionId, F);
              });
              for (auto zit = out.zeroInitRegions().begin();
                   zit != out.zeroInitRegions().end();) {
                if (!O->isStrictlyLocalTo(*zit, F))
                  zit = out.zeroInitRegions().erase(zit);
                else
                  ++zit;
              }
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
              out = refineForCondition(std::move(out), CB->getArgOperand(0),
                                       true);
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
        ExplicitValue res;
        if (O && llvm::isa<llvm::AllocaInst>(&I)) {
          ResolvedAccess ra = O->resolveAccess(F, &I, &I, 0, nullptr);
          if (ra.kind == AccessResolutionKind::ExactTargets &&
              !ra.targets.empty()) {
            out.regionMemory().havocRegionId(ra.targets.front().regionId);
            out.zeroInitRegions().erase(ra.targets.front().regionId);
          }
          res = ExplicitValue::top();
        } else if (O && llvm::isa<llvm::LoadInst>(&I)) {
          const auto *LI = llvm::cast<llvm::LoadInst>(&I);
          const auto ts = dl.getTypeStoreSize(LI->getType());
          res = ExplicitValue::top();
          if (!LI->isVolatile() && !ts.isScalable()) {
            ResolvedAccess ra = O->resolveAccess(
                F, &I, LI->getPointerOperand(), ts.getFixedSize(),
                LI->getType());
            if (ra.kind == AccessResolutionKind::ExactTargets &&
                !ra.targets.empty()) {
              bool hasFirst = false;
              for (const RegionKey &k : ra.targets) {
                if (!k.isValid()) {
                  res = ExplicitValue::top();
                  break;
                }
                ExplicitValue v = out.regionMemory().lookup(k);
                if (v.isTop() && k.offset >= 0 && k.size > 0) {
                  if (out.zeroInitRegions().count(k.regionId) != 0) {
                    v = ExplicitValue::constant(0);
                  } else if (auto init = O->lookupGlobalInitForRegion(
                                 k, /*atProgramEntry=*/false, LI->getType())) {
                    if (init->kind == ConstantScalarInit::Kind::NullPointer) {
                      v = ExplicitValue::constant(0);
                    } else if (init->kind ==
                                   ConstantScalarInit::Kind::Integer &&
                               init->intVal.getBitWidth() <= 64) {
                      v = ExplicitValue::constant(
                          init->intVal.getBitWidth() == 1
                              ? (init->intVal.isZero() ? int64_t{0}
                                                       : int64_t{1})
                              : init->intVal.getSExtValue());
                    }
                  }
                }
                res = hasFirst ? res.join(v) : v;
                hasFirst = true;
                if (res.isTop())
                  break;
              }
            }
          }
        } else if (O && llvm::isa<llvm::GetElementPtrInst>(&I)) {
          res = ExplicitValue::top();
        } else {
          res = transferInstruction(I, out);
        }
        out.set(&I, res);
      }
    }
    out = refineForTakenEdge(t, std::move(out));
    return applyIncomingPhis(t, std::move(out));
  }
  State postCall(const Transition &t, const State &callerState) const override {
    if (callerState.isBottom() || !t.call || !t.callee)
      return callerState;
    State projected(false);
    const llvm::Function *caller = t.source ? t.source->getParent() : nullptr;
    const llvm::Module *M =
        t.callee ? t.callee->getParent()
                 : (caller ? caller->getParent() : nullptr);
    const HeapRegionOracle *O = M ? resolveOracle(M) : oracle_;
    for (const auto &kv : callerState.map_) {
      if (!isFunctionLocalValue(caller, kv.first))
        projected.set(kv.first, kv.second);
    }
    for (const auto &kv : callerState.memory_)
      projected.setMemory(kv.first, kv.second);
    projected.regionMemory() = callerState.regionMemory();
    projected.zeroInitRegions() = callerState.zeroInitRegions();
    if (O) {
      projected.regionMemory().eraseIf([&](const RegionKey &k) {
        return (caller && O->isStrictlyLocalTo(k.regionId, *caller)) ||
               O->isLocalAllocaOf(k.regionId, *t.callee);
      });
      for (auto zit = projected.zeroInitRegions().begin();
           zit != projected.zeroInitRegions().end();) {
        if ((caller && O->isStrictlyLocalTo(*zit, *caller)) ||
            O->isLocalAllocaOf(*zit, *t.callee))
          zit = projected.zeroInitRegions().erase(zit);
        else
          ++zit;
      }
    }
    unsigned actualIndex = 0;
    for (const llvm::Argument &formal : t.callee->args()) {
      if (actualIndex >= t.call->arg_size())
        break;
      projected.set(&formal,
                    getConst(callerState, t.call->getArgOperand(actualIndex)));
      ++actualIndex;
    }
    return projected;
  }
  State postCall(const State &callerState) const override {
    return callerState;
  }
  State postReturn(const Transition &t, const State &callerState,
                   const State &calleeSummary) const override {
    if (callerState.isBottom() || calleeSummary.isBottom())
      return bottom();
    State out = callerState;
    const llvm::Function *caller = t.source ? t.source->getParent() : nullptr;
    const llvm::Function *callee = t.callee;
    const HeapRegionOracle *O =
        callee ? resolveOracle(callee->getParent()) : oracle_;
    for (const auto &kv : calleeSummary.map_) {
      if (!isFunctionLocalValue(callee, kv.first))
        out.set(kv.first, kv.second);
    }
    out.memory_.clear();
    for (const auto &kv : calleeSummary.memory_) {
      if (!isFunctionLocalValue(callee, kv.first))
        out.setMemory(kv.first, kv.second);
    }
    out.regionMemory() = calleeSummary.regionMemory();
    out.zeroInitRegions() = calleeSummary.zeroInitRegions();
    if (O) {
      auto privateFrame = [&](uint32_t id) {
        return (callee && O->isLocalAllocaOf(id, *callee)) ||
               (caller && O->isStrictlyLocalTo(id, *caller));
      };
      out.regionMemory().eraseIf(
          [&](const RegionKey &k) { return privateFrame(k.regionId); });
      for (auto zit = out.zeroInitRegions().begin();
           zit != out.zeroInitRegions().end();) {
        if (privateFrame(*zit))
          zit = out.zeroInitRegions().erase(zit);
        else
          ++zit;
      }
    }
    if (O && caller) {
      std::set<uint32_t> privateRegions;
      for (const auto &kv : callerState.regionMemory().entries()) {
        if (O->isStrictlyLocalTo(kv.first.regionId, *caller))
          privateRegions.insert(kv.first.regionId);
      }
      for (const auto &kv : callerState.regionMemory().smashedEntries())
        if (O->isStrictlyLocalTo(kv.first, *caller))
          privateRegions.insert(kv.first);
      for (uint32_t zid : callerState.zeroInitRegions()) {
        if (O->isStrictlyLocalTo(zid, *caller)) {
          privateRegions.insert(zid);
          out.zeroInitRegions().insert(zid);
        }
      }
      // Frame restoration copies constraints, including overlapping cells and
      // all access-width summaries; it does not perform memory writes.
      for (uint32_t region : privateRegions)
        out.regionMemory().copyRegionFrom(callerState.regionMemory(), region);
    }
    if (t.call && !t.call->getType()->isVoidTy())
      out.set(t.call, returnedValue(*callee, calleeSummary));
    return out;
  }
  State postReturn(const State &callerState,
                   const State &calleeSummary) const override {
    return join(callerState, calleeSummary);
  }

  /// Query the known constant value for \p v in \p state if available.
  static std::optional<int64_t> queryConstant(const State &state,
                                              const llvm::Value *v) {
    if (state.isBottom() || !v)
      return std::nullopt;
    const ExplicitValue ev = getConst(state, v);
    return ev.value;
  }

  /// Narrow \p in by assuming \p condition evaluates to \p truthy.
  State assumeCondition(const State &in, const llvm::Value *condition,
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

  static State applyIncomingPhis(const Transition &t, State out) {
    if (out.isBottom())
      return out;
    if (!t.source || !t.target || !t.landsAtBlockEntry())
      return out;
    std::vector<std::pair<const llvm::PHINode *, ExplicitValue>> updates;
    for (const llvm::Instruction &I : *t.target) {
      const auto *phi = llvm::dyn_cast<llvm::PHINode>(&I);
      if (!phi)
        break;
      updates.emplace_back(
          phi, getConst(out, incomingValueForPredecessor(*phi, t.source)));
    }
    for (const auto &u : updates)
      out.set(u.first, u.second);
    return out;
  }

  static std::optional<int64_t> constantIntValue(const llvm::ConstantInt *C) {
    if (!C || C->getBitWidth() > 64)
      return std::nullopt;
    if (C->getBitWidth() == 1)
      return C->isZero() ? int64_t{0} : int64_t{1};
    return C->getSExtValue();
  }

  static int64_t normalizeForBitWidth(int64_t val, unsigned bits) {
    if (bits == 0 || bits >= 64)
      return val;
    if (bits == 1)
      return static_cast<int64_t>(static_cast<uint64_t>(val) & uint64_t{1});
    uint64_t mask = (uint64_t{1} << bits) - 1;
    uint64_t u = static_cast<uint64_t>(val) & mask;
    if (u & (uint64_t{1} << (bits - 1)))
      u |= ~mask;
    return static_cast<int64_t>(u);
  }

  static ExplicitValue getConst(const State &s, const llvm::Value *V) {
    if (s.isBottom())
      return ExplicitValue::top();
    if (!V)
      return ExplicitValue::top();
    if (const auto *C = llvm::dyn_cast<llvm::ConstantInt>(V)) {
      if (const auto val = constantIntValue(C))
        return ExplicitValue::constant(*val);
      return ExplicitValue::top();
    }
    if (const auto *CPN = llvm::dyn_cast<llvm::ConstantPointerNull>(V)) {
      if (CPN->getType()->getPointerAddressSpace() == 0)
        return ExplicitValue::constant(0);
      return ExplicitValue::top();
    }
    auto it = s.map_.find(V);
    if (it != s.map_.end() && !it->second.isTop())
      return it->second;
    return ExplicitValue::top();
  }
  static State bottomState() { return State(true); }

  static bool evaluatePredicate(llvm::CmpInst::Predicate predicate, int64_t lhs,
                                int64_t rhs) {
    switch (predicate) {
    case llvm::CmpInst::ICMP_EQ:
      return lhs == rhs;
    case llvm::CmpInst::ICMP_NE:
      return lhs != rhs;
    case llvm::CmpInst::ICMP_SLT:
      return lhs < rhs;
    case llvm::CmpInst::ICMP_SLE:
      return lhs <= rhs;
    case llvm::CmpInst::ICMP_SGT:
      return lhs > rhs;
    case llvm::CmpInst::ICMP_SGE:
      return lhs >= rhs;
    case llvm::CmpInst::ICMP_ULT:
      return static_cast<uint64_t>(lhs) < static_cast<uint64_t>(rhs);
    case llvm::CmpInst::ICMP_ULE:
      return static_cast<uint64_t>(lhs) <= static_cast<uint64_t>(rhs);
    case llvm::CmpInst::ICMP_UGT:
      return static_cast<uint64_t>(lhs) > static_cast<uint64_t>(rhs);
    case llvm::CmpInst::ICMP_UGE:
      return static_cast<uint64_t>(lhs) >= static_cast<uint64_t>(rhs);
    default:
      return false;
    }
  }

  static State setValue(State out, const llvm::Value *value,
                        ExplicitValue explicitValue) {
    if (!value || llvm::isa<llvm::Constant>(value))
      return out;
    if (out.isBottom())
      return out;
    out.set(value, explicitValue);
    return out;
  }

  static State refineForPredicate(State out, const llvm::ICmpInst &cmp,
                                  bool truthy) {
    llvm::CmpInst::Predicate predicate = cmp.getPredicate();
    if (!truthy)
      predicate = cmp.getInversePredicate();

    const llvm::Value *lhsValue = cmp.getOperand(0);
    const llvm::Value *rhsValue = cmp.getOperand(1);
    const ExplicitValue lhs = getConst(out, lhsValue);
    const ExplicitValue rhs = getConst(out, rhsValue);
    if (!lhs.isTop() && !rhs.isTop()) {
      int64_t lVal = *lhs.value;
      int64_t rVal = *rhs.value;
      if (lhsValue->getType()->isIntegerTy(1) &&
          llvm::CmpInst::isSigned(predicate)) {
        lVal = (lVal & 1) ? int64_t{-1} : int64_t{0};
        rVal = (rVal & 1) ? int64_t{-1} : int64_t{0};
      }
      return evaluatePredicate(predicate, lVal, rVal) ? out : bottomState();
    }

    switch (predicate) {
    case llvm::CmpInst::ICMP_EQ:
      if (!lhs.isTop())
        out = setValue(std::move(out), rhsValue, lhs);
      else if (!rhs.isTop())
        out = setValue(std::move(out), lhsValue, rhs);
      break;
    case llvm::CmpInst::ICMP_NE:
      if (!lhs.isTop() && !rhs.isTop() && lhs.value == rhs.value)
        return bottomState();
      break;
    default:
      break;
    }
    return out;
  }

  static State refineForCondition(State out, const llvm::Value *condition,
                                  bool truthy) {
    if (out.isBottom() || !condition)
      return out;
    if (const auto *constant = llvm::dyn_cast<llvm::ConstantInt>(condition)) {
      return (!constant->isZero() == truthy) ? out : bottomState();
    }
    if (const auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(condition)) {
      out = refineForPredicate(std::move(out), *cmp, truthy);
      if (out.isBottom())
        return out;
    } else if (const auto *zext = llvm::dyn_cast<llvm::ZExtInst>(condition)) {
      if (zext->getSrcTy()->isIntegerTy(1)) {
        out = refineForCondition(std::move(out), zext->getOperand(0), truthy);
        if (out.isBottom())
          return out;
        return setValue(std::move(out), condition,
                        ExplicitValue::constant(truthy ? 1 : 0));
      }
    } else if (const auto *sext = llvm::dyn_cast<llvm::SExtInst>(condition)) {
      if (sext->getSrcTy()->isIntegerTy(1)) {
        out = refineForCondition(std::move(out), sext->getOperand(0), truthy);
        if (out.isBottom())
          return out;
        return setValue(std::move(out), condition,
                        ExplicitValue::constant(truthy ? -1 : 0));
      }
    }

    const ExplicitValue current = getConst(out, condition);
    if (!current.isTop())
      return (*current.value != 0) == truthy ? out : bottomState();
    if (!truthy || condition->getType()->isIntegerTy(1)) {
      return setValue(std::move(out), condition,
                      ExplicitValue::constant(truthy ? 1 : 0));
    }
    return out;
  }

  static State refineForSwitch(const Transition &t, State out,
                               const llvm::SwitchInst &switchInst) {
    const ExplicitValue current = getConst(out, switchInst.getCondition());
    const llvm::BasicBlock *target = t.target;
    if (!target)
      return out;

    if (switchInst.getDefaultDest() == target) {
      if (!current.isTop()) {
        for (const auto &caseHandle : switchInst.cases()) {
          if (caseHandle.getCaseSuccessor() == target)
            continue;
          const auto val = constantIntValue(caseHandle.getCaseValue());
          if (!val.has_value())
            continue;
          if (*current.value == *val)
            return bottomState();
        }
      }
      return out;
    }

    std::vector<int64_t> matchedCases;
    for (const auto &caseHandle : switchInst.cases()) {
      if (caseHandle.getCaseSuccessor() != target)
        continue;
      const auto val = constantIntValue(caseHandle.getCaseValue());
      if (!val.has_value())
        return out;
      matchedCases.push_back(*val);
    }

    if (matchedCases.empty())
      return out;
    if (!current.isTop()) {
      if (std::find(matchedCases.begin(), matchedCases.end(), *current.value) ==
          matchedCases.end())
        return bottomState();
      return out;
    }
    if (matchedCases.size() == 1) {
      return setValue(std::move(out), switchInst.getCondition(),
                      ExplicitValue::constant(matchedCases.front()));
    }
    return out;
  }

  static State refineForTakenEdge(const Transition &t, State out) {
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

  static ExplicitValue returnedValue(const llvm::Function &callee,
                                     const State &calleeSummary) {
    ExplicitValue result = ExplicitValue::top();
    bool sawReturn = false;
    for (const llvm::BasicBlock &bb : callee) {
      const auto *ret = llvm::dyn_cast<llvm::ReturnInst>(bb.getTerminator());
      if (!ret || ret->getNumOperands() == 0)
        continue;
      const ExplicitValue value =
          getConst(calleeSummary, ret->getReturnValue());
      result = sawReturn ? result.join(value) : value;
      sawReturn = true;
    }
    return sawReturn ? result : ExplicitValue::top();
  }

  static ExplicitValue transferInstruction(const llvm::Instruction &I,
                                           const State &state) {
    if (const auto *C = llvm::dyn_cast<llvm::ConstantInt>(&I)) {
      if (const auto val = constantIntValue(C))
        return ExplicitValue::constant(*val);
      return ExplicitValue::top();
    }
    const unsigned bw = I.getType()->isIntegerTy()
                            ? I.getType()->getIntegerBitWidth()
                            : 64;
    if (bw == 0 || bw > 64)
      return ExplicitValue::top();
    switch (I.getOpcode()) {
    case llvm::Instruction::Add: {
      auto L = getConst(state, I.getOperand(0));
      auto R = getConst(state, I.getOperand(1));
      int64_t sum;
      if (!L.isTop() && !R.isTop() &&
          !__builtin_add_overflow(*L.value, *R.value, &sum))
        return ExplicitValue::constant(normalizeForBitWidth(sum, bw));
      return ExplicitValue::top();
    }
    case llvm::Instruction::Sub: {
      auto L = getConst(state, I.getOperand(0));
      auto R = getConst(state, I.getOperand(1));
      int64_t diff;
      if (!L.isTop() && !R.isTop() &&
          !__builtin_sub_overflow(*L.value, *R.value, &diff))
        return ExplicitValue::constant(normalizeForBitWidth(diff, bw));
      return ExplicitValue::top();
    }
    case llvm::Instruction::Mul: {
      auto L = getConst(state, I.getOperand(0));
      auto R = getConst(state, I.getOperand(1));
      int64_t prod;
      if (!L.isTop() && !R.isTop() &&
          !__builtin_mul_overflow(*L.value, *R.value, &prod))
        return ExplicitValue::constant(normalizeForBitWidth(prod, bw));
      return ExplicitValue::top();
    }
    case llvm::Instruction::SDiv: {
      auto L = getConst(state, I.getOperand(0));
      auto R = getConst(state, I.getOperand(1));
      if (!L.isTop() && !R.isTop() && *R.value != 0 &&
          !(*L.value == std::numeric_limits<int64_t>::min() && *R.value == -1))
        return ExplicitValue::constant(
            normalizeForBitWidth(*L.value / *R.value, bw));
      return ExplicitValue::top();
    }
    case llvm::Instruction::UDiv: {
      auto L = getConst(state, I.getOperand(0));
      auto R = getConst(state, I.getOperand(1));
      if (!L.isTop() && !R.isTop()) {
        uint64_t mask = (bw == 64) ? ~uint64_t{0} : ((uint64_t{1} << bw) - 1);
        uint64_t ul = static_cast<uint64_t>(*L.value) & mask;
        uint64_t ur = static_cast<uint64_t>(*R.value) & mask;
        if (ur != 0)
          return ExplicitValue::constant(
              normalizeForBitWidth(static_cast<int64_t>(ul / ur), bw));
      }
      return ExplicitValue::top();
    }
    case llvm::Instruction::SRem: {
      auto L = getConst(state, I.getOperand(0));
      auto R = getConst(state, I.getOperand(1));
      if (!L.isTop() && !R.isTop() && *R.value != 0 &&
          !(*L.value == std::numeric_limits<int64_t>::min() && *R.value == -1))
        return ExplicitValue::constant(
            normalizeForBitWidth(*L.value % *R.value, bw));
      return ExplicitValue::top();
    }
    case llvm::Instruction::URem: {
      auto L = getConst(state, I.getOperand(0));
      auto R = getConst(state, I.getOperand(1));
      if (!L.isTop() && !R.isTop()) {
        uint64_t mask = (bw == 64) ? ~uint64_t{0} : ((uint64_t{1} << bw) - 1);
        uint64_t ul = static_cast<uint64_t>(*L.value) & mask;
        uint64_t ur = static_cast<uint64_t>(*R.value) & mask;
        if (ur != 0)
          return ExplicitValue::constant(
              normalizeForBitWidth(static_cast<int64_t>(ul % ur), bw));
      }
      return ExplicitValue::top();
    }
    case llvm::Instruction::Trunc: {
      auto V = getConst(state, I.getOperand(0));
      if (V.isTop() || !I.getType()->isIntegerTy())
        return ExplicitValue::top();
      return ExplicitValue::constant(normalizeForBitWidth(*V.value, bw));
    }
    case llvm::Instruction::ZExt: {
      const llvm::Value *op0 = I.getOperand(0);
      auto V = getConst(state, op0);
      if (V.isTop() || !op0->getType()->isIntegerTy())
        return ExplicitValue::top();
      unsigned wIn = op0->getType()->getIntegerBitWidth();
      if (wIn == 0 || wIn > 64)
        return ExplicitValue::top();
      if (wIn < 64) {
        uint64_t mask = (uint64_t{1} << wIn) - 1;
        return ExplicitValue::constant(
            static_cast<int64_t>(static_cast<uint64_t>(*V.value) & mask));
      }
      return *V.value >= 0 ? V : ExplicitValue::top();
    }
    case llvm::Instruction::SExt: {
      const llvm::Value *op0 = I.getOperand(0);
      auto V = getConst(state, op0);
      if (V.isTop() || !op0->getType()->isIntegerTy())
        return ExplicitValue::top();
      unsigned wIn = op0->getType()->getIntegerBitWidth();
      if (wIn == 0 || wIn > 64)
        return ExplicitValue::top();
      if (wIn == 64)
        return V;
      uint64_t mask = (uint64_t{1} << wIn) - 1;
      uint64_t u = static_cast<uint64_t>(*V.value) & mask;
      if (u & (uint64_t{1} << (wIn - 1)))
        u |= ~mask;
      return ExplicitValue::constant(static_cast<int64_t>(u));
    }
    case llvm::Instruction::BitCast: {
      const llvm::Value *op0 = I.getOperand(0);
      if ((op0->getType()->isIntegerTy() && I.getType()->isIntegerTy() &&
           op0->getType()->getIntegerBitWidth() == bw) ||
          (op0->getType()->isPointerTy() && I.getType()->isPointerTy()))
        return getConst(state, op0);
      return ExplicitValue::top();
    }
    case llvm::Instruction::PtrToInt:
    case llvm::Instruction::IntToPtr:
      return getConst(state, I.getOperand(0));
    case llvm::Instruction::And: {
      auto L = getConst(state, I.getOperand(0));
      auto R = getConst(state, I.getOperand(1));
      if ((!L.isTop() && *L.value == 0) || (!R.isTop() && *R.value == 0))
        return ExplicitValue::constant(0);
      if (!L.isTop() && !R.isTop())
        return ExplicitValue::constant(
            normalizeForBitWidth(*L.value & *R.value, bw));
      return ExplicitValue::top();
    }
    case llvm::Instruction::Or: {
      auto L = getConst(state, I.getOperand(0));
      auto R = getConst(state, I.getOperand(1));
      if (!L.isTop() && !R.isTop())
        return ExplicitValue::constant(
            normalizeForBitWidth(*L.value | *R.value, bw));
      return ExplicitValue::top();
    }
    case llvm::Instruction::Xor: {
      if (I.getOperand(0) == I.getOperand(1))
        return ExplicitValue::constant(0);
      auto L = getConst(state, I.getOperand(0));
      auto R = getConst(state, I.getOperand(1));
      if (!L.isTop() && !R.isTop())
        return ExplicitValue::constant(
            normalizeForBitWidth(*L.value ^ *R.value, bw));
      return ExplicitValue::top();
    }
    case llvm::Instruction::ICmp: {
      const auto *Cmp = llvm::cast<llvm::ICmpInst>(&I);
      if (bw != 1)
        return ExplicitValue::top();
      const llvm::Value *op0 = Cmp->getOperand(0);
      const llvm::Value *op1 = Cmp->getOperand(1);
      const llvm::CmpInst::Predicate pred = Cmp->getPredicate();
      if (op0 == op1 && (op0->getType()->isIntegerTy() ||
                         op0->getType()->isPointerTy())) {
        switch (pred) {
        case llvm::CmpInst::ICMP_EQ:
        case llvm::CmpInst::ICMP_SLE:
        case llvm::CmpInst::ICMP_SGE:
        case llvm::CmpInst::ICMP_ULE:
        case llvm::CmpInst::ICMP_UGE:
          return ExplicitValue::constant(1);
        case llvm::CmpInst::ICMP_NE:
        case llvm::CmpInst::ICMP_SLT:
        case llvm::CmpInst::ICMP_SGT:
        case llvm::CmpInst::ICMP_ULT:
        case llvm::CmpInst::ICMP_UGT:
          return ExplicitValue::constant(0);
        default:
          return ExplicitValue::top();
        }
      }
      if (!op0->getType()->isIntegerTy() ||
          op0->getType()->getIntegerBitWidth() > 64) {
        return ExplicitValue::top();
      }
      auto L = getConst(state, op0);
      auto R = getConst(state, op1);
      if (!L.isTop() && !R.isTop()) {
        const unsigned opBw = op0->getType()->getIntegerBitWidth();
        int64_t lVal = *L.value;
        int64_t rVal = *R.value;
        if (opBw == 1 && llvm::CmpInst::isSigned(pred)) {
          lVal = (lVal & 1) ? int64_t{-1} : int64_t{0};
          rVal = (rVal & 1) ? int64_t{-1} : int64_t{0};
        } else if (llvm::CmpInst::isUnsigned(pred) && opBw < 64) {
          uint64_t mask = (uint64_t{1} << opBw) - 1;
          lVal = static_cast<int64_t>(static_cast<uint64_t>(lVal) & mask);
          rVal = static_cast<int64_t>(static_cast<uint64_t>(rVal) & mask);
        }
        return ExplicitValue::constant(
            evaluatePredicate(pred, lVal, rVal) ? 1 : 0);
      }
      return ExplicitValue::top();
    }
    case llvm::Instruction::PHI: {
      auto *Phi = llvm::cast<llvm::PHINode>(&I);
      ExplicitValue acc = getConst(state, Phi->getIncomingValue(0));
      for (unsigned i = 1, e = Phi->getNumIncomingValues(); i < e; ++i)
        acc = acc.join(getConst(state, Phi->getIncomingValue(i)));
      return acc;
    }
    case llvm::Instruction::Select: {
      auto C = getConst(state, I.getOperand(0));
      auto T = getConst(state, I.getOperand(1));
      auto F = getConst(state, I.getOperand(2));
      if (!C.isTop())
        return (*C.value != 0) ? T : F;
      return T.join(F);
    }
    default:
      return ExplicitValue::top();
    }
  }

private:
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

