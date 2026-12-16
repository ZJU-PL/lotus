#pragma once

#include <cstdint>
#include <limits>
#include <memory>
#include <vector>

#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/Analysis/AliasAnalysis.h>

namespace lotus {
class AliasAnalysisWrapper;
} // namespace lotus

namespace mono {
namespace detail {

std::vector<llvm::Function *>
resolveIndirectCalleesWithAA(llvm::Instruction *CallSite,
                             lotus::AliasAnalysisWrapper *AA);

class AliasMemoizer {
public:
  static constexpr uint32_t kUnknownClassId =
      std::numeric_limits<uint32_t>::max();

  explicit AliasMemoizer(lotus::AliasAnalysisWrapper *AA = nullptr) {
    reset(AA);
  }

  void reset(lotus::AliasAnalysisWrapper *NewAA);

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

  uint32_t getDyckEquivClassId(const llvm::Value *StrippedPtr);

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
                                        const llvm::Value *B2);

  enum class AliasClass : uint8_t { NoAlias = 0, MayAlias = 1, MustAlias = 2 };

  AliasClass classifyPair(const llvm::Value *Ptr, const llvm::Value *Cand) {
    if (Ptr == nullptr || Cand == nullptr || !Ptr->getType()->isPointerTy() ||
        !Cand->getType()->isPointerTy()) {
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

  explicit SharedAliasState(std::unique_ptr<lotus::AliasAnalysisWrapper> W);
  ~SharedAliasState();
};

std::shared_ptr<SharedAliasState>
getOrCreateSharedDyckAAState(llvm::Function *F);
std::shared_ptr<lotus::AliasAnalysisWrapper>
getOrCreateSharedDyckAA(llvm::Function *F);

} // namespace detail
} // namespace mono
