//===-- Verification/Sifa/Domain/NonZeroDomain.h --------------------------===//
//
// Lightweight flat domain tracking definitely-zero/null and definitely-non-zero/
// non-null scalar and pointer values (client support for NullDeref,
// DivisionByZero, and Assertion checking).
//
// Lattice per Value*: Bottom < {Zero, NonZero} < Top (omitted from map).
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalValue.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Operator.h"
#include "llvm/IR/Value.h"
#include "llvm/Support/Casting.h"

#include "Verification/Sifa/BlockTransferPolicy.h"
#include "Verification/Sifa/Cfg/Transition.h"
#include "Verification/Sifa/Domain/AbstractDomain.h"
#include "Verification/Sifa/Domain/MemoryEffects.h"
#include "Verification/Sifa/HeapRegionOracle.h"
#include "Verification/Sifa/RegionMemoryMap.h"

#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <unordered_map>
#include <vector>

namespace llvm {
class Module;
} // namespace llvm

namespace lotus {
class AliasAnalysisWrapper;
namespace sifa {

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
};

class NonZeroState {
public:
  using RegionMap = RegionMemoryMap<NonZeroFact, NonZeroRegionOps>;

  NonZeroState() = default;
  explicit NonZeroState(bool isBottom) : isBottom_(isBottom) {}

  bool isBottom() const { return isBottom_; }
  void setBottom(bool b) {
    isBottom_ = b;
    if (b) {
      facts_.clear();
      regionMemory_.clear();
      zeroInitRegions_.clear();
    }
  }

  static NonZeroFact literalFact(const llvm::Value *v) {
    if (!v)
      return NonZeroFact::Top;
    if (const auto *integer = llvm::dyn_cast<llvm::ConstantInt>(v))
      return integer->isZero() ? NonZeroFact::Zero : NonZeroFact::NonZero;
    if (const auto *null = llvm::dyn_cast<llvm::ConstantPointerNull>(v))
      return null->getType()->getPointerAddressSpace() == 0 ? NonZeroFact::Zero
                                                          : NonZeroFact::Top;
    return NonZeroFact::Top;
  }

  NonZeroFact get(const llvm::Value *v) const {
    if (isBottom_)
      return NonZeroFact::Top;
    auto it = facts_.find(v);
    return (it == facts_.end()) ? NonZeroFact::Top : it->second;
  }

  void set(const llvm::Value *v, NonZeroFact f) {
    if (!v || isBottom_)
      return;
    if (f == NonZeroFact::Top)
      facts_.erase(v);
    else
      facts_[v] = f;
  }

  const std::unordered_map<const llvm::Value *, NonZeroFact> &facts() const {
    return facts_;
  }
  RegionMap &regionMemory() { return regionMemory_; }
  const RegionMap &regionMemory() const { return regionMemory_; }
  std::set<uint32_t> &zeroInitRegions() { return zeroInitRegions_; }
  const std::set<uint32_t> &zeroInitRegions() const {
    return zeroInitRegions_;
  }

  bool operator==(const NonZeroState &rhs) const {
    if (isBottom_ || rhs.isBottom_)
      return isBottom_ == rhs.isBottom_;
    return isBottom_ == rhs.isBottom_ && facts_ == rhs.facts_ &&
           regionMemory_ == rhs.regionMemory_ &&
           zeroInitRegions_ == rhs.zeroInitRegions_;
  }

