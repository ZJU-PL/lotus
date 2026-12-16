#include "Dataflow/APA/Analyses/Intra/Lockset.h"

#include "../SolverKernels.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/Instructions.h"

#include <limits>

namespace elimination {
namespace {

enum class LockAction : std::uint8_t { None, Lock, Unlock };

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

class ElimLocksetProblem
    : public LLVMIntraEliminationProblem<LocksetFact, LocksetDomain> {
public:
  explicit ElimLocksetProblem(llvm::Function *F)
      : LLVMIntraEliminationProblem<LocksetFact, LocksetDomain>(F) {
    if (F == nullptr)
      return;
    auto UniversePtr = this->getAbstractDomain().universe();
    for (auto &BB : *F) {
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

  LocksetFact applyTransfer(const transfer_t &T,
                            const LocksetFact &In) const override {
    if (Transfers.empty())
      return In;
    auto It = Transfers.find(T);
    if (It == Transfers.end())
      return In;

    const auto &Info = It->second;
    const bool SameUniverse =
        (In.universe() == this->getAbstractDomain().universe());
    if (Info.Action == LockAction::Lock) {
      if (SameUniverse ? In.testIndex(Info.KeyIdx) : (In.count(Info.Key) != 0))
        return In;
      LocksetFact Out = In;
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
    LocksetFact Out = In;
    if (SameUniverse)
      Out.resetIndex(Info.KeyIdx);
    else
      Out.erase(Info.Key);
    return Out;
  }

  LocksetFact initialFact() const override { return this->bottom(); }

private:
  struct TransferInfo {
    LockAction Action = LockAction::None;
    const llvm::Value *Key = nullptr;
    std::size_t KeyIdx = std::numeric_limits<std::size_t>::max();
  };
  llvm::DenseMap<const llvm::Instruction *, TransferInfo> Transfers;
};

} // namespace

LocksetResult runIntraElimLockset(llvm::Function *F, EliminationOptions Opts) {
  if (F == nullptr || F->isDeclaration()) {
    return LocksetResult{};
  }

  ElimLocksetProblem Problem(F);
  IntraEliminationSolver<LLVMAnalysisTypes<LocksetFact, LocksetDomain>> Solver(
      Problem, Opts);
  auto Status = Solver.solve();
  auto Out = Solver.getResults();
  Out.setSolveMetadata(Status, Solver.getDiagnostics());
  return Out;
}

} // namespace elimination
