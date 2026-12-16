#include "Dataflow/APA/Analyses/Intra/AvailableExpressions.h"

#include "../SolverKernels.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/Analysis/MemoryLocation.h"
#include "llvm/Analysis/MemorySSA.h"
#include "llvm/Analysis/TargetLibraryInfo.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Instructions.h"

#include <utility>
#include <vector>

namespace elimination {
namespace {

bool isCandidateExpr(const llvm::Instruction *Inst,
                     const llvm::DominatorTree *DT,
                     const llvm::TargetLibraryInfo *TLI) {
  if (Inst == nullptr || Inst->getType()->isVoidTy()) {
    return false;
  }
  if (llvm::isa<llvm::PHINode>(Inst) || llvm::isa<llvm::AllocaInst>(Inst) ||
      Inst->isTerminator()) {
    return false;
  }
  if (auto *Load = llvm::dyn_cast<llvm::LoadInst>(Inst)) {
    return !Load->isVolatile();
  }
  if (Inst->mayHaveSideEffects()) {
    return false;
  }
  return llvm::isSafeToSpeculativelyExecute(Inst, Inst, DT, TLI);
}

ExpressionKey makeKeyWithMSSA(const llvm::Instruction *Inst,
                              llvm::MemorySSA *MSSA) {
  auto Key = makeExpressionKey(Inst);
  if (MSSA == nullptr || Inst == nullptr) {
    return Key;
  }
  if (auto *Load = llvm::dyn_cast<llvm::LoadInst>(Inst)) {
    auto *Walker = MSSA->getWalker();
    auto *Clobber = Walker->getClobberingMemoryAccess(Load);
    Key.MemoryAccess = Clobber;
  }
  return Key;
}

class ElimAvailableExpressionsProblem
    : public LLVMIntraEliminationProblem<AvailableExpressionsFact,
                                         AvailableExpressionsDomain> {
public:
  explicit ElimAvailableExpressionsProblem(
      llvm::Function *F, const AliasOracle &Alias,
      llvm::DominatorTree *DT = nullptr, llvm::TargetLibraryInfo *TLI = nullptr,
      llvm::MemorySSA *MSSA = nullptr)
      : LLVMIntraEliminationProblem<AvailableExpressionsFact,
                                    AvailableExpressionsDomain>(F),
        Alias(Alias), DT(DT), TLI(TLI), MSSA(MSSA) {
    buildUniverseAndTransferCache(F);
  }

  AvailableExpressionsFact
  applyTransfer(const transfer_t &T,
                const AvailableExpressionsFact &In) const override {
    auto It = Transfers.find(T);
    if (It == Transfers.end())
      return In;
    return AvailableExpressionsFact::applyGenKill(In, It->second.Kill,
                                                  It->second.Gen);
  }

  AvailableExpressionsFact initialFact() const override {
    return this->getAbstractDomain().empty();
  }

private:
  AliasOracle Alias;
  llvm::DominatorTree *DT = nullptr;
  llvm::TargetLibraryInfo *TLI = nullptr;
  llvm::MemorySSA *MSSA = nullptr;
  struct TransferInfo {
    AvailableExpressionsFact Gen;
    AvailableExpressionsFact Kill;
  };
  llvm::DenseMap<const llvm::Instruction *, TransferInfo> Transfers;

  void buildUniverseAndTransferCache(llvm::Function *F) {
    if (F == nullptr || F->isDeclaration())
      return;

    auto UniversePtr = this->getAbstractDomain().universe();
    AvailableExpressionsFact AllExprs(UniversePtr);
    AvailableExpressionsFact AllLoads(UniversePtr);
    const AvailableExpressionsFact Empty(UniversePtr);
    std::vector<std::pair<ExpressionKey, std::size_t>> LoadEntries;
    llvm::DenseMap<const llvm::Instruction *, std::size_t> CandIndices;

    for (auto &BB : *F) {
      for (auto &I : BB) {
        if (!isCandidateExpr(&I, DT, TLI))
          continue;
        auto Key = makeKeyWithMSSA(&I, MSSA);
        const std::size_t Idx = AllExprs.internIndex(Key);
        AllExprs.setIndex(Idx);
        CandIndices.try_emplace(&I, Idx);
        if (llvm::isa<llvm::LoadInst>(&I) && !AllLoads.testIndex(Idx)) {
          AllLoads.setIndex(Idx);
          LoadEntries.emplace_back(std::move(Key), Idx);
        }
      }
    }

    this->getAbstractDomain().setUniverse(AllExprs);

    auto *Walker = MSSA != nullptr ? MSSA->getWalker() : nullptr;
    const bool UseClassBuckets =
        (MSSA == nullptr && Alias.isEnabled() && !Alias.usesLLVMAA());
    llvm::DenseMap<std::uint32_t, AvailableExpressionsFact> LoadKillByClass;
    std::vector<std::pair<std::uint32_t, const llvm::Value *>> LoadClassReps;
    AvailableExpressionsFact UnknownClassLoads = Empty;
    std::vector<std::size_t> UnknownLoadIndices;

    if (UseClassBuckets) {
      for (std::size_t E = 0; E < LoadEntries.size(); ++E) {
        const auto *Ptr = getLoadPointerOperand(LoadEntries[E].first);
        if (Ptr == nullptr) {
          UnknownClassLoads.setIndex(LoadEntries[E].second);
          UnknownLoadIndices.push_back(E);
          continue;
        }
        const std::uint32_t Cid = Alias.getClassId(Ptr);
        if (Cid == AliasOracle::kUnknownClassId) {
          UnknownClassLoads.setIndex(LoadEntries[E].second);
          UnknownLoadIndices.push_back(E);
          continue;
        }
        auto It = LoadKillByClass.find(Cid);
        if (It == LoadKillByClass.end()) {
          It = LoadKillByClass.try_emplace(Cid, Empty).first;
          LoadClassReps.emplace_back(Cid, Ptr);
        }
        It->second.setIndex(LoadEntries[E].second);
      }
    }

    for (auto &BB : *F) {
      for (auto &I : BB) {
        const bool KillsMem = killsMemory(&I);
        auto CandIt = CandIndices.find(&I);
        const bool IsCand = CandIt != CandIndices.end();
        if (!KillsMem && !IsCand)
          continue;

        TransferInfo Info{Empty, Empty};
        if (KillsMem) {
          if (MSSA != nullptr) {
            auto *MA = MSSA->getMemoryAccess(&I);
            if (MA == nullptr) {
              Info.Kill = AllLoads;
            } else {
              for (const auto &Entry : LoadEntries) {
                const auto *Ptr = getLoadPointerOperand(Entry.first);
                if (Ptr == nullptr) {
                  Info.Kill.setIndex(Entry.second);
                  continue;
                }
                llvm::MemoryLocation LoadLoc(
                    Ptr, llvm::LocationSize::beforeOrAfterPointer(),
                    Entry.first.AATags);
                if (Walker->getClobberingMemoryAccess(MA, LoadLoc) == MA)
                  Info.Kill.setIndex(Entry.second);
              }
            }
          } else if (!Alias.isEnabled()) {
            Info.Kill = AllLoads;
          } else if (auto *Store = llvm::dyn_cast<llvm::StoreInst>(&I)) {
            auto *StorePtr = Store->getPointerOperand();
            const std::uint32_t Cid =
                UseClassBuckets ? Alias.getClassId(StorePtr)
                                : AliasOracle::kUnknownClassId;
            if (UseClassBuckets && Cid != AliasOracle::kUnknownClassId) {
              if (auto ClassIt = LoadKillByClass.find(Cid);
                  ClassIt != LoadKillByClass.end()) {
                Info.Kill = ClassIt->second;
              }
              if (!UnknownClassLoads.empty())
                Info.Kill.unionWith(UnknownClassLoads);
            } else {
              auto StoreLoc = llvm::MemoryLocation::get(Store);
              for (const auto &Entry : LoadEntries) {
                const auto *Ptr = getLoadPointerOperand(Entry.first);
                if (Ptr == nullptr) {
                  Info.Kill.setIndex(Entry.second);
                  continue;
                }
                llvm::MemoryLocation LoadLoc(
                    Ptr, llvm::LocationSize::beforeOrAfterPointer(),
                    Entry.first.AATags);
                if (Alias.mayAlias(StorePtr, StoreLoc, Ptr, LoadLoc))
                  Info.Kill.setIndex(Entry.second);
              }
            }
          } else if (auto *Call = llvm::dyn_cast<llvm::CallBase>(&I)) {
            if (Call->mayWriteToMemory()) {
              if (UseClassBuckets) {
                for (const auto &Rep : LoadClassReps) {
                  if (Alias.mayCallModify(Call, Rep.second))
                    Info.Kill.unionWith(LoadKillByClass.find(Rep.first)->second);
                }
                for (std::size_t E : UnknownLoadIndices) {
                  const auto *Ptr = getLoadPointerOperand(LoadEntries[E].first);
                  if (Ptr == nullptr) {
                    Info.Kill.setIndex(LoadEntries[E].second);
                    continue;
                  }
                  llvm::MemoryLocation LoadLoc(
                      Ptr, llvm::LocationSize::beforeOrAfterPointer(),
                      LoadEntries[E].first.AATags);
                  if (Alias.mayCallModify(Call, Ptr, LoadLoc))
                    Info.Kill.setIndex(LoadEntries[E].second);
                }
              } else {
                for (const auto &Entry : LoadEntries) {
                  const auto *Ptr = getLoadPointerOperand(Entry.first);
                  if (Ptr == nullptr) {
                    Info.Kill.setIndex(Entry.second);
                    continue;
                  }
                  llvm::MemoryLocation LoadLoc(
                      Ptr, llvm::LocationSize::beforeOrAfterPointer(),
                      Entry.first.AATags);
                  if (Alias.mayCallModify(Call, Ptr, LoadLoc))
                    Info.Kill.setIndex(Entry.second);
                }
              }
            }
          } else {
            Info.Kill = AllLoads;
          }
        }

        if (IsCand)
          Info.Gen.setIndex(CandIt->second);

        Transfers.try_emplace(&I, std::move(Info));
      }
    }
  }

  static bool killsMemory(const llvm::Instruction *Inst) {
    if (Inst == nullptr) {
      return false;
    }
    if (auto *Load = llvm::dyn_cast<llvm::LoadInst>(Inst)) {
      return Load->isVolatile();
    }
    return Inst->mayWriteToMemory();
  }
};

} // namespace

AvailableExpressionsResult
runIntraElimAvailableExpressions(llvm::Function *F, EliminationOptions Opts) {
  return runIntraElimAvailableExpressions(
      F, AliasOracle::defaultDyckAA(F != nullptr ? F->getParent() : nullptr),
      nullptr, nullptr, nullptr, Opts);
}

AvailableExpressionsResult
runIntraElimAvailableExpressions(llvm::Function *F, llvm::AAResults *AA,
                                 EliminationOptions Opts) {
  return runIntraElimAvailableExpressions(F, AA, nullptr, nullptr, Opts);
}

AvailableExpressionsResult runIntraElimAvailableExpressions(
    llvm::Function *F, llvm::AAResults *AA, llvm::DominatorTree *DT,
    llvm::TargetLibraryInfo *TLI, EliminationOptions Opts) {
  return runIntraElimAvailableExpressions(F, AA, DT, TLI, nullptr, Opts);
}

AvailableExpressionsResult runIntraElimAvailableExpressions(
    llvm::Function *F, llvm::AAResults *AA, llvm::DominatorTree *DT,
    llvm::TargetLibraryInfo *TLI, llvm::MemorySSA *MSSA,
    EliminationOptions Opts) {
  return runIntraElimAvailableExpressions(
      F, AliasOracle::resolve(AA, F != nullptr ? F->getParent() : nullptr), DT,
      TLI, MSSA, Opts);
}

AvailableExpressionsResult runIntraElimAvailableExpressions(
    llvm::Function *F, const AliasOracle &Alias, llvm::DominatorTree *DT,
    llvm::TargetLibraryInfo *TLI, llvm::MemorySSA *MSSA,
    EliminationOptions Opts) {
  if (F == nullptr || F->isDeclaration()) {
    return AvailableExpressionsResult{};
  }

  ElimAvailableExpressionsProblem Problem(F, Alias, DT, TLI, MSSA);
  IntraEliminationSolver<LLVMAnalysisTypes<AvailableExpressionsFact,
                                           AvailableExpressionsDomain>>
      Solver(Problem, Opts);
  auto Status = Solver.solve();
  auto Out = Solver.getResults();
  Out.setSolveMetadata(Status, Solver.getDiagnostics());
  return Out;
}

} // namespace elimination
