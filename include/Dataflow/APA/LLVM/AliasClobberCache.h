#pragma once

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/MemoryLocation.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Value.h"

#include "Dataflow/APA/LLVM/AliasSupport.h"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <utility>
#include <vector>

namespace elimination {

/// Precomputes bitmask pages (`PAGE_SIZE = 16`, matching `CopyOnWriteMap`)
/// grouped by `DyckAA` equivalence class so Store/Call alias clobbering
/// reduces to `CopyOnWriteMap::setMatchingPresent` instead of per-entry live
/// alias queries inside solver loops.
class AliasClobberCache final {
public:
  static constexpr std::size_t kPageSize = 16;

  template <typename PredFn>
  void syncUniverse(const AliasOracle &Alias,
                    const std::vector<const llvm::Value *> &Keys,
                    PredFn &&IsMutableKey) {
    if (!Alias.isEnabled() || Alias.usesLLVMAA())
      return;
    const std::size_t CurSize = Keys.size();
    if (SyncedCount == CurSize)
      return;
    for (std::size_t Idx = SyncedCount; Idx < CurSize; ++Idx) {
      const llvm::Value *V = Keys[Idx];
      if (!IsMutableKey(V))
        continue;
      markBit(AllMutableMaskPages, Idx);
      MutableEntries.emplace_back(Idx, V);
      if (llvm::isa<llvm::GlobalVariable>(V))
        MutableGlobals.emplace_back(Idx, V);

      const std::uint32_t Cid = Alias.getClassId(V);
      if (Cid == AliasOracle::kUnknownClassId) {
        markBit(UnknownClassMaskPages, Idx);
        UnknownEntries.emplace_back(Idx, V);
      } else {
        auto It = Classes.find(Cid);
        if (It == Classes.end())
          It = Classes.try_emplace(Cid).first;
        markBit(It->second.MaskPages, Idx);
        It->second.Members.emplace_back(Idx, V);
      }
    }
    if (SyncedCount != 0) {
      StoreMasks.clear();
      CallMasks.clear();
      CallGlobalMasks.clear();
    }
    SyncedCount = CurSize;
  }

  template <typename PredFn>
  const std::vector<std::uint16_t> &
  getStoreClobberMask(const AliasOracle &Alias, const llvm::StoreInst *Store,
                      std::size_t SelfIdx,
                      const std::vector<const llvm::Value *> &Keys,
                      PredFn &&IsMutableKey) {
    syncUniverse(Alias, Keys, std::forward<PredFn>(IsMutableKey));
    if (auto It = StoreMasks.find(Store); It != StoreMasks.end())
      return It->second;

    std::vector<std::uint16_t> Mask;
    const llvm::Value *Ptr =
        Store != nullptr ? Store->getPointerOperand() : nullptr;
    const std::uint32_t Cid =
        Ptr != nullptr ? Alias.getClassId(Ptr) : AliasOracle::kUnknownClassId;
    if (Cid == AliasOracle::kUnknownClassId) {
      Mask = AllMutableMaskPages;
    } else {
      if (auto CIt = Classes.find(Cid); CIt != Classes.end())
        orMask(Mask, CIt->second.MaskPages);
      orMask(Mask, UnknownClassMaskPages);
    }
    if (SelfIdx < Keys.size())
      clearBit(Mask, SelfIdx);
    trimMask(Mask);
    return StoreMasks.try_emplace(Store, std::move(Mask)).first->second;
  }

