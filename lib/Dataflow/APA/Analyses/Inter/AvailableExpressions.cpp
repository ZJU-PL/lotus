#include "Dataflow/APA/Analyses/Inter/AvailableExpressions.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/Analysis/MemoryLocation.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Module.h"

#include "Dataflow/APA/LLVM/AliasSupport.h"
#include "Dataflow/APA/LLVM/InterProblem.h"
#include "Dataflow/APA/Solver/Inter/ExpandedSolver.h"

#include <memory>
#include <utility>
#include <vector>

namespace elimination {
namespace {

struct InterAvailableExpressionsAnalysisTypes {
  using n_t = llvm::Instruction *;
  using fact_t = AvailableExpressionsFact;
  using transfer_t = llvm::Instruction *;
  using f_t = llvm::Function *;
  using i_t = dataflow::controlflow::InterCFG;
  using abstract_domain_t = AvailableExpressionsDomain;
};

bool isCandidateExpression(const llvm::Instruction *Inst) {
  if (Inst == nullptr || Inst->getType()->isVoidTy() ||
      llvm::isa<llvm::PHINode>(Inst) || llvm::isa<llvm::AllocaInst>(Inst) ||
      Inst->isTerminator()) {
    return false;
  }
  if (auto *Load = llvm::dyn_cast<llvm::LoadInst>(Inst))
    return !Load->isVolatile();
  return !Inst->mayHaveSideEffects() &&
         llvm::isSafeToSpeculativelyExecute(Inst);
}

class InterAvailableExpressionsProblem final
    : public LLVMInterEliminationProblem<
          InterAvailableExpressionsAnalysisTypes> {
public:
  InterAvailableExpressionsProblem(llvm::Function *Entry,
                                   const AliasOracle &Alias,
                                   const dataflow::controlflow::InterCFG *ICF)
      : LLVMInterEliminationProblem<InterAvailableExpressionsAnalysisTypes>(
            std::vector<llvm::Function *>{Entry}, ICF),
        Alias(Alias) {
    buildTransferCache(Entry != nullptr ? Entry->getParent() : nullptr);
  }

  fact_t normalFlow(n_t Inst, const fact_t &In) override {
    auto It = Transfers.find(Inst);
    if (It == Transfers.end())
      return In;
    return fact_t::applyGenKill(In, It->second.Kill, It->second.Gen);
  }

  fact_t callFlow(n_t, f_t, const fact_t &In) override { return In; }

  fact_t returnFlow(n_t CallSite, f_t, n_t, n_t, const fact_t &In) override {
    return normalFlow(CallSite, In);
  }

  fact_t returnFlowWithCallerFact(n_t CallSite, f_t, n_t, n_t,
                                  const fact_t &CalleeExit,
                                  const fact_t &) override {
    return normalFlow(CallSite, CalleeExit);
  }

  fact_t callToRetFlow(n_t CallSite, n_t, const std::vector<f_t> &,
                       const fact_t &In) override {
    auto It = CallKillTransfers.find(CallSite);
    if (It == CallKillTransfers.end())
      return In;
    return fact_t::applyGenKill(In, It->second, EmptyFact);
  }

  std::unordered_map<n_t, fact_t> initialSeeds() override {
    std::unordered_map<n_t, fact_t> Seeds;
    auto *Entry = getEntryPoints().empty() ? nullptr : getEntryPoints().front();
    if (Entry != nullptr && !Entry->empty()) {
      Seeds[&Entry->getEntryBlock().front()] =
          this->getAbstractDomain().empty();
    }
    return Seeds;
  }

private:
  AliasOracle Alias;
  fact_t EmptyFact;
  struct TransferInfo {
    fact_t Gen;
    fact_t Kill;
  };

  llvm::DenseMap<n_t, TransferInfo> Transfers;
  llvm::DenseMap<n_t, fact_t> CallKillTransfers;

  void buildTransferCache(llvm::Module *M) {
    if (M == nullptr)
      return;
    auto UniversePtr = this->getAbstractDomain().universe();
    fact_t Universe(UniversePtr);
    fact_t AllLoads(UniversePtr);
    const fact_t Empty(UniversePtr);
    EmptyFact = Empty;

    std::vector<std::pair<ExpressionKey, std::size_t>> LoadEntries;
    llvm::DenseMap<const llvm::Instruction *, std::size_t> CandIndices;
    for (auto &F : *M) {
      if (F.isDeclaration())
        continue;
      for (auto &BB : F) {
        for (auto &I : BB) {
          if (!isCandidateExpression(&I))
            continue;
          auto Key = makeExpressionKey(&I);
          const std::size_t Idx = Universe.internIndex(Key);
          Universe.setIndex(Idx);
          CandIndices.try_emplace(&I, Idx);
          if (llvm::isa<llvm::LoadInst>(&I) && !AllLoads.testIndex(Idx)) {
            AllLoads.setIndex(Idx);
            LoadEntries.emplace_back(std::move(Key), Idx);
          }
        }
      }
    }
    this->getAbstractDomain().setUniverse(Universe);

    const bool UseClassBuckets = (Alias.isEnabled() && !Alias.usesLLVMAA());
    llvm::DenseMap<std::uint32_t, fact_t> LoadKillByClass;
    std::vector<std::pair<std::uint32_t, const llvm::Value *>> LoadClassReps;
    fact_t UnknownClassLoads = Empty;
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

    auto ComputeCallKill = [&](const llvm::CallBase *Call) -> fact_t {
      if (Call == nullptr || !Call->mayWriteToMemory())
        return Empty;
      if (!Alias.isEnabled())
        return AllLoads;
      fact_t Kill = Empty;
      if (UseClassBuckets) {
        for (const auto &Rep : LoadClassReps) {
          if (Alias.mayCallModify(Call, Rep.second))
            Kill.unionWith(LoadKillByClass.find(Rep.first)->second);
        }
        for (std::size_t E : UnknownLoadIndices) {
          const auto *Ptr = getLoadPointerOperand(LoadEntries[E].first);
          if (Ptr == nullptr) {
            Kill.setIndex(LoadEntries[E].second);
            continue;
          }
          llvm::MemoryLocation LoadLoc(
              Ptr, llvm::LocationSize::beforeOrAfterPointer(),
              LoadEntries[E].first.AATags);
          if (Alias.mayCallModify(Call, Ptr, LoadLoc))
            Kill.setIndex(LoadEntries[E].second);
        }
      } else {
        for (const auto &Entry : LoadEntries) {
          const auto *Ptr = getLoadPointerOperand(Entry.first);
          if (Ptr == nullptr) {
            Kill.setIndex(Entry.second);
            continue;
          }
          llvm::MemoryLocation LoadLoc(
              Ptr, llvm::LocationSize::beforeOrAfterPointer(),
              Entry.first.AATags);
          if (Alias.mayCallModify(Call, Ptr, LoadLoc))
            Kill.setIndex(Entry.second);
        }
      }
      return Kill;
    };

    for (auto &F : *M) {
      if (F.isDeclaration())
        continue;
      for (auto &BB : F) {
        for (auto &I : BB) {
          if (const auto *Call = llvm::dyn_cast<llvm::CallBase>(&I)) {
            if (!Call->mayWriteToMemory())
              continue;
            if (llvm::isa<llvm::MemIntrinsic>(Call)) {
              fact_t Kill = ComputeCallKill(Call);
              if (!Kill.empty())
                Transfers.try_emplace(&I, TransferInfo{Empty, std::move(Kill)});
            } else {
              fact_t Kill = ComputeCallKill(Call);
              if (!Kill.empty())
                CallKillTransfers.try_emplace(&I, std::move(Kill));
            }
            continue;
          }

          const bool KillsMemory =
              (llvm::isa<llvm::LoadInst>(I) &&
               llvm::cast<llvm::LoadInst>(I).isVolatile()) ||
              I.mayWriteToMemory();
          auto CandIt = CandIndices.find(&I);
          const bool IsCand = CandIt != CandIndices.end();
          if (!KillsMemory && !IsCand)
            continue;
          TransferInfo Transfer{Empty, Empty};
          if (KillsMemory) {
            if (!Alias.isEnabled()) {
              Transfer.Kill = AllLoads;
            } else if (auto *Store = llvm::dyn_cast<llvm::StoreInst>(&I)) {
              auto *StorePtr = Store->getPointerOperand();
              const std::uint32_t Cid =
                  UseClassBuckets ? Alias.getClassId(StorePtr)
                                  : AliasOracle::kUnknownClassId;
              if (UseClassBuckets && Cid != AliasOracle::kUnknownClassId) {
                if (auto ClassIt = LoadKillByClass.find(Cid);
                    ClassIt != LoadKillByClass.end()) {
                  Transfer.Kill = ClassIt->second;
                }
                if (!UnknownClassLoads.empty())
                  Transfer.Kill.unionWith(UnknownClassLoads);
              } else {
                auto StoreLoc = llvm::MemoryLocation::get(Store);
                for (const auto &Entry : LoadEntries) {
                  const auto *Ptr = getLoadPointerOperand(Entry.first);
                  if (Ptr == nullptr) {
                    Transfer.Kill.setIndex(Entry.second);
                    continue;
                  }
                  llvm::MemoryLocation LoadLoc(
                      Ptr, llvm::LocationSize::beforeOrAfterPointer(),
                      Entry.first.AATags);
                  if (Alias.mayAlias(StorePtr, StoreLoc, Ptr, LoadLoc))
                    Transfer.Kill.setIndex(Entry.second);
                }
              }
            } else {
              Transfer.Kill = AllLoads;
            }
          }
          if (IsCand)
            Transfer.Gen.setIndex(CandIt->second);
          Transfers.try_emplace(&I, std::move(Transfer));
        }
      }
    }
  }
};

} // namespace

InterAvailableExpressionsResult runInterElimAvailableExpressions(
    llvm::Function *Entry, const dataflow::controlflow::InterCFG *ICF,
    EliminationOptions Options) {
  return runInterElimAvailableExpressions(
      Entry,
      AliasOracle::defaultDyckAA(Entry != nullptr ? Entry->getParent() : nullptr),
      ICF, std::move(Options));
}

InterAvailableExpressionsResult runInterElimAvailableExpressions(
    llvm::Function *Entry, llvm::AAResults *AA,
    const dataflow::controlflow::InterCFG *ICF, EliminationOptions Options) {
  return runInterElimAvailableExpressions(
      Entry,
      AliasOracle::resolve(AA, Entry != nullptr ? Entry->getParent() : nullptr),
      ICF, std::move(Options));
}

InterAvailableExpressionsResult runInterElimAvailableExpressions(
    llvm::Function *Entry, const AliasOracle &Alias,
    const dataflow::controlflow::InterCFG *ICF, EliminationOptions Options) {
  InterAvailableExpressionsResult Out;
  if (Entry == nullptr || Entry->isDeclaration())
    return Out;
  std::unique_ptr<dataflow::controlflow::LLVMInterCFG> OwnedICF;
  if (ICF == nullptr) {
    OwnedICF = (Alias.usesWrapper() || !Alias.isEnabled())
                   ? makeInterCFG(Entry->getParent(), Alias.wrapper())
                   : makeDefaultInterCFG(Entry->getParent());
    ICF = OwnedICF.get();
  }
  InterAvailableExpressionsProblem Problem(Entry, Alias, ICF);
  InterEliminationSolver<InterAvailableExpressionsAnalysisTypes,
                         kDefaultInterElimAvailableExpressionsCallStringLength>
      Solver(Problem, Options);
  auto Status = Solver.solve();
  if (const auto *Result = Solver.getResults())
    Out = *Result;
  Out.setSolveStatus(Status);
  return Out;
}

InterAvailableExpressionsResult runInterSummaryElimAvailableExpressions(
    llvm::Function *Entry, const dataflow::controlflow::InterCFG *ICF,
    PathSummaryEquationOptions Options) {
  return runInterSummaryElimAvailableExpressions(
      Entry,
      AliasOracle::defaultDyckAA(Entry != nullptr ? Entry->getParent() : nullptr),
      ICF, std::move(Options));
}

InterAvailableExpressionsResult runInterSummaryElimAvailableExpressions(
    llvm::Function *Entry, llvm::AAResults *AA,
    const dataflow::controlflow::InterCFG *ICF,
    PathSummaryEquationOptions Options) {
  return runInterSummaryElimAvailableExpressions(
      Entry,
      AliasOracle::resolve(AA, Entry != nullptr ? Entry->getParent() : nullptr),
      ICF, std::move(Options));
}

InterAvailableExpressionsResult runInterSummaryElimAvailableExpressions(
    llvm::Function *Entry, const AliasOracle &Alias,
    const dataflow::controlflow::InterCFG *ICF,
    PathSummaryEquationOptions Options) {
  InterAvailableExpressionsResult Out;
  if (Entry == nullptr || Entry->isDeclaration())
    return Out;
  std::unique_ptr<dataflow::controlflow::LLVMInterCFG> OwnedICF;
  if (ICF == nullptr) {
    OwnedICF = (Alias.usesWrapper() || !Alias.isEnabled())
                   ? makeInterCFG(Entry->getParent(), Alias.wrapper())
                   : makeDefaultInterCFG(Entry->getParent());
    ICF = OwnedICF.get();
  }
  InterAvailableExpressionsProblem Problem(Entry, Alias, ICF);
  ForwardInterSummarySolver<
      InterAvailableExpressionsAnalysisTypes,
      kDefaultInterElimAvailableExpressionsCallStringLength>
      Solver(Problem, Options);
  auto Status = Solver.solve();
  if (const auto *Result = Solver.getResults())
    Out = *Result;
  Out.setSolveStatus(Status);
  Out.setSummarySolveDiagnostics(Solver.resultDiagnostics());
  return Out;
}

} // namespace elimination
