#include "AliasHelpers.h"

#include "Alias/Infrastructure/AliasAnalysisWrapper/AliasAnalysisWrapper.h"

#include <algorithm>
#include <deque>
#include <iterator>
#include <utility>

#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/ValueHandle.h>

namespace mono {
namespace detail {

std::vector<llvm::Function *>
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

namespace {
// ============================================================================
// Sound thread-local DyckAA module cache
// ============================================================================

void mixFingerprintWord(uint64_t &H, uint64_t V) {
  V += 0x9e3779b97f4a7c15ULL;
  V = (V ^ (V >> 30)) * 0xbf58476d1ce4e5b9ULL;
  V = (V ^ (V >> 27)) * 0x94d049bb133111ebULL;
  V ^= (V >> 31);
  H ^= V + 0x9e3779b97f4a7c15ULL + (H << 6) + (H >> 2);
}

uint64_t computeFunctionFingerprint(const llvm::Function &F) {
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

bool isSmallModuleForFullFingerprint(const llvm::Module *M) {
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

uint64_t computeModuleFingerprint(const llvm::Module *M) {
  uint64_t H = reinterpret_cast<uintptr_t>(M);
  size_t GlobalCount = 0;
  for (const auto &GV : M->globals()) {
    mixFingerprintWord(H, reinterpret_cast<uintptr_t>(&GV));
    mixFingerprintWord(H, reinterpret_cast<uintptr_t>(GV.getType()));
    mixFingerprintWord(H, reinterpret_cast<uintptr_t>(GV.hasInitializer()
                                                          ? GV.getInitializer()
                                                          : nullptr));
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
} // namespace

void AliasMemoizer::reset(lotus::AliasAnalysisWrapper *NewAA) {
  AA = NewAA;
  HaveAA = (AA != nullptr && AA->isInitialized());
  UsesDyckEquiv =
      HaveAA && AA->getConfig().impl == lotus::AAConfig::Implementation::DyckAA;
  NextEquivClassId = 0;
  StrippedCache.clear();
  QueryCache.clear();
  EquivClassMap.clear();
  TempAliasSet.clear();
}

uint32_t AliasMemoizer::getDyckEquivClassId(const llvm::Value *StrippedPtr) {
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

llvm::AliasResult AliasMemoizer::queryStrippedCached(const llvm::Value *B1,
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
    return C1 == C2 ? llvm::AliasResult::MayAlias : llvm::AliasResult::NoAlias;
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

SharedAliasState::SharedAliasState(
    std::unique_ptr<lotus::AliasAnalysisWrapper> W)
    : Wrapper(std::move(W)), Memo(Wrapper.get()) {}
SharedAliasState::~SharedAliasState() = default;

std::shared_ptr<SharedAliasState>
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
  const llvm::Function *CurBackF = M->empty() ? nullptr : &*std::prev(M->end());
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

std::shared_ptr<lotus::AliasAnalysisWrapper>
getOrCreateSharedDyckAA(llvm::Function *F) {
  auto S = getOrCreateSharedDyckAAState(F);
  if (!S) {
    return nullptr;
  }
  return std::shared_ptr<lotus::AliasAnalysisWrapper>(S, S->Wrapper.get());
}

} // namespace detail
} // namespace mono