  template <typename PredFn>
  const std::vector<std::uint16_t> &
  getCallClobberMask(const AliasOracle &Alias, const llvm::CallBase *Call,
                     const std::vector<const llvm::Value *> &Keys,
                     PredFn &&IsMutableKey) {
    syncUniverse(Alias, Keys, std::forward<PredFn>(IsMutableKey));
    if (auto It = CallMasks.find(Call); It != CallMasks.end())
      return It->second;

    std::vector<std::uint16_t> Mask;
    if (Call != nullptr && Call->mayWriteToMemory()) {
      if (MutableEntries.size() <= 512) {
        for (const auto &Entry : MutableEntries) {
          if (Alias.mayCallModify(Call, Entry.second))
            markBit(Mask, Entry.first);
        }
      } else {
        for (const auto &Entry : UnknownEntries) {
          if (Alias.mayCallModify(Call, Entry.second))
            markBit(Mask, Entry.first);
        }
        for (const auto &Pair : Classes) {
          const auto &Bucket = Pair.second;
          if (Bucket.Members.size() <= 4) {
            for (const auto &Entry : Bucket.Members) {
              if (Alias.mayCallModify(Call, Entry.second))
                markBit(Mask, Entry.first);
            }
          } else {
            const llvm::Value *AllocaRep = nullptr;
            const llvm::Value *NonAllocaRep = nullptr;
            for (const auto &Entry : Bucket.Members) {
              if (llvm::isa<llvm::AllocaInst>(Entry.second)) {
                if (AllocaRep == nullptr)
                  AllocaRep = Entry.second;
              } else if (NonAllocaRep == nullptr) {
                NonAllocaRep = Entry.second;
              }
              if (AllocaRep != nullptr && NonAllocaRep != nullptr)
                break;
            }
            const bool Mod =
                (NonAllocaRep != nullptr &&
                 Alias.mayCallModify(Call, NonAllocaRep)) ||
                (AllocaRep != nullptr && Alias.mayCallModify(Call, AllocaRep));
            if (Mod)
              orMask(Mask, Bucket.MaskPages);
          }
        }
        for (const auto &ArgOp : Call->args()) {
          const llvm::Value *Arg = ArgOp.get();
          if (Arg == nullptr || !Arg->getType()->isPointerTy() ||
              !Alias.mayCallModify(Call, Arg))
            continue;
          const std::uint32_t Cid = Alias.getClassId(Arg);
          if (Cid == AliasOracle::kUnknownClassId) {
            orMask(Mask, UnknownClassMaskPages);
          } else if (auto CIt = Classes.find(Cid); CIt != Classes.end()) {
            orMask(Mask, CIt->second.MaskPages);
          }
        }
      }
    }
    trimMask(Mask);
    return CallMasks.try_emplace(Call, std::move(Mask)).first->second;
  }

  void clear() {
    SyncedCount = 0;
    AllMutableMaskPages.clear();
    UnknownClassMaskPages.clear();
    MutableEntries.clear();
    MutableGlobals.clear();
    UnknownEntries.clear();
    Classes.clear();
    StoreMasks.clear();
    CallMasks.clear();
    CallGlobalMasks.clear();
  }

  template <typename MapT, typename UniversePtr, typename PredFn, typename ValT,
            typename IsTopFn>
  void clobberCall(const AliasOracle &Alias, const llvm::CallBase *Call,
                   MapT &Out, const UniversePtr &U,
                   const std::vector<std::uint16_t> &FallbackMaskPages,
                   PredFn &&IsMutableKey, const ValT &TopVal,
                   IsTopFn &&IsTop) {
    if (Call == nullptr || Out.empty())
      return;
    if (!Alias.isEnabled()) {
      if (U && Out.universe() == U) {
        Out.setMatchingPresent(FallbackMaskPages, TopVal);
        return;
      }
      llvm::SmallVector<const llvm::Value *, 16> Keys;
      for (const auto &Entry : Out) {
        if (IsMutableKey(Entry.first))
          Keys.push_back(Entry.first);
      }
      for (const auto *Key : Keys)
        Out.set(Key, TopVal);
      return;
    }

    if (U && !Alias.usesLLVMAA() && Out.universe() == U) {
      const auto &Mask =
          getCallClobberMask(Alias, Call, U->Keys, IsMutableKey);
      if (!Mask.empty())
        Out.setMatchingPresent(Mask, TopVal);
      return;
    }

    llvm::SmallVector<const llvm::Value *, 16> Keys;
    for (const auto &Entry : Out) {
      const auto *Key = Entry.first;
      if (!IsMutableKey(Key) || IsTop(Entry.second))
        continue;
      llvm::MemoryLocation Loc(Key, llvm::LocationSize::beforeOrAfterPointer(),
                               llvm::AAMDNodes());
      if (Alias.mayCallModify(Call, Key, Loc))
        Keys.push_back(Key);
    }
    for (const auto *Key : Keys)
      Out.set(Key, TopVal);
  }

