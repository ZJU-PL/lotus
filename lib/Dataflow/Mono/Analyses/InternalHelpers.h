#pragma once

#include "llvm/ADT/BitVector.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/ValueHandle.h"
#include "llvm/Support/MathExtras.h"

#include "Alias/Infrastructure/AliasAnalysisWrapper/AliasAnalysisWrapper.h"
#include "Dataflow/Mono/LLVM/AnalysisTypes.h"

#include <algorithm>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <memory>
#include <set>
#include <unordered_map>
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

inline std::vector<llvm::Function *>
resolveIndirectCalleesWithAA(llvm::Instruction *CallSite,
                             lotus::AliasAnalysisWrapper *AA) {
  std::vector<llvm::Function *> Callees;
  auto *Call = llvm::dyn_cast_or_null<llvm::CallBase>(CallSite);
  if (Call == nullptr || AA == nullptr || !AA->isInitialized()) {
    return Callees;
  }

  std::vector<const llvm::Function *> Targets;
  AA->getIndirectCallTargets(Call, Targets);
  for (const auto *Target : Targets) {
    if (Target == nullptr) {
      continue;
    }
    auto *MutableTarget = const_cast<llvm::Function *>(Target);
    if (std::find(Callees.begin(), Callees.end(), MutableTarget) ==
        Callees.end()) {
      Callees.push_back(MutableTarget);
    }
  }
  return Callees;
}

// ============================================================================
// Sound thread-local DyckAA module cache
// ============================================================================

inline void mixFingerprintWord(uint64_t &H, uint64_t V) {
  V += 0x9e3779b97f4a7c15ULL;
  V = (V ^ (V >> 30)) * 0xbf58476d1ce4e5b9ULL;
  V = (V ^ (V >> 27)) * 0x94d049bb133111ebULL;
  V ^= (V >> 31);
  H ^= V + 0x9e3779b97f4a7c15ULL + (H << 6) + (H >> 2);
}

inline uint64_t computeFunctionFingerprint(const llvm::Function &F) {
  uint64_t H = reinterpret_cast<uintptr_t>(&F);
  mixFingerprintWord(H, F.isDeclaration() ? 1ULL : 0ULL);
  mixFingerprintWord(H, F.arg_size());
  for (const auto &BB : F) {
    mixFingerprintWord(H, reinterpret_cast<uintptr_t>(&BB));
    mixFingerprintWord(H, BB.size());
    mixFingerprintWord(H, reinterpret_cast<uintptr_t>(BB.getTerminator()));
    for (const auto &I : BB) {
      mixFingerprintWord(H, reinterpret_cast<uintptr_t>(&I));
      mixFingerprintWord(H, (static_cast<uint64_t>(I.getOpcode()) << 32) |
                                I.getNumOperands());
      for (const auto &Op : I.operands()) {
        mixFingerprintWord(H, reinterpret_cast<uintptr_t>(Op.get()));
      }
    }
  }
  return H;
}

inline bool isSmallModuleForFullFingerprint(const llvm::Module *M) {
  size_t Budget = 0;
  for (const auto &GV : M->globals()) {
    (void)GV;
    if (++Budget > 512u) {
      return false;
    }
  }
  for (const auto &Fn : *M) {
    Budget += Fn.size() + 1u;
    if (Budget > 512u) {
      return false;
    }
  }
  return true;
}

inline uint64_t computeModuleFingerprint(const llvm::Module *M) {
  uint64_t H = reinterpret_cast<uintptr_t>(M);
  size_t GlobalCount = 0;
  for (const auto &GV : M->globals()) {
    mixFingerprintWord(H, reinterpret_cast<uintptr_t>(&GV));
    mixFingerprintWord(H, reinterpret_cast<uintptr_t>(GV.getType()));
    mixFingerprintWord(
        H, reinterpret_cast<uintptr_t>(
               GV.hasInitializer() ? GV.getInitializer() : nullptr));
    ++GlobalCount;
  }
  mixFingerprintWord(H, GlobalCount);

  size_t FuncCount = 0;
  for (const auto &Fn : *M) {
    mixFingerprintWord(H, reinterpret_cast<uintptr_t>(&Fn));
    mixFingerprintWord(H, Fn.isDeclaration() ? 1ULL : 0ULL);
    mixFingerprintWord(H, computeFunctionFingerprint(Fn));
    ++FuncCount;
  }
  mixFingerprintWord(H, FuncCount);
  return H;
}

// ============================================================================
// Cached alias-classification & base-stripping helper
// ============================================================================

