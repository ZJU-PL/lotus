#include "Dataflow/APA/Analyses/Inter/ReachingDefinitions.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/Analysis/MemoryLocation.h"
#include "llvm/Analysis/MemorySSA.h"
#include "llvm/IR/Instructions.h"

#include "Dataflow/APA/Analyses/Inter/FlowHelpers.h"
#include "Dataflow/APA/LLVM/AliasSupport.h"
#include "Dataflow/APA/LLVM/InterProblem.h"
#include "Dataflow/APA/Solver/Inter/ExpandedSolver.h"

#include <memory>
#include <utility>
#include <vector>

namespace elimination {
namespace {

struct InterReachingDefinitionsAnalysisTypes {
  using n_t = llvm::Instruction *;
  using fact_t = ReachingDefinitionsFact;
  using transfer_t = llvm::Instruction *;
  using f_t = llvm::Function *;
  using i_t = dataflow::controlflow::InterCFG;
  using abstract_domain_t = ReachingDefinitionsDomain;
};

class InterElimReachingDefinitionsProblem
    : public LLVMInterEliminationProblem<
          InterReachingDefinitionsAnalysisTypes> {
public:
  explicit InterElimReachingDefinitionsProblem(
      llvm::Function *Entry, const AliasOracle &Alias,
      llvm::MemorySSA *MSSA = nullptr,
      const dataflow::controlflow::InterCFG *ICF = nullptr)
      : LLVMInterEliminationProblem<InterReachingDefinitionsAnalysisTypes>(
            std::vector<llvm::Function *>{Entry}, ICF),
        Alias(Alias), MSSA(MSSA) {
    buildTransferCache(Entry != nullptr ? Entry->getParent() : nullptr);
  }

  fact_t normalFlow(n_t Inst, const fact_t &In) override {
    auto It = Transfers.find(Inst);
    if (It == Transfers.end())
      return In;
    return fact_t::applyGenKill(In, It->second.Kill, It->second.Gen);
  }

  fact_t callFlow(n_t /*CallSite*/, f_t Callee, const fact_t &In) override {
    fact_t Out = retainGlobalsAndStores(In);
    if (Callee == nullptr)
      return Out;
    auto ArgIt = CalleeArgs.find(Callee);
    if (ArgIt != CalleeArgs.end())
      Out.unionWith(ArgIt->second);
    else {
      for (auto &Arg : Callee->args())
        Out.insert(&Arg);
    }
    return Out;
  }

  fact_t returnFlow(n_t CallSite, f_t /*Callee*/, n_t ExitStmt,
                    n_t /*RetSite*/, const fact_t &In) override {
    fact_t Out = retainGlobalsAndStores(In);

    auto *Ret = llvm::dyn_cast_or_null<llvm::ReturnInst>(ExitStmt);
    auto *Call = llvm::dyn_cast_or_null<llvm::CallBase>(CallSite);
    if (!llvm_inter::hasConcreteReturnValue(Call, Ret))
      return Out;

    if (auto IdxIt = CallIndices.find(CallSite);
        IdxIt != CallIndices.end() && Out.universe() == AllStores.universe()) {
      Out.setIndex(IdxIt->second);
    } else {
      Out.insert(CallSite);
    }
    return Out;
  }

  fact_t callToRetFlow(n_t CallSite, n_t /*RetSite*/,
                       const std::vector<f_t> & /*Callees*/,
                       const fact_t &In) override {
    return normalFlow(CallSite, In);
  }

  std::unordered_map<n_t, fact_t> initialSeeds() override {
    std::unordered_map<n_t, fact_t> Seeds;
    auto *Entry = getEntryPoints().empty() ? nullptr : getEntryPoints().front();
    if (Entry == nullptr || Entry->empty()) {
      return Seeds;
    }

    fact_t Init = this->bottom();
    for (auto &Arg : Entry->args()) {
      Init.insert(&Arg);
    }
    Seeds[&*Entry->getEntryBlock().begin()] = std::move(Init);
    return Seeds;
  }

private:
  AliasOracle Alias;
  llvm::MemorySSA *MSSA = nullptr;
  struct TransferInfo {
    fact_t Gen;
    fact_t Kill;
  };
  llvm::DenseMap<n_t, TransferInfo> Transfers;
  llvm::DenseMap<f_t, fact_t> CalleeArgs;
  llvm::DenseMap<n_t, std::size_t> CallIndices;
  fact_t AllStores;
  mutable fact_t RetainMask;
  mutable std::size_t SyncedUniverseCount = 0;

  void syncRetainMask() const {
    const auto U = RetainMask.universe();
    const std::size_t CurSize = U->size();
    if (SyncedUniverseCount == CurSize)
      return;
    for (std::size_t Idx = SyncedUniverseCount; Idx < CurSize; ++Idx) {
      const llvm::Value *V = U->Values[Idx];
      if (V != nullptr && llvm::isa<llvm::GlobalValue>(V))
        RetainMask.setIndex(Idx);
    }
    SyncedUniverseCount = CurSize;
  }

  fact_t retainGlobalsAndStores(const fact_t &In) const {
    if (In.empty())
      return this->bottom();
    if (In.universe() == RetainMask.universe()) {
      syncRetainMask();
      return fact_t::filter(In, RetainMask);
    }
    fact_t Out = fact_t::filter(In, AllStores);
    llvm_inter::copyGlobalValueFacts(In, Out);
    return Out;
  }

  void buildTransferCache(llvm::Module *M) {
    const auto Empty = this->bottom();
    AllStores = Empty;
    RetainMask = Empty;
    SyncedUniverseCount = 0;
    if (M == nullptr)
      return;

    std::vector<std::pair<const llvm::StoreInst *, std::size_t>> StoreFacts;
    llvm::DenseMap<const llvm::Instruction *, std::size_t> InstIndices;

    for (auto &F : *M) {
      if (F.isDeclaration())
        continue;
      fact_t ArgsFact = Empty;
      for (auto &Arg : F.args())
        ArgsFact.setIndex(ArgsFact.internIndex(&Arg));
      if (!ArgsFact.empty())
        CalleeArgs.try_emplace(&F, std::move(ArgsFact));

      for (auto &BB : F) {
        for (auto &I : BB) {
          const bool IsStore = llvm::isa<llvm::StoreInst>(&I);
          const bool IsNonVoid = !I.getType()->isVoidTy();
          if (IsStore || IsNonVoid) {
            const std::size_t Idx = AllStores.internIndex(&I);
            InstIndices.try_emplace(&I, Idx);
            if (IsStore) {
              AllStores.setIndex(Idx);
              StoreFacts.emplace_back(llvm::cast<llvm::StoreInst>(&I), Idx);
            } else if (llvm::isa<llvm::CallBase>(&I)) {
              CallIndices.try_emplace(&I, Idx);
            }
          }
        }
      }
    }
    RetainMask = AllStores;
    syncRetainMask();

    auto *Walker = MSSA != nullptr ? MSSA->getWalker() : nullptr;
    const bool UseClassBuckets =
        (MSSA == nullptr && Alias.isEnabled() && !Alias.usesLLVMAA());
    llvm::DenseMap<std::uint32_t, fact_t> StoreKillByClass;
    std::vector<std::pair<std::uint32_t, const llvm::Value *>> StoreClassReps;
    fact_t UnknownClassStores = Empty;
    std::vector<std::size_t> UnknownStoreIndices;

    if (UseClassBuckets) {
      for (std::size_t S = 0; S < StoreFacts.size(); ++S) {
        const llvm::Value *Ptr = StoreFacts[S].first->getPointerOperand();
        const std::uint32_t Cid = Alias.getClassId(Ptr);
        if (Cid == AliasOracle::kUnknownClassId) {
          UnknownClassStores.setIndex(StoreFacts[S].second);
          UnknownStoreIndices.push_back(S);
          continue;
        }
        auto It = StoreKillByClass.find(Cid);
        if (It == StoreKillByClass.end()) {
          It = StoreKillByClass.try_emplace(Cid, Empty).first;
          StoreClassReps.emplace_back(Cid, Ptr);
        }
        It->second.setIndex(StoreFacts[S].second);
      }
    }

    for (auto &F : *M) {
      if (F.isDeclaration())
        continue;
      for (auto &BB : F) {
        for (auto &I : BB) {
          const bool IsStore = llvm::isa<llvm::StoreInst>(&I);
          const auto *Call =
              !IsStore ? llvm::dyn_cast<llvm::CallBase>(&I) : nullptr;
          const bool WritesMem =
              IsStore || (Call != nullptr && Call->mayWriteToMemory());
          const bool IsNonVoid = !I.getType()->isVoidTy();
          if (!WritesMem && !IsNonVoid)
            continue;

          TransferInfo Info{Empty, Empty};
          if (IsStore || IsNonVoid)
            Info.Gen.setIndex(InstIndices.lookup(&I));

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
            } else if (!Alias.isEnabled()) {
              Info.Kill = AllStores;
            } else if (IsStore) {
              const auto *Store = llvm::cast<llvm::StoreInst>(&I);
              const llvm::Value *StorePtr = Store->getPointerOperand();
              const std::uint32_t Cid =
                  UseClassBuckets ? Alias.getClassId(StorePtr)
                                  : AliasOracle::kUnknownClassId;
              if (UseClassBuckets && Cid != AliasOracle::kUnknownClassId) {
                if (auto ClassIt = StoreKillByClass.find(Cid);
                    ClassIt != StoreKillByClass.end()) {
                  Info.Kill = ClassIt->second;
                }
                if (!UnknownClassStores.empty())
                  Info.Kill.unionWith(UnknownClassStores);
              } else {
                auto StoreLoc = llvm::MemoryLocation::get(Store);
                for (const auto &Entry : StoreFacts) {
                  auto DefLoc = llvm::MemoryLocation::get(Entry.first);
                  if (Alias.mayAlias(StorePtr, StoreLoc,
                                     Entry.first->getPointerOperand(), DefLoc)) {
                    Info.Kill.setIndex(Entry.second);
                  }
                }
              }
            } else if (UseClassBuckets) {
              for (const auto &Rep : StoreClassReps) {
                if (Alias.mayCallModify(Call, Rep.second))
                  Info.Kill.unionWith(StoreKillByClass.find(Rep.first)->second);
              }
              for (std::size_t S : UnknownStoreIndices) {
                auto DefLoc = llvm::MemoryLocation::get(StoreFacts[S].first);
                if (Alias.mayCallModify(
                        Call, StoreFacts[S].first->getPointerOperand(), DefLoc)) {
                  Info.Kill.setIndex(StoreFacts[S].second);
                }
              }
            } else {
              for (const auto &Entry : StoreFacts) {
                auto DefLoc = llvm::MemoryLocation::get(Entry.first);
                if (Alias.mayCallModify(
                        Call, Entry.first->getPointerOperand(), DefLoc)) {
                  Info.Kill.setIndex(Entry.second);
                }
              }
            }
          }

          Transfers.try_emplace(&I, std::move(Info));
        }
      }
    }
  }
};

} // namespace

