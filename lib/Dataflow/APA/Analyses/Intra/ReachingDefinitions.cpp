#include "Dataflow/APA/Analyses/Intra/ReachingDefinitions.h"

#include "Dataflow/APA/Baseline/TranslAPA/AtomTranslator.h"
#include "Dataflow/APA/Baseline/TranslAPA/Driver.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/Analysis/MemoryLocation.h"
#include "llvm/Analysis/MemorySSA.h"
#include "llvm/IR/Instructions.h"

#include <utility>
#include <vector>

namespace elimination {
namespace detail {

class ElimReachingDefinitionsProblem
    : public LLVMIntraEliminationProblem<ReachingDefinitionsFact,
                                         ReachingDefinitionsDomain> {
public:
  explicit ElimReachingDefinitionsProblem(llvm::Function *F,
                                          llvm::AAResults *AA = nullptr,
                                          llvm::MemorySSA *MSSA = nullptr)
      : LLVMIntraEliminationProblem<ReachingDefinitionsFact,
                                    ReachingDefinitionsDomain>(F),
        AA(AA), MSSA(MSSA) {
    buildTransferCache(F);
  }

  ReachingDefinitionsFact
  applyTransfer(const transfer_t &T,
                const ReachingDefinitionsFact &In) const override {
    auto It = Transfers.find(T);
    if (It == Transfers.end())
      return In;
    return ReachingDefinitionsFact::applyGenKill(In, It->second.Kill,
                                                 It->second.Gen);
  }

  ReachingDefinitionsFact initialFact() const override { return InitFact; }

  ReachingDefinitionsResult solve(const EliminationOptions &Opts) const {
    const bool FastConstruction =
        Opts.EnableFastRDConstruction &&
        Opts.Method == EliminationMethod::StateElimination &&
        Opts.Ordering == OrderingPolicy::HybridNoStar;
    IntraEliminationSolver<
        LLVMAnalysisTypes<ReachingDefinitionsFact, ReachingDefinitionsDomain>>
        Solver(*this, Opts, FastConstruction);
    auto Status = Solver.solve();
    auto Out = Solver.getResults();
    Out.setSolveMetadata(Status, Solver.getDiagnostics());
    return Out;
  }

private:
  llvm::AAResults *AA = nullptr;
  llvm::MemorySSA *MSSA = nullptr;
  struct TransferInfo {
    ReachingDefinitionsFact Gen;
    ReachingDefinitionsFact Kill;
  };
  llvm::DenseMap<const llvm::Instruction *, TransferInfo> Transfers;
  ReachingDefinitionsFact InitFact;

  void buildTransferCache(llvm::Function *F) {
    const auto Empty = this->bottom();
    InitFact = Empty;
    if (F == nullptr || F->isDeclaration())
      return;

    for (auto &Arg : F->args())
      InitFact.insert(&Arg);

    ReachingDefinitionsFact AllStores = Empty;
    std::vector<std::pair<const llvm::StoreInst *, std::size_t>> StoreFacts;
    std::vector<std::pair<llvm::Instruction *, std::size_t>> NonVoidInsts;
    llvm::DenseMap<const llvm::Instruction *, std::size_t> StoreIndices;

    for (auto &BB : *F) {
      for (auto &I : BB) {
        const bool IsStore = llvm::isa<llvm::StoreInst>(&I);
        const bool IsNonVoid = !I.getType()->isVoidTy();
        if (IsStore || IsNonVoid) {
          const std::size_t Idx = AllStores.internIndex(&I);
          if (IsStore) {
            AllStores.setIndex(Idx);
            StoreFacts.emplace_back(llvm::cast<llvm::StoreInst>(&I), Idx);
            StoreIndices.try_emplace(&I, Idx);
          }
          if (IsNonVoid)
            NonVoidInsts.emplace_back(&I, Idx);
        }
      }
    }

    auto *Walker = MSSA != nullptr ? MSSA->getWalker() : nullptr;

    for (auto &BB : *F) {
      for (auto &I : BB) {
        const bool IsStore = llvm::isa<llvm::StoreInst>(&I);
        const auto *Call = !IsStore ? llvm::dyn_cast<llvm::CallBase>(&I) : nullptr;
        const bool WritesMem =
            IsStore || (Call != nullptr && Call->mayWriteToMemory());
        const bool IsNonVoid = !I.getType()->isVoidTy();
        if (!WritesMem && !IsNonVoid)
          continue;

        TransferInfo Info{Empty, Empty};
        if (IsStore) {
          Info.Gen.setIndex(StoreIndices.lookup(&I));
        } else if (IsNonVoid) {
          Info.Gen.setIndex(Info.Gen.internIndex(&I));
        }

        if (WritesMem) {
          if (MSSA != nullptr) {
            auto *MA = MSSA->getMemoryAccess(&I);
            if (MA == nullptr) {
              Info.Kill = AllStores;
            } else {
              for (const auto &Entry : StoreFacts) {
                auto DefLoc = llvm::MemoryLocation::get(Entry.first);
                if (Walker->getClobberingMemoryAccess(MA, DefLoc) == MA)
                  Info.Kill.setIndex(Entry.second);
              }
            }
          } else if (AA == nullptr) {
            Info.Kill = AllStores;
          } else if (IsStore) {
            auto StoreLoc =
                llvm::MemoryLocation::get(llvm::cast<llvm::StoreInst>(&I));
            for (const auto &Entry : StoreFacts) {
              auto DefLoc = llvm::MemoryLocation::get(Entry.first);
              if (AA->alias(StoreLoc, DefLoc) != llvm::AliasResult::NoAlias)
                Info.Kill.setIndex(Entry.second);
            }
          } else {
            for (const auto &Entry : StoreFacts) {
              auto DefLoc = llvm::MemoryLocation::get(Entry.first);
              if (llvm::isModSet(AA->getModRefInfo(Call, DefLoc)))
                Info.Kill.setIndex(Entry.second);
            }
          }
        }

        Transfers.try_emplace(&I, std::move(Info));
      }
    }
  }
};

} // namespace detail

ReachingDefinitionsResult
runIntraElimReachingDefinitions(llvm::Function *F, EliminationOptions Opts) {
  return runIntraElimReachingDefinitions(F, nullptr, Opts);
}

ReachingDefinitionsResult
runIntraElimReachingDefinitions(llvm::Function *F, llvm::AAResults *AA,
                                EliminationOptions Opts) {
  return runIntraElimReachingDefinitions(F, AA, nullptr, Opts);
}

ReachingDefinitionsResult
runIntraElimReachingDefinitions(llvm::Function *F, llvm::AAResults *AA,
                                llvm::MemorySSA *MSSA,
                                EliminationOptions Opts) {
  if (F == nullptr || F->isDeclaration()) {
    return ReachingDefinitionsResult{};
  }

  return detail::ElimReachingDefinitionsProblem(F, AA, MSSA).solve(Opts);
}

ReachingDefinitionsResult
runIntraTranslApaReachingDefinitions(llvm::Function *F, llvm::AAResults *AA,
                                     EliminationOptions Opts) {
  if (F == nullptr || F->isDeclaration()) {
    return ReachingDefinitionsResult{};
  }

  // Composition (EAN/Greedy ⊕ TranslAPA): those post-passes rewrite
  // Results.ExprTo(N) to the optimized DAG in place. Enabling InterpMemo makes
  // the solver's post-pass (and the base materialization) skip their generic
  // eval, since we fill IN by folding the (now optimized) DAG ourselves. Without
  // this the run would waste — and possibly time out on — a full generic
  // interpretation of the graph we are about to fold instead. This is what turns
  // "--ean --interp=translapa" into a genuine measurement of folding the
  // EAN-reduced DAG. The EAN/Greedy normalization time is already accumulated in
  // norm_time_us by the post-pass; we add the mechanical extraction below.
  if (Opts.EnableEAN || Opts.EnableGreedy) {
    Opts.InterpMemo = true;
  }

  detail::ElimReachingDefinitionsProblem Problem(F, AA, nullptr);
  IntraEliminationSolver<
      LLVMAnalysisTypes<ReachingDefinitionsFact, ReachingDefinitionsDomain>>
      Solver(Problem, Opts);
  auto Status = Solver.solve();
  auto Out = Solver.getResults();
  auto Diag = Solver.getDiagnostics();

  // The finite fact universe: every value the transfer can put in a fact set —
  // function arguments (initial fact), store instructions, and non-void
  // instructions (see applyTransfer above).
  std::vector<const llvm::Value *> Universe;
  for (auto &Arg : F->args()) {
    Universe.push_back(&Arg);
  }
  for (auto &BB : *F) {
    for (auto &I : BB) {
      if (llvm::isa<llvm::StoreInst>(&I)) {
        Universe.push_back(&I);
      } else if (!I.getType()->isVoidTy()) {
        Universe.push_back(&I);
      }
    }
  }

  translapa::GenKillAtomTranslator<llvm::Instruction *, ReachingDefinitionsFact>
      Tr(std::move(Universe),
         [&Problem](const llvm::Instruction *const &T,
                    const ReachingDefinitionsFact &In) {
           return Problem.applyTransfer(const_cast<llvm::Instruction *>(T), In);
         },
         /*Separable=*/true);

  auto TT =
      translapa::foldFillGenKillTimed<LLVMAnalysisTypes<
          ReachingDefinitionsFact, ReachingDefinitionsDomain>>(Problem, Out, Tr);
  // Extraction is the one-time IDA->APA translation cost (paper's construction);
  // the closed-form fold is the per-query evaluation cost. Under EAN/Greedy the
  // post-pass has already put its saturation time into norm_time_us, so we add
  // (not overwrite) the extraction to report total construction = EAN + extract.
  Diag.norm_time_us += TT.extract_us;
  Diag.interp_time_us = TT.fold_us;
  Out.setSolveMetadata(Status, Diag);
  return Out;
}

} // namespace elimination
