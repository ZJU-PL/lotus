//===-- PointerAbstractValue.h - First-class (base set, offset) ptr state --===//
//
// Tracks abstract pointer base regions, nullability, signed byte offset, and
// allocation byte-size bounds for Plasma native domains and PropertyChecker.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Operator.h"

#include "Verification/Plasma/Domain/Primitives/IntervalValue.h"
#include "Verification/Plasma/Domain/Primitives/MachineInteger.h"
#include "Verification/SymAbsAI/Core/Integration/RegionMemoryMap.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

namespace lotus {
namespace plasma {

struct PointerAbstractValue {
  enum class BaseKind : uint8_t {
    Bottom = 0,
    KnownSet,
    Unknown,
  };

  static constexpr std::size_t kMaxTrackedBases = 128;

  class RegionIdSet {
  public:
    using value_type = uint32_t;
    using const_iterator = const uint32_t *;
    using iterator = const_iterator;
    using size_type = std::size_t;

    const_iterator begin() const noexcept { return vec_.begin(); }
    const_iterator end() const noexcept { return vec_.end(); }
    bool empty() const noexcept { return vec_.empty(); }
    size_type size() const noexcept { return vec_.size(); }
    void clear() noexcept { vec_.clear(); }

    size_type count(uint32_t id) const {
      if (vec_.empty())
        return 0;
      if (vec_.size() == 1)
        return vec_[0] == id ? 1u : 0u;
      return std::binary_search(vec_.begin(), vec_.end(), id) ? 1u : 0u;
    }

    std::pair<const_iterator, bool> insert(uint32_t id) {
      if (vec_.empty()) {
        vec_.push_back(id);
        return {vec_.begin(), true};
      }
      if (id > vec_.back()) {
        vec_.push_back(id);
        return {vec_.end() - 1, true};
      }
      auto *it = std::lower_bound(vec_.begin(), vec_.end(), id);
      if (it != vec_.end() && *it == id)
        return {it, false};
      auto *inserted = vec_.insert(it, id);
      return {inserted, true};
    }

    template <typename It> void insert(It first, It last) {
      if (first == last)
        return;
      if (vec_.empty()) {
        vec_.append(first, last);
        std::sort(vec_.begin(), vec_.end());
        vec_.erase(std::unique(vec_.begin(), vec_.end()), vec_.end());
        return;
      }
      for (; first != last; ++first)
        insert(*first);
    }

    size_type erase(uint32_t id) {
      if (vec_.empty())
        return 0;
      auto *it = std::lower_bound(vec_.begin(), vec_.end(), id);
      if (it == vec_.end() || *it != id)
        return 0;
      vec_.erase(it);
      return 1;
    }

    bool operator==(const RegionIdSet &other) const noexcept {
      return vec_ == other.vec_;
    }
    bool operator!=(const RegionIdSet &other) const noexcept {
      return vec_ != other.vec_;
    }

  private:
    llvm::SmallVector<uint32_t, 2> vec_;
  };

  BaseKind kind = BaseKind::Unknown;
  bool mayBeNull = true;
  RegionIdSet regionIds;
  Interval offset = Interval::top();
  Interval allocBytes = Interval::top();

  static PointerAbstractValue bottom();
  static PointerAbstractValue top() { return PointerAbstractValue{}; }
  static PointerAbstractValue nullPtr();
  static PointerAbstractValue singleton(uint32_t regionId,
                                        Interval off = Interval::point(0),
                                        Interval allocSz = Interval::top(),
                                        bool nullable = false);

  bool isBottom() const { return kind == BaseKind::Bottom; }
  bool isTop() const {
    return kind == BaseKind::Unknown && mayBeNull && regionIds.empty() &&
           offset.isTop() && allocBytes.isTop();
  }
  bool isDefinitelyNull() const {
    return kind == BaseKind::KnownSet && mayBeNull && regionIds.empty();
  }
  bool isDefinitelyNonNull() const;
  std::optional<uint32_t> singleKnownRegionId() const;

  bool leq(const PointerAbstractValue &other) const;
  PointerAbstractValue join(const PointerAbstractValue &other) const;
  /// Join base sets, nullability, offset, and allocation-size bounds for
  /// IKOS-style `MemLocToPointerSet` accumulation across writes to a memory
  /// location.
  PointerAbstractValue
  mergePointerSet(const PointerAbstractValue &other) const;
  /// Unsigned projection of `offset` at pointer bit-width \p ptrBits (default
  /// 64), represented soundly in the signed 64-bit `Interval` carrier.
  Interval unsignedOffsetRange(unsigned ptrBits = 64) const;
  PointerAbstractValue widen(const PointerAbstractValue &next) const;
  PointerAbstractValue
  widenWithThresholds(const PointerAbstractValue &next,
                      const std::vector<int64_t> &thresholds) const;
  PointerAbstractValue narrow(const PointerAbstractValue &next) const;
  void replaceRegionId(uint32_t fromId, uint32_t toId);
  void includeRegionId(uint32_t fromId, uint32_t toId);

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
PointerAbstractValue addPointerOffset(const PointerAbstractValue &base,
                                      const Interval &delta, bool inBounds);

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
  static std::optional<uint64_t>
  asConstantBytes(const PointerAbstractValue &v, uint64_t numBytes) {
    if (!v.isDefinitelyNull() || numBytes == 0 || numBytes > 8)
      return std::nullopt;
    return uint64_t{0};
  }
  static PointerAbstractValue fromConstantBytes(uint64_t rawBits,
                                                uint64_t numBytes) {
    if (numBytes == 0 || numBytes > 8)
      return PointerAbstractValue::top();
    const uint64_t mask =
        (numBytes >= 8) ? ~uint64_t{0} : ((uint64_t{1} << (numBytes * 8)) - 1);
    return (rawBits & mask) == 0 ? PointerAbstractValue::nullPtr()
                                 : PointerAbstractValue::top();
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

} // namespace plasma
} // namespace lotus
