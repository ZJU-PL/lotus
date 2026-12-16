#pragma once

#include "llvm/ADT/BitVector.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/MathExtras.h"

#include "Dataflow/Mono/LLVM/AnalysisTypes.h"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <memory>
#include <set>
#include <utility>
#include <vector>

namespace mono {
namespace detail {

// ============================================================================
// Compact BitVector abstract domain for internal set-based Mono solves
// ============================================================================

class IndexedBitSetDomain {
public:
  using value_type = llvm::BitVector;
  static constexpr bool is_legacy = false;

  explicit IndexedBitSetDomain(unsigned UniverseSize = 0,
                               bool FillBottom = false)
      : UniverseSize(UniverseSize), FillBottom(FillBottom) {}

  value_type bottom() const {
    return llvm::BitVector(UniverseSize, FillBottom);
  }

  value_type join(const value_type &Lhs, const value_type &Rhs) const {
    if (&Lhs == &Rhs) {
      return Lhs;
    }
    value_type Out = Lhs;
    if (FillBottom) {
      Out &= Rhs;
    } else {
      Out |= Rhs;
    }
    return Out;
  }

  void joinInPlace(value_type &Lhs, const value_type &Rhs) const {
    if (&Lhs == &Rhs) {
      return;
    }
    if (FillBottom) {
      Lhs &= Rhs;
    } else {
      Lhs |= Rhs;
    }
  }

  bool equal(const value_type &Lhs, const value_type &Rhs) const {
    return Lhs == Rhs;
  }

  value_type widen(const value_type &, const value_type &NewVal) const {
    return NewVal;
  }

  unsigned universeSize() const { return UniverseSize; }

private:
  unsigned UniverseSize = 0;
  bool FillBottom = false;
};

using IndexedBitSetAnalysisTypes =
    LLVMMonoAnalysisTypes<llvm::BitVector, IndexedBitSetDomain>;

template <typename BaseProblemT>
class IndexedBitSetProblemBase : public BaseProblemT {
public:
  using BaseProblemT::BaseProblemT;

  void joinInPlace(llvm::BitVector &Lhs,
                   const llvm::BitVector &Rhs) override {
    this->getAbstractDomain().joinInPlace(Lhs, Rhs);
  }
};

/// Sort and deduplicate \p Universe in ascending pointer order so converted
/// `std::set` insertions via `emplace_hint(end())` are O(1) amortized.
inline void sortAndUniqueValues(std::vector<llvm::Value *> &Universe) {
  std::sort(Universe.begin(), Universe.end(), std::less<llvm::Value *>{});
  Universe.erase(std::unique(Universe.begin(), Universe.end()), Universe.end());
}

inline llvm::DenseMap<const llvm::Value *, uint32_t>
buildValueIndexMap(const std::vector<llvm::Value *> &Universe) {
  llvm::DenseMap<const llvm::Value *, uint32_t> Map;
  Map.reserve(Universe.size());
  for (uint32_t I = 0; I < static_cast<uint32_t>(Universe.size()); ++I) {
    Map.try_emplace(Universe[I], I);
  }
  return Map;
}

inline unsigned estimateInstructionCount(const llvm::Function &F) {
  size_t Count = 0;
  for (const auto &BB : F) {
    Count += BB.size();
  }
  return static_cast<unsigned>(Count);
}

template <typename CallbackFn>
inline void forEachSetBit(const llvm::BitVector &BV, CallbackFn &&Fn) {
  if (BV.empty()) {
    return;
  }
  const auto Words = BV.getData();
  using WordT = uintptr_t;
  constexpr unsigned BitsPerWord = static_cast<unsigned>(sizeof(WordT) * 8u);
  const size_t NumBits = static_cast<size_t>(BV.size());
  for (size_t WordIdx = 0; WordIdx < Words.size(); ++WordIdx) {
    const size_t Base = WordIdx * BitsPerWord;
    if (Base >= NumBits) {
      break;
    }
    WordT Word = Words[WordIdx];
    if (Base + BitsPerWord > NumBits) {
      const unsigned Rem = static_cast<unsigned>(NumBits - Base);
      Word &= (WordT(1) << Rem) - 1u;
    }
    while (Word != 0u) {
      const unsigned Tz = llvm::countTrailingZeros(Word);
      Fn(static_cast<unsigned>(Base + Tz));
      Word &= (Word - 1u);
    }
  }
}

inline void bitVectorToValueSet(const llvm::BitVector &BV,
                                const std::vector<llvm::Value *> &SortedUniverse,
                                std::set<llvm::Value *> &OutSet) {
  OutSet.clear();
  forEachSetBit(BV, [&](unsigned Idx) {
    OutSet.emplace_hint(OutSet.end(),
                        SortedUniverse[static_cast<size_t>(Idx)]);
  });
}

template <typename ElemT, typename ContainerT>
inline void bitVectorToOrderedContainer(const llvm::BitVector &BV,
                                        const std::vector<ElemT> &SortedUniverse,
                                        ContainerT &OutContainer) {
  OutContainer.clear();
  forEachSetBit(BV, [&](unsigned Idx) {
    OutContainer.insert(SortedUniverse[static_cast<size_t>(Idx)]);
  });
}

template <typename SetT, typename ElemT>
inline void bitVectorToStdSetHint(const llvm::BitVector &BV,
                                  const std::vector<ElemT> &SortedUniverse,
                                  SetT &OutSet) {
  OutSet.clear();
  forEachSetBit(BV, [&](unsigned Idx) {
    OutSet.emplace_hint(OutSet.end(), SortedUniverse[static_cast<size_t>(Idx)]);
  });
}

template <typename DestResultTy, typename SrcResultTy, typename ConvertFn>
inline std::unique_ptr<DestResultTy>
materializeInterResult(const SrcResultTy *Src, ConvertFn &&Convert,
                       const llvm::BitVector *MissingFallbackBV = nullptr) {
  if (Src == nullptr) {
    return nullptr;
  }
  auto Dest = std::make_unique<DestResultTy>();
  using DestKey = typename DestResultTy::ContextKey;
  for (const auto &Entry : Src->getINMap()) {
    DestKey Key{Entry.first.Inst, Entry.first.Ctx};
    Convert(Entry.second, Dest->IN(Key));
  }
  for (const auto &Entry : Src->getOUTMap()) {
    DestKey Key{Entry.first.Inst, Entry.first.Ctx};
    Convert(Entry.second, Dest->OUT(Key));
  }
  if (MissingFallbackBV != nullptr) {
    typename std::decay<decltype(Dest->IN(DestKey{}))>::type Fallback;
    Convert(*MissingFallbackBV, Fallback);
    Dest->setMissingFactFallback(std::move(Fallback));
  }
  return Dest;
}

} // namespace detail
} // namespace mono