class AliasMemoizer {
public:
  static constexpr uint32_t kUnknownClassId =
      std::numeric_limits<uint32_t>::max();

  explicit AliasMemoizer(lotus::AliasAnalysisWrapper *AA = nullptr) {
    reset(AA);
  }

  void reset(lotus::AliasAnalysisWrapper *NewAA) {
    AA = NewAA;
    HaveAA = (AA != nullptr && AA->isInitialized());
    UsesDyckEquiv =
        HaveAA &&
        AA->getConfig().impl == lotus::AAConfig::Implementation::DyckAA;
    NextEquivClassId = 0;
    StrippedCache.clear();
    QueryCache.clear();
    EquivClassMap.clear();
    TempAliasSet.clear();
  }

  bool hasAA() const { return HaveAA; }
  bool usesDyckEquivClasses() const { return UsesDyckEquiv; }

  const llvm::Value *stripCastsCached(const llvm::Value *V) {
    if (V == nullptr) {
      return nullptr;
    }
    auto It = StrippedCache.find(V);
    if (It != StrippedCache.end()) {
      return It->second;
    }
    const llvm::Value *Base = V->stripPointerCasts();
    StrippedCache.try_emplace(V, Base);
    return Base;
  }

  uint32_t getDyckEquivClassId(const llvm::Value *StrippedPtr) {
    if (!UsesDyckEquiv || StrippedPtr == nullptr ||
        !StrippedPtr->getType()->isPointerTy()) {
      return kUnknownClassId;
    }
    auto It = EquivClassMap.find(StrippedPtr);
    if (It != EquivClassMap.end()) {
      return It->second;
    }
    TempAliasSet.clear();
    if (!AA->getAliasSet(StrippedPtr, TempAliasSet)) {
      EquivClassMap.try_emplace(StrippedPtr, kUnknownClassId);
      return kUnknownClassId;
    }
    const uint32_t ClassId = NextEquivClassId++;
    EquivClassMap.try_emplace(StrippedPtr, ClassId);
    for (const llvm::Value *Member : TempAliasSet) {
      if (Member != nullptr) {
        EquivClassMap.try_emplace(Member, ClassId);
      }
    }
    return ClassId;
  }

  llvm::AliasResult queryCached(const llvm::Value *P1, const llvm::Value *P2) {
    if (!HaveAA) {
      return llvm::AliasResult::MayAlias;
    }
    const llvm::Value *B1 = stripCastsCached(P1);
    const llvm::Value *B2 = stripCastsCached(P2);
    if (B1 == nullptr || B2 == nullptr) {
      return llvm::AliasResult::MayAlias;
    }
    if (B1 == B2) {
      return llvm::AliasResult::MustAlias;
    }
    return queryStrippedCached(B1, B2);
  }

  llvm::AliasResult queryStrippedCached(const llvm::Value *B1,
                                        const llvm::Value *B2) {
    if (!HaveAA) {
      return llvm::AliasResult::MayAlias;
    }
    if (B1 == nullptr || B2 == nullptr) {
      return llvm::AliasResult::MayAlias;
    }
    if (B1 == B2) {
      return llvm::AliasResult::MustAlias;
    }
    if (UsesDyckEquiv) {
      const uint32_t C1 = getDyckEquivClassId(B1);
      if (C1 == kUnknownClassId) {
        return llvm::AliasResult::MayAlias;
      }
      const uint32_t C2 = getDyckEquivClassId(B2);
      if (C2 == kUnknownClassId) {
        return llvm::AliasResult::MayAlias;
      }
      return C1 == C2 ? llvm::AliasResult::MayAlias
                      : llvm::AliasResult::NoAlias;
    }
    if (B1 > B2) {
      std::swap(B1, B2);
    }
    auto Key = std::make_pair(B1, B2);
    auto It = QueryCache.find(Key);
    if (It != QueryCache.end()) {
      return It->second;
    }
    auto Res = AA->query(B1, B2);
    QueryCache.try_emplace(Key, Res);
    return Res;
  }

  enum class AliasClass : uint8_t { NoAlias = 0, MayAlias = 1, MustAlias = 2 };

