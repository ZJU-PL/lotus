#include "Dataflow/APA/LLVM/AliasSupport.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Analysis/CaptureTracking.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Module.h"

#include "Alias/Infrastructure/AliasAnalysisWrapper/AliasAnalysisWrapper.h"
#include "Utils/LLVM/RecursiveTimer.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace elimination {

namespace {

constexpr std::size_t kMaxSummaryClasses = 256;
constexpr std::size_t kMaxSummaryPtrs = 32;
constexpr std::size_t kMaxSharedCacheEntries = 4;

std::string normalizeSpec(llvm::StringRef Spec) {
  return Spec.trim().lower();
}

bool isDisabledSpec(llvm::StringRef Spec) {
  const std::string Lower = normalizeSpec(Spec);
  return Lower == "none" || Lower == "off" || Lower == "disabled";
}

bool isSameStrippedPtr(const llvm::Value *PtrA, const llvm::Value *PtrB) {
  if (PtrA == PtrB)
    return true;
  if (PtrA == nullptr || PtrB == nullptr)
    return false;
  return PtrA->stripPointerCasts() == PtrB->stripPointerCasts();
}

std::vector<llvm::Function *>
resolveCalleesForInst(llvm::Instruction *Inst, lotus::AliasAnalysisWrapper *PTA) {
  std::vector<llvm::Function *> Callees;
  auto *Call = llvm::dyn_cast_or_null<llvm::CallBase>(Inst);
  if (Call == nullptr)
    return Callees;

  if (auto *Callee = Call->getCalledFunction()) {
    Callees.push_back(Callee);
    return Callees;
  }

  if (auto *CalledVal = Call->getCalledOperand()) {
    if (auto *Direct = llvm::dyn_cast<llvm::Function>(
            CalledVal->stripPointerCastsAndAliases())) {
      Callees.push_back(Direct);
      return Callees;
    }
  }

  if (PTA != nullptr) {
    std::vector<const llvm::Function *> Targets;
    PTA->getIndirectCallTargets(Call, Targets);
    llvm::SmallPtrSet<const llvm::Function *, 8> Seen;
    for (const llvm::Function *F : Targets) {
      if (F == nullptr || F->isIntrinsic() || !Seen.insert(F).second)
        continue;
      Callees.push_back(const_cast<llvm::Function *>(F));
    }
  }
  return Callees;
}

std::uint64_t mixHash(std::uint64_t H, std::uint64_t V) {
  H ^= V + 0x9e3779b97f4a7c15ULL + (H << 6) + (H >> 2);
  return H;
}

struct ModuleFingerprint final {
  std::size_t NumGlobals = 0;
  std::size_t NumFunctions = 0;
  std::size_t NumBlocks = 0;
  std::size_t NumInsts = 0;
  std::uint64_t StructuralHash = 0;

  bool operator==(const ModuleFingerprint &Other) const {
    return NumGlobals == Other.NumGlobals &&
           NumFunctions == Other.NumFunctions &&
           NumBlocks == Other.NumBlocks && NumInsts == Other.NumInsts &&
           StructuralHash == Other.StructuralHash;
  }
};

ModuleFingerprint computeModuleFingerprint(const llvm::Module &M) {
  ModuleFingerprint FP;
  FP.NumGlobals = M.global_size();
  FP.NumFunctions = M.size();
  std::uint64_t H = mixHash(FP.NumGlobals, FP.NumFunctions);

  for (const auto &GV : M.globals()) {
    H = mixHash(H, reinterpret_cast<std::uintptr_t>(&GV));
    H = mixHash(H, GV.getName().size());
    H = mixHash(H, GV.isConstant() ? 1u : 0u);
  }
  for (const auto &F : M) {
    H = mixHash(H, reinterpret_cast<std::uintptr_t>(&F));
    H = mixHash(H, F.size());
    H = mixHash(H, F.arg_size());
    FP.NumBlocks += F.size();
    for (const auto &BB : F) {
      FP.NumInsts += BB.size();
      H = mixHash(H, BB.size());
      if (!BB.empty()) {
        H = mixHash(H, BB.front().getOpcode());
        H = mixHash(H, BB.back().getOpcode());
      }
    }
  }
  FP.StructuralHash = H;
  return FP;
}

} // namespace