InterReachingDefinitionsResult runInterElimReachingDefinitions(
    llvm::Function *Entry, llvm::AAResults *AA, llvm::MemorySSA *MSSA,
    const dataflow::controlflow::InterCFG *ICF, EliminationOptions Options) {
  return runInterElimReachingDefinitions(
      Entry,
      AliasOracle::resolve(AA, Entry != nullptr ? Entry->getParent() : nullptr),
      MSSA, ICF, std::move(Options));
}

InterReachingDefinitionsResult runInterElimReachingDefinitions(
    llvm::Function *Entry, const AliasOracle &Alias, llvm::MemorySSA *MSSA,
    const dataflow::controlflow::InterCFG *ICF, EliminationOptions Options) {
  InterReachingDefinitionsResult Out;
  if (Entry == nullptr || Entry->isDeclaration()) {
    return Out;
  }

  std::unique_ptr<dataflow::controlflow::LLVMInterCFG> OwnedICF;
  if (ICF == nullptr) {
    OwnedICF = (Alias.usesWrapper() || !Alias.isEnabled())
                   ? makeInterCFG(Entry->getParent(), Alias.wrapper())
                   : makeDefaultInterCFG(Entry->getParent());
    ICF = OwnedICF.get();
  }

  InterElimReachingDefinitionsProblem Problem(Entry, Alias, MSSA, ICF);
  InterEliminationSolver<InterReachingDefinitionsAnalysisTypes,
                         kDefaultInterElimReachingDefinitionsCallStringLength>
      Solver(Problem, Options);
  auto Status = Solver.solve();
  if (const auto *Res = Solver.getResults()) {
    Out = *Res;
  }
  Out.setSolveStatus(Status);
  return Out;
}

