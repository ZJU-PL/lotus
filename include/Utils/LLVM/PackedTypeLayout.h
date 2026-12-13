#pragma once

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <mutex>
#include <shared_mutex>

#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/IR/DataLayout.h>
#include <llvm/IR/DerivedTypes.h>

namespace lotus {

/// Bit widths for analyses that concatenate aggregate fields without padding.
/// This is an analysis abstraction, not a replacement for LLVM's ABI layout.
/// Thread-safe memoization avoids exponential re-traversal on deep nested
/// struct DAGs and O(N^2) prefix scans on struct field offsets.
class PackedTypeLayout {
  uint64_t pointer_width_;
  mutable std::shared_mutex cache_mutex_;
  mutable llvm::DenseMap<llvm::Type *, uint64_t> type_size_cache_;
  mutable llvm::DenseMap<llvm::StructType *, llvm::SmallVector<uint64_t, 8>>
      struct_offsets_cache_;

  uint64_t getTypeSizeInBitsLocked(llvm::Type *type) const {
    if (type->isPointerTy())
      return pointer_width_;
    if (!type->isAggregateType() && !type->isVectorTy())
      return type->getPrimitiveSizeInBits().getFixedValue();
    auto it = type_size_cache_.find(type);
    if (it != type_size_cache_.end())
      return it->second;

    uint64_t width = 0;
    if (auto *array = llvm::dyn_cast<llvm::ArrayType>(type)) {
      width = array->getNumElements() *
              getTypeSizeInBitsLocked(array->getElementType());
    } else if (auto *vector = llvm::dyn_cast<llvm::FixedVectorType>(type)) {
      width = vector->getNumElements() *
              getTypeSizeInBitsLocked(vector->getElementType());
    } else if (auto *structure = llvm::dyn_cast<llvm::StructType>(type)) {
      for (llvm::Type *element : structure->elements())
        width += getTypeSizeInBitsLocked(element);
    } else {
      // Scalable vectors have no fixed bit-vector representation.
      width = 0;
    }
    type_size_cache_[type] = width;
    return width;
  }

  const llvm::SmallVector<uint64_t, 8> &
  getStructOffsetsLocked(llvm::StructType *type) const {
    auto it = struct_offsets_cache_.find(type);
    if (it != struct_offsets_cache_.end())
      return it->second;

    const unsigned numElems = type->getNumElements();
    llvm::SmallVector<uint64_t, 8> offsets;
    offsets.reserve(numElems + 1);
    uint64_t acc = 0;
    offsets.push_back(0);
    for (unsigned field = 0; field < numElems; ++field) {
      acc += getTypeSizeInBitsLocked(type->getElementType(field));
      offsets.push_back(acc);
    }
    type_size_cache_[type] = acc;
    auto [insertedIt, _] =
        struct_offsets_cache_.try_emplace(type, std::move(offsets));
    return insertedIt->second;
  }

  static unsigned
  findFieldForOffset(const llvm::SmallVectorImpl<uint64_t> &offsets,
                     unsigned numElems, uint64_t offset) noexcept {
    if (offset > offsets[numElems])
      return 0;
    const auto it = std::lower_bound(offsets.begin(), offsets.end(), offset);
    const unsigned idx = static_cast<unsigned>(it - offsets.begin());
    if (*it == offset)
      return idx;
    return idx - 1;
  }

public:
  explicit PackedTypeLayout(uint64_t pointer_width)
      : pointer_width_(pointer_width) {}
  explicit PackedTypeLayout(const llvm::DataLayout &layout)
      : pointer_width_(layout.getPointerSizeInBits()) {}

  PackedTypeLayout(const PackedTypeLayout &other)
      : pointer_width_(other.pointer_width_) {}
  PackedTypeLayout(PackedTypeLayout &&other) noexcept
      : pointer_width_(other.pointer_width_) {}
  PackedTypeLayout &operator=(const PackedTypeLayout &other) {
    if (this != &other) {
      std::unique_lock<std::shared_mutex> lock(cache_mutex_);
      pointer_width_ = other.pointer_width_;
      type_size_cache_.clear();
      struct_offsets_cache_.clear();
    }
    return *this;
  }
  PackedTypeLayout &operator=(PackedTypeLayout &&other) noexcept {
    if (this != &other) {
      std::unique_lock<std::shared_mutex> lock(cache_mutex_);
      pointer_width_ = other.pointer_width_;
      type_size_cache_.clear();
      struct_offsets_cache_.clear();
    }
    return *this;
  }

  uint64_t getTypeSizeInBits(llvm::Type *type) const {
    if (type->isPointerTy())
      return pointer_width_;
    if (!type->isAggregateType() && !type->isVectorTy())
      return type->getPrimitiveSizeInBits().getFixedValue();
    {
      std::shared_lock<std::shared_mutex> lock(cache_mutex_);
      auto it = type_size_cache_.find(type);
      if (it != type_size_cache_.end())
        return it->second;
    }
    std::unique_lock<std::shared_mutex> lock(cache_mutex_);
    return getTypeSizeInBitsLocked(type);
  }

  uint64_t getElementOffsetInBits(llvm::StructType *type, unsigned index) const {
    assert(index < type->getNumElements());
    if (index == 0)
      return 0;
    {
      std::shared_lock<std::shared_mutex> lock(cache_mutex_);
      auto it = struct_offsets_cache_.find(type);
      if (it != struct_offsets_cache_.end())
        return it->second[index];
    }
    std::unique_lock<std::shared_mutex> lock(cache_mutex_);
    return getStructOffsetsLocked(type)[index];
  }

  unsigned getElementContainingOffset(llvm::StructType *type,
                                      uint64_t offset) const {
    const unsigned numElems = type->getNumElements();
    {
      std::shared_lock<std::shared_mutex> lock(cache_mutex_);
      auto it = struct_offsets_cache_.find(type);
      if (it != struct_offsets_cache_.end())
        return findFieldForOffset(it->second, numElems, offset);
    }
    std::unique_lock<std::shared_mutex> lock(cache_mutex_);
    return findFieldForOffset(getStructOffsetsLocked(type), numElems, offset);
  }
};

} // namespace lotus