struct AliasOracle::Impl final {
  lotus::AliasAnalysisWrapper *PTA = nullptr;
  llvm::Module *Mod = nullptr;
  mutable llvm::DenseMap<const llvm::Value *, std::uint32_t> ClassIds;
  mutable llvm::DenseMap<const llvm::AllocaInst *, bool> CapturedAllocas;
  mutable std::uint32_t NextClassId = 1;

  struct FuncModSummary final {
    bool ModUnknown = false;
    llvm::SmallDenseSet<std::uint32_t, 8> ModClasses;
    llvm::SmallVector<const llvm::Value *, 8> ModPtrs;

    bool isPure() const {
      return !ModUnknown && ModClasses.empty() && ModPtrs.empty();
    }

    bool addPointer(const llvm::Value *Ptr, const Impl &Self) {
      if (ModUnknown || Ptr == nullptr || AliasOracle::isImmutableMemory(Ptr))
        return false;
      const std::uint32_t Cid = Self.getClassId(Ptr);
      if (Cid != AliasOracle::kUnknownClassId) {
        if (ModClasses.count(Cid) != 0)
          return false;
        if (ModClasses.size() >= kMaxSummaryClasses) {
          ModUnknown = true;
          ModClasses.clear();
          ModPtrs.clear();
          return true;
        }
        ModClasses.insert(Cid);
        return true;
      }
      const llvm::Value *Stripped = Ptr->stripPointerCasts();
      for (const llvm::Value *Existing : ModPtrs) {
        if (Existing == Stripped)
          return false;
      }
      if (ModPtrs.size() >= kMaxSummaryPtrs) {
        ModUnknown = true;
        ModClasses.clear();
        ModPtrs.clear();
        return true;
      }
      ModPtrs.push_back(Stripped);
      return true;
    }

    bool mergeFrom(const FuncModSummary &Other) {
      if (ModUnknown)
        return false;
      if (Other.ModUnknown) {
        ModUnknown = true;
        ModClasses.clear();
        ModPtrs.clear();
        return true;
      }
      bool Changed = false;
      for (std::uint32_t Cid : Other.ModClasses) {
        if (ModClasses.count(Cid) != 0)
          continue;
        if (ModClasses.size() >= kMaxSummaryClasses) {
          ModUnknown = true;
          ModClasses.clear();
          ModPtrs.clear();
          return true;
        }
        ModClasses.insert(Cid);
        Changed = true;
      }
      for (const llvm::Value *Ptr : Other.ModPtrs) {
        bool Found = false;
        for (const llvm::Value *Existing : ModPtrs) {
          if (Existing == Ptr) {
            Found = true;
            break;
          }
        }
        if (Found)
          continue;
        if (ModPtrs.size() >= kMaxSummaryPtrs) {
          ModUnknown = true;
          ModClasses.clear();
          ModPtrs.clear();
          return true;
        }
        ModPtrs.push_back(Ptr);
        Changed = true;
      }
      return Changed;
    }
  };

  mutable bool ModSummaryBuilt = false;
  mutable llvm::DenseMap<const llvm::Function *, FuncModSummary> ModSummaries;

