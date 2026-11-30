//===-- PointerAbstractValue.h - First-class (base set, offset) ptr state --===//
//
// Tracks abstract pointer base regions, nullability, signed byte offset, and
// allocation byte-size bounds for Sifa native domains and PropertyChecker.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Operator.h"

#include "Verification/Sifa/Domain/IntervalValue.h"
#include "Verification/Sifa/Domain/MachineInteger.h"
#include "Verification/SymAbsAI/Core/Integration/RegionMemoryMap.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <set>

namespace lotus {
namespace sifa {

struct PointerAbstractValue {
  enum class BaseKind : uint8_t {
    Bottom = 0,
    KnownSet,
    Unknown,
  };

  static constexpr std::size_t kMaxTrackedBases = 8;

  BaseKind kind = BaseKind::Unknown;
  bool mayBeNull = true;
  std::set<uint32_t> regionIds;
  Interval offset = Interval::top();
  Interval allocBytes = Interval::top();

  static PointerAbstractValue bottom() {
    PointerAbstractValue p;
    p.kind = BaseKind::Bottom;
    p.mayBeNull = false;
    p.offset = Interval::bottom();
    p.allocBytes = Interval::bottom();
    return p;
  }

  static PointerAbstractValue top() { return PointerAbstractValue{}; }

  static PointerAbstractValue nullPtr() {
    PointerAbstractValue p;
    p.kind = BaseKind::KnownSet;
    p.mayBeNull = true;
    p.regionIds.clear();
    p.offset = Interval::bottom();
    p.allocBytes = Interval::point(0);
    return p;
  }

  static PointerAbstractValue singleton(uint32_t regionId,
                                        Interval off = Interval::point(0),
                                        Interval allocSz = Interval::top(),
                                        bool nullable = false) {
    if (regionId == 0) {
      PointerAbstractValue p = top();
      p.mayBeNull = true;
      p.allocBytes = std::move(allocSz);
      return p;
    }
    PointerAbstractValue p;
    p.kind = BaseKind::KnownSet;
    p.mayBeNull = nullable;
    p.regionIds.insert(regionId);
    p.offset = std::move(off);
    p.allocBytes = std::move(allocSz);
    return p;
  }

  bool isBottom() const { return kind == BaseKind::Bottom; }

  bool isTop() const {
    return kind == BaseKind::Unknown && mayBeNull && regionIds.empty() &&
           offset.isTop() && allocBytes.isTop();
  }

  bool isDefinitelyNull() const {
    return kind == BaseKind::KnownSet && mayBeNull && regionIds.empty();
  }

  bool isDefinitelyNonNull() const {
    if (kind == BaseKind::Bottom)
      return false;
    if (mayBeNull)
      return false;
    return kind == BaseKind::Unknown || !regionIds.empty();
  }

  std::optional<uint32_t> singleKnownRegionId() const {
    if (kind == BaseKind::KnownSet && !mayBeNull && regionIds.size() == 1)
      return *regionIds.begin();
    return std::nullopt;
  }

  bool leq(const PointerAbstractValue &other) const {
    if (isBottom())
      return true;
    if (other.isBottom())
      return false;
    if (other.isTop())
      return true;
    // Null is a separate disjunct; offset and allocation bounds describe only
    // non-null pointers, including when the base is unknown.
    if (isDefinitelyNull())
      return other.mayBeNull;
    if (mayBeNull && !other.mayBeNull)
      return false;
    if (kind == BaseKind::Unknown && other.kind != BaseKind::Unknown)
      return false;
    if (kind == BaseKind::KnownSet && other.kind == BaseKind::KnownSet) {
      for (uint32_t id : regionIds) {
        if (other.regionIds.count(id) == 0)
          return false;
      }
    }
    if (!regionIds.empty() || other.kind == BaseKind::Unknown) {
      if (!IntervalRegionOps::leq(offset, other.offset))
        return false;
      if (!IntervalRegionOps::leq(allocBytes, other.allocBytes))
        return false;
    }
    return true;
  }

