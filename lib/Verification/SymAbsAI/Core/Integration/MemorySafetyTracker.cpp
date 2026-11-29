//===-- MemorySafetyTracker.cpp - Shared RegionLifetime & InitState impl --===//

#include "Verification/SymAbsAI/Core/Integration/MemorySafetyTracker.h"

#include "Verification/SymAbsAI/Core/Integration/Checks.h"

#include <algorithm>
#include <deque>
#include <limits>
#include <unordered_map>

#include <llvm/IR/CFG.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DataLayout.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/InstrTypes.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/Operator.h>

using namespace llvm;

namespace symabs_ai {

namespace {

bool isUndefOrPoisonVal(const Value *V) {
  return V && (isa<UndefValue>(V) || isa<PoisonValue>(V));
}

struct ByteRange {
  uint64_t lo = 0;
  uint64_t hi = 0;
};

void collectNonPaddingRanges(Type *ty, uint64_t baseOff, const DataLayout &DL,
                             std::vector<ByteRange> &out, unsigned depth = 0) {
  if (!ty || !ty->isSized() || depth > 8)
    return;
  if (auto *ST = dyn_cast<StructType>(ty)) {
    const StructLayout *SL = DL.getStructLayout(ST);
    for (unsigned i = 0, e = ST->getNumElements(); i < e; ++i) {
      collectNonPaddingRanges(ST->getElementType(i),
                              baseOff + SL->getElementOffset(i), DL, out,
                              depth + 1);
    }
    return;
  }
  if (auto *AT = dyn_cast<ArrayType>(ty)) {
    Type *elemTy = AT->getElementType();
    if (!elemTy || !elemTy->isSized())
      return;
    const TypeSize ets = DL.getTypeAllocSize(elemTy);
    if (ets.isScalable())
      return;
    const uint64_t stride = ets.getFixedSize();
    const uint64_t n = AT->getNumElements();
    if (n == 0 || stride == 0)
      return;
    if (n <= 64 && !isa<IntegerType>(elemTy) && !elemTy->isFloatingPointTy() &&
        !elemTy->isPointerTy()) {
      for (uint64_t i = 0; i < n && out.size() < 256; ++i) {
        collectNonPaddingRanges(elemTy, baseOff + i * stride, DL, out,
                                depth + 1);
      }
      return;
    }
  }
  const TypeSize ts = DL.getTypeStoreSize(ty);
  if (ts.isScalable())
    return;
  const uint64_t bytes = ts.getFixedSize();
  if (bytes > 0)
    out.push_back(ByteRange{baseOff, baseOff + bytes});
}

std::optional<uint64_t> evalPositiveConstInt(const Value *V) {
  if (const auto *CI = dyn_cast_or_null<ConstantInt>(V)) {
    if (CI->getBitWidth() <= 64 && !CI->isNegative())
      return CI->getZExtValue();
  }
  return std::nullopt;
}

const Value *unwrapPointerRootSimple(const Value *ptr, int64_t &constByteOff,
                                     bool &hasConstOff) {
  constByteOff = 0;
  hasConstOff = true;
  const Value *cur = ptr;
  SmallPtrSet<const Value *, 8> seen;
  while (cur && seen.insert(cur).second) {
    if (const auto *BC = dyn_cast<BitCastOperator>(cur)) {
      cur = BC->getOperand(0);
      continue;
    }
    if (const auto *ASC = dyn_cast<AddrSpaceCastOperator>(cur)) {
      cur = ASC->getOperand(0);
      continue;
    }
    if (const auto *GEP = dyn_cast<GEPOperator>(cur)) {
      if (hasConstOff && GEP->hasAllZeroIndices()) {
        cur = GEP->getPointerOperand();
        continue;
      }
      hasConstOff = false;
      cur = GEP->getPointerOperand();
      continue;
    }
    break;
  }
  return cur;
}

bool callPassesPointerToRegion(const Function &F, const CallBase &CB,
                               uint32_t rid, const HeapRegionOracle *oracle) {
  if (!oracle)
    return true;
  for (const Use &arg : CB.args()) {
    const Value *v = arg.get();
    if (!v || !v->getType()->isPointerTy())
      continue;
    ResolvedAccess ra = oracle->resolveAccess(F, &CB, v, 0, nullptr);
    if (ra.kind != AccessResolutionKind::ExactTargets)
      return true;
    for (const RegionKey &k : ra.targets) {
      if (k.regionId == rid)
        return true;
    }
  }
  return false;
}

} // namespace

InitState MemorySafetyState::lookupSlotRaw(const RegionKey &rk) const {
  if (isBottom_ || !rk.isValid())
    return InitState::Unknown;
  if (rk.isWholeObject())
    return getSmashedInit(rk.regionId);
  auto it = slotInits_.find(rk);
  if (it != slotInits_.end())
    return it->second;
  for (const auto &kv : slotInits_) {
    if (kv.first.regionId == rk.regionId && rk.overlaps(kv.first))
      return InitState::MayUninit;
  }
  return getSmashedInit(rk.regionId);
}

void MemorySafetyState::eraseOverlappingSlots(const RegionKey &key,
                                              bool keepExact) {
  for (auto it = slotInits_.begin(); it != slotInits_.end();) {
    if (keepExact && it->first == key) {
      ++it;
      continue;
    }
    if (key.overlaps(it->first))
      it = slotInits_.erase(it);
    else
      ++it;
  }
}

void MemorySafetyState::enforceSlotCap() {
  while (slotInits_.size() > kMaxTrackedSlots) {
    auto last = slotInits_.end();
    --last;
    slotInits_.erase(last);
  }
}

void MemorySafetyState::strongUpdateSlotInit(const RegionKey &rk,
                                             InitState st) {
  if (isBottom_ || !rk.isValid())
    return;
  if (rk.isWholeObject()) {
    setSmashedInit(rk.regionId, st);
    return;
  }
  eraseOverlappingSlots(rk, /*keepExact=*/false);
  if (st == getSmashedInit(rk.regionId))
    slotInits_.erase(rk);
  else
    slotInits_[rk] = st;
  enforceSlotCap();
}

void MemorySafetyState::weakUpdateSlotInit(const RegionKey &rk, InitState st) {
  if (isBottom_ || !rk.isValid())
    return;
  if (rk.isWholeObject() || rk.isSummary) {
    const InitState oldSmashed = getSmashedInit(rk.regionId);
    const InitState joined = joinInit(oldSmashed, st);
    // Clear overlapping exact slots to MayUninit/Unknown since summary write
    // may touch arbitrary elements of the region.
    for (auto it = slotInits_.begin(); it != slotInits_.end();) {
      if (it->first.regionId == rk.regionId &&
          (rk.isWholeObject() || rk.overlaps(it->first))) {
        it = slotInits_.erase(it);
      } else {
        ++it;
      }
    }
    if (joined == InitState::Unknown)
      smashedInits_.erase(rk.regionId);
    else
      smashedInits_[rk.regionId] = joined;
    return;
  }
  const InitState oldVal = lookupSlotRaw(rk);
  const InitState joined = joinInit(oldVal, st);
  eraseOverlappingSlots(rk, /*keepExact=*/true);
  if (joined == getSmashedInit(rk.regionId))
    slotInits_.erase(rk);
  else
    slotInits_[rk] = joined;
  enforceSlotCap();
}

void MemorySafetyState::havocInitRegion(uint32_t regionId,
                                        InitState smashedFallback) {
  if (isBottom_ || regionId == 0)
    return;
  for (auto it = slotInits_.begin(); it != slotInits_.end();) {
    if (it->first.regionId == regionId)
      it = slotInits_.erase(it);
    else
      ++it;
  }
  if (smashedFallback == InitState::Unknown)
    smashedInits_.erase(regionId);
  else
    smashedInits_[regionId] = smashedFallback;
}

void MemorySafetyState::foldRecency(uint32_t summaryId, uint32_t recentId) {
  if (isBottom_ || summaryId == 0 || recentId == 0 || summaryId == recentId)
    return;
  const RegionLifetime rl = getLifetime(recentId);
  if (rl != RegionLifetime::Unknown) {
    const RegionLifetime sl = getLifetime(summaryId);
    setLifetime(summaryId, (sl == RegionLifetime::Unknown) ? rl : joinLifetime(sl, rl));
    lifetimes_.erase(recentId);
  }
  const InitState ri = getSmashedInit(recentId);
  const InitState si = getSmashedInit(summaryId);
  if (ri != InitState::Unknown || si != InitState::Unknown) {
    const InitState ji = (si == InitState::Unknown) ? ri : joinInit(si, ri);
    if (ji == InitState::Unknown)
      smashedInits_.erase(summaryId);
    else
      smashedInits_[summaryId] = ji;
    smashedInits_.erase(recentId);
  }
  std::vector<std::pair<RegionKey, InitState>> toFold;
  for (auto it = slotInits_.begin(); it != slotInits_.end();) {
    if (it->first.regionId == recentId) {
      RegionKey sumKey = it->first;
      sumKey.regionId = summaryId;
      sumKey.isSummary = true;
      toFold.emplace_back(sumKey, it->second);
      it = slotInits_.erase(it);
    } else {
      ++it;
    }
  }
  for (const auto &kv : toFold)
    weakUpdateSlotInit(kv.first, kv.second);
}

bool MemorySafetyState::leq(const MemorySafetyState &other) const {
  if (isBottom_)
    return true;
  if (other.isBottom_)
    return false;
  for (const auto &kv : other.lifetimes_) {
    if (!lifetimeLeq(getLifetime(kv.first), kv.second))
      return false;
  }
  for (const auto &kv : other.smashedInits_) {
    if (!initLeq(getSmashedInit(kv.first), kv.second))
      return false;
  }
  for (const auto &kv : smashedInits_) {
    if (!initLeq(kv.second, other.getSmashedInit(kv.first)))
      return false;
  }
  for (const auto &kv : other.slotInits_) {
    if (!initLeq(lookupSlotRaw(kv.first), kv.second))
      return false;
  }
  for (const auto &kv : slotInits_) {
    if (!initLeq(kv.second, other.lookupSlotRaw(kv.first)))
      return false;
  }
  return true;
}

MemorySafetyState MemorySafetyState::join(const MemorySafetyState &other) const {
  if (isBottom_)
    return other;
  if (other.isBottom_)
    return *this;
  MemorySafetyState out(false);

  auto joinMapsKeys = [](const auto &m1, const auto &m2, auto &keysOut) {
    for (const auto &kv : m1)
      keysOut.insert(kv.first);
    for (const auto &kv : m2)
      keysOut.insert(kv.first);
  };

  std::set<uint32_t> lifeKeys;
  joinMapsKeys(lifetimes_, other.lifetimes_, lifeKeys);
  for (uint32_t id : lifeKeys) {
    const RegionLifetime jl =
        joinLifetime(getLifetime(id), other.getLifetime(id));
    if (jl != RegionLifetime::Unknown)
      out.lifetimes_[id] = jl;
  }

  std::set<uint32_t> smashKeys;
  joinMapsKeys(smashedInits_, other.smashedInits_, smashKeys);
  for (uint32_t id : smashKeys) {
    const InitState ji = joinInit(getSmashedInit(id), other.getSmashedInit(id));
    if (ji != InitState::Unknown)
      out.smashedInits_[id] = ji;
  }

  std::set<RegionKey> slotKeys;
  joinMapsKeys(slotInits_, other.slotInits_, slotKeys);
  for (const RegionKey &rk : slotKeys) {
    const InitState ji = joinInit(lookupSlotRaw(rk), other.lookupSlotRaw(rk));
    if (ji != out.getSmashedInit(rk.regionId))
      out.slotInits_[rk] = ji;
  }
  out.enforceSlotCap();
  return out;
}

RegionLifetime MemorySafetyState::queryPointerLifetime(
    const Function &F, const Instruction *ctxInst, const Value *ptr,
    const HeapRegionOracle *oracle) const {
  if (isBottom_ || !ptr || !ptr->getType()->isPointerTy())
    return RegionLifetime::Unknown;
  int64_t dummyOff = 0;
  bool dummyConst = true;
  const Value *root = unwrapPointerRootSimple(ptr, dummyOff, dummyConst);
  if (isa<ConstantPointerNull>(root))
    return RegionLifetime::Allocated; // Null checked by NullDereference, not UAF
  if (isa<GlobalVariable>(root))
    return RegionLifetime::Allocated;
  if (const auto *AI = dyn_cast<AllocaInst>(root)) {
    if (AI->getFunction() == &F)
      return RegionLifetime::Allocated;
  }
  if (!oracle)
    return RegionLifetime::Unknown;

  const ResolvedAccess ra = oracle->resolveAccess(F, ctxInst, ptr, 0, nullptr);
  if (ra.kind == AccessResolutionKind::NullOnly)
    return RegionLifetime::Allocated;
  if (ra.kind != AccessResolutionKind::ExactTargets || ra.targets.empty())
    return RegionLifetime::Unknown;

  RegionLifetime acc = RegionLifetime::Unknown;
  bool first = true;
  for (const RegionKey &rk : ra.targets) {
    RegionLifetime rl = getLifetime(rk.regionId);
    if (rl == RegionLifetime::Unknown) {
      if (const RegionMeta *meta = oracle->getRegionMeta(rk.regionId)) {
        if (meta->isGlobal)
          rl = RegionLifetime::Allocated;
        else if (meta->canonicalAlloc && isa<AllocaInst>(meta->canonicalAlloc) &&
                 meta->owningFunction == &F)
          rl = RegionLifetime::Allocated;
      }
    }
    if (first) {
      acc = rl;
      first = false;
    } else {
      acc = joinLifetime(acc, rl);
    }
    if (acc == RegionLifetime::Unknown)
      break;
  }
  return acc;
}

InitState MemorySafetyState::queryPointerInit(
    const Function &F, const Instruction *ctxInst, const Value *ptr,
    uint64_t readBytes, Type *readType, const HeapRegionOracle *oracle,
    const DataLayout &DL) const {
  if (isBottom_ || !ptr || !ptr->getType()->isPointerTy())
    return InitState::Unknown;
  if (readBytes == 0 && !readType)
    return InitState::MustInit;

  int64_t dummyOff = 0;
  bool dummyConst = true;
  const Value *root = unwrapPointerRootSimple(ptr, dummyOff, dummyConst);
  if (isa<ConstantPointerNull>(root))
    return InitState::Unknown;
  if (isa<GlobalVariable>(root))
    return InitState::MustInit;
  if (!oracle)
    return InitState::Unknown;

  const ResolvedAccess ra =
      oracle->resolveAccess(F, ctxInst, ptr, readBytes, readType);
  if (ra.kind != AccessResolutionKind::ExactTargets || ra.targets.empty())
    return InitState::Unknown;

  auto querySingleTarget = [&](const RegionKey &rk) -> InitState {
    if (!rk.isValid())
      return InitState::Unknown;
    if (const RegionMeta *meta = oracle->getRegionMeta(rk.regionId)) {
      if (meta->isGlobal)
        return InitState::MustInit;
    }

    const InitState smashed = getSmashedInit(rk.regionId);
    if (smashed == InitState::MustInit)
      return InitState::MustInit;

    if (!rk.isWholeObject() && rk.offset >= 0 && rk.size > 0) {
      // Exact slot lookup
      auto direct = slotInits_.find(rk);
      if (direct != slotInits_.end() && !readType)
        return direct->second;

      const uint64_t rLo = static_cast<uint64_t>(rk.offset);
      const uint64_t rHi = rLo + rk.size;
      std::vector<ByteRange> reqRanges;
      if (isa_and_nonnull<StructType>(readType)) {
        collectNonPaddingRanges(readType, rLo, DL, reqRanges);
      }
      if (reqRanges.empty())
        reqRanges.push_back(ByteRange{rLo, rHi});

      // Collect all MustInit / MayUninit / MustUninit slots overlapping rLo..rHi
      std::vector<ByteRange> mustInitCov;
      bool sawOverlapMayOrUninit = false;
      bool sawOverlapMustUninit = false;
      for (const auto &kv : slotInits_) {
        if (kv.first.regionId != rk.regionId || kv.first.isWholeObject())
          continue;
        const uint64_t sLo = static_cast<uint64_t>(kv.first.offset);
        const uint64_t sHi = sLo + kv.first.size;
        if (sLo >= rHi || sHi <= rLo)
          continue;
        if (kv.second == InitState::MustInit)
          mustInitCov.push_back(ByteRange{sLo, sHi});
        else if (kv.second == InitState::MustUninit)
          sawOverlapMustUninit = true;
        else
          sawOverlapMayOrUninit = true;
      }

      std::sort(mustInitCov.begin(), mustInitCov.end(),
                [](const ByteRange &a, const ByteRange &b) {
                  return std::tie(a.lo, a.hi) < std::tie(b.lo, b.hi);
                });

      auto rangeCoveredByMustInit = [&](uint64_t qLo, uint64_t qHi) -> bool {
        uint64_t pos = qLo;
        for (const ByteRange &c : mustInitCov) {
          if (c.hi <= pos)
            continue;
          if (c.lo > pos)
            return false;
          pos = std::max(pos, c.hi);
          if (pos >= qHi)
            return true;
        }
        return pos >= qHi;
      };

      bool allReqInit = true;
      bool anyReqMustUninit = false;
      bool anyReqUncertain = false;
      for (const ByteRange &req : reqRanges) {
        if (rangeCoveredByMustInit(req.lo, req.hi))
          continue;
        allReqInit = false;
        if (smashed == InitState::MustUninit && !sawOverlapMayOrUninit &&
            !sawOverlapMustUninit && mustInitCov.empty()) {
          anyReqMustUninit = true;
        } else {
          // Partial intersection with explicit MustUninit slot vs unknown
          bool partCovered = false;
          for (const ByteRange &c : mustInitCov) {
            if (c.lo < req.hi && req.lo < c.hi) {
              partCovered = true;
              break;
            }
          }
          if (smashed == InitState::MustUninit && !partCovered &&
              !sawOverlapMayOrUninit)
            anyReqMustUninit = true;
          else
            anyReqUncertain = true;
        }
      }
      if (allReqInit)
        return InitState::MustInit;
      if (anyReqMustUninit && !anyReqUncertain)
        return InitState::MustUninit;
      if (smashed == InitState::MayUninit || anyReqUncertain)
        return InitState::MayUninit;
      return InitState::Unknown;
    }

    // Whole/collapsed access fallback: check if smashedInit exists or all non-padding fields init
    if (smashed != InitState::Unknown) {
      if (smashed == InitState::MustUninit && readBytes > 0) {
        std::vector<ByteRange> reqRanges;
        if (isa_and_nonnull<StructType>(readType))
          collectNonPaddingRanges(readType, 0, DL, reqRanges);
        if (!reqRanges.empty()) {
          std::vector<ByteRange> mustInitCov;
          for (const auto &kv : slotInits_) {
            if (kv.first.regionId == rk.regionId && !kv.first.isWholeObject() &&
                kv.second == InitState::MustInit) {
              mustInitCov.push_back(
                  ByteRange{static_cast<uint64_t>(kv.first.offset),
                            static_cast<uint64_t>(kv.first.offset) + kv.first.size});
            }
          }
          std::sort(mustInitCov.begin(), mustInitCov.end(),
                    [](const ByteRange &a, const ByteRange &b) {
                      return std::tie(a.lo, a.hi) < std::tie(b.lo, b.hi);
                    });
          bool allCov = true;
          for (const ByteRange &req : reqRanges) {
            uint64_t pos = req.lo;
            for (const ByteRange &c : mustInitCov) {
              if (c.hi <= pos)
                continue;
              if (c.lo > pos)
                break;
              pos = std::max(pos, c.hi);
              if (pos >= req.hi)
                break;
            }
            if (pos < req.hi) {
              allCov = false;
              break;
            }
          }
          if (allCov)
            return InitState::MustInit;
        }
      }
      return smashed;
    }
    return InitState::Unknown;
  };

  InitState acc = querySingleTarget(ra.targets.front());
  for (std::size_t i = 1; i < ra.targets.size(); ++i) {
    acc = joinInit(acc, querySingleTarget(ra.targets[i]));
    if (acc == InitState::Unknown)
      break;
  }
  return acc;
}

void MemorySafetyState::applyCallEffect(const Function &F, const CallBase &CB,
                                        const HeapRegionOracle *oracle,
                                        const DataLayout &DL) {
  if (isBottom_ || !oracle)
    return;

  if (const auto *II = dyn_cast<IntrinsicInst>(&CB)) {
    if (II->getIntrinsicID() == Intrinsic::lifetime_start &&
        CB.arg_size() >= 2) {
      auto ra = oracle->resolveAccess(F, &CB, CB.getArgOperand(1), 0, nullptr);
      if (ra.canStrongUpdate() ||
          (ra.kind == AccessResolutionKind::ExactTargets &&
           ra.targets.size() == 1 &&
           oracle->isSingleLiveObjectRegion(ra.targets.front().regionId))) {
        const uint32_t rid = ra.targets.front().regionId;
        setLifetime(rid, RegionLifetime::Allocated);
        setSmashedInit(rid, InitState::MustUninit);
      }
      return;
    }
    if (II->getIntrinsicID() == Intrinsic::lifetime_end)
      return;
  }

  if (const auto *MSI = dyn_cast<MemSetInst>(&CB)) {
    uint64_t lenConst = 0;
    if (auto lc = evalPositiveConstInt(MSI->getLength()))
      lenConst = *lc;
    ResolvedAccess ra =
        oracle->resolveAccess(F, &CB, MSI->getRawDest(), lenConst, nullptr);
    if (ra.kind == AccessResolutionKind::ExactTargets) {
      int64_t byteOff = 0;
      bool hasConstOff = true;
      (void)unwrapPointerRootSimple(MSI->getRawDest(), byteOff, hasConstOff);
      for (const RegionKey &rk : ra.targets) {
        auto objSz = oracle->getConstantObjectSizeBytes(rk.regionId);
        if (ra.targets.size() == 1 &&
            oracle->isSingleLiveObjectRegion(rk.regionId) && lenConst > 0 &&
            ((objSz && rk.offset == 0 && lenConst >= *objSz) ||
             (objSz && hasConstOff && byteOff == 0 && lenConst >= *objSz))) {
          setSmashedInit(rk.regionId, InitState::MustInit);
        } else if (!rk.isWholeObject() && lenConst > 0 &&
                   ra.targets.size() == 1 &&
                   oracle->isSingleLiveObjectRegion(rk.regionId) &&
                   lenConst == rk.size) {
          strongUpdateSlotInit(rk, InitState::MustInit);
        } else if (!rk.isSummary && rk.offset >= 0 && lenConst > 0 &&
                   ra.targets.size() == 1 &&
                   oracle->isSingleLiveObjectRegion(rk.regionId)) {
          strongUpdateSlotInit(
              RegionKey{rk.regionId, rk.offset, lenConst, false},
              InitState::MustInit);
        } else if (getSmashedInit(rk.regionId) == InitState::MustUninit) {
          weakUpdateSlotInit(RegionKey{rk.regionId, -1, 0, true},
                             InitState::MayUninit);
        }
      }
    } else {
      for (auto &kv : smashedInits_) {
        if (!oracle->isStrictlyLocalTo(kv.first, F) &&
            kv.second == InitState::MustUninit) {
          kv.second = InitState::MayUninit;
        }
      }
      for (auto &kv : slotInits_) {
        if (!oracle->isStrictlyLocalTo(kv.first.regionId, F) &&
            kv.second == InitState::MustUninit) {
          kv.second = InitState::MayUninit;
        }
      }
    }
    return;
  }

  if (const auto *MTI = dyn_cast<MemTransferInst>(&CB)) {
    uint64_t lenConst = 0;
    if (auto lc = evalPositiveConstInt(MTI->getLength()))
      lenConst = *lc;
    InitState srcInit = InitState::MayUninit;
    if (lenConst == 0) {
      return;
    }
    srcInit = queryPointerInit(F, &CB, MTI->getRawSource(), lenConst, nullptr,
                               oracle, DL);
    const InitState writeInit =
        (srcInit == InitState::MustInit) ? InitState::MustInit
                                         : InitState::MayUninit;
    ResolvedAccess ra =
        oracle->resolveAccess(F, &CB, MTI->getRawDest(), lenConst, nullptr);
    if (ra.kind == AccessResolutionKind::ExactTargets) {
      for (const RegionKey &rk : ra.targets) {
        auto objSz = oracle->getConstantObjectSizeBytes(rk.regionId);
        if (ra.targets.size() == 1 &&
            oracle->isSingleLiveObjectRegion(rk.regionId) && objSz &&
            rk.offset == 0 && lenConst >= *objSz) {
          setSmashedInit(rk.regionId, writeInit);
        } else if (!rk.isSummary && rk.offset >= 0 &&
                   ra.targets.size() == 1 &&
                   oracle->isSingleLiveObjectRegion(rk.regionId)) {
          strongUpdateSlotInit(
              RegionKey{rk.regionId, rk.offset, lenConst, false}, writeInit);
        } else {
          weakUpdateSlotInit(RegionKey{rk.regionId, -1, 0, true}, writeInit);
        }
      }
    } else {
      for (auto &kv : smashedInits_) {
        if (!oracle->isStrictlyLocalTo(kv.first, F) &&
            kv.second == InitState::MustUninit) {
          kv.second = InitState::MayUninit;
        }
      }
    }
    return;
  }

  const LibcMemoryOpKind libKind = classifyLibcMemoryOp(CB);
  if (libKind == LibcMemoryOpKind::Free) {
    ResolvedAccess ra =
        oracle->resolveAccess(F, &CB, CB.getArgOperand(0), 0, nullptr);
    if (ra.kind == AccessResolutionKind::ExactTargets) {
      for (const RegionKey &rk : ra.targets) {
        if (ra.targets.size() == 1 &&
            oracle->isSingleLiveObjectRegion(rk.regionId)) {
          setLifetime(rk.regionId, RegionLifetime::Freed);
        } else {
          weakUpdateLifetime(rk.regionId, RegionLifetime::Freed);
        }
        if (auto recentId = oracle->findRecentRegion(rk.regionId))
          weakUpdateLifetime(*recentId, RegionLifetime::Freed);
      }
    }
    return;
  }

  const CallModRefEffect eff = oracle->resolveModRef(CB);

  if (libKind == LibcMemoryOpKind::Realloc && CB.arg_size() >= 1) {
    const Value *oldPtr = CB.getArgOperand(0);
    ResolvedAccess oldRa = oracle->resolveAccess(F, &CB, oldPtr, 0, nullptr);
    if (oldRa.kind == AccessResolutionKind::ExactTargets) {
      for (const RegionKey &rk : oldRa.targets) {
        // realloc only frees the old pointer when it succeeds, so conservatively
        // mark old targets MayInvalid unless identical to the new allocation id.
        weakUpdateLifetime(rk.regionId, RegionLifetime::MayInvalid);
      }
    }
  }

  if (eff.modifiesUnknownMemory) {
    for (auto &kv : lifetimes_) {
      if (kv.second != RegionLifetime::Allocated)
        continue;
      const RegionMeta *m = oracle->getRegionMeta(kv.first);
      if (!m || m->isGlobal || oracle->isStackConfinedTo(kv.first, F))
        continue;
      if (m->isHeap && callPassesPointerToRegion(F, CB, kv.first, oracle))
        kv.second = RegionLifetime::MayInvalid;
    }
    for (auto &kv : smashedInits_) {
      if (!oracle->isStrictlyLocalTo(kv.first, F) &&
          kv.second == InitState::MustUninit) {
        kv.second = InitState::MayUninit;
      }
    }
    for (auto &kv : slotInits_) {
      if (!oracle->isStrictlyLocalTo(kv.first.regionId, F) &&
          kv.second == InitState::MustUninit) {
        kv.second = InitState::MayUninit;
      }
    }
  } else if (!eff.modifiedRegions.empty()) {
    for (const RegionKey &mk : eff.modifiedRegions) {
      if (!mk.isValid())
        continue;
      if (mk.isWholeObject()) {
        if (getSmashedInit(mk.regionId) == InitState::MustUninit)
          weakUpdateSlotInit(mk, InitState::MayUninit);
      } else if (lookupSlotRaw(mk) == InitState::MustUninit) {
        weakUpdateSlotInit(mk, InitState::MayUninit);
      }
    }
  }

  if (eff.returnsFreshAllocation) {
    const auto ra = oracle->resolveAccess(F, &CB, &CB, 0, nullptr);
    std::optional<uint32_t> summaryId =
        oracle->getCanonicalAllocationRegionId(F, CB);
    if (!summaryId && ra.kind == AccessResolutionKind::ExactTargets &&
        ra.targets.size() == 1 && ra.targets.front().isValid()) {
      summaryId = ra.targets.front().regionId;
    }
    if (summaryId) {
      uint32_t effId = *summaryId;
      const bool needRecency =
          ra.kind != AccessResolutionKind::ExactTargets ||
          ra.targets.empty() || ra.targets.front().isSummary;
      if (needRecency) {
        const uint32_t recentId = oracle->getOrCreateRecentRegion(*summaryId);
        if (recentId != 0) {
          foldRecency(*summaryId, recentId);
          effId = recentId;
        }
      }
      setLifetime(effId, RegionLifetime::Allocated);
      if (eff.returnsZeroInitialized)
        setSmashedInit(effId, InitState::MustInit);
      else if (libKind == LibcMemoryOpKind::Realloc)
        havocInitRegion(effId, InitState::MayUninit);
      else
        setSmashedInit(effId, InitState::MustUninit);
    }
  }
}

void MemorySafetyState::applyInstruction(const Function &F,
                                         const Instruction &I,
                                         const HeapRegionOracle *oracle,
                                         const DataLayout &DL) {
  if (isBottom_ || !oracle)
    return;

  if (const auto *AI = dyn_cast<AllocaInst>(&I)) {
    std::optional<uint32_t> summaryId =
        oracle->getCanonicalAllocationRegionId(F, *AI);
    if (!summaryId) {
      ResolvedAccess ra = oracle->resolveAccess(F, &I, &I, 0, nullptr);
      if (ra.kind == AccessResolutionKind::ExactTargets &&
          !ra.targets.empty()) {
        summaryId = ra.targets.front().regionId;
      }
    }
    if (summaryId) {
      uint32_t effId = *summaryId;
      if (!oracle->isSingleLiveObjectRegion(*summaryId)) {
        const uint32_t recentId = oracle->getOrCreateRecentRegion(*summaryId);
        if (recentId != 0) {
          foldRecency(*summaryId, recentId);
          effId = recentId;
        }
      }
      setLifetime(effId, RegionLifetime::Allocated);
      setSmashedInit(effId, InitState::MustUninit);
    }
    return;
  }

  if (const auto *SI = dyn_cast<StoreInst>(&I)) {
    Type *valTy = SI->getValueOperand()->getType();
    const TypeSize ts = valTy->isSized() ? DL.getTypeStoreSize(valTy)
                                         : TypeSize::Fixed(0);
    if (ts.isScalable()) {
      for (auto &kv : smashedInits_) {
        if (!oracle->isStrictlyLocalTo(kv.first, F) &&
            kv.second == InitState::MustUninit) {
          kv.second = InitState::MayUninit;
        }
      }
      return;
    }
    const ResolvedAccess ra = oracle->resolveAccess(
        F, &I, SI->getPointerOperand(), ts.getFixedSize(), valTy);
    const InitState valInit = isUndefOrPoisonVal(SI->getValueOperand())
                                  ? InitState::MustUninit
                                  : InitState::MustInit;
    if (ra.kind == AccessResolutionKind::ExactTargets) {
      if (ra.canStrongUpdate()) {
        strongUpdateSlotInit(ra.targets.front(), valInit);
      } else {
        for (const RegionKey &rk : ra.targets) {
          weakUpdateSlotInit(rk,
                             (valInit == InitState::MustInit)
                                 ? InitState::MayUninit
                                 : valInit);
        }
      }
    } else if (ra.kind == AccessResolutionKind::Unknown) {
      for (auto &kv : smashedInits_) {
        if (!oracle->isStrictlyLocalTo(kv.first, F) &&
            kv.second == InitState::MustUninit) {
          kv.second = InitState::MayUninit;
        }
      }
    }
    return;
  }

  if (const auto *RMW = dyn_cast<AtomicRMWInst>(&I)) {
    Type *valTy = RMW->getValOperand()->getType();
    const TypeSize ts = valTy->isSized() ? DL.getTypeStoreSize(valTy)
                                         : TypeSize::Fixed(0);
    const uint64_t bytes = ts.isScalable() ? 0 : ts.getFixedSize();
    const ResolvedAccess ra =
        oracle->resolveAccess(F, &I, RMW->getPointerOperand(), bytes, valTy);
    if (ra.kind == AccessResolutionKind::ExactTargets) {
      for (const RegionKey &rk : ra.targets) {
        if (ra.canStrongUpdate())
          strongUpdateSlotInit(rk, InitState::MustInit);
        else
          weakUpdateSlotInit(rk, InitState::MayUninit);
      }
    }
    return;
  }

  if (const auto *CX = dyn_cast<AtomicCmpXchgInst>(&I)) {
    Type *valTy = CX->getNewValOperand()->getType();
    const TypeSize ts = valTy->isSized() ? DL.getTypeStoreSize(valTy)
                                         : TypeSize::Fixed(0);
    const uint64_t bytes = ts.isScalable() ? 0 : ts.getFixedSize();
    const ResolvedAccess ra =
        oracle->resolveAccess(F, &I, CX->getPointerOperand(), bytes, valTy);
    if (ra.kind == AccessResolutionKind::ExactTargets) {
      for (const RegionKey &rk : ra.targets)
        weakUpdateSlotInit(rk, InitState::MayUninit);
    }
    return;
  }

  if (const auto *CB = dyn_cast<CallBase>(&I)) {
    applyCallEffect(F, *CB, oracle, DL);
  }
}

MemorySafetyState
MemorySafetyState::projectCall(const Function *caller, const Function *callee,
                               const MemorySafetyState &callerState,
                               const HeapRegionOracle *oracle) {
  if (callerState.isBottom())
    return MemorySafetyState(true);
  MemorySafetyState projected = callerState;
  if (oracle) {
    auto shouldDrop = [&](uint32_t rid) {
      return (caller && oracle->isStrictlyLocalTo(rid, *caller)) ||
             (callee && oracle->isLocalAllocaOf(rid, *callee));
    };
    for (auto it = projected.lifetimes_.begin();
         it != projected.lifetimes_.end();) {
      if (shouldDrop(it->first))
        it = projected.lifetimes_.erase(it);
      else
        ++it;
    }
    for (auto it = projected.smashedInits_.begin();
         it != projected.smashedInits_.end();) {
      if (shouldDrop(it->first))
        it = projected.smashedInits_.erase(it);
      else
        ++it;
    }
    for (auto it = projected.slotInits_.begin();
         it != projected.slotInits_.end();) {
      if (shouldDrop(it->first.regionId))
        it = projected.slotInits_.erase(it);
      else
        ++it;
    }
  }
  return projected;
}

MemorySafetyState
MemorySafetyState::combineReturn(const Function *caller, const Function *callee,
                                 const MemorySafetyState &callerState,
                                 const MemorySafetyState &calleeSummary,
                                 const HeapRegionOracle *oracle) {
  if (callerState.isBottom() || calleeSummary.isBottom())
    return MemorySafetyState(true);
  MemorySafetyState out = calleeSummary;
  if (oracle && callee) {
    for (const auto &kv : calleeSummary.lifetimes_) {
      if (oracle->isLocalAllocaOf(kv.first, *callee))
        out.lifetimes_[kv.first] = RegionLifetime::DeadStack;
    }
  }
  if (oracle && caller) {
    for (const auto &kv : callerState.lifetimes_) {
      if (oracle->isStrictlyLocalTo(kv.first, *caller))
        out.setLifetime(kv.first, kv.second);
    }
    for (const auto &kv : callerState.smashedInits_) {
      if (oracle->isStrictlyLocalTo(kv.first, *caller))
        out.smashedInits_[kv.first] = kv.second;
    }
    for (auto it = out.slotInits_.begin(); it != out.slotInits_.end();) {
      if (oracle->isStrictlyLocalTo(it->first.regionId, *caller))
        it = out.slotInits_.erase(it);
      else
        ++it;
    }
    for (const auto &kv : callerState.slotInits_) {
      if (oracle->isStrictlyLocalTo(kv.first.regionId, *caller))
        out.slotInits_[kv.first] = kv.second;
    }
  }
  return out;
}

std::map<const BasicBlock *, MemorySafetyState>
computeFunctionMemorySafetyStates(const Function &F,
                                  const HeapRegionOracle *oracle,
                                  const DataLayout &DL) {
  std::map<const BasicBlock *, MemorySafetyState> entryStates;
  if (F.isDeclaration() || F.empty())
    return entryStates;

  std::deque<const BasicBlock *> worklist;
  std::unordered_map<const BasicBlock *, unsigned> visits;
  const BasicBlock *entryBB = &F.getEntryBlock();
  entryStates.emplace(entryBB, MemorySafetyState(false));
  worklist.push_back(entryBB);

  while (!worklist.empty()) {
    const BasicBlock *bb = worklist.front();
    worklist.pop_front();

    auto itState = entryStates.find(bb);
    if (itState == entryStates.end() || itState->second.isBottom())
      continue;
    MemorySafetyState cur = itState->second;
    for (const Instruction &I : *bb) {
      if (isa<PHINode>(&I) || I.isTerminator())
        continue;
      cur.applyInstruction(F, I, oracle, DL);
    }

    for (const BasicBlock *succ : successors(bb)) {
      if (visits[succ] >= 64) {
        MemorySafetyState topState(false);
        auto sit = entryStates.find(succ);
        if (sit == entryStates.end() || !sit->second.leq(topState)) {
          entryStates[succ] = topState;
          worklist.push_back(succ);
        }
        continue;
      }
      auto sit = entryStates.find(succ);
      if (sit == entryStates.end()) {
        entryStates.emplace(succ, cur);
        ++visits[succ];
        worklist.push_back(succ);
      } else {
        MemorySafetyState joined = sit->second.join(cur);
        if (joined != sit->second) {
          sit->second = std::move(joined);
          ++visits[succ];
          worklist.push_back(succ);
        }
      }
    }
  }

  return entryStates;
}

} // namespace symabs_ai