  std::uint32_t getClassId(const llvm::Value *Ptr) const {
    if (PTA == nullptr || Ptr == nullptr || !Ptr->getType()->isPointerTy())
      return AliasOracle::kUnknownClassId;

    const llvm::Value *Stripped = Ptr->stripPointerCasts();
    if (auto It = ClassIds.find(Stripped); It != ClassIds.end())
      return It->second;
    if (Stripped != Ptr) {
      if (auto It = ClassIds.find(Ptr); It != ClassIds.end())
        return It->second;
    }

    std::vector<const llvm::Value *> AliasSet;
    bool Found = PTA->getAliasSet(Stripped, AliasSet);
    if (!Found && Stripped != Ptr)
      Found = PTA->getAliasSet(Ptr, AliasSet);
    if (!Found || AliasSet.empty()) {
      ClassIds.try_emplace(Stripped, AliasOracle::kUnknownClassId);
      if (Stripped != Ptr)
        ClassIds.try_emplace(Ptr, AliasOracle::kUnknownClassId);
      return AliasOracle::kUnknownClassId;
    }

    std::uint32_t Cid = NextClassId;
    if (Cid == AliasOracle::kUnknownClassId)
      return AliasOracle::kUnknownClassId;
    ++NextClassId;
    ClassIds.try_emplace(Stripped, Cid);
    if (Stripped != Ptr)
      ClassIds.try_emplace(Ptr, Cid);
    for (const llvm::Value *Member : AliasSet) {
      if (Member != nullptr)
        ClassIds.try_emplace(Member, Cid);
    }
    return Cid;
  }

  bool isCapturedAlloca(const llvm::AllocaInst *AI) const {
    if (AI == nullptr)
      return true;
    auto It = CapturedAllocas.find(AI);
    if (It != CapturedAllocas.end())
      return It->second;
    const bool Captured = llvm::PointerMayBeCaptured(
        AI, /*ReturnCaptures=*/false, /*StoreCaptures=*/true);
    CapturedAllocas.try_emplace(AI, Captured);
    return Captured;
  }

  void ensureModSummary() const {
    if (ModSummaryBuilt)
      return;
    ModSummaryBuilt = true;
    if (Mod == nullptr || PTA == nullptr)
      return;

    llvm::DenseMap<const llvm::Function *,
                   llvm::SmallVector<const llvm::Function *, 4>>
        ReverseEdges;
    llvm::SmallPtrSet<const llvm::Function *, 32> InQueue;
    std::vector<const llvm::Function *> Worklist;

    for (auto &F : *Mod) {
      if (F.isDeclaration() || F.empty())
        continue;
      auto &Summary = ModSummaries[&F];
      for (auto &BB : F) {
        for (auto &I : BB) {
          if (const auto *Store = llvm::dyn_cast<llvm::StoreInst>(&I)) {
            Summary.addPointer(Store->getPointerOperand(), *this);
            continue;
          }
          if (const auto *MI = llvm::dyn_cast<llvm::MemIntrinsic>(&I)) {
            Summary.addPointer(MI->getRawDest(), *this);
            continue;
          }
          if (const auto *Call = llvm::dyn_cast<llvm::CallBase>(&I)) {
            if (!Call->mayWriteToMemory())
              continue;
            const auto Callees =
                resolveCalleesForInst(const_cast<llvm::CallBase *>(Call), PTA);
            bool AnyOpaque = Callees.empty();
            for (const llvm::Function *Callee : Callees) {
              if (Callee == nullptr || Callee->isDeclaration() ||
                  Callee->empty()) {
                AnyOpaque = true;
                continue;
              }
              if (Callee != &F)
                ReverseEdges[Callee].push_back(&F);
            }
            if (AnyOpaque) {
              if (Call->onlyAccessesArgMemory()) {
                for (unsigned Idx = 0; Idx < Call->arg_size(); ++Idx) {
                  const llvm::Value *ArgOp = Call->getArgOperand(Idx);
                  if (ArgOp == nullptr || !ArgOp->getType()->isPointerTy())
                    continue;
                  if (Call->doesNotAccessMemory(Idx) ||
                      Call->onlyReadsMemory(Idx)) {
                    continue;
                  }
                  Summary.addPointer(ArgOp, *this);
                }
              } else {
                Summary.ModUnknown = true;
              }
            }
            continue;
          }
          if (I.mayWriteToMemory()) {
            Summary.ModUnknown = true;
          }
        }
      }
      if (!Summary.isPure() && InQueue.insert(&F).second)
        Worklist.push_back(&F);
    }

    while (!Worklist.empty()) {
      const llvm::Function *Callee = Worklist.back();
      Worklist.pop_back();
      InQueue.erase(Callee);

      auto EdgeIt = ReverseEdges.find(Callee);
      if (EdgeIt == ReverseEdges.end())
        continue;
      const FuncModSummary CalleeSummary = ModSummaries[Callee];
      if (CalleeSummary.isPure())
        continue;

      for (const llvm::Function *Caller : EdgeIt->second) {
        if (Caller == nullptr)
          continue;
        auto &CallerSummary = ModSummaries[Caller];
        if (CallerSummary.mergeFrom(CalleeSummary) &&
            InQueue.insert(Caller).second) {
          Worklist.push_back(Caller);
        }
      }
    }
  }
};