  PointerAbstractValue join(const PointerAbstractValue &other) const {
    if (isBottom())
      return other;
    if (other.isBottom())
      return *this;

    if (isDefinitelyNull()) {
      auto r = other;
      r.mayBeNull = true;
      return r;
    }
    if (other.isDefinitelyNull()) {
      auto r = *this;
      r.mayBeNull = true;
      return r;
    }

    PointerAbstractValue r;
    r.mayBeNull = mayBeNull || other.mayBeNull;
    if (kind == BaseKind::Unknown || other.kind == BaseKind::Unknown) {
      r.kind = BaseKind::Unknown;
    } else {
      r.kind = BaseKind::KnownSet;
      r.regionIds = regionIds;
      r.regionIds.insert(other.regionIds.begin(), other.regionIds.end());
      if (r.regionIds.size() > kMaxTrackedBases) {
        r.kind = BaseKind::Unknown;
        r.regionIds.clear();
      }
    }
    if (!regionIds.empty() && !other.regionIds.empty()) {
      r.offset = offset.join(other.offset);
      r.allocBytes = allocBytes.join(other.allocBytes);
    } else if (!regionIds.empty() && other.isDefinitelyNull()) {
      r.offset = offset;
      r.allocBytes = allocBytes;
    } else if (!other.regionIds.empty() && isDefinitelyNull()) {
      r.offset = other.offset;
      r.allocBytes = other.allocBytes;
    } else if (kind == BaseKind::Unknown || other.kind == BaseKind::Unknown) {
      r.offset = offset.join(other.offset);
      r.allocBytes = allocBytes.join(other.allocBytes);
    }
    return r;
  }

  PointerAbstractValue widen(const PointerAbstractValue &next) const {
    if (isBottom())
      return next;
    if (next.isBottom())
      return *this;

    if (isDefinitelyNull()) {
      auto r = next;
      r.mayBeNull = true;
      return r;
    }
    if (next.isDefinitelyNull()) {
      auto r = *this;
      r.mayBeNull = true;
      return r;
    }

    PointerAbstractValue r;
    r.mayBeNull = mayBeNull || next.mayBeNull;
    if (kind == BaseKind::Unknown || next.kind == BaseKind::Unknown) {
      r.kind = BaseKind::Unknown;
    } else {
      r.kind = BaseKind::KnownSet;
      r.regionIds = regionIds;
      r.regionIds.insert(next.regionIds.begin(), next.regionIds.end());
      if (r.regionIds.size() > kMaxTrackedBases) {
        r.kind = BaseKind::Unknown;
        r.regionIds.clear();
      }
    }
    if (!regionIds.empty() && !next.regionIds.empty()) {
      r.offset = offset.widen(next.offset);
      r.allocBytes = allocBytes.widen(next.allocBytes);
    } else if (!regionIds.empty() && next.isDefinitelyNull()) {
      r.offset = offset;
      r.allocBytes = allocBytes;
    } else if (!next.regionIds.empty() && isDefinitelyNull()) {
      r.offset = next.offset;
      r.allocBytes = next.allocBytes;
    } else {
      r.offset = offset.widen(next.offset);
      r.allocBytes = allocBytes.widen(next.allocBytes);
    }
    return r;
  }

  PointerAbstractValue
  widenWithThresholds(const PointerAbstractValue &next,
                      const std::vector<int64_t> &thresholds) const {
    if (isBottom())
      return next;
    if (next.isBottom())
      return *this;

    if (isDefinitelyNull()) {
      auto r = next;
      r.mayBeNull = true;
      return r;
    }
    if (next.isDefinitelyNull()) {
      auto r = *this;
      r.mayBeNull = true;
      return r;
    }

    PointerAbstractValue r;
    r.mayBeNull = mayBeNull || next.mayBeNull;
    if (kind == BaseKind::Unknown || next.kind == BaseKind::Unknown) {
      r.kind = BaseKind::Unknown;
    } else {
      r.kind = BaseKind::KnownSet;
      r.regionIds = regionIds;
      r.regionIds.insert(next.regionIds.begin(), next.regionIds.end());
      if (r.regionIds.size() > kMaxTrackedBases) {
        r.kind = BaseKind::Unknown;
        r.regionIds.clear();
      }
    }
    if (!regionIds.empty() && !next.regionIds.empty()) {
      r.offset = offset.widenWithThresholds(next.offset, thresholds);
      r.allocBytes = allocBytes.widenWithThresholds(next.allocBytes, thresholds);
    } else if (!regionIds.empty() && next.isDefinitelyNull()) {
      r.offset = offset;
      r.allocBytes = allocBytes;
    } else if (!next.regionIds.empty() && isDefinitelyNull()) {
      r.offset = next.offset;
      r.allocBytes = next.allocBytes;
    } else {
      r.offset = offset.widenWithThresholds(next.offset, thresholds);
      r.allocBytes = allocBytes.widenWithThresholds(next.allocBytes, thresholds);
    }
    return r;
  }

