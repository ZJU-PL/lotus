//===-- Verification/Plasma/Domain/Symbolic/UninitializedDomain.cpp ---------===//
//
// Out-of-line implementations for UninitializedDomain.
//
//===----------------------------------------------------------------------===//

#include "Verification/Plasma/Domain/Symbolic/UninitializedDomain.h"
#include "Verification/Plasma/Memory/ScalarFrame.h"
#include "Verification/Plasma/Domain/Primitives/MemoryEffects.h"

#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Operator.h"
#include "llvm/Support/Casting.h"

#include <algorithm>
#include <limits>
#include <utility>

namespace lotus {
namespace plasma {

namespace {

bool safeRangeHi(int64_t off, uint64_t size, int64_t &hiOut) {
  if (off < 0 || size == 0)
    return false;
  constexpr uint64_t kMaxI64 =
      static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
  if (size > kMaxI64)
    return false;
  const int64_t sz = static_cast<int64_t>(size);
  if (off > std::numeric_limits<int64_t>::max() - sz)
    return false;
  hiOut = off + sz;
  return true;
}

std::vector<int64_t> collectBreakpoints(const RegionInitState &a,
                                        const RegionInitState &b) {
  std::vector<int64_t> pts;
  pts.reserve(2 * (a.slices.size() + b.slices.size()));
  for (const auto &s : a.slices) {
    pts.push_back(s.lo);
    pts.push_back(s.hi);
  }
  for (const auto &s : b.slices) {
    pts.push_back(s.lo);
    pts.push_back(s.hi);
  }
  std::sort(pts.begin(), pts.end());
  pts.erase(std::unique(pts.begin(), pts.end()), pts.end());
  return pts;
}

UninitializedValue constantInitValue(const llvm::Constant *C,
                                     unsigned depth = 0) {
  if (!C)
    return UninitializedValue::top();
  if (llvm::isa<llvm::UndefValue>(C) || llvm::isa<llvm::PoisonValue>(C))
    return UninitializedValue::uninitialized();
  if (llvm::isa<llvm::ConstantInt>(C) || llvm::isa<llvm::ConstantFP>(C) ||
      llvm::isa<llvm::ConstantPointerNull>(C) ||
      llvm::isa<llvm::ConstantAggregateZero>(C) ||
      llvm::isa<llvm::ConstantDataSequential>(C) ||
      llvm::isa<llvm::GlobalValue>(C) || llvm::isa<llvm::BlockAddress>(C) ||
      llvm::isa<llvm::ConstantTokenNone>(C)) {
    return UninitializedValue::initialized();
  }
  if (depth >= 8)
    return UninitializedValue::top();
  if (const auto *CE = llvm::dyn_cast<llvm::ConstantExpr>(C)) {
    UninitializedValue acc = UninitializedValue::initialized();
    for (unsigned i = 0; i < CE->getNumOperands(); ++i) {
      const auto *opC = llvm::dyn_cast<llvm::Constant>(CE->getOperand(i));
      const UninitializedValue v = constantInitValue(opC, depth + 1);
      if (v.isDefinitelyUninitialized())
        return UninitializedValue::uninitialized();
      if (!v.isDefinitelyInitialized())
        acc = UninitializedValue::top();
    }
    return acc;
  }
  if (const auto *CA = llvm::dyn_cast<llvm::ConstantAggregate>(C)) {
    UninitializedValue acc = UninitializedValue::initialized();
    for (unsigned i = 0; i < CA->getNumOperands(); ++i) {
      const auto *opC = llvm::dyn_cast<llvm::Constant>(CA->getOperand(i));
      const UninitializedValue v = constantInitValue(opC, depth + 1);
      if (v.isDefinitelyUninitialized())
        return UninitializedValue::uninitialized();
      if (!v.isDefinitelyInitialized())
        acc = UninitializedValue::top();
    }
    return acc;
  }
  return UninitializedValue::initialized();
}

bool isConstantZeroInt(const llvm::Value *v) {
  if (const auto *CI = llvm::dyn_cast_or_null<llvm::ConstantInt>(v))
    return CI->isZero();
  return false;
}

bool isConstantAllOnesInt(const llvm::Value *v) {
  if (const auto *CI = llvm::dyn_cast_or_null<llvm::ConstantInt>(v))
    return CI->isAllOnesValue();
  return false;
}

bool isZeroInitAllocatorName(llvm::StringRef name) {
  return name == "calloc" || name == "__calloc";
}

bool isUninitAllocatorName(llvm::StringRef name) {
  return name == "malloc" || name == "__malloc" || name == "aligned_alloc" ||
         name == "valloc" || name == "pvalloc" || name == "_Znwm" ||
         name == "_Znam" || name == "_ZnwmRKSt9nothrow_t" ||
         name == "_ZnamRKSt9nothrow_t" || name == "_Znwj" || name == "_Znaj";
}

bool isReallocName(llvm::StringRef name) {
  return name == "realloc" || name == "reallocf" || name == "reallocarray";
}

bool isConstantInitializedGlobal(uint32_t regionId,
                                 const HeapRegionOracle *oracle) {
  if (!oracle || !regionId)
    return false;
  const RegionMeta *meta = oracle->getRegionMeta(regionId);
  if (!meta || !meta->isGlobal)
    return false;
  const auto *GV =
      llvm::dyn_cast_or_null<llvm::GlobalVariable>(meta->canonicalAlloc);
  if (!GV || !GV->isConstant() || !GV->hasInitializer())
    return false;
  return constantInitValue(GV->getInitializer()).isDefinitelyInitialized();
}

bool isNoEffectIntrinsic(const llvm::CallBase &CB) {
  if (llvm::isa<llvm::DbgInfoIntrinsic>(&CB))
    return true;
  if (const llvm::Function *callee = CB.getCalledFunction()) {
    switch (callee->getIntrinsicID()) {
    case llvm::Intrinsic::assume:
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
    llvm::StringRef name = callee->getName();
    if (name == "__VERIFIER_assume" || name == "__CPROVER_assume")
      return true;
  }
  return false;
}

} // namespace

//===----------------------------------------------------------------------===//
// RegionInitState
//===----------------------------------------------------------------------===//

UninitializedValue RegionInitState::valueAt(int64_t off) const {
  auto it = std::upper_bound(
      slices.begin(), slices.end(), off,
      [](int64_t x, const ByteRangeSlice &s) { return x < s.lo; });
  if (it != slices.begin()) {
    --it;
    if (it->lo <= off && off < it->hi)
      return it->val;
  }
  return defaultState;
}

void RegionInitState::normalize(std::size_t maxSlices) {
  maxSlices = std::max<std::size_t>(1, maxSlices);
  if (defaultState.isBottom())
    defaultState = UninitializedValue::top();
  if (slices.empty())
    return;

  std::sort(slices.begin(), slices.end(),
            [](const ByteRangeSlice &a, const ByteRangeSlice &b) {
              return a.lo < b.lo || (a.lo == b.lo && a.hi < b.hi);
            });

  std::vector<ByteRangeSlice> cleaned;
  cleaned.reserve(slices.size());
  for (const auto &s : slices) {
    if (s.lo >= s.hi || s.val.isBottom() || s.val == defaultState)
      continue;
    if (!cleaned.empty() && cleaned.back().hi == s.lo &&
        cleaned.back().val == s.val) {
      cleaned.back().hi = s.hi;
    } else {
      cleaned.push_back(s);
    }
  }
  slices = std::move(cleaned);

  // Soundly coarsen if slice count exceeds maxSlices: merge adjacent slices
  // with minimum intervening gap, joining across the gap with defaultState.
  while (slices.size() > maxSlices) {
    std::size_t bestIdx = 0;
    uint64_t bestGap = std::numeric_limits<uint64_t>::max();
    for (std::size_t i = 0; i + 1 < slices.size(); ++i) {
      const uint64_t gap =
          static_cast<uint64_t>(slices[i + 1].lo - slices[i].hi);
      if (gap < bestGap) {
        bestGap = gap;
        bestIdx = i;
      }
    }
    ByteRangeSlice &lhs = slices[bestIdx];
    const ByteRangeSlice &rhs = slices[bestIdx + 1];
    UninitializedValue mergedVal = lhs.val.join(rhs.val);
    if (rhs.lo > lhs.hi)
      mergedVal = mergedVal.join(defaultState);
    lhs.hi = rhs.hi;
    lhs.val = mergedVal;
    slices.erase(slices.begin() + static_cast<std::ptrdiff_t>(bestIdx + 1));

    // Drop if merged back to defaultState, or coalesce with neighbors.
    if (lhs.val == defaultState) {
      slices.erase(slices.begin() + static_cast<std::ptrdiff_t>(bestIdx));
    } else {
      if (bestIdx > 0 && slices[bestIdx - 1].hi == slices[bestIdx].lo &&
          slices[bestIdx - 1].val == slices[bestIdx].val) {
        slices[bestIdx - 1].hi = slices[bestIdx].hi;
        slices.erase(slices.begin() + static_cast<std::ptrdiff_t>(bestIdx));
        --bestIdx;
      }
      if (bestIdx + 1 < slices.size() &&
          slices[bestIdx].hi == slices[bestIdx + 1].lo &&
          slices[bestIdx].val == slices[bestIdx + 1].val) {
        slices[bestIdx].hi = slices[bestIdx + 1].hi;
        slices.erase(slices.begin() + static_cast<std::ptrdiff_t>(bestIdx + 1));
      }
    }
  }
}

bool RegionInitState::leq(const RegionInitState &a, const RegionInitState &b) {
  if (a == b)
    return true;
  if (!a.defaultState.leq(b.defaultState))
    return false;
  const std::vector<int64_t> pts = collectBreakpoints(a, b);
  for (std::size_t i = 0; i + 1 < pts.size(); ++i) {
    if (!a.valueAt(pts[i]).leq(b.valueAt(pts[i])))
      return false;
  }
  return true;
}

RegionInitState RegionInitState::join(const RegionInitState &a,
                                      const RegionInitState &b) {
  if (a == b)
    return a;
  RegionInitState out;
  out.defaultState = a.defaultState.join(b.defaultState);
  const std::vector<int64_t> pts = collectBreakpoints(a, b);
  for (std::size_t i = 0; i + 1 < pts.size(); ++i) {
    const int64_t lo = pts[i];
    const int64_t hi = pts[i + 1];
    const UninitializedValue v = a.valueAt(lo).join(b.valueAt(lo));
    if (v != out.defaultState)
      out.slices.push_back(ByteRangeSlice{lo, hi, v});
  }
  out.normalize();
  return out;
}

std::optional<RegionInitState> RegionInitState::meet(const RegionInitState &a,
                                                     const RegionInitState &b) {
  if (a == b)
    return a;
  RegionInitState out;
  out.defaultState = a.defaultState.meet(b.defaultState);
  if (out.defaultState.isBottom())
    return std::nullopt;
  const std::vector<int64_t> pts = collectBreakpoints(a, b);
  for (std::size_t i = 0; i + 1 < pts.size(); ++i) {
    const int64_t lo = pts[i];
    const int64_t hi = pts[i + 1];
    const UninitializedValue v = a.valueAt(lo).meet(b.valueAt(lo));
    if (v.isBottom())
      return std::nullopt;
    if (v != out.defaultState)
      out.slices.push_back(ByteRangeSlice{lo, hi, v});
  }
  out.normalize();
  return out;
}

//===----------------------------------------------------------------------===//
// ByteRangeInitMap
//===----------------------------------------------------------------------===//

RegionInitState ByteRangeInitMap::getRegion(uint32_t regionId) const {
  if (!regionId)
    return RegionInitState{};
  if (const RegionInitState *st = regions_.find(regionId))
    return *st;
  return RegionInitState{};
}

void ByteRangeInitMap::putRegion(uint32_t regionId, RegionInitState st) {
  if (!regionId)
    return;
  st.normalize();
  if (st.isTop())
    regions_ = regions_.erase(regionId);
  else
    regions_ = regions_.set(regionId, std::move(st));
}

void ByteRangeInitMap::setRegionDefault(uint32_t regionId,
                                        UninitializedValue val) {
  if (!regionId || val.isBottom())
    return;
  if (val.isTop()) {
    regions_ = regions_.erase(regionId);
    return;
  }
  RegionInitState st;
  st.defaultState = val;
  regions_ = regions_.set(regionId, std::move(st));
}

void ByteRangeInitMap::weakWriteWholeRegion(uint32_t regionId,
                                            UninitializedValue val) {
  if (!regionId || val.isBottom())
    return;
  if (val.isTop()) {
    regions_ = regions_.erase(regionId);
    return;
  }
  RegionInitState st = getRegion(regionId);
  st.defaultState = st.defaultState.join(val);
  for (auto &s : st.slices)
    s.val = s.val.join(val);
  putRegion(regionId, std::move(st));
}

void ByteRangeInitMap::writeRange(uint32_t regionId, int64_t off, uint64_t size,
                                  UninitializedValue val, bool mustAlias) {
  if (!regionId || size == 0 || val.isBottom())
    return;
  int64_t wHi = 0;
  if (!safeRangeHi(off, size, wHi)) {
    weakWriteWholeRegion(regionId, val);
    return;
  }
  const int64_t wLo = off;
  RegionInitState st = getRegion(regionId);
  std::vector<ByteRangeSlice> nextSlices;
  nextSlices.reserve(st.slices.size() + 3);

  if (mustAlias) {
    for (const auto &s : st.slices) {
      if (s.hi <= wLo || s.lo >= wHi) {
        nextSlices.push_back(s);
        continue;
      }
      if (s.lo < wLo)
        nextSlices.push_back(ByteRangeSlice{s.lo, wLo, s.val});
      if (wHi < s.hi)
        nextSlices.push_back(ByteRangeSlice{wHi, s.hi, s.val});
    }
    if (val != st.defaultState)
      nextSlices.push_back(ByteRangeSlice{wLo, wHi, val});
  } else {
    int64_t cur = wLo;
    for (const auto &s : st.slices) {
      if (s.hi <= wLo || s.lo >= wHi) {
        nextSlices.push_back(s);
        continue;
      }
      if (s.lo < wLo)
        nextSlices.push_back(ByteRangeSlice{s.lo, wLo, s.val});
      const int64_t ovLo = std::max(s.lo, wLo);
      const int64_t ovHi = std::min(s.hi, wHi);
      if (cur < ovLo) {
        const UninitializedValue gapVal = st.defaultState.join(val);
        if (gapVal != st.defaultState)
          nextSlices.push_back(ByteRangeSlice{cur, ovLo, gapVal});
      }
      const UninitializedValue joinedVal = s.val.join(val);
      if (joinedVal != st.defaultState)
        nextSlices.push_back(ByteRangeSlice{ovLo, ovHi, joinedVal});
      cur = ovHi;
      if (s.hi > wHi)
        nextSlices.push_back(ByteRangeSlice{wHi, s.hi, s.val});
    }
    if (cur < wHi) {
      const UninitializedValue gapVal = st.defaultState.join(val);
      if (gapVal != st.defaultState)
        nextSlices.push_back(ByteRangeSlice{cur, wHi, gapVal});
    }
  }

  st.slices = std::move(nextSlices);
  putRegion(regionId, std::move(st));
}

void ByteRangeInitMap::copyRange(uint32_t dstRegion, int64_t dstOff,
                                 uint32_t srcRegion, int64_t srcOff,
                                 uint64_t numBytes, bool dstMustAlias) {
  if (!dstRegion || numBytes == 0)
    return;
  int64_t srcHi = 0;
  int64_t dstHi = 0;
  if (!safeRangeHi(srcOff, numBytes, srcHi) ||
      !safeRangeHi(dstOff, numBytes, dstHi)) {
    const UninitializedValue srcVal =
        srcRegion ? queryWholeRegion(srcRegion) : UninitializedValue::top();
    weakWriteWholeRegion(dstRegion, srcVal);
    return;
  }

  // Snapshot source before mutating destination so overlapping memmove works.
  const RegionInitState srcState = getRegion(srcRegion);
  std::vector<ByteRangeSlice> relocated;
  int64_t cur = srcOff;
  for (const auto &s : srcState.slices) {
    if (s.hi <= srcOff)
      continue;
    if (s.lo >= srcHi)
      break;
    const int64_t ovLo = std::max(s.lo, srcOff);
    const int64_t ovHi = std::min(s.hi, srcHi);
    if (cur < ovLo) {
      const int64_t dLo = dstOff + (cur - srcOff);
      const int64_t dHi = dstOff + (ovLo - srcOff);
      relocated.push_back(ByteRangeSlice{dLo, dHi, srcState.defaultState});
    }
    const int64_t dLo = dstOff + (ovLo - srcOff);
    const int64_t dHi = dstOff + (ovHi - srcOff);
    relocated.push_back(ByteRangeSlice{dLo, dHi, s.val});
    cur = ovHi;
  }
  if (cur < srcHi) {
    const int64_t dLo = dstOff + (cur - srcOff);
    const int64_t dHi = dstOff + (srcHi - srcOff);
    relocated.push_back(ByteRangeSlice{dLo, dHi, srcState.defaultState});
  }

  for (const auto &piece : relocated) {
    writeRange(dstRegion, piece.lo, static_cast<uint64_t>(piece.hi - piece.lo),
               piece.val, dstMustAlias);
  }
}

UninitializedValue ByteRangeInitMap::queryRange(uint32_t regionId, int64_t off,
                                                uint64_t size) const {
  if (size == 0)
    return UninitializedValue::initialized();
  if (!regionId)
    return UninitializedValue::top();
  int64_t qHi = 0;
  if (!safeRangeHi(off, size, qHi))
    return queryWholeRegion(regionId);

  const RegionInitState st = getRegion(regionId);
  bool sawUninit = false;
  bool sawTop = false;
  auto observe = [&](UninitializedValue v) {
    if (v.isDefinitelyUninitialized())
      sawUninit = true;
    else if (v.isTop())
      sawTop = true;
  };

  int64_t cur = off;
  for (const auto &s : st.slices) {
    if (s.hi <= off)
      continue;
    if (s.lo >= qHi)
      break;
    const int64_t ovLo = std::max(s.lo, off);
    const int64_t ovHi = std::min(s.hi, qHi);
    if (cur < ovLo)
      observe(st.defaultState);
    observe(s.val);
    cur = ovHi;
    if (sawUninit)
      return UninitializedValue::uninitialized();
  }
  if (cur < qHi)
    observe(st.defaultState);

  if (sawUninit)
    return UninitializedValue::uninitialized();
  if (sawTop)
    return UninitializedValue::top();
  return UninitializedValue::initialized();
}

UninitializedValue ByteRangeInitMap::queryWholeRegion(uint32_t regionId) const {
  if (!regionId)
    return UninitializedValue::top();
  const RegionInitState *st = regions_.find(regionId);
  if (!st)
    return UninitializedValue::top();
  UninitializedValue acc = st->defaultState;
  for (const auto &s : st->slices) {
    acc = acc.join(s.val);
    if (acc.isTop())
      return UninitializedValue::top();
  }
  return acc;
}

void ByteRangeInitMap::havocRegion(uint32_t regionId) {
  if (regionId)
    regions_ = regions_.erase(regionId);
}

void ByteRangeInitMap::copyRegionFrom(const ByteRangeInitMap &source,
                                      uint32_t regionId) {
  if (!regionId || this == &source)
    return;
  if (const RegionInitState *st = source.regions_.find(regionId))
    regions_ = regions_.set(regionId, *st);
  else
    regions_ = regions_.erase(regionId);
}

bool ByteRangeInitMap::leq(const ByteRangeInitMap &other) const {
  return regions_.leq(other.regions_, RegionInitState::leq);
}

ByteRangeInitMap ByteRangeInitMap::join(const ByteRangeInitMap &other) const {
  ByteRangeInitMap out;
  out.regions_ = regions_.intersectKeys(
      other.regions_,
      [](const RegionInitState &a,
         const RegionInitState &b) -> std::optional<RegionInitState> {
        RegionInitState j = RegionInitState::join(a, b);
        if (j.isTop())
          return std::nullopt;
        return j;
      });
  return out;
}

std::optional<ByteRangeInitMap>
ByteRangeInitMap::meet(const ByteRangeInitMap &other) const {
  bool conflict = false;
  ByteRangeInitMap out;
  out.regions_ = regions_.unionKeys(
      other.regions_,
      [&](const RegionInitState &a,
          const RegionInitState &b) -> std::optional<RegionInitState> {
        if (conflict)
          return std::nullopt;
        auto m = RegionInitState::meet(a, b);
        if (!m.has_value()) {
          conflict = true;
          return std::nullopt;
        }
        if (m->isTop())
          return std::nullopt;
        return m;
      });
  if (conflict)
    return std::nullopt;
  return out;
}

void ByteRangeInitMap::print(llvm::raw_ostream &os) const {
  regions_.forEach([&](uint32_t rid, const RegionInitState &st) {
    os << "  region#" << rid << " default=" << st.defaultState.name();
    for (const auto &s : st.slices) {
      os << " [" << s.lo << "," << s.hi << "):" << s.val.name();
    }
    os << "\n";
  });
}

//===----------------------------------------------------------------------===//
// UninitializedState
//===----------------------------------------------------------------------===//

void UninitializedState::setBottom(bool b) {
  isBottom_ = b;
  if (b) {
    scalars_ = ScalarMap();
    memory_.clear();
  }
}

UninitializedValue UninitializedState::getScalar(const llvm::Value *v) const {
  if (isBottom_)
    return UninitializedValue::bottom();
  if (!v)
    return UninitializedValue::top();
  if (const UninitializedValue *val = scalars_.find(v))
    return *val;
  return UninitializedValue::top();
}

void UninitializedState::setScalar(const llvm::Value *v,
                                   UninitializedValue val) {
  if (!v || isBottom_)
    return;
  if (val.isBottom()) {
    setBottom(true);
    return;
  }
  if (val.isTop())
    scalars_ = scalars_.erase(v);
  else
    scalars_ = scalars_.set(v, val);
}

void UninitializedState::forgetScalar(const llvm::Value *v) {
  if (!v || isBottom_)
    return;
  scalars_ = scalars_.erase(v);
}

bool UninitializedState::operator==(const UninitializedState &other) const {
  if (isBottom_ || other.isBottom_)
    return isBottom_ == other.isBottom_;
  return scalars_ == other.scalars_ && memory_ == other.memory_;
}

bool UninitializedState::leq(const UninitializedState &other) const {
  if (isBottom_)
    return true;
  if (other.isBottom_)
    return false;
  return scalars_.leq(other.scalars_,
                      [](UninitializedValue a, UninitializedValue b) {
                        return a.leq(b);
                      }) &&
         memory_.leq(other.memory_);
}

UninitializedState
UninitializedState::join(const UninitializedState &other) const {
  if (isBottom_)
    return other;
  if (other.isBottom_)
    return *this;
  UninitializedState out(false);
  out.scalars_ = scalars_.intersectKeys(
      other.scalars_,
      [](UninitializedValue a,
         UninitializedValue b) -> std::optional<UninitializedValue> {
        const UninitializedValue j = a.join(b);
        if (j.isTop())
          return std::nullopt;
        return j;
      });
  out.memory_ = memory_.join(other.memory_);
  return out;
}

UninitializedState
UninitializedState::meet(const UninitializedState &other) const {
  if (isBottom_ || other.isBottom_)
    return UninitializedState::bottom();
  bool conflict = false;
  UninitializedState out(false);
  out.scalars_ = scalars_.unionKeys(
      other.scalars_,
      [&](UninitializedValue a,
          UninitializedValue b) -> std::optional<UninitializedValue> {
        if (conflict)
          return std::nullopt;
        const UninitializedValue m = a.meet(b);
        if (m.isBottom()) {
          conflict = true;
          return std::nullopt;
        }
        if (m.isTop())
          return std::nullopt;
        return m;
      });
  if (conflict)
    return UninitializedState::bottom();
  auto mem = memory_.meet(other.memory_);
  if (!mem.has_value())
    return UninitializedState::bottom();
  out.memory_ = std::move(*mem);
  return out;
}

void UninitializedState::print(llvm::raw_ostream &os) const {
  if (isBottom_) {
    os << "  (bottom)\n";
    return;
  }
  if (isTop()) {
    os << "  (top)\n";
    return;
  }
  scalars_.forEach([&](const llvm::Value *v, UninitializedValue val) {
    os << "  ";
    if (v && v->hasName())
      os << v->getName();
    else if (v)
      v->printAsOperand(os, false);
    else
      os << "<null>";
    os << " : " << val.name() << "\n";
  });
  memory_.print(os);
}

//===----------------------------------------------------------------------===//
// UninitializedDomain
//===----------------------------------------------------------------------===//

const HeapRegionOracle *
UninitializedDomain::resolveOracle(const llvm::Module *M) const {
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

bool UninitializedDomain::isFunctionLocalValue(const llvm::Function *F,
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

UninitializedValue UninitializedDomain::propagateStrict(UninitializedValue a,
                                                        UninitializedValue b) {
  if (a.isBottom() || b.isBottom())
    return UninitializedValue::bottom();
  if (a.isDefinitelyUninitialized() || b.isDefinitelyUninitialized())
    return UninitializedValue::uninitialized();
  if (a.isDefinitelyInitialized() && b.isDefinitelyInitialized())
    return UninitializedValue::initialized();
  return UninitializedValue::top();
}

void UninitializedDomain::seedGlobalInitializers(
    State &state, const llvm::Module &M, const HeapRegionOracle *oracle) {
  if (state.isBottom() || !oracle)
    return;
  for (const llvm::GlobalVariable &GV : M.globals()) {
    if (!GV.hasInitializer())
      continue;
    auto rid = oracle->getGlobalRegionId(&GV);
    if (!rid)
      continue;
    const UninitializedValue initVal = constantInitValue(GV.getInitializer());
    if (!initVal.isTop() && !initVal.isBottom())
      state.memory().setRegionDefault(*rid, initVal);
  }
}

UninitializedValue UninitializedDomain::queryValue(const State &s,
                                                   const llvm::Value *v) {
  if (s.isBottom())
    return UninitializedValue::bottom();
  if (!v)
    return UninitializedValue::top();
  if (const auto *C = llvm::dyn_cast<llvm::Constant>(v))
    return constantInitValue(C);
  if (llvm::isa<llvm::AllocaInst>(v))
    return UninitializedValue::initialized();
  return s.getScalar(v);
}

UninitializedValue
UninitializedDomain::queryLoadInit(const State &s, const llvm::LoadInst &LI,
                                   const HeapRegionOracle *oracle,
                                   const llvm::DataLayout &dl) {
  if (s.isBottom())
    return UninitializedValue::bottom();
  const llvm::TypeSize ts = dl.getTypeStoreSize(LI.getType());
  if (ts.isScalable())
    return UninitializedValue::top();
  const uint64_t loadBytes = ts.getFixedSize();
  if (loadBytes == 0)
    return UninitializedValue::initialized();
  if (!oracle)
    return UninitializedValue::top();

  const llvm::Function *F = LI.getFunction();
  if (!F)
    return UninitializedValue::top();

  ResolvedAccess ra = oracle->resolveAccess(
      *F, &LI, LI.getPointerOperand(), loadBytes, LI.getType());
  recoverExactAccessOffsets(ra, LI.getPointerOperand(), oracle, &dl);
  if (ra.kind != AccessResolutionKind::ExactTargets || ra.targets.empty())
    return UninitializedValue::top();

  bool first = true;
  UninitializedValue acc = UninitializedValue::top();
  for (const RegionKey &rk : ra.targets) {
    UninitializedValue v = UninitializedValue::top();
    if (rk.offset >= 0 && loadBytes > 0)
      v = s.memory().queryRange(rk.regionId, rk.offset, loadBytes);
    else
      v = s.memory().queryWholeRegion(rk.regionId);

    if (v.isTop() && isConstantInitializedGlobal(rk.regionId, oracle))
      v = UninitializedValue::initialized();

    acc = first ? v : acc.join(v);
    first = false;
    if (acc.isTop())
      break;
  }
  return first ? UninitializedValue::top() : acc;
}

UninitializedValue UninitializedDomain::transferInstruction(
    const llvm::Instruction &I, const State &state,
    const HeapRegionOracle *oracle, const llvm::DataLayout &dl) {
  if (llvm::isa<llvm::AllocaInst>(&I))
    return UninitializedValue::initialized();

  if (const auto *LI = llvm::dyn_cast<llvm::LoadInst>(&I)) {
    if (LI->isVolatile())
      return UninitializedValue::top();
    return queryLoadInit(state, *LI, oracle, dl);
  }

  if (const auto *BO = llvm::dyn_cast<llvm::BinaryOperator>(&I)) {
    const llvm::Value *op0 = BO->getOperand(0);
    const llvm::Value *op1 = BO->getOperand(1);
    const UninitializedValue v0 = queryValue(state, op0);
    const UninitializedValue v1 = queryValue(state, op1);

    // Sound constant-absorbing bitwise identities (excluding poison).
    if (BO->getOpcode() == llvm::Instruction::And) {
      if ((isConstantZeroInt(op0) && !llvm::isa<llvm::PoisonValue>(op1)) ||
          (isConstantZeroInt(op1) && !llvm::isa<llvm::PoisonValue>(op0))) {
        return UninitializedValue::initialized();
      }
    } else if (BO->getOpcode() == llvm::Instruction::Or) {
      if ((isConstantAllOnesInt(op0) && !llvm::isa<llvm::PoisonValue>(op1)) ||
          (isConstantAllOnesInt(op1) && !llvm::isa<llvm::PoisonValue>(op0))) {
        return UninitializedValue::initialized();
      }
    }
    return propagateStrict(v0, v1);
  }

  if (const auto *UO = llvm::dyn_cast<llvm::UnaryOperator>(&I))
    return queryValue(state, UO->getOperand(0));

  if (const auto *CI = llvm::dyn_cast<llvm::CastInst>(&I))
    return queryValue(state, CI->getOperand(0));

  if (const auto *FI = llvm::dyn_cast<llvm::FreezeInst>(&I))
    return queryValue(state, FI->getOperand(0));

  if (const auto *GEP = llvm::dyn_cast<llvm::GetElementPtrInst>(&I)) {
    UninitializedValue acc = queryValue(state, GEP->getPointerOperand());
    for (const llvm::Value *idx : GEP->indices())
      acc = propagateStrict(acc, queryValue(state, idx));
    return acc;
  }

  if (const auto *Cmp = llvm::dyn_cast<llvm::CmpInst>(&I)) {
    return propagateStrict(queryValue(state, Cmp->getOperand(0)),
                           queryValue(state, Cmp->getOperand(1)));
  }

  if (const auto *Sel = llvm::dyn_cast<llvm::SelectInst>(&I)) {
    const UninitializedValue c = queryValue(state, Sel->getCondition());
    const UninitializedValue t = queryValue(state, Sel->getTrueValue());
    const UninitializedValue f = queryValue(state, Sel->getFalseValue());
    if (c.isDefinitelyUninitialized())
      return UninitializedValue::uninitialized();
    const UninitializedValue arms = t.join(f);
    if (c.isDefinitelyInitialized())
      return arms;
    return arms.isDefinitelyUninitialized() ? UninitializedValue::uninitialized()
                                            : UninitializedValue::top();
  }

  if (const auto *EV = llvm::dyn_cast<llvm::ExtractValueInst>(&I))
    return queryValue(state, EV->getAggregateOperand());

  if (const auto *IV = llvm::dyn_cast<llvm::InsertValueInst>(&I)) {
    return propagateStrict(queryValue(state, IV->getAggregateOperand()),
                           queryValue(state, IV->getInsertedValueOperand()));
  }

  if (const auto *EE = llvm::dyn_cast<llvm::ExtractElementInst>(&I)) {
    return propagateStrict(queryValue(state, EE->getVectorOperand()),
                           queryValue(state, EE->getIndexOperand()));
  }

  if (const auto *IE = llvm::dyn_cast<llvm::InsertElementInst>(&I)) {
    return propagateStrict(
        propagateStrict(queryValue(state, IE->getOperand(0)),
                        queryValue(state, IE->getOperand(1))),
        queryValue(state, IE->getOperand(2)));
  }

  return UninitializedValue::top();
}

UninitializedDomain::State UninitializedDomain::applyBlockWiseHavoc(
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
      out.memory().clear();
      return;
    }
    out.memory().eraseIf(
        [&](uint32_t rid) { return !O->isStrictlyLocalTo(rid, F); });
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
    if (needsConservativeMemoryHavoc(I, O != nullptr))
      out.memory().clear();
    if (I.mayWriteToMemory())
      havocNonStrictlyLocal();
    if (!I.getType()->isVoidTy())
      out.forgetScalar(&I);
  }
  return out;
}

UninitializedDomain::State UninitializedDomain::applyBlockTransfer(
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

  auto havocNonStrictlyLocal = [&]() {
    if (!O) {
      out.memory().clear();
      return;
    }
    out.memory().eraseIf(
        [&](uint32_t rid) { return !O->isStrictlyLocalTo(rid, F); });
  };

  auto havocNonStackConfined = [&]() {
    if (!O) {
      out.memory().clear();
      return;
    }
    out.memory().eraseIf(
        [&](uint32_t rid) { return !O->isStackConfinedTo(rid, F); });
  };

  auto markAllocationRegion = [&](uint32_t rid, UninitializedValue initState) {
    if (!O || !rid)
      return;
    if (O->isSingleLiveObjectRegion(rid))
      out.memory().setRegionDefault(rid, initState);
    else
      out.memory().weakWriteWholeRegion(rid, initState);
  };

  auto it = segmentStart ? segmentStart->getIterator() : bb->begin();
  while (it != bb->end() && llvm::isa<llvm::PHINode>(&*it))
    ++it;

  for (; it != bb->end(); ++it) {
    const llvm::Instruction &I = *it;
    if (&I == stopBefore || I.isTerminator())
      break;

    if (const auto *AI = llvm::dyn_cast<llvm::AllocaInst>(&I)) {
      out.setScalar(AI, UninitializedValue::initialized());
      if (O) {
        if (auto rid = O->getCanonicalAllocationRegionId(F, *AI))
          markAllocationRegion(*rid, UninitializedValue::uninitialized());
      }
      continue;
    }

    if (const auto *SI = llvm::dyn_cast<llvm::StoreInst>(&I)) {
      const llvm::Value *valOp = SI->getValueOperand();
      const UninitializedValue valInit = queryValue(out, valOp);
      if (!O) {
        out.memory().clear();
        continue;
      }
      const llvm::TypeSize ts = dl.getTypeStoreSize(valOp->getType());
      if (ts.isScalable()) {
        havocNonStrictlyLocal();
        continue;
      }
      const uint64_t storeBytes = ts.getFixedSize();
      ResolvedAccess ra = O->resolveAccess(
          F, SI, SI->getPointerOperand(), storeBytes, valOp->getType());
      recoverExactAccessOffsets(ra, SI->getPointerOperand(), O, dl);
      if (ra.kind == AccessResolutionKind::ExactTargets) {
        const bool mustAlias = ra.canStrongUpdate();
        for (const RegionKey &rk : ra.targets) {
          if (rk.offset >= 0 && storeBytes > 0) {
            out.memory().writeRange(rk.regionId, rk.offset, storeBytes, valInit,
                                    mustAlias);
          } else {
            out.memory().weakWriteWholeRegion(rk.regionId, valInit);
          }
        }
      } else if (ra.kind == AccessResolutionKind::Unknown) {
        havocNonStrictlyLocal();
      }
      continue;
    }

    if (const auto *MSI = llvm::dyn_cast<llvm::MemSetInst>(&I)) {
      const UninitializedValue byteInit = queryValue(out, MSI->getValue());
      if (!O) {
        out.memory().clear();
        continue;
      }
      std::optional<uint64_t> constLen;
      if (const auto *CI = llvm::dyn_cast<llvm::ConstantInt>(MSI->getLength())) {
        if (CI->getBitWidth() <= 64)
          constLen = CI->getZExtValue();
      }
      const uint64_t queryLen = constLen.value_or(0);
      ResolvedAccess ra =
          O->resolveAccess(F, MSI, MSI->getRawDest(), queryLen, nullptr);
      recoverExactAccessOffsets(ra, MSI->getRawDest(), O, dl);
      if (ra.kind != AccessResolutionKind::ExactTargets) {
        havocNonStrictlyLocal();
        continue;
      }
      const bool singleTarget = (ra.targets.size() == 1);
      for (const RegionKey &rk : ra.targets) {
        const bool canStrong =
            singleTarget && O->isSingleLiveObjectRegion(rk.regionId);
        auto objSize = O->getConstantObjectSizeBytes(rk.regionId);
        if (canStrong && rk.offset == 0 && constLen && objSize &&
            *constLen >= *objSize) {
          out.memory().setRegionDefault(rk.regionId, byteInit);
        } else if (rk.offset >= 0 && constLen && *constLen > 0) {
          out.memory().writeRange(rk.regionId, rk.offset, *constLen, byteInit,
                                  canStrong);
        } else {
          out.memory().weakWriteWholeRegion(rk.regionId, byteInit);
        }
      }
      continue;
    }

    if (const auto *MTI = llvm::dyn_cast<llvm::MemTransferInst>(&I)) {
      // Handles both MemCpyInst and MemMoveInst.
      if (!O) {
        out.memory().clear();
        continue;
      }
      std::optional<uint64_t> constLen;
      if (const auto *CI = llvm::dyn_cast<llvm::ConstantInt>(MTI->getLength())) {
        if (CI->getBitWidth() <= 64)
          constLen = CI->getZExtValue();
      }
      const uint64_t queryLen = constLen.value_or(0);
      ResolvedAccess dstRa =
          O->resolveAccess(F, MTI, MTI->getRawDest(), queryLen, nullptr);
      ResolvedAccess srcRa =
          O->resolveAccess(F, MTI, MTI->getRawSource(), queryLen, nullptr);
      recoverExactAccessOffsets(dstRa, MTI->getRawDest(), O, dl);
      recoverExactAccessOffsets(srcRa, MTI->getRawSource(), O, dl);

      if (dstRa.kind != AccessResolutionKind::ExactTargets) {
        havocNonStrictlyLocal();
        continue;
      }
      const bool singleDst = (dstRa.targets.size() == 1);
      if (srcRa.kind == AccessResolutionKind::ExactTargets &&
          srcRa.targets.size() == 1 && constLen && *constLen > 0) {
        const RegionKey &srcRk = srcRa.targets.front();
        const bool srcIsConstInit =
            isConstantInitializedGlobal(srcRk.regionId, O);
        for (const RegionKey &dstRk : dstRa.targets) {
          const bool dstStrong =
              singleDst && O->isSingleLiveObjectRegion(dstRk.regionId);
          if (srcRk.offset >= 0 && dstRk.offset >= 0) {
            if (srcIsConstInit &&
                out.memory().getRegion(srcRk.regionId).isTop()) {
              out.memory().writeRange(dstRk.regionId, dstRk.offset, *constLen,
                                      UninitializedValue::initialized(),
                                      dstStrong);
            } else {
              out.memory().copyRange(dstRk.regionId, dstRk.offset,
                                     srcRk.regionId, srcRk.offset, *constLen,
                                     dstStrong);
            }
          } else {
            const UninitializedValue srcVal =
                srcIsConstInit ? UninitializedValue::initialized()
                               : out.memory().queryWholeRegion(srcRk.regionId);
            out.memory().weakWriteWholeRegion(dstRk.regionId, srcVal);
          }
        }
      } else {
        UninitializedValue srcVal = UninitializedValue::top();
        if (srcRa.kind == AccessResolutionKind::ExactTargets &&
            !srcRa.targets.empty()) {
          bool first = true;
          for (const RegionKey &srk : srcRa.targets) {
            UninitializedValue v = out.memory().queryWholeRegion(srk.regionId);
            if (v.isTop() && isConstantInitializedGlobal(srk.regionId, O))
              v = UninitializedValue::initialized();
            srcVal = first ? v : srcVal.join(v);
            first = false;
          }
        }
        for (const RegionKey &dstRk : dstRa.targets) {
          const bool dstStrong =
              singleDst && O->isSingleLiveObjectRegion(dstRk.regionId);
          if (dstRk.offset >= 0 && constLen && *constLen > 0) {
            out.memory().writeRange(dstRk.regionId, dstRk.offset, *constLen,
                                    srcVal, dstStrong);
          } else {
            out.memory().weakWriteWholeRegion(dstRk.regionId, srcVal);
          }
        }
      }
      continue;
    }

    if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
      if (isNoEffectIntrinsic(*CB))
        continue;

      const llvm::Function *callee = CB->getCalledFunction();
      if (callee) {
        const llvm::Intrinsic::ID iid = callee->getIntrinsicID();
        if (iid == llvm::Intrinsic::lifetime_start ||
            iid == llvm::Intrinsic::lifetime_end) {
          if (O && CB->arg_size() >= 2) {
            const ResolvedAccess ra =
                O->resolveAccess(F, CB, CB->getArgOperand(1), 0, nullptr);
            if (ra.kind == AccessResolutionKind::ExactTargets) {
              for (const RegionKey &rk : ra.targets) {
                if (ra.targets.size() == 1 &&
                    O->isSingleLiveObjectRegion(rk.regionId)) {
                  out.memory().setRegionDefault(
                      rk.regionId, UninitializedValue::uninitialized());
                } else {
                  out.memory().weakWriteWholeRegion(
                      rk.regionId, UninitializedValue::uninitialized());
                }
              }
            }
          }
          continue;
        }
        if (iid == llvm::Intrinsic::expect && CB->arg_size() >= 1) {
          out.setScalar(CB, queryValue(out, CB->getArgOperand(0)));
          continue;
        }
        if ((iid == llvm::Intrinsic::abs || iid == llvm::Intrinsic::bswap ||
             iid == llvm::Intrinsic::bitreverse ||
             iid == llvm::Intrinsic::ctpop || iid == llvm::Intrinsic::ctlz ||
             iid == llvm::Intrinsic::cttz) &&
            CB->arg_size() >= 1) {
          out.setScalar(CB, queryValue(out, CB->getArgOperand(0)));
          continue;
        }
        if ((iid == llvm::Intrinsic::smin || iid == llvm::Intrinsic::smax ||
             iid == llvm::Intrinsic::umin || iid == llvm::Intrinsic::umax) &&
            CB->arg_size() >= 2) {
          out.setScalar(CB, propagateStrict(queryValue(out, CB->getArgOperand(0)),
                                            queryValue(out, CB->getArgOperand(1))));
          continue;
        }
      }

      if (!O) {
        if (CB->mayWriteToMemory())
          out.memory().clear();
        if (!CB->getType()->isVoidTy())
          out.forgetScalar(CB);
        continue;
      }

      const CallModRefEffect eff = O->resolveModRef(*CB);
      const llvm::StringRef cname = callee ? callee->getName() : llvm::StringRef();

      if (eff.returnsFreshAllocation || isZeroInitAllocatorName(cname) ||
          isUninitAllocatorName(cname) || isReallocName(cname)) {
        if (!CB->getType()->isVoidTy())
          out.setScalar(CB, UninitializedValue::initialized());
        if (auto rid = O->getCanonicalAllocationRegionId(F, *CB)) {
          if (eff.returnsZeroInitialized || isZeroInitAllocatorName(cname)) {
            markAllocationRegion(*rid, UninitializedValue::initialized());
          } else if (isReallocName(cname)) {
            out.memory().havocRegion(*rid);
          } else {
            markAllocationRegion(*rid, UninitializedValue::uninitialized());
          }
        }
        continue;
      }

      // General call mod-ref havocs.
      if (eff.modifiesUnknownMemory) {
        havocNonStrictlyLocal();
      } else {
        for (const RegionKey &rk : eff.modifiedRegions) {
          if (rk.offset >= 0 && rk.size > 0)
            out.memory().writeRange(rk.regionId, rk.offset, rk.size,
                                    UninitializedValue::top(), false);
          else
            out.memory().havocRegion(rk.regionId);
        }
        if (eff.modifiesEscapedOrGlobals)
          havocNonStackConfined();
      }

      if (!CB->getType()->isVoidTy())
        out.forgetScalar(CB);
      continue;
    }

    if (needsConservativeMemoryHavoc(I, O != nullptr))
      havocNonStrictlyLocal();

    if (!I.getType()->isVoidTy())
      out.setScalar(&I, transferInstruction(I, out, O, dl));
  }