namespace {

struct ScopedDisableRecursiveTimer final {
  std::lock_guard<std::mutex> Guard;
  bool WasEnabled = false;

  static std::mutex &timerMutex() {
    static std::mutex M;
    return M;
  }

  ScopedDisableRecursiveTimer()
      : Guard(timerMutex()), WasEnabled(RecursiveTimer::isEnabled()) {
    RecursiveTimer::setEnabled(false);
  }

  ~ScopedDisableRecursiveTimer() { RecursiveTimer::setEnabled(WasEnabled); }
};

struct CachedModuleAA final {
  llvm::Module *Mod = nullptr;
  ModuleFingerprint Fingerprint;
  std::shared_ptr<lotus::AliasAnalysisWrapper> PTA;
  std::shared_ptr<const AliasOracle::Impl> OracleImpl;
};

struct SharedAACacheEntry final {
  std::shared_ptr<lotus::AliasAnalysisWrapper> PTA;
  std::shared_ptr<const AliasOracle::Impl> OracleImpl;
};

SharedAACacheEntry getOrCreateSharedCacheEntry(llvm::Module *M) {
  if (M == nullptr)
    return {};

  thread_local std::vector<CachedModuleAA> Cache;
  const ModuleFingerprint CurrentFP = computeModuleFingerprint(*M);

  for (auto It = Cache.begin(); It != Cache.end(); ++It) {
    if (It->Mod == M && It->Fingerprint == CurrentFP && It->PTA != nullptr) {
      SharedAACacheEntry Hit{It->PTA, It->OracleImpl};
      if (It != Cache.begin()) {
        auto Moved = std::move(*It);
        Cache.erase(It);
        Cache.insert(Cache.begin(), std::move(Moved));
      }
      return Hit;
    }
  }

  std::shared_ptr<lotus::AliasAnalysisWrapper> PTA;
  {
    ScopedDisableRecursiveTimer QuietTimer;
    PTA = std::make_shared<lotus::AliasAnalysisWrapper>(
        *M, lotus::AAConfig::DyckAA());
  }
  auto ImplPtr = std::make_shared<AliasOracle::Impl>();
  ImplPtr->PTA = PTA.get();
  ImplPtr->Mod = M;

  Cache.erase(std::remove_if(Cache.begin(), Cache.end(),
                             [M](const CachedModuleAA &Entry) {
                               return Entry.Mod == M;
                             }),
              Cache.end());
  if (Cache.size() >= kMaxSharedCacheEntries)
    Cache.pop_back();
  Cache.insert(Cache.begin(),
               CachedModuleAA{M, CurrentFP, PTA, ImplPtr});
  return SharedAACacheEntry{std::move(PTA), std::move(ImplPtr)};
}

} // namespace

AliasOracle AliasOracle::none() { return AliasOracle{}; }

AliasOracle AliasOracle::fromLLVMAA(llvm::AAResults *AA) {
  AliasOracle Out;
  if (AA != nullptr) {
    Out.Enabled = true;
    Out.AA = AA;
  }
  return Out;
}