  PointerAbstractValue narrow(const PointerAbstractValue &next) const {
    if (isBottom() || next.isBottom())
      return bottom();
    PointerAbstractValue r = *this;
    r.mayBeNull = mayBeNull && next.mayBeNull;
    if (kind == BaseKind::Unknown && next.kind == BaseKind::KnownSet) {
      r.kind = BaseKind::KnownSet;
      r.regionIds = next.regionIds;
    } else if (kind == BaseKind::KnownSet && next.kind == BaseKind::KnownSet) {
      std::set<uint32_t> inter;
      for (uint32_t id : regionIds) {
        if (next.regionIds.count(id) != 0)
          inter.insert(id);
      }
      r.regionIds = std::move(inter);
    }
    if (r.kind == BaseKind::KnownSet && r.regionIds.empty())
      return r.mayBeNull ? nullPtr() : bottom();
    r.offset = offset.intersect(next.offset);
    r.allocBytes = allocBytes.intersect(next.allocBytes);
    if (r.offset.isBottom() || r.allocBytes.isBottom())
      return r.mayBeNull ? nullPtr() : bottom();
    return r;
  }

  void replaceRegionId(uint32_t fromId, uint32_t toId) {
    if (kind != BaseKind::KnownSet || fromId == 0 || toId == 0 ||
        fromId == toId)
      return;
    if (regionIds.erase(fromId) > 0) {
      regionIds.insert(toId);
      if (regionIds.size() > kMaxTrackedBases) {
        kind = BaseKind::Unknown;
        regionIds.clear();
      }
    }
  }

  bool operator==(const PointerAbstractValue &other) const {
    return kind == other.kind && mayBeNull == other.mayBeNull &&
           regionIds == other.regionIds && offset == other.offset &&
           allocBytes == other.allocBytes;
  }