  NonZeroState meet(const NonZeroState &other) const {
    if (isBottom_ || other.isBottom_)
      return NonZeroState(true);
    bool conflict = false;
    auto intersect = [&](NonZeroFact a, NonZeroFact b) {
      if (a == NonZeroFact::Top)
        return b;
      if (b == NonZeroFact::Top || a == b)
        return a;
      conflict = true;
      return NonZeroFact::Top;
    };
    NonZeroState out;
    for (const auto *state : {this, &other}) {
      for (const auto &entry : state->facts_) {
        out.set(entry.first, intersect(out.get(entry.first), entry.second));
        if (conflict || out.isBottom_)
          return NonZeroState(true);
      }
      out.zeroInitRegions_.insert(state->zeroInitRegions_.begin(),
                                  state->zeroInitRegions_.end());
    }
    out.regionMemory_ = regionMemory_;
    out.regionMemory_.meetWithFn(other.regionMemory_, intersect);
    for (const auto &entry : out.regionMemory_.entries())
      if (out.zeroInitRegions_.count(entry.first.regionId))
        intersect(entry.second, NonZeroFact::Zero);
    for (const auto &entry : out.regionMemory_.smashedEntries())
      if (out.zeroInitRegions_.count(entry.first))
        intersect(entry.second.val, NonZeroFact::Zero);
    return conflict ? NonZeroState(true) : out;
  }
  // Conjunction adds at most one flat-domain fact per name/cell before bottom.
  NonZeroState narrow(const NonZeroState &other) const { return meet(other); }

  void forget(const llvm::Value *v) {
    requireVariable(v);
    facts_.erase(v);
  }
  void project(const std::set<const llvm::Value *> &keep) {
    for (auto it = facts_.begin(); it != facts_.end();)
      if (!llvm::isa<llvm::Constant>(it->first) && !keep.count(it->first))
        it = facts_.erase(it);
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
            "Nonzero renaming must be injective and preserve types");
    }
    if (isBottom_)
      return;
    const auto before = facts_;
    for (const auto &entry : names) {
      facts_.erase(entry.first);
      facts_.erase(entry.second);
    }
    for (const auto &entry : names) {
      const auto value = before.find(entry.first);
      set(entry.second, value == before.end() ? NonZeroFact::Top : value->second);
    }
  }
  void assignCopy(const llvm::Value *destination, const llvm::Value *source) {
    requireVariable(destination);
    if (!source || destination->getType() != source->getType())
      throw std::invalid_argument("Nonzero copy must preserve types");
    if (!isBottom_) {
      // Generic copy treats LLVM values as mutable names. Only literal
      // constants contribute facts not already present in the input state.
      if (llvm::isa<llvm::UndefValue>(source) ||
          llvm::isa<llvm::PoisonValue>(source)) {
        set(destination, NonZeroFact::Top);
        return;
      }
      const bool literal = llvm::isa<llvm::ConstantInt>(source) ||
                           llvm::isa<llvm::ConstantPointerNull>(source);
      const auto value = literal ? literalFact(source) : get(source);
      set(destination, value);
    }
  }

