#include "Dataflow/APA/Analyses/Intra/AvailableExpressions.h"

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
      llvm::Function *F, llvm::AAResults *AA = nullptr,
      llvm::DominatorTree *DT = nullptr, llvm::TargetLibraryInfo *TLI = nullptr,
      llvm::MemorySSA *MSSA = nullptr)
      : LLVMIntraEliminationProblem<AvailableExpressionsFact,
                                    AvailableExpressionsDomain>(F),
        AA(AA), DT(DT), TLI(TLI), MSSA(MSSA) {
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
  llvm::AAResults *AA = nullptr;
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
          } else if (AA == nullptr) {
            Info.Kill = AllLoads;
          } else if (auto *Store = llvm::dyn_cast<llvm::StoreInst>(&I)) {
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
              if (AA->alias(StoreLoc, LoadLoc) != llvm::AliasResult::NoAlias)
                Info.Kill.setIndex(Entry.second);
            }
          } else if (auto *Call = llvm::dyn_cast<llvm::CallBase>(&I)) {
            if (Call->mayWriteToMemory()) {
              for (const auto &Entry : LoadEntries) {
                const auto *Ptr = getLoadPointerOperand(Entry.first);
                if (Ptr == nullptr) {
                  Info.Kill.setIndex(Entry.second);
                  continue;
                }
                llvm::MemoryLocation LoadLoc(
                    Ptr, llvm::LocationSize::beforeOrAfterPointer(),
                    Entry.first.AATags);
                if (llvm::isModSet(AA->getModRefInfo(Call, LoadLoc)))
                  Info.Kill.setIndex(Entry.second);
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
  return runIntraElimAvailableExpressions(F, nullptr, Opts);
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
  if (F == nullptr || F->isDeclaration()) {
    return AvailableExpressionsResult{};
  }

  ElimAvailableExpressionsProblem Problem(F, AA, DT, TLI, MSSA);
  IntraEliminationSolver<LLVMAnalysisTypes<AvailableExpressionsFact,
                                           AvailableExpressionsDomain>>
      Solver(Problem, Opts);
  auto Status = Solver.solve();
  auto Out = Solver.getResults();
  Out.setSolveMetadata(Status, Solver.getDiagnostics());
  return Out;
}

} // namespace elimination