  bool operator!=(const PointerAbstractValue &other) const {
    return !(*this == other);
  }
};

// GEP is byte-address arithmetic. A nonzero displacement from null is not
// null; a nullable base also has an integer-address alternative that cannot
// be represented by its known allocation regions.
inline PointerAbstractValue addPointerOffset(const PointerAbstractValue &base,
                                             const Interval &delta,
                                             bool inBounds) {
  if (base.isBottom() || delta.isBottom())
    return PointerAbstractValue::bottom();
  if (delta.isPoint() && *delta.lo == 0)
    return base;
  if (base.isDefinitelyNull() || (base.mayBeNull && !inBounds)) {
    auto result = PointerAbstractValue::top();
    if (base.isDefinitelyNull() && !inBounds && !delta.containsZero())
      result.mayBeNull = false;
    return result;
  }
  auto result = base;
  result.offset = result.offset.add(delta);
  if (!inBounds) {
    const bool inside = result.offset.lo && result.offset.hi &&
                        result.allocBytes.lo && *result.offset.lo >= 0 &&
                        *result.offset.hi < *result.allocBytes.lo;
    if (!inside)
      result.mayBeNull = true;
  }
  return result;
}

struct PointerRegionOps {
  static PointerAbstractValue top() { return PointerAbstractValue::top(); }
  static bool isTop(const PointerAbstractValue &v) { return v.isTop(); }
  static PointerAbstractValue join(const PointerAbstractValue &a,
                                   const PointerAbstractValue &b) {
    return a.join(b);
  }
  static PointerAbstractValue widen(const PointerAbstractValue &a,
                                    const PointerAbstractValue &b) {
    return a.widen(b);
  }
  static PointerAbstractValue meet(const PointerAbstractValue &a,
                                   const PointerAbstractValue &b) {
    return a.narrow(b);
  }
  static bool leq(const PointerAbstractValue &a,
                  const PointerAbstractValue &b) {
    return a.leq(b);
  }
  static bool equals(const PointerAbstractValue &a,
                     const PointerAbstractValue &b) {
    return a == b;
  }
};

/// Compute the byte displacement interval of a single GEPOperator using \p queryIv.
template <typename QueryIvFn>
inline Interval computeGepByteDelta(const llvm::GEPOperator &GEP,
                                    const llvm::DataLayout &DL,
                                    QueryIvFn &&queryIv) {
  Interval total = Interval::point(0);
  llvm::Type *curTy = GEP.getSourceElementType();
  const unsigned indexWidth =
      DL.getIndexSizeInBits(GEP.getPointerAddressSpace());
  if (!indexWidth || indexWidth > 64)
    return Interval::top();
  auto signedIdx = [&](const llvm::Value *idxVal) -> Interval {
    if (!idxVal || !idxVal->getType()->isIntegerTy())
      return Interval::top();
    if (const auto *constant = llvm::dyn_cast<llvm::ConstantInt>(idxVal))
      return Interval::point(
          constant->getValue().sextOrTrunc(indexWidth).getSExtValue());
    const unsigned width = idxVal->getType()->getIntegerBitWidth();
    if (width > 64)
      return Interval::top();
    auto bits = machine_integer::toRange(queryIv(idxVal), width);
    bits = bits.sextOrTrunc(indexWidth);
    if (bits.isEmptySet())
      return Interval::bottom();
    // Unlike scalar i1 values, GEP indices are always interpreted as signed.
    return {bits.getSignedMin().getSExtValue(),
            bits.getSignedMax().getSExtValue(), false};
  };

  for (unsigned idxPos = 0, idxEnd = GEP.getNumIndices(); idxPos < idxEnd;
       ++idxPos) {
    const llvm::Value *idxVal = GEP.getOperand(1 + idxPos);
    if (idxPos == 0) {
      if (!curTy || !curTy->isSized())
        return Interval::top();
      const llvm::TypeSize ts = DL.getTypeAllocSize(curTy);
      if (ts.isScalable() || ts.getFixedSize() > static_cast<uint64_t>(INT64_MAX))
        return Interval::top();
      total = total.add(signedIdx(idxVal).multiply(
          Interval::point(static_cast<int64_t>(ts.getFixedSize()))));
      continue;
    }
    if (auto *ST = llvm::dyn_cast<llvm::StructType>(curTy)) {
      auto *CI = llvm::dyn_cast<llvm::ConstantInt>(idxVal);
      if (!CI || !ST->isSized())
        return Interval::top();
      const unsigned fieldIdx = static_cast<unsigned>(CI->getZExtValue());
      if (fieldIdx >= ST->getNumElements())
        return Interval::top();
      const uint64_t fOff = DL.getStructLayout(ST)->getElementOffset(fieldIdx);
      if (fOff > static_cast<uint64_t>(INT64_MAX))
        return Interval::top();
      total = total.add(Interval::point(static_cast<int64_t>(fOff)));
      curTy = ST->getElementType(fieldIdx);
    } else if (auto *AT = llvm::dyn_cast<llvm::ArrayType>(curTy)) {
      curTy = AT->getElementType();
      if (!curTy || !curTy->isSized())
        return Interval::top();
      const llvm::TypeSize ts = DL.getTypeAllocSize(curTy);
      if (ts.isScalable() || ts.getFixedSize() > static_cast<uint64_t>(INT64_MAX))
        return Interval::top();
      total = total.add(signedIdx(idxVal).multiply(
          Interval::point(static_cast<int64_t>(ts.getFixedSize()))));
    } else if (auto *VT = llvm::dyn_cast<llvm::VectorType>(curTy)) {
      curTy = VT->getElementType();
      if (!curTy || !curTy->isSized())
        return Interval::top();
      const llvm::TypeSize ts = DL.getTypeAllocSize(curTy);
      if (ts.isScalable() || ts.getFixedSize() > static_cast<uint64_t>(INT64_MAX))
        return Interval::top();
      total = total.add(signedIdx(idxVal).multiply(
          Interval::point(static_cast<int64_t>(ts.getFixedSize()))));
    } else {
      return Interval::top();
    }
  }
  if (!total.isBottom()) {
    const int64_t lower =
        llvm::APInt::getSignedMinValue(indexWidth).getSExtValue();
    const int64_t upper =
        llvm::APInt::getSignedMaxValue(indexWidth).getSExtValue();
    if (!total.lo || !total.hi || *total.lo < lower || *total.hi > upper)
      return Interval::top();
  }
  return total;
}

} // namespace sifa
} // namespace lotus