InterReachingDefinitionsResult runInterSummaryElimReachingDefinitions(
    llvm::Function *Entry, llvm::AAResults *AA, llvm::MemorySSA *MSSA,
    const dataflow::controlflow::InterCFG *ICF,
    PathSummaryEquationOptions Options) {
  return runInterSummaryElimReachingDefinitions(
      Entry,
      AliasOracle::resolve(AA, Entry != nullptr ? Entry->getParent() : nullptr),
      MSSA, ICF, std::move(Options));
}

InterReachingDefinitionsResult runInterSummaryElimReachingDefinitions(
    llvm::Function *Entry, const AliasOracle &Alias, llvm::MemorySSA *MSSA,
    const dataflow::controlflow::InterCFG *ICF,
    PathSummaryEquationOptions Options) {
  InterReachingDefinitionsResult Out;
  if (Entry == nullptr || Entry->isDeclaration()) {
    return Out;
  }

  std::unique_ptr<dataflow::controlflow::LLVMInterCFG> OwnedICF;
  if (ICF == nullptr) {
    OwnedICF = (Alias.usesWrapper() || !Alias.isEnabled())
                   ? makeInterCFG(Entry->getParent(), Alias.wrapper())
                   : makeDefaultInterCFG(Entry->getParent());
    ICF = OwnedICF.get();
  }

  InterElimReachingDefinitionsProblem Problem(Entry, Alias, MSSA, ICF);
  ForwardInterSummarySolver<
      InterReachingDefinitionsAnalysisTypes,
      kDefaultInterElimReachingDefinitionsCallStringLength>
      Solver(Problem, Options);
  auto Status = Solver.solve();
  if (const auto *Res = Solver.getResults()) {
    Out = *Res;
  }
  Out.setSolveStatus(Status);
  Out.setSummarySolveDiagnostics(Solver.resultDiagnostics());
  return Out;
}

} // namespace elimination