  template <typename MapT, typename UniversePtr, typename PredFn, typename ValT,
            typename IsTopFn>
  void clobberStoreAliases(const AliasOracle &Alias, const llvm::StoreInst *Store,
                           std::size_t SelfIdx, const llvm::Value *SelfRaw,
                           MapT &Out, const UniversePtr &U, bool SameUniverse,
                           PredFn &&IsMutableKey, const ValT &TopVal,
                           IsTopFn &&IsTop) {
    if (!Alias.isEnabled() || Store == nullptr)
      return;
    if (U && !Alias.usesLLVMAA() && SameUniverse) {
      const auto &Mask =
          getStoreClobberMask(Alias, Store, SelfIdx, U->Keys, IsMutableKey);
      if (!Mask.empty())
        Out.setMatchingPresent(Mask, TopVal);
      return;
    }
    const llvm::MemoryLocation StoreLoc = llvm::MemoryLocation::get(Store);
    llvm::SmallVector<const llvm::Value *, 16> Keys;
    for (const auto &Entry : Out) {
      const auto *Cand = Entry.first;
      if (Cand == SelfRaw || !IsMutableKey(Cand) || IsTop(Entry.second))
        continue;
      llvm::MemoryLocation CandLoc(Cand,
                                   llvm::LocationSize::beforeOrAfterPointer(),
                                   llvm::AAMDNodes());
      if (Alias.mayAlias(Store->getPointerOperand(), StoreLoc, Cand, CandLoc))
        Keys.push_back(Cand);
    }
    for (const auto *Cand : Keys)
      Out.set(Cand, TopVal);
  }

  template <typename MapT, typename UniversePtr, typename PredFn,
            typename HandledSet>
  void eraseModifiedGlobals(const AliasOracle &Alias, const llvm::CallBase *Call,
                            MapT &Out, const UniversePtr &U, bool SameUniverse,
                            PredFn &&IsMutableKey, HandledSet &HandledKeys) {
    if (Call == nullptr || Out.empty())
      return;
    if (Alias.isEnabled() && U && !Alias.usesLLVMAA() && SameUniverse) {
      const auto &Mask =
          getCallGlobalEraseMask(Alias, Call, U->Keys, IsMutableKey);
      if (!Mask.empty())
        Out.eraseMatchingPresent(Mask);
      return;
    }
    llvm::SmallVector<const llvm::Value *, 16> EraseKeys;
    for (const auto &Entry : Out) {
      if (llvm::isa_and_nonnull<llvm::GlobalVariable>(Entry.first) &&
          IsMutableKey(Entry.first)) {
        if (!Alias.isEnabled() || Alias.mayCallModify(Call, Entry.first)) {
          EraseKeys.push_back(Entry.first);
          HandledKeys.insert(Entry.first);
        }
      }
    }
    for (const auto *K : EraseKeys)
      Out.erase(K);
  }