  AliasClass classifyPair(const llvm::Value *Ptr, const llvm::Value *Cand) {
    if (Ptr == nullptr || Cand == nullptr ||
        !Ptr->getType()->isPointerTy() || !Cand->getType()->isPointerTy()) {
      return AliasClass::NoAlias;
    }
    if (Cand == Ptr) {
      return AliasClass::MustAlias;
    }
    const llvm::Value *PtrBase = stripCastsCached(Ptr);
    const llvm::Value *CandBase = stripCastsCached(Cand);
    if (PtrBase != nullptr && CandBase != nullptr && PtrBase == CandBase) {
      return AliasClass::MustAlias;
    }
    if (!HaveAA) {
      return AliasClass::MayAlias;
    }
    auto Res = queryStrippedCached(PtrBase, CandBase);
    if (Res == llvm::AliasResult::MustAlias) {
      return AliasClass::MustAlias;
    }
    return Res == llvm::AliasResult::NoAlias ? AliasClass::NoAlias
                                             : AliasClass::MayAlias;
  }

private:
  lotus::AliasAnalysisWrapper *AA = nullptr;
  bool HaveAA = false;
  bool UsesDyckEquiv = false;
  uint32_t NextEquivClassId = 0;
  llvm::DenseMap<const llvm::Value *, const llvm::Value *> StrippedCache;
  llvm::DenseMap<const llvm::Value *, uint32_t> EquivClassMap;
  llvm::DenseMap<std::pair<const llvm::Value *, const llvm::Value *>,
                 llvm::AliasResult>
      QueryCache;
  std::vector<const llvm::Value *> TempAliasSet;
};

struct PointerBaseGroup {
  const llvm::Value *Base = nullptr;
  llvm::SmallVector<uint32_t, 4> MemberIdxs;
};

struct PointerBaseGrouping {
  std::vector<PointerBaseGroup> Groups;
  llvm::DenseMap<const llvm::Value *, uint32_t> BaseToGroupIdx;
  llvm::DenseMap<uint32_t, llvm::SmallVector<uint32_t, 4>> ClassToGroupIdxs;
  llvm::SmallVector<uint32_t, 4> UnknownClassGroupIdxs;

  void addMember(const llvm::Value *Ptr, uint32_t MemberIdx,
                 AliasMemoizer &Memo) {
    if (Ptr == nullptr || !Ptr->getType()->isPointerTy()) {
      return;
    }
    const llvm::Value *Base = Memo.stripCastsCached(Ptr);
    if (Base == nullptr) {
      return;
    }
    auto It = BaseToGroupIdx.find(Base);
    if (It == BaseToGroupIdx.end()) {
      uint32_t GIdx = static_cast<uint32_t>(Groups.size());
      Groups.push_back(PointerBaseGroup{Base, {MemberIdx}});
      BaseToGroupIdx.try_emplace(Base, GIdx);
    } else {
      Groups[It->second].MemberIdxs.push_back(MemberIdx);
    }
  }

  void buildDyckClasses(AliasMemoizer &Memo) {
    if (!Memo.usesDyckEquivClasses()) {
      return;
    }
    for (uint32_t GIdx = 0; GIdx < static_cast<uint32_t>(Groups.size());
         ++GIdx) {
      const uint32_t CId = Memo.getDyckEquivClassId(Groups[GIdx].Base);
      if (CId == AliasMemoizer::kUnknownClassId) {
        UnknownClassGroupIdxs.push_back(GIdx);
      } else {
        ClassToGroupIdxs[CId].push_back(GIdx);
      }
    }
  }

  template <typename FnT>
  void forEachDyckMayAliasGroup(const llvm::Value *PtrBase, AliasMemoizer &Memo,
                                uint32_t ExcludeGIdx, FnT &&Fn) const {
    const uint32_t PtrCId = Memo.getDyckEquivClassId(PtrBase);
    if (PtrCId == AliasMemoizer::kUnknownClassId) {
      for (uint32_t GIdx = 0; GIdx < static_cast<uint32_t>(Groups.size());
           ++GIdx) {
        if (GIdx != ExcludeGIdx) {
          Fn(Groups[GIdx]);
        }
      }
      return;
    }
    auto CIt = ClassToGroupIdxs.find(PtrCId);
    if (CIt != ClassToGroupIdxs.end()) {
      for (uint32_t GIdx : CIt->second) {
        if (GIdx != ExcludeGIdx) {
          Fn(Groups[GIdx]);
        }
      }
    }
    for (uint32_t GIdx : UnknownClassGroupIdxs) {
      if (GIdx != ExcludeGIdx) {
        Fn(Groups[GIdx]);
      }
    }
  }
};

struct SharedAliasState {
  std::unique_ptr<lotus::AliasAnalysisWrapper> Wrapper;
  AliasMemoizer Memo;

  explicit SharedAliasState(std::unique_ptr<lotus::AliasAnalysisWrapper> W)
      : Wrapper(std::move(W)), Memo(Wrapper.get()) {}
};

