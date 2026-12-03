//===-- Verification/Plasma/Domain/Primitives/PointerAbstractValue.cpp ------===//
//
// Out-of-line implementations for PointerAbstractValue lattice and offset ops.
//
//===----------------------------------------------------------------------===//

#include "Verification/Plasma/Domain/Primitives/PointerAbstractValue.h"

#include <limits>

namespace lotus {
namespace plasma {

PointerAbstractValue PointerAbstractValue::bottom() {
  PointerAbstractValue p;
  p.kind = BaseKind::Bottom;
  p.mayBeNull = false;
  p.offset = Interval::bottom();
  p.allocBytes = Interval::bottom();
  return p;
}

PointerAbstractValue PointerAbstractValue::nullPtr() {
  PointerAbstractValue p;
  p.kind = BaseKind::KnownSet;
  p.mayBeNull = true;
  p.regionIds.clear();
  p.offset = Interval::bottom();
  p.allocBytes = Interval::point(0);
  return p;
}

PointerAbstractValue PointerAbstractValue::singleton(uint32_t regionId,
                                                     Interval off,
                                                     Interval allocSz,
                                                     bool nullable) {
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

bool PointerAbstractValue::isDefinitelyNonNull() const {
  if (kind == BaseKind::Bottom)
    return false;
  if (mayBeNull)
    return false;
  return kind == BaseKind::Unknown || !regionIds.empty();
}

std::optional<uint32_t> PointerAbstractValue::singleKnownRegionId() const {
  if (kind == BaseKind::KnownSet && !mayBeNull && regionIds.size() == 1)
    return *regionIds.begin();
  return std::nullopt;
}

bool PointerAbstractValue::leq(const PointerAbstractValue &other) const {
  if (isBottom())
    return true;
  if (other.isBottom())
    return false;
  if (other.isTop())
    return true;
  if (isDefinitelyNull())
    return other.mayBeNull;
  if (mayBeNull && !other.mayBeNull)
    return false;
  if (kind == BaseKind::Unknown && other.kind != BaseKind::Unknown)
    return false;
  if (kind == BaseKind::KnownSet && other.kind == BaseKind::KnownSet) {
    if (regionIds.size() > other.regionIds.size())
      return false;
    if (!std::includes(other.regionIds.begin(), other.regionIds.end(),
                       regionIds.begin(), regionIds.end()))
      return false;
  }
  if (!regionIds.empty() || other.kind == BaseKind::Unknown) {
    if (!IntervalRegionOps::leq(offset, other.offset))
      return false;
    if (!IntervalRegionOps::leq(allocBytes, other.allocBytes))
      return false;
  }
  return true;
}

PointerAbstractValue
PointerAbstractValue::join(const PointerAbstractValue &other) const {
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

PointerAbstractValue PointerAbstractValue::mergePointerSet(
    const PointerAbstractValue &other) const {
  return join(other);
}

Interval
PointerAbstractValue::unsignedOffsetRange(unsigned ptrBits) const {
  if (isBottom() || offset.isBottom())
    return Interval::bottom();
  if (ptrBits == 0 || ptrBits > 64) {
    if (offset.lo && offset.hi && *offset.lo >= 0)
      return offset;
    return Interval{0, std::nullopt, false};
  }
  if (ptrBits == 1) {
    if (offset.lo && offset.hi && *offset.lo >= 0 && *offset.hi <= 1)
      return offset;
    return Interval{0, 1, false};
  }
  if (ptrBits == 64) {
    if (offset.lo && offset.hi && *offset.lo >= 0)
      return offset;
    if (offset.hi && *offset.hi < 0) {
      // Every negative signed 64-bit value maps to [2^63, 2^64 - 1], which
      // strictly exceeds INT64_MAX; INT64_MAX is the tightest sound lower bound
      // representable in the signed int64_t Interval carrier.
      return Interval{std::numeric_limits<int64_t>::max(), std::nullopt, false};
    }
    return machine_integer::unsignedRange(64);
  }
  const int64_t maxUnsigned =
      static_cast<int64_t>((uint64_t{1} << ptrBits) - 1);
  const int64_t modulus = static_cast<int64_t>(uint64_t{1} << ptrBits);
  const int64_t minSigned = -static_cast<int64_t>(uint64_t{1} << (ptrBits - 1));
  if (offset.lo && offset.hi) {
    if (*offset.lo >= 0 && *offset.hi <= maxUnsigned)
      return offset;
    if (*offset.lo >= minSigned && *offset.hi < 0)
      return Interval{modulus + *offset.lo, modulus + *offset.hi, false};
  }
  return machine_integer::unsignedRange(ptrBits);
}

PointerAbstractValue
PointerAbstractValue::widen(const PointerAbstractValue &next) const {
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

PointerAbstractValue PointerAbstractValue::widenWithThresholds(
    const PointerAbstractValue &next,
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

PointerAbstractValue
PointerAbstractValue::narrow(const PointerAbstractValue &next) const {
  if (isBottom() || next.isBottom())
    return bottom();
  PointerAbstractValue r = *this;
  r.mayBeNull = mayBeNull && next.mayBeNull;
  if (kind == BaseKind::Unknown && next.kind == BaseKind::KnownSet) {
    r.kind = BaseKind::KnownSet;
    r.regionIds = next.regionIds;
  } else if (kind == BaseKind::KnownSet && next.kind == BaseKind::KnownSet) {
    PointerAbstractValue::RegionIdSet inter;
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

void PointerAbstractValue::replaceRegionId(uint32_t fromId, uint32_t toId) {
  if (kind != BaseKind::KnownSet || fromId == 0 || toId == 0 || fromId == toId)
    return;
  if (regionIds.erase(fromId) > 0) {
    regionIds.insert(toId);
    if (regionIds.size() > kMaxTrackedBases) {
      kind = BaseKind::Unknown;
      regionIds.clear();
    }
  }
}

void PointerAbstractValue::includeRegionId(uint32_t fromId, uint32_t toId) {
  if (kind != BaseKind::KnownSet || fromId == 0 || toId == 0 || fromId == toId)
    return;
  if (regionIds.count(fromId) != 0) {
    regionIds.insert(toId);
    if (regionIds.size() > kMaxTrackedBases) {
      kind = BaseKind::Unknown;
      regionIds.clear();
    }
  }
}

PointerAbstractValue addPointerOffset(const PointerAbstractValue &base,
                                      const Interval &delta, bool inBounds) {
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

} // namespace plasma
} // namespace lotus