  template <typename MapT, typename UniversePtr, typename PredFn,
            typename HandledSet, typename ValT, typename IsTopFn>
  void clobberNonHandledCallAliases(const AliasOracle &Alias,
                                    const llvm::CallBase *Call, MapT &Out,
                                    const UniversePtr &U, bool SameUniverse,
                                    PredFn &&IsMutableKey,
                                    const HandledSet &HandledKeys,
                                    const ValT &TopVal, IsTopFn &&IsTop) {
    if (!Alias.isEnabled() || Call == nullptr || Out.empty())
      return;
    if (U && !Alias.usesLLVMAA() && SameUniverse) {
      const auto &Mask =
          getCallClobberMask(Alias, Call, U->Keys, IsMutableKey);
      if (!Mask.empty())
        Out.setMatchingPresent(Mask, TopVal);
      return;
    }
    llvm::SmallVector<const llvm::Value *, 16> ClobberKeys;
    for (const auto &Entry : Out) {
      const auto *Key = Entry.first;
      if (!IsMutableKey(Key) || HandledKeys.count(Key) != 0 ||
          IsTop(Entry.second))
        continue;
      if (Alias.mayCallModify(Call, Key))
        ClobberKeys.push_back(Key);
    }
    for (const auto *Key : ClobberKeys)
      Out.set(Key, TopVal);
  }

  template <typename PredFn>
  const std::vector<std::uint16_t> &
  getCallGlobalEraseMask(const AliasOracle &Alias, const llvm::CallBase *Call,
                         const std::vector<const llvm::Value *> &Keys,
                         PredFn &&IsMutableKey) {
    syncUniverse(Alias, Keys, std::forward<PredFn>(IsMutableKey));
    if (auto It = CallGlobalMasks.find(Call); It != CallGlobalMasks.end())
      return It->second;

    std::vector<std::uint16_t> Mask;
    if (Call != nullptr && Call->mayWriteToMemory()) {
      for (const auto &Entry : MutableGlobals) {
        if (Alias.mayCallModify(Call, Entry.second))
          markBit(Mask, Entry.first);
      }
    }
    trimMask(Mask);
    return CallGlobalMasks.try_emplace(Call, std::move(Mask)).first->second;
  }

private:
  struct ClassBucket {
    std::vector<std::uint16_t> MaskPages;
    std::vector<std::pair<std::size_t, const llvm::Value *>> Members;
  };

  std::size_t SyncedCount = 0;
  std::vector<std::uint16_t> AllMutableMaskPages;
  std::vector<std::uint16_t> UnknownClassMaskPages;
  std::vector<std::pair<std::size_t, const llvm::Value *>> MutableEntries;
  std::vector<std::pair<std::size_t, const llvm::Value *>> MutableGlobals;
  std::vector<std::pair<std::size_t, const llvm::Value *>> UnknownEntries;
  llvm::DenseMap<std::uint32_t, ClassBucket> Classes;
  llvm::DenseMap<const llvm::StoreInst *, std::vector<std::uint16_t>> StoreMasks;
  llvm::DenseMap<const llvm::CallBase *, std::vector<std::uint16_t>> CallMasks;
  llvm::DenseMap<const llvm::CallBase *, std::vector<std::uint16_t>>
      CallGlobalMasks;

  static void markBit(std::vector<std::uint16_t> &Mask, std::size_t Idx) {
    const std::size_t PageIdx = Idx / kPageSize;
    if (PageIdx >= Mask.size())
      Mask.resize(PageIdx + 1, 0);
    Mask[PageIdx] |= static_cast<std::uint16_t>(std::uint16_t{1} << (Idx % kPageSize));
  }

  static void clearBit(std::vector<std::uint16_t> &Mask, std::size_t Idx) {
    const std::size_t PageIdx = Idx / kPageSize;
    if (PageIdx < Mask.size()) {
      Mask[PageIdx] &=
          static_cast<std::uint16_t>(~(std::uint16_t{1} << (Idx % kPageSize)));
    }
  }

  static void orMask(std::vector<std::uint16_t> &Dst,
                     const std::vector<std::uint16_t> &Src) {
    if (Src.size() > Dst.size())
      Dst.resize(Src.size(), 0);
    for (std::size_t I = 0; I < Src.size(); ++I)
      Dst[I] |= Src[I];
  }

  static void trimMask(std::vector<std::uint16_t> &Mask) {
    while (!Mask.empty() && Mask.back() == 0)
      Mask.pop_back();
  }
};

} // namespace elimination