AliasOracle AliasOracle::fromWrapper(lotus::AliasAnalysisWrapper *PTA,
                                     llvm::Module *M) {
  AliasOracle Out;
  if (PTA != nullptr) {
    Out.Enabled = true;
    Out.PTA = PTA;
    auto ImplPtr = std::make_shared<Impl>();
    ImplPtr->PTA = PTA;
    ImplPtr->Mod = M;
    Out.Data = std::move(ImplPtr);
  }
  return Out;
}

AliasOracle AliasOracle::defaultDyckAA(llvm::Module *M) {
  if (M == nullptr)
    return none();
  auto Entry = getOrCreateSharedCacheEntry(M);
  if (!Entry.PTA)
    return none();
  AliasOracle Out;
  Out.Enabled = true;
  Out.PTA = Entry.PTA.get();
  Out.Data = std::move(Entry.OracleImpl);
  return Out;
}

AliasOracle AliasOracle::resolve(llvm::AAResults *AA, llvm::Module *M) {
  if (AA != nullptr)
    return fromLLVMAA(AA);
  return defaultDyckAA(M);
}

bool AliasOracle::isImmutableMemory(const llvm::Value *Ptr) {
  if (Ptr == nullptr)
    return true;
  const llvm::Value *Base = llvm::getUnderlyingObject(Ptr);
  if (Base == nullptr)
    Base = Ptr->stripPointerCasts();
  if (const auto *GV = llvm::dyn_cast_or_null<llvm::GlobalVariable>(Base))
    return GV->isConstant();
  if (llvm::isa<llvm::ConstantPointerNull>(Base) ||
      llvm::isa<llvm::UndefValue>(Base) || llvm::isa<llvm::Function>(Base)) {
    return true;
  }
  return false;
}

std::uint32_t AliasOracle::getClassId(const llvm::Value *Ptr) const {
  if (!Enabled || Data == nullptr)
    return kUnknownClassId;
  return Data->getClassId(Ptr);
}

bool AliasOracle::mayAlias(const llvm::Value *PtrA,
                           const llvm::Value *PtrB) const {
  if (PtrA == nullptr || PtrB == nullptr)
    return false;
  if (isSameStrippedPtr(PtrA, PtrB))
    return true;
  if (!Enabled)
    return false;

  if (AA != nullptr) {
    llvm::MemoryLocation LocA(
        PtrA, llvm::LocationSize::beforeOrAfterPointer(), llvm::AAMDNodes());
    llvm::MemoryLocation LocB(
        PtrB, llvm::LocationSize::beforeOrAfterPointer(), llvm::AAMDNodes());
    if (AA->alias(LocA, LocB) != llvm::AliasResult::NoAlias)
      return true;
    if (PTA == nullptr)
      return false;
  }

  if (PTA != nullptr) {
    if (Data != nullptr) {
      const std::uint32_t CidA = Data->getClassId(PtrA);
      const std::uint32_t CidB = Data->getClassId(PtrB);
      if (CidA != kUnknownClassId && CidB != kUnknownClassId)
        return CidA == CidB;
    }
    return PTA->mayAlias(PtrA, PtrB);
  }
  return false;
}

bool AliasOracle::mayAlias(const llvm::Value *PtrA,
                           const llvm::MemoryLocation &LocA,
                           const llvm::Value *PtrB,
                           const llvm::MemoryLocation &LocB) const {
  if (PtrA == nullptr || PtrB == nullptr)
    return false;
  if (isSameStrippedPtr(PtrA, PtrB))
    return true;
  if (!Enabled)
    return false;

  if (AA != nullptr) {
    if (AA->alias(LocA, LocB) != llvm::AliasResult::NoAlias)
      return true;
    if (PTA == nullptr)
      return false;
  }

  if (PTA != nullptr) {
    if (Data != nullptr) {
      const std::uint32_t CidA = Data->getClassId(PtrA);
      const std::uint32_t CidB = Data->getClassId(PtrB);
      if (CidA != kUnknownClassId && CidB != kUnknownClassId)
        return CidA == CidB;
    }
    return PTA->query(LocA, LocB) != llvm::AliasResult::NoAlias;
  }
  return false;
}