private:
  static void requireVariable(const llvm::Value *v) {
    if (!v || llvm::isa<llvm::Constant>(v) ||
        (!v->getType()->isIntegerTy() && !v->getType()->isPointerTy()))
      throw std::invalid_argument("Expected an integer or pointer variable");
  }
  bool isBottom_ = false;
  std::unordered_map<const llvm::Value *, NonZeroFact> facts_;
  RegionMap regionMemory_;
  std::set<uint32_t> zeroInitRegions_;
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

  State top() const override { return State(false); }
  State bottom() const override { return State(true); }
  bool isBottom(const State &s) const override { return s.isBottom(); }

  bool leq(const State &a, const State &b) const override {
    if (a.isBottom())
      return true;
    if (b.isBottom())
      return false;
    for (const auto &kv : b.facts()) {
      if (a.get(kv.first) != kv.second)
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
    State out(false);
    for (const auto &kv : a.facts()) {
      if (b.get(kv.first) == kv.second)
        out.set(kv.first, kv.second);
    }
    out.regionMemory() = a.regionMemory();
    out.regionMemory().joinWith(b.regionMemory());
    for (uint32_t z : a.zeroInitRegions()) {
      if (b.zeroInitRegions().count(z) != 0)
        out.zeroInitRegions().insert(z);
    }
    return out;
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
    for (const auto &entry : s.facts())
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

  static NonZeroFact queryFact(const State &state, const llvm::Value *v) {
    if (!v || state.isBottom())
      return NonZeroFact::Top;
    const NonZeroFact stored = state.get(v);
    return stored == NonZeroFact::Top ? intrinsicFact(v) : stored;
  }

  /// Narrow \p in by assuming \p condition evaluates to \p truthy.
  State assumeCondition(const State &in, const llvm::Value *condition,
                        bool truthy = true) const {
    return refineForCondition(in, condition, truthy);
  }

  State post(const Transition &t, const State &in) const override {
    if (in.isBottom())
      return in;
    if (t.kind != TransitionKind::Edge || !t.source)
      return in;

    State out = in;
    const llvm::Function &F = *t.source->getParent();
    const HeapRegionOracle *O = resolveOracle(F.getParent());
    const llvm::DataLayout &dl = F.getParent()->getDataLayout();
    auto applyCallEffect = [&](const llvm::CallBase &CB) {
      if (!O)
        return;
      const CallModRefEffect eff = O->resolveModRef(CB);
      if (eff.modifiesUnknownMemory) {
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
      } else if (!eff.modifiedRegions.empty()) {
        out.regionMemory().havocRegions(eff.modifiedRegions);
        for (const RegionKey &mk : eff.modifiedRegions)
          out.zeroInitRegions().erase(mk.regionId);
      }
      if (eff.updatesOptind && eff.optindRegion) {
        out.regionMemory().strongUpdate(*eff.optindRegion,
                                        NonZeroFact::NonZero);
      }
      if (eff.returnsZeroInitialized && CB.getType()->isPointerTy()) {
        ResolvedAccess ra = O->resolveAccess(F, &CB, &CB, 0, nullptr);
        if (ra.kind == AccessResolutionKind::ExactTargets &&
            ra.targets.size() == 1 && !ra.targets.front().isSummary)
          out.zeroInitRegions().insert(ra.targets.front().regionId);
      }
      if (CB.getType()->isPointerTy()) {
        const PointerObjectFacts pof = O->getPointerObjectFacts(F, &CB);
        if (!pof.mayBeNull) {
          out.set(&CB, NonZeroFact::NonZero);
        } else if (eff.returnsAliasToArg0 && !eff.returnsArg0OrNull &&
                   CB.arg_size() >= 1) {
          out.set(&CB, queryFact(out, CB.getArgOperand(0)));
        } else {
          out.set(&CB, NonZeroFact::Top);
        }
      } else if (CB.getType()->isIntegerTy() &&
                 CB.getType()->getIntegerBitWidth() <= 64) {
        if ((eff.returnIntMin && *eff.returnIntMin >= 1) ||
            (eff.returnIntMax && *eff.returnIntMax <= -1)) {
          out.set(&CB, NonZeroFact::NonZero);
        } else if (eff.returnIntMin && eff.returnIntMax &&
                   *eff.returnIntMin == 0 && *eff.returnIntMax == 0) {
          out.set(&CB, NonZeroFact::Zero);
        } else {
          out.set(&CB, NonZeroFact::Top);
        }
      }
    };

    auto it =
        t.segmentStart ? t.segmentStart->getIterator() : t.source->begin();
    while (it != t.source->end() && llvm::isa<llvm::PHINode>(&*it))
      ++it;

    for (; it != t.source->end(); ++it) {
      const llvm::Instruction &I = *it;
      if (&I == t.stopBefore || I.isTerminator())
        break;
      if (needsConservativeMemoryHavoc(I, O != nullptr)) {
        out.regionMemory().clear();
        out.zeroInitRegions().clear();
      }
      if (I.getType()->isVoidTy()) {
        if (O && llvm::isa<llvm::StoreInst>(&I)) {
          const auto *SI = llvm::cast<llvm::StoreInst>(&I);
          llvm::Type *valTy = SI->getValueOperand()->getType();
          const auto ts = dl.getTypeStoreSize(valTy);
          if (!ts.isScalable()) {
            const NonZeroFact vf = SI->isVolatile()
                                       ? NonZeroFact::Top
                                       : queryFact(out, SI->getValueOperand());
            ResolvedAccess ra = O->resolveAccess(
                F, &I, SI->getPointerOperand(), ts.getFixedSize(), valTy);
            if (ra.kind == AccessResolutionKind::ExactTargets) {
              for (const RegionKey &rk : ra.targets)
                out.zeroInitRegions().erase(rk.regionId);
              out.regionMemory().store(ra.targets, vf);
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
        continue;
      }
      if (I.getType()->isIntegerTy() || I.getType()->isPointerTy()) {
        if (O && llvm::isa<llvm::AllocaInst>(&I)) {
          ResolvedAccess ra = O->resolveAccess(F, &I, &I, 0, nullptr);
          if (ra.kind == AccessResolutionKind::ExactTargets &&
              !ra.targets.empty()) {
            out.regionMemory().havocRegionId(ra.targets.front().regionId);
            out.zeroInitRegions().erase(ra.targets.front().regionId);
          }
          out.set(&I, NonZeroFact::NonZero);
        } else if (O && llvm::isa<llvm::LoadInst>(&I)) {
          const auto *LI = llvm::cast<llvm::LoadInst>(&I);
          const auto ts = dl.getTypeStoreSize(LI->getType());
          NonZeroFact loaded = NonZeroFact::Top;
          if (!LI->isVolatile() && !ts.isScalable()) {
            ResolvedAccess ra = O->resolveAccess(
                F, &I, LI->getPointerOperand(), ts.getFixedSize(),
                LI->getType());
            if (ra.kind == AccessResolutionKind::ExactTargets &&
                !ra.targets.empty()) {
              bool hasFirst = false;
              for (const RegionKey &k : ra.targets) {
                if (!k.isValid()) {
                  loaded = NonZeroFact::Top;
                  break;
                }
                NonZeroFact lf = out.regionMemory().lookup(k);
                if (lf == NonZeroFact::Top && k.offset >= 0 && k.size > 0) {
                  if (out.zeroInitRegions().count(k.regionId) != 0) {
                    lf = NonZeroFact::Zero;
                  } else if (auto init = O->lookupGlobalInitForRegion(
                                 k, /*atProgramEntry=*/false, LI->getType())) {
                    if (init->kind == ConstantScalarInit::Kind::NullPointer) {
                      lf = NonZeroFact::Zero;
                    } else if (init->kind ==
                               ConstantScalarInit::Kind::Pointer) {
                      const auto *GV =
                          llvm::dyn_cast_or_null<llvm::GlobalValue>(
                              init->ptrTarget);
                      if (GV && !GV->hasExternalWeakLinkage())
                        lf = NonZeroFact::NonZero;
                    } else if (init->kind ==
                               ConstantScalarInit::Kind::Integer) {
                      lf = init->intVal.isZero() ? NonZeroFact::Zero
                                                 : NonZeroFact::NonZero;
                    }
                  }
                }
                loaded = hasFirst ? joinFacts(loaded, lf) : lf;
                hasFirst = true;
                if (loaded == NonZeroFact::Top)
                  break;
              }
            }
          }
          out.set(&I, loaded);
        } else {
          out.set(&I, transferInstruction(I, out));
        }
      }
    }

    out = refineForTakenEdge(t, std::move(out));
    return applyIncomingPhis(t, std::move(out));
  }

  State postCall(const Transition &t,
                 const State &callerState) const override {
    if (callerState.isBottom() || !t.call || !t.callee)
      return callerState;
    State projected(false);
    const llvm::Function *caller = t.source ? t.source->getParent() : nullptr;
    const llvm::Module *M =
        t.callee ? t.callee->getParent()
                 : (caller ? caller->getParent() : nullptr);
    const HeapRegionOracle *O = M ? resolveOracle(M) : oracle_;
    for (const auto &kv : callerState.facts()) {
      if (!isFunctionLocalValue(caller, kv.first))
        projected.set(kv.first, kv.second);
    }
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
    unsigned actualIdx = 0;
    for (const llvm::Argument &formal : t.callee->args()) {
      if (actualIdx >= t.call->arg_size())
        break;
      const NonZeroFact f =
          queryFact(callerState, t.call->getArgOperand(actualIdx));
      if (f != NonZeroFact::Top)
        projected.set(&formal, f);
      else if (formal.getType()->isPointerTy() &&
               (formal.hasNonNullAttr() ||
                formal.getDereferenceableBytes() > 0))
        projected.set(&formal, NonZeroFact::NonZero);
      ++actualIdx;
    }
    return projected;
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
    for (const auto &kv : calleeSummary.facts()) {
      if (!isFunctionLocalValue(callee, kv.first))
        out.set(kv.first, kv.second);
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
    if (t.call && !t.call->getType()->isVoidTy() && callee) {
      out.set(t.call, returnedFact(*callee, calleeSummary));
    }
    return out;
  }

private:
  static NonZeroFact intrinsicFact(const llvm::Value *v) {
    if (!v)
      return NonZeroFact::Top;
    const auto literal = State::literalFact(v);
    if (literal != NonZeroFact::Top)
      return literal;
    if (llvm::isa<llvm::AllocaInst>(v))
      return NonZeroFact::NonZero;
    if (const auto *global = llvm::dyn_cast<llvm::GlobalValue>(v))
      return global->hasExternalWeakLinkage() ? NonZeroFact::Top
                                            : NonZeroFact::NonZero;
    if (const auto *argument = llvm::dyn_cast<llvm::Argument>(v))
      if (argument->getType()->isPointerTy() &&
          argument->getType()->getPointerAddressSpace() == 0 &&
          (argument->hasNonNullAttr() || argument->getDereferenceableBytes() > 0))
        return NonZeroFact::NonZero;
    return NonZeroFact::Top;
  }

  static NonZeroFact joinFacts(NonZeroFact a, NonZeroFact b) {
    return (a == b) ? a : NonZeroFact::Top;
  }

  static bool isFunctionLocalValue(const llvm::Function *F,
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

  static NonZeroFact transferInstruction(const llvm::Instruction &I,
                                         const State &state) {
    if (llvm::isa<llvm::AllocaInst>(&I))
      return NonZeroFact::NonZero;

    if (const auto *BC = llvm::dyn_cast<llvm::BitCastInst>(&I)) {
      llvm::Type *srcTy = BC->getSrcTy();
      llvm::Type *dstTy = BC->getDestTy();
      if ((srcTy->isPointerTy() && dstTy->isPointerTy()) ||
          (srcTy->isIntegerTy() && dstTy->isIntegerTy())) {
        return queryFact(state, BC->getOperand(0));
      }
      return NonZeroFact::Top;
    }

    if (const auto *ZE = llvm::dyn_cast<llvm::ZExtInst>(&I))
      return queryFact(state, ZE->getOperand(0));
    if (const auto *SE = llvm::dyn_cast<llvm::SExtInst>(&I))
      return queryFact(state, SE->getOperand(0));

    if (const auto *GEP = llvm::dyn_cast<llvm::GetElementPtrInst>(&I)) {
      const NonZeroFact baseFact = queryFact(state, GEP->getPointerOperand());
      if (GEP->isInBounds() && baseFact == NonZeroFact::NonZero &&
          GEP->getType()->getPointerAddressSpace() == 0) {
        return NonZeroFact::NonZero;
      }
      if (GEP->hasAllZeroIndices())
        return baseFact;
      return NonZeroFact::Top;
    }

    if (const auto *Sel = llvm::dyn_cast<llvm::SelectInst>(&I)) {
      const NonZeroFact cf = queryFact(state, Sel->getCondition());
      const NonZeroFact tf = queryFact(state, Sel->getTrueValue());
      const NonZeroFact ff = queryFact(state, Sel->getFalseValue());
      if (cf == NonZeroFact::NonZero)
        return tf;
      if (cf == NonZeroFact::Zero)
        return ff;
      return joinFacts(tf, ff);
    }

    if (const auto *Phi = llvm::dyn_cast<llvm::PHINode>(&I)) {
      if (Phi->getNumIncomingValues() == 0)
        return NonZeroFact::Top;
      NonZeroFact acc = queryFact(state, Phi->getIncomingValue(0));
      for (unsigned i = 1, e = Phi->getNumIncomingValues(); i < e; ++i) {
        acc = joinFacts(acc, queryFact(state, Phi->getIncomingValue(i)));
        if (acc == NonZeroFact::Top)
          break;
      }
      return acc;
    }

    if (const auto *Cmp = llvm::dyn_cast<llvm::ICmpInst>(&I)) {
      const NonZeroFact lf = queryFact(state, Cmp->getOperand(0));
      const NonZeroFact rf = queryFact(state, Cmp->getOperand(1));
      switch (Cmp->getPredicate()) {
      case llvm::CmpInst::ICMP_EQ:
        if (lf == NonZeroFact::Zero && rf == NonZeroFact::Zero)
          return NonZeroFact::NonZero;
        if ((lf == NonZeroFact::Zero && rf == NonZeroFact::NonZero) ||
            (lf == NonZeroFact::NonZero && rf == NonZeroFact::Zero))
          return NonZeroFact::Zero;
        return NonZeroFact::Top;
      case llvm::CmpInst::ICMP_NE:
        if (lf == NonZeroFact::Zero && rf == NonZeroFact::Zero)
          return NonZeroFact::Zero;
        if ((lf == NonZeroFact::Zero && rf == NonZeroFact::NonZero) ||
            (lf == NonZeroFact::NonZero && rf == NonZeroFact::Zero))
          return NonZeroFact::NonZero;
        return NonZeroFact::Top;
      case llvm::CmpInst::ICMP_UGT:
        if (lf == NonZeroFact::Zero)
          return NonZeroFact::Zero;
        if (rf == NonZeroFact::Zero && lf == NonZeroFact::NonZero)
          return NonZeroFact::NonZero;
        return NonZeroFact::Top;
      case llvm::CmpInst::ICMP_ULT:
        if (rf == NonZeroFact::Zero)
          return NonZeroFact::Zero;
        if (lf == NonZeroFact::Zero && rf == NonZeroFact::NonZero)
          return NonZeroFact::NonZero;
        return NonZeroFact::Top;
      default:
        return NonZeroFact::Top;
      }
    }

    return NonZeroFact::Top;
  }

  static State refineFact(State out, const llvm::Value *v, NonZeroFact req) {
    if (out.isBottom() || !v || req == NonZeroFact::Top)
      return out;
    const NonZeroFact cur = queryFact(out, v);
    if (cur != NonZeroFact::Top && cur != req)
      return State(true);
    if (!llvm::isa<llvm::Constant>(v))
      out.set(v, req);
    return out;
  }

  static State refineForPredicate(State out, const llvm::ICmpInst &cmp,
                                  bool truthy) {
    if (out.isBottom())
      return out;
    const llvm::Value *lhs = cmp.getOperand(0);
    const llvm::Value *rhs = cmp.getOperand(1);
    const NonZeroFact lf = queryFact(out, lhs);
    const NonZeroFact rf = queryFact(out, rhs);

    const llvm::CmpInst::Predicate pred =
        truthy ? cmp.getPredicate() : cmp.getInversePredicate();

    switch (pred) {
    case llvm::CmpInst::ICMP_EQ:
      if (lf != NonZeroFact::Top && rf != NonZeroFact::Top && lf != rf) {
        // Zero != NonZero; note two NonZero values could still differ, only
        // Zero vs NonZero is a contradiction.
        return State(true);
      }
      if (rf != NonZeroFact::Top)
        out = refineFact(std::move(out), lhs, rf);
      if (lf != NonZeroFact::Top && !out.isBottom())
        out = refineFact(std::move(out), rhs, lf);
      return out;
    case llvm::CmpInst::ICMP_NE:
      if (lf == NonZeroFact::Zero && rf == NonZeroFact::Zero)
        return State(true);
      if (rf == NonZeroFact::Zero)
        return refineFact(std::move(out), lhs, NonZeroFact::NonZero);
      if (lf == NonZeroFact::Zero)
        return refineFact(std::move(out), rhs, NonZeroFact::NonZero);
      return out;
    case llvm::CmpInst::ICMP_SGT:
    case llvm::CmpInst::ICMP_UGT:
      if (rf == NonZeroFact::Zero)
        return refineFact(std::move(out), lhs, NonZeroFact::NonZero);
      if (pred == llvm::CmpInst::ICMP_SGT && lf == NonZeroFact::Zero)
        return refineFact(std::move(out), rhs, NonZeroFact::NonZero);
      if (pred == llvm::CmpInst::ICMP_UGT && lf == NonZeroFact::Zero)
        return State(true); // 0 > unsigned x is impossible
      return out;
    case llvm::CmpInst::ICMP_SLT:
      if (rf == NonZeroFact::Zero || lf == NonZeroFact::Zero) {
        // x < 0 or 0 < y means x != 0 / y != 0
        if (rf == NonZeroFact::Zero)
          out = refineFact(std::move(out), lhs, NonZeroFact::NonZero);
        if (lf == NonZeroFact::Zero && !out.isBottom())
          out = refineFact(std::move(out), rhs, NonZeroFact::NonZero);
      }
      return out;
    case llvm::CmpInst::ICMP_ULT:
      if (rf == NonZeroFact::Zero)
        return State(true); // x <u 0 impossible
      if (lf == NonZeroFact::Zero)
        return refineFact(std::move(out), rhs, NonZeroFact::NonZero);
      return out;
    default:
      return out;
    }
  }

  static State refineForCondition(State out, const llvm::Value *cond,
                                  bool truthy, unsigned depth = 0) {
    if (out.isBottom() || !cond)
      return out;
    if (const auto *C = llvm::dyn_cast<llvm::ConstantInt>(cond))
      return ((!C->isZero()) == truthy) ? out : State(true);
    if (const auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(cond)) {
      out = refineForPredicate(std::move(out), *cmp, truthy);
      if (out.isBottom())
        return out;
    } else if (const auto *bo = llvm::dyn_cast<llvm::BinaryOperator>(cond)) {
      if (bo->getType()->isIntegerTy(1) && depth < 8) {
        if (bo->getOpcode() == llvm::Instruction::And && truthy) {
          out = refineForCondition(std::move(out), bo->getOperand(0), true,
                                   depth + 1);
          out = refineForCondition(std::move(out), bo->getOperand(1), true,
                                   depth + 1);
          if (out.isBottom())
            return out;
        } else if (bo->getOpcode() == llvm::Instruction::Or && !truthy) {
          out = refineForCondition(std::move(out), bo->getOperand(0), false,
                                   depth + 1);
          out = refineForCondition(std::move(out), bo->getOperand(1), false,
                                   depth + 1);
          if (out.isBottom())
            return out;
        } else if (bo->getOpcode() == llvm::Instruction::Xor) {
          if (const auto *c0 =
                  llvm::dyn_cast<llvm::ConstantInt>(bo->getOperand(0))) {
            if (c0->getBitWidth() == 1) {
              out = refineForCondition(std::move(out), bo->getOperand(1),
                                       c0->isOne() ? !truthy : truthy,
                                       depth + 1);
              if (out.isBottom())
                return out;
            }
          } else if (const auto *c1 =
                         llvm::dyn_cast<llvm::ConstantInt>(bo->getOperand(1))) {
            if (c1->getBitWidth() == 1) {
              out = refineForCondition(std::move(out), bo->getOperand(0),
                                       c1->isOne() ? !truthy : truthy,
                                       depth + 1);
              if (out.isBottom())
                return out;
            }
          }
        }
      }
    } else if (const auto *zext = llvm::dyn_cast<llvm::ZExtInst>(cond)) {
      if (zext->getSrcTy()->isIntegerTy(1) && depth < 8) {
        out = refineForCondition(std::move(out), zext->getOperand(0), truthy,
                                 depth + 1);
        if (out.isBottom())
          return out;
      }
    } else if (const auto *sext = llvm::dyn_cast<llvm::SExtInst>(cond)) {
      if (sext->getSrcTy()->isIntegerTy(1) && depth < 8) {
        out = refineForCondition(std::move(out), sext->getOperand(0), truthy,
                                 depth + 1);
        if (out.isBottom())
          return out;
      }
    }
    return refineFact(std::move(out), cond,
                      truthy ? NonZeroFact::NonZero : NonZeroFact::Zero);
  }

  static State refineForTakenEdge(const Transition &t, State out) {
    if (out.isBottom() || !t.source || t.stopBefore != nullptr ||
        !t.landsAtBlockEntry())
      return out;
    const llvm::Instruction *term = t.source->getTerminator();
    if (const auto *br = llvm::dyn_cast<llvm::BranchInst>(term)) {
      if (!br->isConditional())
        return out;
      if (br->getSuccessor(0) == br->getSuccessor(1))
        return br->getSuccessor(0) == t.target ? out : State(true);
      if (br->getSuccessor(0) == t.target)
        return refineForCondition(std::move(out), br->getCondition(), true);
      if (br->getSuccessor(1) == t.target)
        return refineForCondition(std::move(out), br->getCondition(), false);
      return State(true);
    }
    if (const auto *sw = llvm::dyn_cast<llvm::SwitchInst>(term)) {
      const llvm::Value *cond = sw->getCondition();
      const llvm::BasicBlock *target = t.target;
      if (!target)
        return out;
      if (sw->getDefaultDest() == target) {
        for (const auto &ch : sw->cases()) {
          if (ch.getCaseSuccessor() != target &&
              ch.getCaseValue()->isZero()) {
            return refineFact(std::move(out), cond, NonZeroFact::NonZero);
          }
        }
        return out;
      }
      bool hasCases = false;
      NonZeroFact acc = NonZeroFact::Top;
      for (const auto &ch : sw->cases()) {
        if (ch.getCaseSuccessor() != target)
          continue;
        NonZeroFact cf =
            ch.getCaseValue()->isZero() ? NonZeroFact::Zero : NonZeroFact::NonZero;
        if (!hasCases) {
          acc = cf;
          hasCases = true;
        } else {
          acc = joinFacts(acc, cf);
        }
      }
      if (hasCases && acc != NonZeroFact::Top)
        return refineFact(std::move(out), cond, acc);
    }
    return out;
  }

  static State applyIncomingPhis(const Transition &t, State out) {
    if (out.isBottom() || !t.source)
      return out;
    if (!t.target) {
      if (t.stopBefore == nullptr && t.targetOrdinal == 0 &&
          t.source->getParent() && !t.source->getParent()->empty()) {
        if (const auto *ret = llvm::dyn_cast_or_null<llvm::ReturnInst>(
                t.source->getTerminator())) {
          if (ret->getNumOperands() > 0) {
            out.set(&t.source->getParent()->getEntryBlock(),
                    queryFact(out, ret->getReturnValue()));
          }
        }
      }
      return out;
    }
    if (!t.landsAtBlockEntry())
      return out;
    std::vector<std::pair<const llvm::PHINode *, NonZeroFact>> updates;
    for (const llvm::Instruction &I : *t.target) {
      const auto *phi = llvm::dyn_cast<llvm::PHINode>(&I);
      if (!phi)
        break;
      const int idx =
          phi->getBasicBlockIndex(const_cast<llvm::BasicBlock *>(t.source));
      const llvm::Value *inc =
          idx >= 0 ? phi->getIncomingValue(static_cast<unsigned>(idx))
                   : nullptr;
      updates.emplace_back(phi, queryFact(out, inc));
    }
    for (const auto &u : updates)
      out.set(u.first, u.second);
    return out;
  }

  static NonZeroFact returnedFact(const llvm::Function &callee,
                                  const State &calleeSummary) {
    if (!callee.empty()) {
      const NonZeroFact slot = calleeSummary.get(&callee.getEntryBlock());
      if (slot != NonZeroFact::Top)
        return slot;
    }
    NonZeroFact result = NonZeroFact::Top;
    bool sawReturn = false;
    for (const llvm::BasicBlock &bb : callee) {
      const auto *ret = llvm::dyn_cast<llvm::ReturnInst>(bb.getTerminator());
      if (!ret || ret->getNumOperands() == 0)
        continue;
      const NonZeroFact f = queryFact(calleeSummary, ret->getReturnValue());
      result = sawReturn ? joinFacts(result, f) : f;
      sawReturn = true;
      if (result == NonZeroFact::Top)
        break;
    }
    return sawReturn ? result : NonZeroFact::Top;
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