  return out;
}

UninitializedDomain::State
UninitializedDomain::applyIncomingPhis(const Transition &t, State out) {
  if (out.isBottom() || !t.source)
    return out;
  if (!t.target) {
    if (t.stopBefore == nullptr && t.targetOrdinal == 0 &&
        t.source->getParent() && !t.source->getParent()->empty()) {
      if (const auto *ret = llvm::dyn_cast_or_null<llvm::ReturnInst>(
              t.source->getTerminator())) {
        if (ret->getNumOperands() > 0) {
          out.setScalar(&t.source->getParent()->getEntryBlock(),
                        queryValue(out, ret->getReturnValue()));
        }
      }
    }
    return out;
  }
  if (!t.landsAtBlockEntry())
    return out;

  std::vector<std::pair<const llvm::PHINode *, UninitializedValue>> updates;
  for (const llvm::Instruction &I : *t.target) {
    const auto *phi = llvm::dyn_cast<llvm::PHINode>(&I);
    if (!phi)
      break;
    const int idx =
        phi->getBasicBlockIndex(const_cast<llvm::BasicBlock *>(t.source));
    const llvm::Value *inc =
        idx >= 0 ? phi->getIncomingValue(static_cast<unsigned>(idx)) : nullptr;
    updates.emplace_back(phi, queryValue(out, inc));
  }
  for (const auto &u : updates)
    out.setScalar(u.first, u.second);
  return out;
}

UninitializedValue
UninitializedDomain::returnedValue(const llvm::Function &callee,
                                   const State &calleeSummary) {
  if (!callee.empty()) {
    const UninitializedValue slot =
        calleeSummary.getScalar(&callee.getEntryBlock());
    if (!slot.isTop())
      return slot;
  }
  bool sawReturn = false;
  UninitializedValue result = UninitializedValue::top();
  for (const llvm::BasicBlock &bb : callee) {
    const auto *ret = llvm::dyn_cast<llvm::ReturnInst>(bb.getTerminator());
    if (!ret || ret->getNumOperands() == 0)
      continue;
    const UninitializedValue v = queryValue(calleeSummary, ret->getReturnValue());
    result = sawReturn ? result.join(v) : v;
    sawReturn = true;
    if (result.isTop())
      break;
  }
  return sawReturn ? result : UninitializedValue::top();
}

UninitializedDomain::State UninitializedDomain::post(const Transition &t,
                                                     const State &in) const {
  if (in.isBottom())
    return bottom();
  if (t.kind == TransitionKind::Marker ||
      t.kind == TransitionKind::EnterCall ||
      t.kind == TransitionKind::ReturnSummary)
    return in;
  if (t.kind != TransitionKind::Edge || !t.source)
    return in;

  State out =
      blockTransferPolicy_ && blockTransferPolicy_->useBlockWise(t.source)
          ? applyBlockWiseHavoc(t.source, in, t.segmentStart, t.stopBefore)
          : applyBlockTransfer(t.source, in, t.segmentStart, t.stopBefore);
  return applyIncomingPhis(t, std::move(out));
}

namespace {
// Only an identity mapping can inherit a whole-object default. Slice facts
// can additionally cross call boundaries through exact field translations.
template <typename Rename>
void copyInitRegions(const ByteRangeInitMap &source, ByteRangeInitMap &dest,
                     Rename rename) {
  source.regions().forEach([&](uint32_t id, const RegionInitState &region) {
    auto whole = rename(RegionKey{id, -1, 0, true});
    if (whole && whole->regionId == id) {
      dest.copyRegionFrom(source, id);
      return;
    }
    for (const auto &slice : region.slices) {
      const auto width = static_cast<uint64_t>(slice.hi - slice.lo);
      auto dst = rename(RegionKey{id, slice.lo, width, false});
      if (dst)
        dest.writeRange(dst->regionId, dst->offset, width, slice.val,
                        /*mustAlias=*/true);
    }
  });
}
} // namespace

UninitializedDomain::State
UninitializedDomain::postCall(const Transition &t,
                              const State &callerState) const {
  if (callerState.isBottom())
    return bottom();
  State projected(false);
  const llvm::Function *caller = t.source ? t.source->getParent() : nullptr;
  const llvm::Function *callee = t.callee;
  const llvm::Module *M =
      callee ? callee->getParent() : (caller ? caller->getParent() : nullptr);
  const HeapRegionOracle *O = resolveOracle(M);

  callerState.scalars().forEach(
      [&](const llvm::Value *v, UninitializedValue val) {
        if (!isFunctionLocalValue(caller, v) && !isFunctionLocalValue(callee, v))
          projected.setScalar(v, val);
      });

  const RegionCallFrame frame(O, t);
  copyInitRegions(callerState.memory(), projected.memory(),
                  [&](RegionKey key) { return frame.inputKey(key); });

  if (callee && t.call) {
    unsigned idx = 0;
    for (const llvm::Argument &arg : callee->args()) {
      if (idx >= t.call->arg_size())
        break;
      projected.setScalar(&arg,
                          queryValue(callerState, t.call->getArgOperand(idx)));
      ++idx;
    }
  }
  return projected;
}

UninitializedDomain::State
UninitializedDomain::postReturn(const Transition &t, const State &callerState,
                                const State &calleeSummary) const {
  if (callerState.isBottom() || calleeSummary.isBottom())
    return bottom();

  State out = callerState;
  const llvm::Function *caller = t.source ? t.source->getParent() : nullptr;
  const llvm::Function *callee = t.callee;
  const llvm::Module *M =
      callee ? callee->getParent() : (caller ? caller->getParent() : nullptr);
  const HeapRegionOracle *O = resolveOracle(M);

  calleeSummary.scalars().forEach(
      [&](const llvm::Value *v, UninitializedValue val) {
        if (!isFunctionLocalValue(callee, v))
          out.setScalar(v, val);
      });

  const RegionCallFrame frame(O, t);
  out.memory().clear();
  copyInitRegions(calleeSummary.memory(), out.memory(),
                  [&](RegionKey key) { return frame.outputKey(key); });
  copyInitRegions(callerState.memory(), out.memory(),
                  [&](RegionKey key) -> std::optional<RegionKey> {
                    return frame.preserved(key) ? std::optional<RegionKey>(key)
                                                : std::nullopt;
                  });

  if (t.call && !t.call->getType()->isVoidTy() && callee)
    out.setScalar(t.call, returnedValue(*callee, calleeSummary));

  return out;
}

std::vector<const llvm::Value *>
UninitializedDomain::trackedVariables(const State &s) {
  std::vector<const llvm::Value *> vars;
  if (s.isBottom())
    return vars;
  s.scalars().forEach([&](const llvm::Value *v, UninitializedValue val) {
    if (v && !llvm::isa<llvm::Constant>(v) && !val.isTop())
      vars.push_back(v);
  });
  return vars;
}

UninitializedDomain::State
UninitializedDomain::forget(State s, const llvm::Value *v) const {
  if (!s.isBottom() && v)
    s.forgetScalar(v);
  return s;
}

UninitializedDomain::State
UninitializedDomain::forget(State s,
                            const std::vector<const llvm::Value *> &vars) const {
  if (s.isBottom())
    return s;
  for (const llvm::Value *v : vars) {
    if (v)
      s.forgetScalar(v);
  }
  return s;
}

UninitializedDomain::State
UninitializedDomain::project(State s,
                             const std::set<const llvm::Value *> &keep) const {
  if (s.isBottom())
    return s;
  State::ScalarMap next;
  s.scalars().forEach([&](const llvm::Value *v, UninitializedValue val) {
    if (!val.isTop() &&
        (llvm::isa<llvm::Constant>(v) || keep.count(v) != 0))
      next = next.set(v, val);
  });
  s.scalars() = std::move(next);
  return s;
}

UninitializedDomain::State UninitializedDomain::rename(
    State s,
    const std::map<const llvm::Value *, const llvm::Value *> &names) const {
  domain_transform::validateVariableRenaming(names, true);
  if (s.isBottom() || names.empty())
    return s;
  const State::ScalarMap before = s.scalars();
  for (const auto &entry : names) {
    s.forgetScalar(entry.first);
    s.forgetScalar(entry.second);
  }
  for (const auto &entry : names) {
    if (const auto *val = before.find(entry.first))
      s.setScalar(entry.second, *val);
  }
  return s;
}

UninitializedDomain::State
UninitializedDomain::expand(State s, const llvm::Value *var,
                            const llvm::Value *newVar) const {
  domain_transform::validateExpandPair(var, newVar, true);
  if (s.isBottom() || var == newVar)
    return s;
  s.forgetScalar(newVar);
  const UninitializedValue val = s.getScalar(var);
  if (!val.isTop())
    s.setScalar(newVar, val);
  return s;
}

UninitializedDomain::State UninitializedDomain::minimize(State s) const {
  if (s.isBottom())
    return bottom();
  State::ScalarMap compact;
  s.scalars().forEach([&](const llvm::Value *v, UninitializedValue val) {
    if (v && !val.isTop())
      compact = compact.set(v, val);
  });
  s.scalars() = std::move(compact);
  return s;
}

} // namespace plasma
} // namespace lotus