bool AliasOracle::mustAlias(const llvm::Value *PtrA,
                            const llvm::Value *PtrB) const {
  if (PtrA == nullptr || PtrB == nullptr)
    return false;
  if (isSameStrippedPtr(PtrA, PtrB))
    return true;
  if (!Enabled)
    return false;

  if (AA != nullptr) {
    llvm::MemoryLocation LocA(
        PtrA, llvm::LocationSize::beforeOrAfterPointer(), llvm::AAMDNodes());
    llvm::MemoryLocation LocB(
        PtrB, llvm::LocationSize::beforeOrAfterPointer(), llvm::AAMDNodes());
    if (AA->alias(LocA, LocB) == llvm::AliasResult::MustAlias)
      return true;
    if (PTA == nullptr)
      return false;
  }

  if (PTA != nullptr)
    return PTA->mustAlias(PtrA, PtrB);
  return false;
}

bool AliasOracle::mustAlias(const llvm::Value *PtrA,
                            const llvm::MemoryLocation &LocA,
                            const llvm::Value *PtrB,
                            const llvm::MemoryLocation &LocB) const {
  if (PtrA == nullptr || PtrB == nullptr)
    return false;
  if (isSameStrippedPtr(PtrA, PtrB))
    return true;
  if (!Enabled)
    return false;

  if (AA != nullptr) {
    if (AA->alias(LocA, LocB) == llvm::AliasResult::MustAlias)
      return true;
    if (PTA == nullptr)
      return false;
  }

  if (PTA != nullptr)
    return PTA->query(LocA, LocB) == llvm::AliasResult::MustAlias;
  return false;
}

bool AliasOracle::mayCallModify(const llvm::CallBase *Call,
                                const llvm::Value *Ptr,
                                const llvm::MemoryLocation &Loc) const {
  if (Call == nullptr || Ptr == nullptr)
    return false;
  if (isImmutableMemory(Ptr))
    return false;

  if (AA != nullptr) {
    if (llvm::isModSet(AA->getModRefInfo(Call, Loc)))
      return true;
    if (PTA == nullptr)
      return false;
  }

  if (!Enabled || PTA == nullptr)
    return Call->mayWriteToMemory();

  if (!Call->mayWriteToMemory())
    return false;

  if (const auto *MI = llvm::dyn_cast<llvm::MemIntrinsic>(Call))
    return mayAlias(MI->getRawDest(), Ptr);

  if (Data != nullptr && Data->Mod != nullptr) {
    const auto Callees =
        resolveCalleesForInst(const_cast<llvm::CallBase *>(Call), PTA);
    if (!Callees.empty()) {
      bool AllDefined = true;
      for (const llvm::Function *Callee : Callees) {
        if (Callee == nullptr || Callee->isDeclaration() || Callee->empty()) {
          AllDefined = false;
          break;
        }
      }
      if (AllDefined) {
        Data->ensureModSummary();
        bool AnyUnknown = false;
        const std::uint32_t PtrCid = Data->getClassId(Ptr);
        bool Touched = false;
        for (const llvm::Function *Callee : Callees) {
          auto SumIt = Data->ModSummaries.find(Callee);
          if (SumIt == Data->ModSummaries.end()) {
            AnyUnknown = true;
            break;
          }
          const auto &Summary = SumIt->second;
          if (Summary.ModUnknown) {
            AnyUnknown = true;
            break;
          }
          if (Summary.isPure())
            continue;
          if (PtrCid == kUnknownClassId) {
            return true;
          }
          if (Summary.ModClasses.count(PtrCid) != 0) {
            Touched = true;
            break;
          }
          for (const llvm::Value *MPtr : Summary.ModPtrs) {
            if (mayAlias(MPtr, Ptr)) {
              Touched = true;
              break;
            }
          }
          if (Touched)
            break;
        }
        if (Touched)
          return true;
        if (!AnyUnknown)
          return false;
      }
    }
  }

  if (Call->onlyAccessesArgMemory()) {
    for (unsigned Idx = 0; Idx < Call->arg_size(); ++Idx) {
      const llvm::Value *ArgOp = Call->getArgOperand(Idx);
      if (ArgOp == nullptr || !ArgOp->getType()->isPointerTy())
        continue;
      if (Call->doesNotAccessMemory(Idx) || Call->onlyReadsMemory(Idx))
        continue;
      if (mayAlias(ArgOp, Ptr))
        return true;
    }
    return false;
  }

  for (unsigned Idx = 0; Idx < Call->arg_size(); ++Idx) {
    const llvm::Value *ArgOp = Call->getArgOperand(Idx);
    if (ArgOp == nullptr || !ArgOp->getType()->isPointerTy())
      continue;
    if (mayAlias(ArgOp, Ptr))
      return true;
  }

  const llvm::Value *Base = llvm::getUnderlyingObject(Ptr);
  if (const auto *AI = llvm::dyn_cast_or_null<llvm::AllocaInst>(Base)) {
    if (Data != nullptr && !Data->isCapturedAlloca(AI))
      return false;
  }

  return true;
}