inline std::shared_ptr<SharedAliasState>
getOrCreateSharedDyckAAState(llvm::Function *F) {
  if (F == nullptr || F->getParent() == nullptr) {
    return nullptr;
  }
  llvm::Module *M = F->getParent();

  struct CacheEntry {
    struct Watcher final : public llvm::CallbackVH {
      bool *Invalidated = nullptr;
      Watcher(const llvm::Value *V, bool *Flag)
          : llvm::CallbackVH(V), Invalidated(Flag) {}
      void deleted() override {
        if (Invalidated != nullptr) {
          *Invalidated = true;
        }
        setValPtr(nullptr);
      }
    };

    const llvm::Module *Mod = nullptr;
    bool SmallModule = false;
    uint64_t Fingerprint = 0;
    const llvm::Function *FrontFunc = nullptr;
    const llvm::Function *BackFunc = nullptr;
    const llvm::GlobalVariable *FrontGlobal = nullptr;
    const llvm::GlobalVariable *BackGlobal = nullptr;
    llvm::DenseMap<const llvm::Function *, uint64_t> FuncFingerprints;
    bool Invalidated = false;
    std::deque<Watcher> Watchers;
    std::shared_ptr<SharedAliasState> State;

    void reset() {
      Watchers.clear();
      FuncFingerprints.clear();
      State.reset();
      Mod = nullptr;
      SmallModule = false;
      Fingerprint = 0;
      FrontFunc = nullptr;
      BackFunc = nullptr;
      FrontGlobal = nullptr;
      BackGlobal = nullptr;
      Invalidated = false;
    }
  };

  thread_local CacheEntry Entry;
  const llvm::Function *CurFrontF = M->empty() ? nullptr : &*M->begin();
  const llvm::Function *CurBackF =
      M->empty() ? nullptr : &*std::prev(M->end());
  const llvm::GlobalVariable *CurFrontG =
      M->global_empty() ? nullptr : &*M->global_begin();
  const llvm::GlobalVariable *CurBackG =
      M->global_empty() ? nullptr : &*std::prev(M->global_end());

  const bool SmallMod = isSmallModuleForFullFingerprint(M);
  if (SmallMod) {
    const uint64_t FP = computeModuleFingerprint(M);
    if (!Entry.Invalidated && Entry.Mod == M && Entry.SmallModule &&
        Entry.Fingerprint == FP && Entry.State != nullptr) {
      return Entry.State;
    }
    Entry.reset();
    Entry.Mod = M;
    Entry.SmallModule = true;
    Entry.Fingerprint = FP;
  } else {
    const uint64_t FuncFP = computeFunctionFingerprint(*F);
    if (!Entry.Invalidated && Entry.Mod == M && !Entry.SmallModule &&
        Entry.FrontFunc == CurFrontF && Entry.BackFunc == CurBackF &&
        Entry.FrontGlobal == CurFrontG && Entry.BackGlobal == CurBackG &&
        Entry.State != nullptr) {
      auto It = Entry.FuncFingerprints.find(F);
      if (It == Entry.FuncFingerprints.end()) {
        Entry.FuncFingerprints.try_emplace(F, FuncFP);
        return Entry.State;
      }
      if (It->second == FuncFP) {
        return Entry.State;
      }
    }
    Entry.reset();
    Entry.Mod = M;
    Entry.SmallModule = false;
    Entry.FrontFunc = CurFrontF;
    Entry.BackFunc = CurBackF;
    Entry.FrontGlobal = CurFrontG;
    Entry.BackGlobal = CurBackG;
    Entry.FuncFingerprints.try_emplace(F, FuncFP);
  }

  auto Wrapper = std::make_unique<lotus::AliasAnalysisWrapper>(
      *M, lotus::AAConfig(lotus::AAConfig::Implementation::DyckAA,
                          lotus::AAConfig::ContextSensitivity::None, 0, true,
                          lotus::AAConfig::Solver::Default));
  Entry.State = std::make_shared<SharedAliasState>(std::move(Wrapper));
  for (auto &Fn : *M) {
    Entry.Watchers.emplace_back(&Fn, &Entry.Invalidated);
  }
  for (auto &GV : M->globals()) {
    Entry.Watchers.emplace_back(&GV, &Entry.Invalidated);
  }
  return Entry.State;
}

inline std::shared_ptr<lotus::AliasAnalysisWrapper>
getOrCreateSharedDyckAA(llvm::Function *F) {
  auto S = getOrCreateSharedDyckAAState(F);
  if (!S) {
    return nullptr;
  }
  return std::shared_ptr<lotus::AliasAnalysisWrapper>(S, S->Wrapper.get());
}

} // namespace detail
} // namespace mono
