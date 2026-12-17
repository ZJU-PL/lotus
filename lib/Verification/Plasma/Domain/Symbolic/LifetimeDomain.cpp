//===-- Verification/Plasma/Domain/Symbolic/LifetimeDomain.cpp --------------===//
//
// Out-of-line implementations for LifetimeDomain.
//
//===----------------------------------------------------------------------===//

#include "Verification/Plasma/Domain/Symbolic/LifetimeDomain.h"
#include "Verification/Plasma/Domain/Primitives/MemoryEffects.h"
#include "Verification/Plasma/Memory/ScalarFrame.h"

#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Operator.h"
#include "llvm/Support/Casting.h"

#include <algorithm>
#include <iterator>
#include <limits>
#include <set>
#include <utility>

namespace lotus {
namespace plasma {

namespace {

const llvm::Module *getModuleForValue(const llvm::Value *V) {
  if (!V)
    return nullptr;
  if (const auto *Arg = llvm::dyn_cast<llvm::Argument>(V))
    return Arg->getParent() ? Arg->getParent()->getParent() : nullptr;
  if (const auto *BB = llvm::dyn_cast<llvm::BasicBlock>(V))
    return BB->getModule();
  if (const auto *I = llvm::dyn_cast<llvm::Instruction>(V))
    return I->getFunction() ? I->getFunction()->getParent() : nullptr;
  if (const auto *GV = llvm::dyn_cast<llvm::GlobalValue>(V))
    return GV->getParent();
  return nullptr;
}

const llvm::Function *getFunctionForValue(const llvm::Value *V) {
  if (!V)
    return nullptr;
  if (const auto *I = llvm::dyn_cast<llvm::Instruction>(V))
    return I->getFunction();
  if (const auto *Arg = llvm::dyn_cast<llvm::Argument>(V))
    return Arg->getParent();
  if (const auto *BB = llvm::dyn_cast<llvm::BasicBlock>(V))
    return BB->getParent();
  return nullptr;
}

bool isDeallocatorName(llvm::StringRef name) {
  return name == "free" || name == "__free" || name == "cfree" ||
         name == "_ZdlPv" || name == "_ZdaPv" || name == "_ZdlPvm" ||
         name == "_ZdaPvm" || name == "_ZdlPvj" || name == "_ZdaPvj" ||
         name == "_ZdlPvSt11align_val_t" || name == "_ZdaPvSt11align_val_t" ||
         name == "_ZdlPvmSt11align_val_t" || name == "_ZdaPvmSt11align_val_t" ||
         name == "_ZdlPvRKSt9nothrow_t" || name == "_ZdaPvRKSt9nothrow_t";
}

bool isAllocatorName(llvm::StringRef name) {
  return name == "malloc" || name == "__malloc" || name == "calloc" ||
         name == "__calloc" || name == "aligned_alloc" || name == "valloc" ||
         name == "pvalloc" || name == "strdup" || name == "strndup" ||
         name == "_Znwm" || name == "_Znam" || name == "_Znwj" ||
         name == "_Znaj" || name == "_ZnwmRKSt9nothrow_t" ||
         name == "_ZnamRKSt9nothrow_t";
}

bool isThrowingNewName(llvm::StringRef name) {
  return name == "_Znwm" || name == "_Znam" || name == "_Znwj" ||
         name == "_Znaj";
}

bool isReallocName(llvm::StringRef name) {
  return name == "realloc" || name == "reallocf" || name == "reallocarray";
}

bool isNoEffectIntrinsic(const llvm::CallBase &CB) {
  if (llvm::isa<llvm::DbgInfoIntrinsic>(&CB))
    return true;
  if (const llvm::Function *callee = CB.getCalledFunction()) {
    switch (callee->getIntrinsicID()) {
    case llvm::Intrinsic::donothing:
    case llvm::Intrinsic::invariant_start:
    case llvm::Intrinsic::invariant_end:
    case llvm::Intrinsic::var_annotation:
    case llvm::Intrinsic::ptr_annotation:
    case llvm::Intrinsic::annotation:
    case llvm::Intrinsic::prefetch:
      return true;
    default:
      break;
    }
  }
  return false;
}

Interval constantAllocSizeInterval(const HeapRegionOracle *oracle,
                                   uint32_t regionId) {
  if (!oracle || !regionId)
    return Interval::top();
  if (auto sz = oracle->getConstantObjectSizeBytes(regionId)) {
    if (*sz <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max()))
      return Interval::point(static_cast<int64_t>(*sz));
  }
  return Interval::top();
}

// A SeaDSA equivalence class is a may-alias relation, not a proof that a
// particular dynamic object was freed. Fields with the same base already
// share its lifetime, irrespective of their byte offsets. Propagate only
// weak effects to other region names for that object, including recent ones.
void updateLifetime(LifetimeState &state, const HeapRegionOracle *oracle,
                    uint32_t id, LifetimeValue value, bool strong) {
  if (strong)
    state.setRegionLifetime(id, value);
  else
    state.weakUpdateRegionLifetime(id, value);
  if (!oracle)
    return;
  const auto *regions = oracle->seaDsaRegions();
  if (!regions)
    return;
  const uint32_t canonical = oracle->canonicalizeRegionId(id);
  for (uint32_t peer : regions->equivalentRegions(canonical)) {
    if (!peer || peer == canonical)
      continue;
    state.weakUpdateRegionLifetime(peer, value);
    if (auto recent = oracle->findRecentRegion(peer))
      state.weakUpdateRegionLifetime(*recent, value);
  }
}

std::set<uint32_t> commonGenerations(const std::set<uint32_t> &a,
                                     const std::set<uint32_t> &b) {
  std::set<uint32_t> common;
  std::set_intersection(a.begin(), a.end(), b.begin(), b.end(),
                        std::inserter(common, common.end()));
  return common;
}

} // namespace

//===----------------------------------------------------------------------===//
// LifetimeState
//===----------------------------------------------------------------------===//

void LifetimeState::setBottom(bool b) {
  isBottom_ = b;
  if (b) {
    unchangedRecent_.clear();
    regionLifetimes_ = LifetimeMap();
    pointers_ = PointerMap();
    pointerRegionMemory_.clear();
  }
}

LifetimeValue LifetimeState::getRegionLifetime(uint32_t regionId) const {
  if (isBottom_)
    return LifetimeValue::bottom();
  if (!regionId)
    return LifetimeValue::top();
  if (const LifetimeValue *lv = regionLifetimes_.find(regionId))
    return *lv;
  return LifetimeValue::top();
}

void LifetimeState::setRegionLifetime(uint32_t regionId, LifetimeValue val) {
  if (!regionId || isBottom_)
    return;
  if (val.isBottom()) {
    setBottom(true);
    return;
  }
  if (val.isTop())
    regionLifetimes_ = regionLifetimes_.erase(regionId);
  else
    regionLifetimes_ = regionLifetimes_.set(regionId, val);
}

void LifetimeState::weakUpdateRegionLifetime(uint32_t regionId,
                                             LifetimeValue val) {
  if (!regionId || isBottom_ || val.isBottom())
    return;
  const LifetimeValue cur = getRegionLifetime(regionId);
  setRegionLifetime(regionId, cur.join(val));
}

void LifetimeState::forgetRegionLifetime(uint32_t regionId) {
  if (!regionId || isBottom_)
    return;
  regionLifetimes_ = regionLifetimes_.erase(regionId);
}

std::optional<PointerAbstractValue>
LifetimeState::getPointer(const llvm::Value *v) const {
  if (isBottom_ || !v)
    return std::nullopt;
  if (const PointerAbstractValue *pv = pointers_.find(v))
    return *pv;
  return std::nullopt;
}

void LifetimeState::setPointer(const llvm::Value *v, PointerAbstractValue pv) {
  if (!v || isBottom_)
    return;
  if (pv.isBottom()) {
    setBottom(true);
    return;
  }
  if (pv.isTop())
    pointers_ = pointers_.erase(v);
  else
    pointers_ = pointers_.set(v, std::move(pv));
}

void LifetimeState::forgetPointer(const llvm::Value *v) {
  if (!v || isBottom_)
    return;
  pointers_ = pointers_.erase(v);
}

bool LifetimeState::operator==(const LifetimeState &other) const {
  if (isBottom_ || other.isBottom_)
    return isBottom_ == other.isBottom_;
  return regionLifetimes_ == other.regionLifetimes_ &&
         unchangedRecent_ == other.unchangedRecent_ &&
         pointers_ == other.pointers_ &&
         pointerRegionMemory_ == other.pointerRegionMemory_;
}

bool LifetimeState::leq(const LifetimeState &other) const {
  if (isBottom_)
    return true;
  if (other.isBottom_)
    return false;
  if (!std::includes(unchangedRecent_.begin(), unchangedRecent_.end(),
                     other.unchangedRecent_.begin(),
                     other.unchangedRecent_.end()))
    return false;
  if (!regionLifetimes_.leq(
          other.regionLifetimes_,
          [](LifetimeValue a, LifetimeValue b) { return a.leq(b); })) {
    return false;
  }
  if (!pointers_.leq(other.pointers_, [](const PointerAbstractValue &a,
                                         const PointerAbstractValue &b) {
        return a.leq(b);
      })) {
    return false;
  }
  return pointerRegionMemory_.leq(other.pointerRegionMemory_);
}

LifetimeState LifetimeState::join(const LifetimeState &other) const {
  if (isBottom_)
    return other;
  if (other.isBottom_)
    return *this;
  LifetimeState out(false);
  out.unchangedRecent_ =
      commonGenerations(unchangedRecent_, other.unchangedRecent_);
  out.regionLifetimes_ = regionLifetimes_.intersectKeys(
      other.regionLifetimes_,
      [](LifetimeValue a, LifetimeValue b) -> std::optional<LifetimeValue> {
        const LifetimeValue j = a.join(b);
        return j.isTop() ? std::nullopt : std::optional<LifetimeValue>(j);
      });
  out.pointers_ = pointers_.intersectKeys(
      other.pointers_,
      [](const PointerAbstractValue &a,
         const PointerAbstractValue &b) -> std::optional<PointerAbstractValue> {
        PointerAbstractValue j = a.join(b);
        return j.isTop() ? std::nullopt
                         : std::optional<PointerAbstractValue>(std::move(j));
      });
  out.pointerRegionMemory_ = pointerRegionMemory_;
  out.pointerRegionMemory_.joinWith(other.pointerRegionMemory_);
  return out;
}

LifetimeState LifetimeState::widen(const LifetimeState &other) const {
  if (other.isBottom_)
    return *this;
  if (isBottom_)
    return other;
  LifetimeState out(false);
  out.unchangedRecent_ =
      commonGenerations(unchangedRecent_, other.unchangedRecent_);
  // LifetimeValue has finite height (2), so join terminates immediately.
  out.regionLifetimes_ = regionLifetimes_.intersectKeys(
      other.regionLifetimes_,
      [](LifetimeValue a, LifetimeValue b) -> std::optional<LifetimeValue> {
        const LifetimeValue w = a.widen(b);
        return w.isTop() ? std::nullopt : std::optional<LifetimeValue>(w);
      });
  out.pointers_ = pointers_.intersectKeys(
      other.pointers_,
      [](const PointerAbstractValue &a,
         const PointerAbstractValue &b) -> std::optional<PointerAbstractValue> {
        PointerAbstractValue w = a.widen(b);
        return w.isTop() ? std::nullopt
                         : std::optional<PointerAbstractValue>(std::move(w));
      });
  out.pointerRegionMemory_ = pointerRegionMemory_;
  out.pointerRegionMemory_.widenWith(other.pointerRegionMemory_);
  return out;
}

LifetimeState LifetimeState::meet(const LifetimeState &other) const {
  if (isBottom_ || other.isBottom_)
    return LifetimeState::bottom();
  bool conflict = false;
  LifetimeState out(false);
  out.unchangedRecent_ = unchangedRecent_;
  out.unchangedRecent_.insert(other.unchangedRecent_.begin(),
                              other.unchangedRecent_.end());
  out.regionLifetimes_ = regionLifetimes_.unionKeys(
      other.regionLifetimes_,
      [&](LifetimeValue a, LifetimeValue b) -> std::optional<LifetimeValue> {
        if (conflict)
          return std::nullopt;
        const LifetimeValue m = a.meet(b);
        if (m.isBottom()) {
          conflict = true;
          return std::nullopt;
        }
        return m.isTop() ? std::nullopt : std::optional<LifetimeValue>(m);
      });
  if (conflict)
    return LifetimeState::bottom();

  out.pointers_ = pointers_.unionKeys(
      other.pointers_,
      [&](const PointerAbstractValue &a,
          const PointerAbstractValue &b)
          -> std::optional<PointerAbstractValue> {
        if (conflict)
          return std::nullopt;
        PointerAbstractValue m = a.narrow(b);
        if (m.isBottom()) {
          conflict = true;
          return std::nullopt;
        }
        return m.isTop() ? std::nullopt
                         : std::optional<PointerAbstractValue>(std::move(m));
      });
  if (conflict)
    return LifetimeState::bottom();

  out.pointerRegionMemory_ = pointerRegionMemory_;
  out.pointerRegionMemory_.meetWithFn(
      other.pointerRegionMemory_,
      [&](const PointerAbstractValue &a, const PointerAbstractValue &b) {
        PointerAbstractValue m = a.narrow(b);
        if (m.isBottom())
          conflict = true;
        return m;
      });
  if (conflict)
    return LifetimeState::bottom();
  return out;
}

LifetimeState LifetimeState::narrow(const LifetimeState &other) const {
  return meet(other);
}

void LifetimeState::print(llvm::raw_ostream &os) const {
  if (isBottom_) {
    os << "  (bottom)\n";
    return;
  }
  if (isTop()) {
    os << "  (top)\n";
    return;
  }
  regionLifetimes_.forEach([&](uint32_t rid, LifetimeValue lv) {
    os << "  region#" << rid << " : " << lv.name() << "\n";
  });
  pointers_.forEach([&](const llvm::Value *v, const PointerAbstractValue &pv) {
    os << "  ptr ";
    if (v && v->hasName())
      os << v->getName();
    else if (v)
      v->printAsOperand(os, false);
    else
      os << "<null>";
    os << " -> ";
    if (pv.isDefinitelyNull()) {
      os << "null";
    } else if (pv.kind == PointerAbstractValue::BaseKind::KnownSet) {
      os << "{";
      bool first = true;
      for (uint32_t rid : pv.regionIds) {
        if (!first)
          os << ",";
        os << "r" << rid;
        first = false;
      }
      if (pv.mayBeNull)
        os << (first ? "null" : ",null");
      os << "}";
    } else {
      os << (pv.mayBeNull ? "unknown?" : "unknown!null");
    }
    os << "\n";
  });
}

//===----------------------------------------------------------------------===//
// LifetimeDomain
//===----------------------------------------------------------------------===//

const HeapRegionOracle *
LifetimeDomain::resolveOracle(const llvm::Module *M) const {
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

bool LifetimeDomain::isFunctionLocalValue(const llvm::Function *F,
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

void LifetimeDomain::seedGlobals(State &state, const llvm::Module &M,
                                 const HeapRegionOracle *oracle) {
  if (state.isBottom() || !oracle)
    return;
  for (const llvm::GlobalVariable &GV : M.globals()) {
    if (auto rid = oracle->getGlobalRegionId(&GV))
      state.setRegionLifetime(*rid, LifetimeValue::allocated());
  }
}

PointerAbstractValue LifetimeDomain::resolvePointerValue(
    const State &state, const llvm::Value *ptr, const HeapRegionOracle *oracle,
    const llvm::DataLayout *dl, const llvm::Function *F, unsigned depth) {
  if (state.isBottom())
    return PointerAbstractValue::bottom();
  if (!ptr || !ptr->getType()->isPointerTy())
    return PointerAbstractValue::top();
  if (auto tracked = state.getPointer(ptr))
    return *tracked;
  if (llvm::isa<llvm::ConstantPointerNull>(ptr))
    return PointerAbstractValue::nullPtr();
  if (llvm::isa<llvm::UndefValue>(ptr) || llvm::isa<llvm::PoisonValue>(ptr))
    return PointerAbstractValue::top();

  if (const auto *GV = llvm::dyn_cast<llvm::GlobalVariable>(ptr)) {
    if (oracle) {
      if (auto rid = oracle->getGlobalRegionId(GV)) {
        return PointerAbstractValue::singleton(
            *rid, Interval::point(0), constantAllocSizeInterval(oracle, *rid),
            GV->hasExternalWeakLinkage());
      }
    }
    PointerAbstractValue pv = PointerAbstractValue::top();
    pv.mayBeNull = GV->hasExternalWeakLinkage();
    return pv;
  }

  if (const auto *Fn = llvm::dyn_cast<llvm::Function>(ptr)) {
    PointerAbstractValue pv = PointerAbstractValue::top();
    pv.mayBeNull = Fn->hasExternalWeakLinkage();
    return pv;
  }

  if (depth < 8) {
    if (const auto *BC = llvm::dyn_cast<llvm::BitCastOperator>(ptr))
      return resolvePointerValue(state, BC->getOperand(0), oracle, dl, F,
                                 depth + 1);
    if (const auto *ASC = llvm::dyn_cast<llvm::AddrSpaceCastOperator>(ptr))
      return resolvePointerValue(state, ASC->getOperand(0), oracle, dl, F,
                                 depth + 1);
    if (const auto *GEP = llvm::dyn_cast<llvm::GEPOperator>(ptr)) {
      PointerAbstractValue base = resolvePointerValue(
          state, GEP->getPointerOperand(), oracle, dl, F, depth + 1);
      Interval delta = Interval::top();
      if (dl) {
        delta = computeGepByteDelta(
            *GEP, *dl, [](const llvm::Value *) { return Interval::top(); });
      }
      return addPointerOffset(base, delta, GEP->isInBounds());
    }
    if (const auto *FI = llvm::dyn_cast<llvm::FreezeInst>(ptr))
      return resolvePointerValue(state, FI->getOperand(0), oracle, dl, F,
                                 depth + 1);
  }

  if (oracle) {
    const llvm::Function *ctxF = F ? F : getFunctionForValue(ptr);
    if (const auto *AI = llvm::dyn_cast<llvm::AllocaInst>(ptr)) {
      if (ctxF) {
        if (auto rid = oracle->getCanonicalAllocationRegionId(*ctxF, *AI)) {
          return PointerAbstractValue::singleton(
              *rid, Interval::point(0), constantAllocSizeInterval(oracle, *rid),
              false);
        }
      }
    }
    if (ctxF) {
      const llvm::Instruction *ctxInst =
          llvm::dyn_cast<llvm::Instruction>(ptr);
      const ResolvedAccess ra =
          oracle->resolveAccess(*ctxF, ctxInst, ptr, 0, nullptr);
      if (ra.kind == AccessResolutionKind::NullOnly)
        return PointerAbstractValue::nullPtr();
      if (ra.kind == AccessResolutionKind::ExactTargets &&
          !ra.targets.empty()) {
        PointerAbstractValue pv;
        pv.kind = PointerAbstractValue::BaseKind::KnownSet;
        const PointerObjectFacts facts =
            oracle->getPointerObjectFacts(*ctxF, ptr);
        pv.mayBeNull = facts.mayBeNull;
        for (const RegionKey &rk : ra.targets) {
          if (rk.isValid()) {
            pv.regionIds.insert(rk.regionId);
            // An untracked pointer resolved statically may denote either the
            // most recent heap object or a previous allocation at that site.
            if (auto recent = oracle->findRecentRegion(rk.regionId))
              pv.regionIds.insert(*recent);
          }
        }
        if (pv.regionIds.size() > PointerAbstractValue::kMaxTrackedBases) {
          pv.kind = PointerAbstractValue::BaseKind::Unknown;
          pv.regionIds.clear();
        } else if (pv.regionIds.size() == 1) {
          const RegionKey &rk = ra.targets.front();
          if (rk.offset >= 0)
            pv.offset = Interval::point(rk.offset);
          pv.allocBytes = constantAllocSizeInterval(oracle, rk.regionId);
        }
        return pv;
      }
    }
  }
  return PointerAbstractValue::top();
}

LifetimeValue LifetimeDomain::queryRegionLifetime(const State &s,
                                                  uint32_t regionId) {
  return s.getRegionLifetime(regionId);
}

PointerAbstractValue
LifetimeDomain::queryPointer(const State &s, const llvm::Value *ptr,
                             const HeapRegionOracle *oracle) {
  const llvm::Module *M = getModuleForValue(ptr);
  const llvm::DataLayout *dl = M ? &M->getDataLayout() : nullptr;
  const llvm::Function *F = getFunctionForValue(ptr);
  return resolvePointerValue(s, ptr, oracle, dl, F);
}

LifetimeValue
LifetimeDomain::queryPointerLifetime(const State &s, const llvm::Value *ptr,
                                     const HeapRegionOracle *oracle) {
  if (s.isBottom())
    return LifetimeValue::bottom();
  const PointerAbstractValue pv = queryPointer(s, ptr, oracle);
  if (pv.isBottom())
    return LifetimeValue::bottom();
  if (pv.kind != PointerAbstractValue::BaseKind::KnownSet ||
      pv.regionIds.empty()) {
    return LifetimeValue::top();
  }
  bool first = true;
  LifetimeValue acc = LifetimeValue::top();
  for (uint32_t rid : pv.regionIds) {
    LifetimeValue lv = s.getRegionLifetime(rid);
    if (lv.isTop() && oracle) {
      if (const RegionMeta *meta = oracle->getRegionMeta(rid)) {
        // A merged heap/global node is not a proof of permanent lifetime.
        if (llvm::isa_and_nonnull<llvm::GlobalVariable>(meta->canonicalAlloc))
          lv = LifetimeValue::allocated();
      }
    }
    acc = first ? lv : acc.join(lv);
    first = false;
    if (acc.isTop())
      break;
  }
  return first ? LifetimeValue::top() : acc;
}

LifetimeDomain::State
LifetimeDomain::refineForCondition(State out, const llvm::Value *cond,
                                   bool truthy, const HeapRegionOracle *oracle,
                                   const llvm::DataLayout *dl, unsigned depth) {
  if (out.isBottom() || !cond || depth > 8)
    return out;
  if (const auto *CI = llvm::dyn_cast<llvm::ConstantInt>(cond))
    return ((!CI->isZero()) == truthy) ? out : State::bottom();

  if (const auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(cond)) {
    const llvm::Value *lhs = cmp->getOperand(0);
    const llvm::Value *rhs = cmp->getOperand(1);
    const bool lhsNull = llvm::isa<llvm::ConstantPointerNull>(lhs);
    const bool rhsNull = llvm::isa<llvm::ConstantPointerNull>(rhs);
    if (lhsNull != rhsNull) {
      const llvm::Value *ptrVal = lhsNull ? rhs : lhs;
      if (ptrVal->getType()->isPointerTy() && !llvm::isa<llvm::Constant>(ptrVal)) {
        const llvm::CmpInst::Predicate pred =
            truthy ? cmp->getPredicate() : cmp->getInversePredicate();
        const llvm::Function *F = cmp->getFunction();
        PointerAbstractValue cur =
            resolvePointerValue(out, ptrVal, oracle, dl, F);
        if (pred == llvm::CmpInst::ICMP_EQ) {
          if (cur.isDefinitelyNonNull())
            return State::bottom();
          out.setPointer(ptrVal, PointerAbstractValue::nullPtr());
        } else if (pred == llvm::CmpInst::ICMP_NE) {
          if (cur.isDefinitelyNull())
            return State::bottom();
          cur.mayBeNull = false;
          out.setPointer(ptrVal, std::move(cur));
        }
      }
    }
    return out;
  }

  if (const auto *BO = llvm::dyn_cast<llvm::BinaryOperator>(cond)) {
    if (BO->getType()->isIntegerTy(1)) {
      if (BO->getOpcode() == llvm::Instruction::And && truthy) {
        out = refineForCondition(std::move(out), BO->getOperand(0), true,
                                 oracle, dl, depth + 1);
        return refineForCondition(std::move(out), BO->getOperand(1), true,
                                  oracle, dl, depth + 1);
      }
      if (BO->getOpcode() == llvm::Instruction::Or && !truthy) {
        out = refineForCondition(std::move(out), BO->getOperand(0), false,
                                 oracle, dl, depth + 1);
        return refineForCondition(std::move(out), BO->getOperand(1), false,
                                  oracle, dl, depth + 1);
      }
      if (BO->getOpcode() == llvm::Instruction::Xor) {
        if (const auto *c0 =
                llvm::dyn_cast<llvm::ConstantInt>(BO->getOperand(0))) {
          if (c0->getBitWidth() == 1) {
            return refineForCondition(std::move(out), BO->getOperand(1),
                                      c0->isOne() ? !truthy : truthy, oracle,
                                      dl, depth + 1);
          }
        } else if (const auto *c1 =
                       llvm::dyn_cast<llvm::ConstantInt>(BO->getOperand(1))) {
          if (c1->getBitWidth() == 1) {
            return refineForCondition(std::move(out), BO->getOperand(0),
                                      c1->isOne() ? !truthy : truthy, oracle,
                                      dl, depth + 1);
          }
        }
      }
    }
  }

  if (const auto *ZE = llvm::dyn_cast<llvm::ZExtInst>(cond)) {
    if (ZE->getSrcTy()->isIntegerTy(1))
      return refineForCondition(std::move(out), ZE->getOperand(0), truthy,
                                oracle, dl, depth + 1);
  }
  if (const auto *SE = llvm::dyn_cast<llvm::SExtInst>(cond)) {
    if (SE->getSrcTy()->isIntegerTy(1))
      return refineForCondition(std::move(out), SE->getOperand(0), truthy,
                                oracle, dl, depth + 1);
  }
  return out;
}

LifetimeDomain::State
LifetimeDomain::assumeCondition(const State &in, const llvm::Value *condition,
                                bool truthy) const {
  const llvm::Module *M = getModuleForValue(condition);
  const HeapRegionOracle *O = M ? resolveOracle(M) : oracle_;
  const llvm::DataLayout *dl = M ? &M->getDataLayout() : nullptr;
  return refineForCondition(in, condition, truthy, O, dl);
}

LifetimeDomain::State
LifetimeDomain::refineForTakenEdge(const Transition &t, State out,
                                   const HeapRegionOracle *oracle,
                                   const llvm::DataLayout *dl) {
  if (out.isBottom() || !t.source || t.stopBefore != nullptr ||
      !t.landsAtBlockEntry()) {
    return out;
  }
  const llvm::Instruction *term = t.source->getTerminator();
  if (const auto *br = llvm::dyn_cast_or_null<llvm::BranchInst>(term)) {
    if (!br->isConditional())
      return out;
    if (br->getSuccessor(0) == br->getSuccessor(1))
      return br->getSuccessor(0) == t.target ? out : State::bottom();
    if (br->getSuccessor(0) == t.target)
      return refineForCondition(std::move(out), br->getCondition(), true,
                                oracle, dl);
    if (br->getSuccessor(1) == t.target)
      return refineForCondition(std::move(out), br->getCondition(), false,
                                oracle, dl);
    return State::bottom();
  }
  return out;
}

LifetimeDomain::State
LifetimeDomain::applyIncomingPhis(const Transition &t, State out,
                                  const HeapRegionOracle *oracle,
                                  const llvm::DataLayout *dl) {
  if (out.isBottom() || !t.source)
    return out;
  const llvm::Function *F = t.source->getParent();
  if (!t.target) {
    if (t.stopBefore == nullptr && t.targetOrdinal == 0 && F && !F->empty()) {
      if (const auto *ret = llvm::dyn_cast_or_null<llvm::ReturnInst>(
              t.source->getTerminator())) {
        if (ret->getNumOperands() > 0 &&
            ret->getReturnValue()->getType()->isPointerTy()) {
          out.setPointer(
              &F->getEntryBlock(),
              resolvePointerValue(out, ret->getReturnValue(), oracle, dl, F));
        }
      }
    }
    return out;
  }
  if (!t.landsAtBlockEntry())
    return out;

  std::vector<std::pair<const llvm::PHINode *, PointerAbstractValue>> updates;
  for (const llvm::Instruction &I : *t.target) {
    const auto *phi = llvm::dyn_cast<llvm::PHINode>(&I);
    if (!phi)
      break;
    if (!phi->getType()->isPointerTy())
      continue;
    const int idx =
        phi->getBasicBlockIndex(const_cast<llvm::BasicBlock *>(t.source));
    const llvm::Value *inc =
        idx >= 0 ? phi->getIncomingValue(static_cast<unsigned>(idx)) : nullptr;
    updates.emplace_back(phi, resolvePointerValue(out, inc, oracle, dl, F));
  }
  for (auto &u : updates)
    out.setPointer(u.first, std::move(u.second));
  return out;
}

PointerAbstractValue LifetimeDomain::returnedPointer(
    const llvm::Function &callee, const State &calleeSummary,
    const HeapRegionOracle *oracle, const llvm::DataLayout *dl) {
  if (!callee.empty()) {
    if (auto slot = calleeSummary.getPointer(&callee.getEntryBlock()))
      return *slot;
  }
  bool sawReturn = false;
  PointerAbstractValue result = PointerAbstractValue::top();
  for (const llvm::BasicBlock &bb : callee) {
    const auto *ret = llvm::dyn_cast<llvm::ReturnInst>(bb.getTerminator());
    if (!ret || ret->getNumOperands() == 0 ||
        !ret->getReturnValue()->getType()->isPointerTy()) {
      continue;
    }
    PointerAbstractValue pv = resolvePointerValue(
        calleeSummary, ret->getReturnValue(), oracle, dl, &callee);
    result = sawReturn ? result.join(pv) : std::move(pv);
    sawReturn = true;
    if (result.isTop())
      break;
  }
  return sawReturn ? result : PointerAbstractValue::top();
}

LifetimeDomain::State LifetimeDomain::applyBlockWiseHavoc(
    llvm::BasicBlock *bb, const State &in,
    const llvm::Instruction *segmentStart,
    const llvm::Instruction *stopBefore) const {
  if (in.isBottom() || !bb)
    return in;
  State out = in;
  const llvm::Function &F = *bb->getParent();
  const llvm::Module *M = F.getParent();
  const HeapRegionOracle *O = resolveOracle(M);

  auto havocNonStrictlyLocal = [&]() {
    if (!O) {
      out.pointerRegionMemory().clear();
      out.regionLifetimes() = LifetimeState::LifetimeMap();
      return;
    }
    out.pointerRegionMemory().eraseIf(
        [&](const RegionKey &k) { return !O->isStrictlyLocalTo(k.regionId, F); });
    std::vector<uint32_t> toWeak;
    out.regionLifetimes().forEach([&](uint32_t rid, LifetimeValue) {
      const RegionMeta *meta = O->getRegionMeta(rid);
      if (!O->isStrictlyLocalTo(rid, F) && (!meta || !meta->isGlobal))
        toWeak.push_back(rid);
    });
    for (uint32_t rid : toWeak)
      out.forgetRegionLifetime(rid);
  };

  auto it = segmentStart ? segmentStart->getIterator() : bb->begin();
  while (it != bb->end() && llvm::isa<llvm::PHINode>(&*it))
    ++it;
  for (; it != bb->end(); ++it) {
    const llvm::Instruction &I = *it;
    if (&I == stopBefore || I.isTerminator())
      break;
    if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
      if (isNoEffectIntrinsic(*CB))
        continue;
    }
    if (needsConservativeMemoryHavoc(I, O != nullptr) || I.mayWriteToMemory())
      havocNonStrictlyLocal();
    if (I.getType()->isPointerTy())
      out.forgetPointer(&I);
  }
  return out;
}

LifetimeDomain::State LifetimeDomain::applyBlockTransfer(
    llvm::BasicBlock *bb, const State &in,
    const llvm::Instruction *segmentStart,
    const llvm::Instruction *stopBefore) const {
  if (in.isBottom() || !bb)
    return in;
  State out = in;
  const llvm::Function &F = *bb->getParent();
  const llvm::Module *M = F.getParent();
  const HeapRegionOracle *O = resolveOracle(M);
  const llvm::DataLayout &dl = M->getDataLayout();

  auto havocNonStrictlyLocalPtrMem = [&]() {
    if (!O) {
      out.pointerRegionMemory().clear();
      return;
    }
    out.pointerRegionMemory().eraseIf(
        [&](const RegionKey &k) { return !O->isStrictlyLocalTo(k.regionId, F); });
  };

  auto havocNonStackConfinedPtrMem = [&]() {
    if (!O) {
      out.pointerRegionMemory().clear();
      return;
    }
    out.pointerRegionMemory().eraseIf(
        [&](const RegionKey &k) { return !O->isStackConfinedTo(k.regionId, F); });
  };

  auto deallocatePointer = [&](const llvm::Value *ptr, bool isHeapFree) {
    if (!ptr || !ptr->getType()->isPointerTy())
      return;
    const PointerAbstractValue pv = resolvePointerValue(out, ptr, O, &dl, &F);
    if (pv.isDefinitelyNull())
      return;
    if (pv.kind == PointerAbstractValue::BaseKind::KnownSet &&
        !pv.regionIds.empty()) {
      bool canStrong = false;
      if (pv.regionIds.size() == 1 && O) {
        const uint32_t rid = *pv.regionIds.begin();
        if (O->isSingleLiveObjectRegion(rid) && !O->findRecentRegion(rid)) {
          if (!pv.mayBeNull) {
            canStrong = true;
          } else if (const RegionMeta *meta = O->getRegionMeta(rid)) {
            if (meta->canonicalAlloc &&
                ptr->stripPointerCasts() == meta->canonicalAlloc) {
              // Freeing the unique allocation site value itself: whenever
              // `rid` actually exists (allocation returned non-null), `ptr`
              // points directly to `rid` and deallocates it.
              canStrong = true;
            }
          }
        }
      }
      if (canStrong) {
        updateLifetime(out, O, *pv.regionIds.begin(),
                       LifetimeValue::deallocated(), /*strong=*/true);
      } else {
        for (uint32_t rid : pv.regionIds)
          updateLifetime(out, O, rid, LifetimeValue::deallocated(),
                         /*strong=*/false);
      }
      return;
    }

    // Unknown pointer target: soundly weak-join Deallocated onto potentially
    // affected regions (only heap regions for free/delete; all non-global
    // regions for lifetime.end).
    std::vector<uint32_t> affected;
    out.regionLifetimes().forEach([&](uint32_t rid, LifetimeValue) {
      if (!O) {
        affected.push_back(rid);
        return;
      }
      const RegionMeta *meta = O->getRegionMeta(rid);
      if (isHeapFree) {
        if (!meta || meta->isHeap)
          affected.push_back(rid);
      } else {
        if (!meta || !meta->isGlobal)
          affected.push_back(rid);
      }
    });
    for (uint32_t rid : affected)
      updateLifetime(out, O, rid, LifetimeValue::deallocated(),
                     /*strong=*/false);
  };

  auto markAllocatedRegion = [&](uint32_t rid, bool definite) {
    if (!O || !rid)
      return;
    updateLifetime(out, O, rid, LifetimeValue::allocated(),
                   definite && O->isSingleLiveObjectRegion(rid));
  };

  // A new generation of a heap site must not resurrect a previously freed
  // object. Retire old aliases in registers and in stored pointer fields.
  auto freshHeapObject = [&](uint32_t summary) {
    const auto *meta = O->getRegionMeta(summary);
    if (!meta || !meta->isHeap || meta->isGlobal) {
      out.weakUpdateRegionLifetime(summary, LifetimeValue::allocated());
      return summary;
    }
    const uint32_t recent = O->getOrCreateRecentRegion(summary);
    if (!recent || recent == summary) {
      out.weakUpdateRegionLifetime(summary, LifetimeValue::allocated());
      return summary;
    }
    out.unchangedRecent_.erase(recent);
    out.weakUpdateRegionLifetime(summary, out.getRegionLifetime(recent));
    out.pointerRegionMemory().foldRecentToSummary(recent, summary);
    const auto before = out.pointers();
    before.forEach([&](const llvm::Value *v, PointerAbstractValue pv) {
      if (pv.regionIds.count(recent)) {
        pv.replaceRegionId(recent, summary);
        out.setPointer(v, std::move(pv));
      }
    });
    out.pointerRegionMemory().transformValues([&](PointerAbstractValue &pv) {
      pv.replaceRegionId(recent, summary);
    });
    out.setRegionLifetime(recent, LifetimeValue::allocated());
    return recent;
  };

  // Resolve memory containing a pointer separately from its stored value.
  // RegionMemoryMap::copyRange snapshots the source and supports overlap.
  auto access = [&](const llvm::Instruction &inst, const llvm::Value *ptr,
                    uint64_t bytes, llvm::Type *ty = nullptr) {
    auto ra = O->resolveAccess(F, &inst, ptr, bytes, ty);
    recoverExactAccessOffsets(ra, ptr, O, dl);
    if (ra.kind != AccessResolutionKind::ExactTargets)
      return ra;
    const auto pv = resolvePointerValue(out, ptr, O, &dl, &F);
    for (auto &key : ra.targets) {
      if (auto recent = O->findRecentRegion(key.regionId)) {
        if (pv.regionIds.size() == 1 && pv.regionIds.count(*recent)) {
          key.regionId = *recent;
          if (pv.offset.isPoint() && *pv.offset.lo >= 0)
            key.offset = *pv.offset.lo;
          key.isSummary = key.isWholeObject();
        } else if (!pv.regionIds.count(key.regionId) ||
                   pv.regionIds.count(*recent)) {
          // A static summary cannot select between the two generations.
          return ResolvedAccess{};
        }
      }
    }
    return ra;
  };

  auto copyPointers = [&](const llvm::Instruction &inst, const llvm::Value *dst,
                          const llvm::Value *src, const llvm::Value *length,
                          bool isVolatile) {
    const auto *count = llvm::dyn_cast<llvm::ConstantInt>(length);
    if (count && count->isZero())
      return;
    if (!O) {
      out.pointerRegionMemory().clear();
      return;
    }
    const uint64_t bytes = count ? count->getLimitedValue() : 0;
    const auto dstRa = access(inst, dst, bytes);
    if (dstRa.kind != AccessResolutionKind::ExactTargets) {
      havocNonStrictlyLocalPtrMem();
      return;
    }
    if (bytes && count->getValue().getActiveBits() <= 64 && !isVolatile &&
        dstRa.targets.size() == 1) {
      const auto srcRa = access(inst, src, bytes);
      if (srcRa.kind == AccessResolutionKind::ExactTargets &&
          srcRa.targets.size() == 1) {
        const auto &d = dstRa.targets.front();
        const auto &s = srcRa.targets.front();
        if (d.isValid() && s.isValid() && !d.isWholeObject() &&
            !s.isWholeObject()) {
          out.pointerRegionMemory().copyRange(
              d.regionId, d.offset, s.regionId, s.offset, bytes,
              dstRa.canStrongUpdate());
          return;
        }
      }
    }
    out.pointerRegionMemory().havocRegions(dstRa.targets);
  };

  auto it = segmentStart ? segmentStart->getIterator() : bb->begin();
  while (it != bb->end() && llvm::isa<llvm::PHINode>(&*it))
    ++it;

  for (; it != bb->end(); ++it) {
    const llvm::Instruction &I = *it;
    if (&I == stopBefore || I.isTerminator())
      break;

    if (const auto *AI = llvm::dyn_cast<llvm::AllocaInst>(&I)) {
      if (O) {
        if (auto rid = O->getCanonicalAllocationRegionId(F, *AI)) {
          markAllocatedRegion(*rid, /*definite=*/true);
          out.setPointer(
              AI, PointerAbstractValue::singleton(
                      *rid, Interval::point(0),
                      constantAllocSizeInterval(O, *rid), false));
        } else {
          PointerAbstractValue pv = PointerAbstractValue::top();
          pv.mayBeNull = false;
          out.setPointer(AI, std::move(pv));
        }
      } else {
        PointerAbstractValue pv = PointerAbstractValue::top();
        pv.mayBeNull = false;
        out.setPointer(AI, std::move(pv));
      }
      continue;
    }

    if (const auto *GEP = llvm::dyn_cast<llvm::GetElementPtrInst>(&I)) {
      const PointerAbstractValue base =
          resolvePointerValue(out, GEP->getPointerOperand(), O, &dl, &F);
      const Interval delta = computeGepByteDelta(
          *llvm::cast<llvm::GEPOperator>(GEP), dl,
          [](const llvm::Value *) { return Interval::top(); });
      out.setPointer(GEP, addPointerOffset(base, delta, GEP->isInBounds()));
      continue;
    }

    if (const auto *BC = llvm::dyn_cast<llvm::BitCastInst>(&I)) {
      if (BC->getType()->isPointerTy()) {
        if (BC->getSrcTy()->isPointerTy()) {
          out.setPointer(
              BC, resolvePointerValue(out, BC->getOperand(0), O, &dl, &F));
        } else {
          out.forgetPointer(BC);
        }
      }
      continue;
    }

    if (const auto *ASC = llvm::dyn_cast<llvm::AddrSpaceCastInst>(&I)) {
      if (ASC->getType()->isPointerTy() && ASC->getSrcTy()->isPointerTy()) {
        out.setPointer(
            ASC, resolvePointerValue(out, ASC->getOperand(0), O, &dl, &F));
      }
      continue;
    }

    if (const auto *FI = llvm::dyn_cast<llvm::FreezeInst>(&I)) {
      if (FI->getType()->isPointerTy()) {
        out.setPointer(FI,
                       resolvePointerValue(out, FI->getOperand(0), O, &dl, &F));
      }
      continue;
    }

    if (const auto *Sel = llvm::dyn_cast<llvm::SelectInst>(&I)) {
      if (Sel->getType()->isPointerTy()) {
        const PointerAbstractValue tv =
            resolvePointerValue(out, Sel->getTrueValue(), O, &dl, &F);
        const PointerAbstractValue fv =
            resolvePointerValue(out, Sel->getFalseValue(), O, &dl, &F);
        out.setPointer(Sel, tv.join(fv));
      }
      continue;
    }

    if (const auto *SI = llvm::dyn_cast<llvm::StoreInst>(&I)) {
      const llvm::Value *valOp = SI->getValueOperand();
      llvm::Type *valTy = valOp->getType();
      if (!O) {
        out.pointerRegionMemory().clear();
        continue;
      }
      const llvm::TypeSize ts = dl.getTypeStoreSize(valTy);
      if (ts.isScalable()) {
        havocNonStrictlyLocalPtrMem();
        continue;
      }
      const auto ra = access(*SI, SI->getPointerOperand(), ts.getFixedSize(),
                             valTy);
      if (ra.kind == AccessResolutionKind::ExactTargets) {
        if (!SI->isVolatile() && valTy->isPointerTy()) {
          const PointerAbstractValue pvStore =
              resolvePointerValue(out, valOp, O, &dl, &F);
          out.pointerRegionMemory().store(ra.targets, pvStore);
        } else {
          out.pointerRegionMemory().havocRegions(ra.targets);
        }
      } else if (ra.kind == AccessResolutionKind::Unknown) {
        havocNonStrictlyLocalPtrMem();
      }
      continue;
    }

    if (const auto *LI = llvm::dyn_cast<llvm::LoadInst>(&I)) {
      if (!LI->getType()->isPointerTy())
        continue;
      if (LI->isVolatile() || !O) {
        out.forgetPointer(LI);
        continue;
      }
      const llvm::TypeSize ts = dl.getTypeStoreSize(LI->getType());
      if (ts.isScalable()) {
        out.forgetPointer(LI);
        continue;
      }
      const auto ra = access(*LI, LI->getPointerOperand(), ts.getFixedSize(),
                             LI->getType());
      if (ra.kind == AccessResolutionKind::ExactTargets &&
          !ra.targets.empty()) {
        PointerAbstractValue loaded = out.pointerRegionMemory().load(ra.targets);
        if (loaded.isTop() && ra.targets.size() == 1) {
          if (auto init = O->lookupGlobalInitForRegion(
                  ra.targets.front(), /*atProgramEntry=*/false, LI->getType())) {
            if (init->kind == ConstantScalarInit::Kind::NullPointer)
              loaded = PointerAbstractValue::nullPtr();
            else if (init->kind == ConstantScalarInit::Kind::Pointer &&
                     init->ptrTarget)
              loaded = resolvePointerValue(out, init->ptrTarget, O, &dl, &F);
          }
        }
        out.setPointer(LI, std::move(loaded));
      } else {
        out.forgetPointer(LI);
      }
      continue;
    }

    if (const auto *MSI = llvm::dyn_cast<llvm::MemSetInst>(&I)) {
      if (!O) {
        out.pointerRegionMemory().clear();
        continue;
      }
      const auto ra = access(*MSI, MSI->getRawDest(), 0);
      if (ra.kind != AccessResolutionKind::ExactTargets) {
        havocNonStrictlyLocalPtrMem();
      } else {
        for (const RegionKey &rk : ra.targets)
          out.pointerRegionMemory().havocRegionId(rk.regionId);
      }
      continue;
    }

    if (const auto *MTI = llvm::dyn_cast<llvm::MemTransferInst>(&I)) {
      copyPointers(*MTI, MTI->getRawDest(), MTI->getRawSource(),
                   MTI->getLength(), MTI->isVolatile());
      continue;
    }

    if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
      if (isNoEffectIntrinsic(*CB))
        continue;

      const llvm::Value *calleeOp =
          CB->getCalledOperand() ? CB->getCalledOperand()->stripPointerCasts()
                                 : nullptr;
      const auto *callee = llvm::dyn_cast_or_null<llvm::Function>(calleeOp);
      const llvm::StringRef cname =
          callee ? callee->getName() : llvm::StringRef();

      if (callee) {
        const llvm::Intrinsic::ID iid = callee->getIntrinsicID();
        if (iid == llvm::Intrinsic::assume || cname == "__VERIFIER_assume" ||
            cname == "__CPROVER_assume") {
          if (CB->arg_size() >= 1) {
            out = refineForCondition(std::move(out), CB->getArgOperand(0), true,
                                     O, &dl);
            if (out.isBottom())
              return out;
          }
          continue;
        }
        if (iid == llvm::Intrinsic::lifetime_start) {
          if (CB->arg_size() >= 2) {
            const PointerAbstractValue pv =
                resolvePointerValue(out, CB->getArgOperand(1), O, &dl, &F);
            if (pv.kind == PointerAbstractValue::BaseKind::KnownSet) {
              for (uint32_t rid : pv.regionIds)
                markAllocatedRegion(rid, pv.singleKnownRegionId().has_value());
            }
          }
          continue;
        }
        if (iid == llvm::Intrinsic::lifetime_end) {
          if (CB->arg_size() >= 2)
            deallocatePointer(CB->getArgOperand(1), /*isHeapFree=*/false);
          continue;
        }
      }

      if (isDeallocatorName(cname)) {
        if (CB->arg_size() >= 1)
          deallocatePointer(CB->getArgOperand(0), /*isHeapFree=*/true);
        continue;
      }

      if (callee && callee->isDeclaration() &&
          (cname == "memcpy" || cname == "memmove") && CB->arg_size() == 3 &&
          CB->getArgOperand(0)->getType()->isPointerTy() &&
          CB->getArgOperand(1)->getType()->isPointerTy()) {
        copyPointers(I, CB->getArgOperand(0), CB->getArgOperand(1),
                     CB->getArgOperand(2), /*isVolatile=*/false);
        if (CB->getType()->isPointerTy())
          out.setPointer(CB, resolvePointerValue(out, CB->getArgOperand(0), O,
                                                &dl, &F));
        continue;
      }

      if (isReallocName(cname)) {
        PointerAbstractValue oldPv = PointerAbstractValue::top();
        if (CB->arg_size() >= 1) {
          const llvm::Value *oldPtr = CB->getArgOperand(0);
          oldPv = resolvePointerValue(out, oldPtr, O, &dl, &F);
          if (!oldPv.isDefinitelyNull()) {
            // realloc may free the old object on success or leave it live on
            // failure / in-place resize -> weak-join Deallocated.
            if (oldPv.kind == PointerAbstractValue::BaseKind::KnownSet) {
              for (uint32_t rid : oldPv.regionIds)
                updateLifetime(out, O, rid, LifetimeValue::deallocated(),
                               /*strong=*/false);
            } else {
              deallocatePointer(oldPtr, /*isHeapFree=*/true);
            }
          }
        }
        if (CB->getType()->isPointerTy()) {
          if (O) {
            if (auto newRid = O->getCanonicalAllocationRegionId(F, *CB)) {
              const auto live = freshHeapObject(*newRid);
              out.setPointer(
                  CB, PointerAbstractValue::singleton(
                          live, Interval::point(0),
                          constantAllocSizeInterval(O, *newRid), true));
            } else {
              out.forgetPointer(CB);
            }
          } else {
            out.forgetPointer(CB);
          }
        }
        continue;
      }

      if (!O) {
        if (CB->mayWriteToMemory()) {
          out.pointerRegionMemory().clear();
          // Conservatively forget tracked lifetimes on unknown opaque calls.
          out.regionLifetimes() = LifetimeState::LifetimeMap();
        }
        if (CB->getType()->isPointerTy())
          out.forgetPointer(CB);
        continue;
      }

      const CallModRefEffect eff = O->resolveModRef(*CB);
      if (eff.returnsFreshAllocation || isAllocatorName(cname)) {
        if (CB->getType()->isPointerTy()) {
          const bool nullable = !isThrowingNewName(cname) &&
                                !CB->hasRetAttr(llvm::Attribute::NonNull) &&
                                !(callee && callee->hasRetAttribute(
                                                llvm::Attribute::NonNull));
          if (auto rid = O->getCanonicalAllocationRegionId(F, *CB)) {
            const auto live = freshHeapObject(*rid);
            out.setPointer(
                CB, PointerAbstractValue::singleton(
                        live, Interval::point(0),
                        constantAllocSizeInterval(O, *rid), nullable));
          } else {
            PointerAbstractValue pv = PointerAbstractValue::top();
            pv.mayBeNull = nullable;
            out.setPointer(CB, std::move(pv));
          }
        }
        continue;
      }

      // General external / unmodeled call.
      if (eff.modifiesUnknownMemory) {
        havocNonStrictlyLocalPtrMem();
        // An opaque write does not imply deallocation if the callee promises
        // not to free. Otherwise lose lifetime facts for all heap aliases.
        std::vector<uint32_t> heapRids;
        out.regionLifetimes().forEach([&](uint32_t rid, LifetimeValue) {
          const RegionMeta *meta = O->getRegionMeta(rid);
          if (!meta || meta->isHeap)
            heapRids.push_back(rid);
        });
        if (!CB->hasFnAttr(llvm::Attribute::NoFree))
          for (uint32_t rid : heapRids)
            updateLifetime(out, O, rid, LifetimeValue::deallocated(),
                           /*strong=*/false);
      } else {
        auto modified = eff.modifiedRegions;
        for (auto key : eff.modifiedRegions) {
          if (auto recent = O->findRecentRegion(key.regionId)) {
            key.regionId = *recent;
            modified.push_back(key);
          }
        }
        out.pointerRegionMemory().havocRegions(modified);
        if (eff.modifiesEscapedOrGlobals)
          havocNonStackConfinedPtrMem();
      }

      if (CB->getType()->isPointerTy()) {
        if (eff.returnsAliasToArg0 && CB->arg_size() >= 1) {
          PointerAbstractValue p0 =
              resolvePointerValue(out, CB->getArgOperand(0), O, &dl, &F);
          if (eff.returnsArg0OrNull)
            p0.mayBeNull = true;
          if (eff.returnsAliasSubpointer)
            p0.offset = Interval::top();
          out.setPointer(CB, std::move(p0));
        } else {
          out.forgetPointer(CB);
        }
      }
      continue;
    }

    if (needsConservativeMemoryHavoc(I, O != nullptr))
      havocNonStrictlyLocalPtrMem();

    if (I.getType()->isPointerTy())
      out.forgetPointer(&I);
  }

  return out;
}

LifetimeDomain::State LifetimeDomain::post(const Transition &t,
                                           const State &in) const {
  if (in.isBottom())
    return bottom();
  if (t.kind == TransitionKind::Marker ||
      t.kind == TransitionKind::EnterCall ||
      t.kind == TransitionKind::ReturnSummary)
    return in;
  if (t.kind != TransitionKind::Edge || !t.source)
    return in;

  const llvm::Module *M =
      t.source->getParent() ? t.source->getParent()->getParent() : nullptr;
  const HeapRegionOracle *O = resolveOracle(M);
  const llvm::DataLayout *dl = M ? &M->getDataLayout() : nullptr;

  State out =
      blockTransferPolicy_ && blockTransferPolicy_->useBlockWise(t.source)
          ? applyBlockWiseHavoc(t.source, in, t.segmentStart, t.stopBefore)
          : applyBlockTransfer(t.source, in, t.segmentStart, t.stopBefore);
  out = refineForTakenEdge(t, std::move(out), O, dl);
  return applyIncomingPhis(t, std::move(out), O, dl);
}

LifetimeDomain::State
LifetimeDomain::postCall(const Transition &t, const State &callerState) const {
  if (callerState.isBottom())
    return bottom();
  State projected(false);
  const llvm::Function *caller = t.source ? t.source->getParent() : nullptr;
  const llvm::Function *callee = t.callee;
  const llvm::Module *M =
      callee ? callee->getParent() : (caller ? caller->getParent() : nullptr);
  const HeapRegionOracle *O = resolveOracle(M);
  const llvm::DataLayout *dl = M ? &M->getDataLayout() : nullptr;

  const RegionCallFrame frame(O, t);
  callerState.regionLifetimes().forEach(
      [&](uint32_t rid, LifetimeValue lv) {
        if (O && caller && O->isStrictlyLocalTo(rid, *caller))
          return;
        auto mapped = frame.calleeId(rid);
        // Never let one representative of an ambiguous mapping overwrite
        // another. Missing entries denote top, not "still allocated".
        if (!mapped || frame.callerId(*mapped) != rid)
          return;
        projected.setRegionLifetime(*mapped, lv);
        if (O && O->canonicalizeRegionId(*mapped) != *mapped)
          projected.unchangedRecent_.insert(*mapped);
      });

  callerState.pointers().forEach(
      [&](const llvm::Value *v, const PointerAbstractValue &pv) {
        if (isFunctionLocalValue(caller, v) ||
            isFunctionLocalValue(callee, v))
          return;
        projected.setPointer(v, frame.toCallee(pv));
      });

  if (O && callee)
    frame.project(callerState.pointerRegionMemory(),
                  projected.pointerRegionMemory());
  else
    projected.pointerRegionMemory() = callerState.pointerRegionMemory();

  if (callee && t.call) {
    unsigned idx = 0;
    for (const llvm::Argument &arg : callee->args()) {
      if (idx >= t.call->arg_size())
        break;
      if (arg.getType()->isPointerTy()) {
        projected.setPointer(
            &arg, frame.toCallee(resolvePointerValue(
                        callerState, t.call->getArgOperand(idx), O, dl, caller)));
      }
      ++idx;
    }
  }
  return projected;
}

LifetimeDomain::State
LifetimeDomain::postReturn(const Transition &t, const State &callerState,
                           const State &calleeSummary) const {
  if (callerState.isBottom() || calleeSummary.isBottom())
    return bottom();

  State out = callerState;
  const llvm::Function *caller = t.source ? t.source->getParent() : nullptr;
  const llvm::Function *callee = t.callee;
  const llvm::Module *M =
      callee ? callee->getParent() : (caller ? caller->getParent() : nullptr);
  const HeapRegionOracle *O = resolveOracle(M);
  const llvm::DataLayout *dl = M ? &M->getDataLayout() : nullptr;

  const RegionCallFrame frame(O, t);
  // A callee may have executed the allocation site again. Existing aliases
  // then refer to an older object, not just the current recent generation.
  // At a control-flow join either generation can be feasible.
  if (O) {
    auto unchanged = [&](uint32_t id) {
      auto mapped = frame.calleeId(id);
      return mapped && frame.callerId(*mapped) == id &&
             calleeSummary.unchangedRecent_.count(*mapped);
    };
    auto preserveGenerations = [&](PointerAbstractValue &pv) {
      const auto ids = pv.regionIds;
      for (uint32_t id : ids) {
        const auto canonical = O->canonicalizeRegionId(id);
        if (canonical != id && !unchanged(id))
          pv.includeRegionId(id, canonical);
      }
    };
    callerState.pointers().forEach(
        [&](const llvm::Value *v, PointerAbstractValue pv) {
          const auto before = pv.regionIds.size();
          preserveGenerations(pv);
          if (pv.regionIds.size() != before)
            out.setPointer(v, std::move(pv));
        });
    out.pointerRegionMemory().transformValues(preserveGenerations);
    for (uint32_t id : callerState.unchangedRecent_)
      if (!unchanged(id))
        out.unchangedRecent_.erase(id);
  }
  // Merge non-local pointers from callee summary.
  calleeSummary.pointers().forEach(
      [&](const llvm::Value *v, const PointerAbstractValue &pv) {
        if (!isFunctionLocalValue(callee, v))
          out.setPointer(v, frame.toCaller(pv));
      });

  // Take post-call region lifetimes from callee summary, preserving caller's
  // strictly-local stack alloca lifetimes.
  out.regionLifetimes() = LifetimeState::LifetimeMap();
  calleeSummary.regionLifetimes().forEach(
      [&](uint32_t rid, LifetimeValue lv) {
        auto mapped = frame.callerId(rid);
        if (mapped && frame.calleeId(*mapped) == rid)
          out.setRegionLifetime(*mapped, lv);
      });
  // A read-only *memory* input can be deallocated: free need not store
  // through the argument. Only strictly private frames bypass the summary.
  callerState.regionLifetimes().forEach([&](uint32_t rid, LifetimeValue lv) {
    if (O && caller && O->isStrictlyLocalTo(rid, *caller))
      out.setRegionLifetime(rid, lv);
  });

  // Merge pointer region memory, discarding callee-local frames and restoring
  // caller-strictly-local frames.
  if (O && callee) {
    auto saved = std::move(out.pointerRegionMemory());
    frame.merge(saved, calleeSummary.pointerRegionMemory(),
                out.pointerRegionMemory());
  } else {
    out.pointerRegionMemory() = calleeSummary.pointerRegionMemory();
  }

  // Mark ALL callee-local AllocaInst regions as Deallocated so escaping stack
  // pointers are caught automatically as Use-After-Return!
  if (O && callee) {
    std::vector<uint32_t> calleeLocalRids;
    out.regionLifetimes().forEach([&](uint32_t rid, LifetimeValue) {
      if (O->isLocalAllocaOf(rid, *callee))
        calleeLocalRids.push_back(rid);
    });
    for (uint32_t rid : calleeLocalRids)
      out.setRegionLifetime(rid, LifetimeValue::deallocated());

    for (const llvm::BasicBlock &bb : *callee) {
      for (const llvm::Instruction &I : bb) {
        if (const auto *AI = llvm::dyn_cast<llvm::AllocaInst>(&I)) {
          if (auto rid = O->getCanonicalAllocationRegionId(*callee, *AI)) {
            out.setRegionLifetime(*rid, LifetimeValue::deallocated());
            if (auto recent = O->findRecentRegion(*rid))
              out.setRegionLifetime(*recent, LifetimeValue::deallocated());
          }
        }
      }
    }
  }

  // Propagate returned pointer value to call result.
  if (t.call && t.call->getType()->isPointerTy() && callee) {
    out.setPointer(t.call,
                   frame.toCaller(returnedPointer(*callee, calleeSummary, O,
                                                  dl)));
  }

  return out;
}

std::vector<const llvm::Value *>
LifetimeDomain::trackedVariables(const State &s) {
  std::vector<const llvm::Value *> vars;
  if (s.isBottom())
    return vars;
  s.pointers().forEach([&](const llvm::Value *v, const PointerAbstractValue &pv) {
    if (v && !llvm::isa<llvm::Constant>(v) && !pv.isTop())
      vars.push_back(v);
  });
  return vars;
}

LifetimeDomain::State LifetimeDomain::forget(State s, const llvm::Value *v) const {
  if (!s.isBottom() && v)
    s.forgetPointer(v);
  return s;
}

LifetimeDomain::State
LifetimeDomain::forget(State s,
                       const std::vector<const llvm::Value *> &vars) const {
  if (s.isBottom())
    return s;
  for (const llvm::Value *v : vars) {
    if (v)
      s.forgetPointer(v);
  }
  return s;
}

LifetimeDomain::State
LifetimeDomain::project(State s,
                        const std::set<const llvm::Value *> &keep) const {
  if (s.isBottom())
    return s;
  State::PointerMap next;
  s.pointers().forEach([&](const llvm::Value *v, const PointerAbstractValue &pv) {
    if (!pv.isTop() &&
        (llvm::isa<llvm::Constant>(v) || keep.count(v) != 0))
      next = next.set(v, pv);
  });
  s.pointers() = std::move(next);
  return s;
}

LifetimeDomain::State LifetimeDomain::rename(
    State s,
    const std::map<const llvm::Value *, const llvm::Value *> &names) const {
  domain_transform::validateVariableRenaming(names, true);
  if (s.isBottom() || names.empty())
    return s;
  const State::PointerMap before = s.pointers();
  for (const auto &entry : names) {
    s.forgetPointer(entry.first);
    s.forgetPointer(entry.second);
  }
  for (const auto &entry : names) {
    if (const auto *pv = before.find(entry.first))
      s.setPointer(entry.second, *pv);
  }
  return s;
}

LifetimeDomain::State LifetimeDomain::expand(State s, const llvm::Value *var,
                                             const llvm::Value *newVar) const {
  domain_transform::validateExpandPair(var, newVar, true);
  if (s.isBottom() || var == newVar)
    return s;
  s.forgetPointer(newVar);
  if (auto pv = s.getPointer(var))
    s.setPointer(newVar, *pv);
  return s;
}

LifetimeDomain::State LifetimeDomain::minimize(State s) const {
  if (s.isBottom())
    return bottom();
  State::PointerMap compact;
  s.pointers().forEach([&](const llvm::Value *v, const PointerAbstractValue &pv) {
    if (v && !pv.isTop())
      compact = compact.set(v, pv);
  });
  s.pointers() = std::move(compact);
  return s;
}

} // namespace plasma
} // namespace lotus