bool AliasOracle::mayCallModify(const llvm::CallBase *Call,
                                const llvm::Value *Ptr) const {
  llvm::MemoryLocation Loc(
      Ptr, llvm::LocationSize::beforeOrAfterPointer(), llvm::AAMDNodes());
  return mayCallModify(Call, Ptr, Loc);
}

std::vector<llvm::Function *>
AliasOracle::getCalleesOfCallAt(llvm::Instruction *Inst) const {
  return resolveCalleesForInst(Inst, Enabled ? PTA : nullptr);
}

std::shared_ptr<lotus::AliasAnalysisWrapper>
getOrCreateSharedDyckAA(llvm::Module *M) {
  return getOrCreateSharedCacheEntry(M).PTA;
}

bool isValidAASpec(llvm::StringRef AASpec) {
  if (isDisabledSpec(AASpec))
    return true;
  const std::string Lower = normalizeSpec(AASpec);
  const auto A =
      lotus::parseAAConfigFromString(Lower, lotus::AAConfig::DyckAA());
  const auto B =
      lotus::parseAAConfigFromString(Lower, lotus::AAConfig::UnderApprox());
  return A == B;
}

std::shared_ptr<lotus::AliasAnalysisWrapper>
createConfiguredPTA(llvm::Module &M, llvm::StringRef AASpec) {
  if (isDisabledSpec(AASpec))
    return nullptr;
  if (!isValidAASpec(AASpec)) {
    throw std::invalid_argument("unknown APA alias analysis: " + AASpec.str());
  }
  const lotus::AAConfig Config = lotus::parseAAConfigFromString(
      normalizeSpec(AASpec), lotus::AAConfig::DyckAA());
  if (Config == lotus::AAConfig::DyckAA())
    return getOrCreateSharedDyckAA(&M);
  ScopedDisableRecursiveTimer QuietTimer;
  return std::make_shared<lotus::AliasAnalysisWrapper>(M, Config);
}

std::unique_ptr<dataflow::controlflow::LLVMInterCFG>
makeInterCFG(llvm::Module *M, lotus::AliasAnalysisWrapper *PTA) {
  return std::make_unique<dataflow::controlflow::LLVMInterCFG>(
      M, [PTA](llvm::Instruction *Inst) {
        return resolveCalleesForInst(Inst, PTA);
      });
}

std::unique_ptr<dataflow::controlflow::LLVMInterCFG>
makeDefaultInterCFG(llvm::Module *M) {
  auto PTA = getOrCreateSharedDyckAA(M);
  return makeInterCFG(M, PTA.get());
}

} // namespace elimination
