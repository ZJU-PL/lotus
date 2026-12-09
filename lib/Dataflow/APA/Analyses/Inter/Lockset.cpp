#include "Dataflow/APA/Analyses/Inter/Lockset.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/Instructions.h"

#include "Dataflow/APA/Analyses/Inter/FlowHelpers.h"
#include "Dataflow/APA/LLVM/InterProblem.h"
#include "Dataflow/APA/Solver/Inter/ExpandedSolver.h"

#include <limits>

namespace elimination {
namespace {

enum class LockAction : std::uint8_t { None, Lock, Unlock };

struct InterLocksetAnalysisTypes {
  using n_t = llvm::Instruction *;
  using fact_t = LocksetFact;
  using transfer_t = llvm::Instruction *;
  using f_t = llvm::Function *;
  using i_t = dataflow::controlflow::InterCFG;
  using abstract_domain_t = LocksetDomain;
};

llvm::StringRef calledName(const llvm::CallBase *Call) {
  if (Call == nullptr) {
    return llvm::StringRef();
  }
  const auto *Callee = Call->getCalledFunction();
  return Callee != nullptr ? Callee->getName() : llvm::StringRef();
}

LockAction classifyCall(const llvm::CallBase *Call) {
  const auto Name = calledName(Call);
  if (Name.empty()) {
    return LockAction::None;
  }

  if (Name == "pthread_mutex_lock" || Name == "pthread_mutex_trylock" ||
      Name == "mtx_lock" || Name == "mtx_trylock" || Name == "mutex_lock" ||
      Name == "spin_lock" || Name == "raw_spin_lock") {
    return LockAction::Lock;
  }

  if (Name == "pthread_mutex_unlock" || Name == "mtx_unlock" ||
      Name == "mutex_unlock" || Name == "spin_unlock" ||
      Name == "raw_spin_unlock") {
    return LockAction::Unlock;
  }

  return LockAction::None;
}

const llvm::Value *lockKey(const llvm::Value *V) {
  if (V == nullptr) {
    return nullptr;
  }
  const auto *Base = llvm::getUnderlyingObject(V);
  return Base != nullptr ? Base : V;
}

const llvm::Value *lockOperand(const llvm::CallBase *Call) {
  if (Call == nullptr || Call->arg_empty()) {
    return nullptr;
  }
  return lockKey(Call->getArgOperand(0));
}

class InterElimLocksetProblem
    : public LLVMInterEliminationProblem<InterLocksetAnalysisTypes> {
public:
  explicit InterElimLocksetProblem(llvm::Function *Entry,
                                   const dataflow::controlflow::InterCFG *ICF)
      : LLVMInterEliminationProblem<InterLocksetAnalysisTypes>(
            std::vector<llvm::Function *>{Entry}, ICF) {
    auto *M = Entry != nullptr ? Entry->getParent() : nullptr;
    if (M == nullptr)
      return;
    auto UniversePtr = this->getAbstractDomain().universe();
    for (auto &F : *M) {
      if (F.isDeclaration())
        continue;
      for (auto &BB : F) {
        for (auto &I : BB) {
          auto *Call = llvm::dyn_cast<llvm::CallBase>(&I);
          if (Call == nullptr)
            continue;
          const LockAction Action = classifyCall(Call);
          if (Action == LockAction::None)
            continue;
          const llvm::Value *Key = lockOperand(Call);
          if (Key == nullptr)
            continue;
          const std::size_t KeyIdx = UniversePtr->intern(Key);
          Transfers.try_emplace(&I, TransferInfo{Action, Key, KeyIdx});
        }
      }
    }
  }

  fact_t normalFlow(n_t Inst, const fact_t &In) override {
    if (Transfers.empty())
      return In;
    auto It = Transfers.find(Inst);
    if (It == Transfers.end())
      return In;

    const auto &Info = It->second;
    const bool SameUniverse =
        (In.universe() == this->getAbstractDomain().universe());
    if (Info.Action == LockAction::Lock) {
      if (SameUniverse ? In.testIndex(Info.KeyIdx) : (In.count(Info.Key) != 0))
        return In;
      fact_t Out = In;
      if (SameUniverse)
        Out.setIndex(Info.KeyIdx);
      else
        Out.insert(Info.Key);
      return Out;
    }

    if (In.empty())
      return In;
    if (SameUniverse ? !In.testIndex(Info.KeyIdx) : (In.count(Info.Key) == 0))
      return In;
    fact_t Out = In;
    if (SameUniverse)
      Out.resetIndex(Info.KeyIdx);
    else
      Out.erase(Info.Key);
    return Out;
  }

  fact_t callFlow(n_t CallSite, f_t Callee, const fact_t &In) override {
    if (In.empty())
      return this->bottom();
    fact_t Out = this->bottom();
    const auto *Call = llvm::dyn_cast_or_null<llvm::CallBase>(CallSite);
    if (Call == nullptr || Callee == nullptr) {
      return Out;
    }

    llvm_inter::copyGlobalValueFacts(In, Out);
    llvm_inter::forEachActualFormalPair(
        Call, Callee,
        [&](llvm::Value *Actual, llvm::Argument *Formal, unsigned /*Index*/) {
          if (Actual != nullptr && In.count(lockKey(Actual))) {
            Out.insert(Formal);
          }
        });
    return Out;
  }

  fact_t returnFlow(n_t CallSite, f_t Callee, n_t /*ExitStmt*/,
                    n_t /*RetSite*/, const fact_t &In) override {
    if (In.empty())
      return this->bottom();
    fact_t Out = this->bottom();
    const auto *Call = llvm::dyn_cast_or_null<llvm::CallBase>(CallSite);
    if (Call == nullptr) {
      return Out;
    }

    llvm_inter::copyGlobalValueFacts(In, Out);
    if (Callee != nullptr) {
      llvm_inter::forEachActualFormalPair(
          Call, Callee,
          [&](llvm::Value *Actual, llvm::Argument *Formal, unsigned /*Index*/) {
            if (Actual != nullptr && In.count(Formal)) {
              Out.insert(lockKey(Actual));
            }
          });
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
    Seeds[&*Entry->getEntryBlock().begin()] = this->bottom();
    return Seeds;
  }

private:
  struct TransferInfo {
    LockAction Action = LockAction::None;
    const llvm::Value *Key = nullptr;
    std::size_t KeyIdx = std::numeric_limits<std::size_t>::max();
  };
  llvm::DenseMap<n_t, TransferInfo> Transfers;
};

} // namespace

InterLocksetResult
runInterElimLockset(llvm::Function *Entry,
                    const dataflow::controlflow::InterCFG *ICF,
                    EliminationOptions Options) {
  InterLocksetResult Out;
  if (Entry == nullptr || Entry->isDeclaration()) {
    return Out;
  }

  std::unique_ptr<dataflow::controlflow::LLVMInterCFG> OwnedICF;
  if (ICF == nullptr) {
    OwnedICF = std::make_unique<dataflow::controlflow::LLVMInterCFG>(
        Entry != nullptr ? Entry->getParent() : nullptr);
    ICF = OwnedICF.get();
  }

  InterElimLocksetProblem Problem(Entry, ICF);
  InterEliminationSolver<InterLocksetAnalysisTypes,
                         kDefaultInterElimLocksetCallStringLength>
      Solver(Problem, Options);
  auto Status = Solver.solve();
  if (const auto *Res = Solver.getResults()) {
    Out = *Res;
  }
  Out.setSolveStatus(Status);
  return Out;
}

InterLocksetResult
runInterSummaryElimLockset(llvm::Function *Entry,
                           const dataflow::controlflow::InterCFG *ICF,
                           PathSummaryEquationOptions Options) {
  InterLocksetResult Out;
  if (Entry == nullptr || Entry->isDeclaration()) {
    return Out;
  }

  std::unique_ptr<dataflow::controlflow::LLVMInterCFG> OwnedICF;
  if (ICF == nullptr) {
    OwnedICF = std::make_unique<dataflow::controlflow::LLVMInterCFG>(
        Entry != nullptr ? Entry->getParent() : nullptr);
    ICF = OwnedICF.get();
  }

  InterElimLocksetProblem Problem(Entry, ICF);
  ForwardInterSummarySolver<InterLocksetAnalysisTypes,
                            kDefaultInterElimLocksetCallStringLength>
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
