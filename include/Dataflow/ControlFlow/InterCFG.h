#pragma once

#include "llvm/ADT/DenseMap.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"

#include "Dataflow/ControlFlow/IntraCFG.h"
#include "Utils/LLVM/CallUtils.h"

#include <functional>
#include <vector>

namespace dataflow {
namespace controlflow {

/// Instruction-level interprocedural CFG interface (Phasar-like).
template <typename NodeT, typename FunctionT, typename ModuleT>
class GenericInterCFG : public GenericIntraCFG<NodeT, FunctionT> {
public:
  using n_t = NodeT;
  using f_t = FunctionT;
  using m_t = ModuleT;
  using GenericIntraCFG<NodeT, FunctionT>::getExitPointsOf;
  using GenericIntraCFG<NodeT, FunctionT>::getStartPointsOf;
  using GenericIntraCFG<NodeT, FunctionT>::isExitInst;

  virtual ~GenericInterCFG() = default;

  virtual bool isCallSite(n_t Inst) const = 0;
  virtual bool isExitInst(n_t Inst) const = 0;

  virtual std::vector<n_t> getStartPointsOf(f_t Callee) const = 0;
  virtual std::vector<n_t> getExitPointsOf(f_t Callee) const = 0;

  virtual std::vector<n_t> getReturnSitesOfCallAt(n_t CallSite) const = 0;

  virtual std::vector<f_t> getCalleesOfCallAt(n_t CallSite) const = 0;
  virtual std::vector<n_t> getCallersOf(f_t Callee) const = 0;

  virtual m_t getModule() const = 0;
};

using InterCFG =
    GenericInterCFG<llvm::Instruction *, llvm::Function *, llvm::Module *>;

/// Default LLVM-backed interprocedural CFG with pluggable callee resolution.
///
/// getCallersOf() now uses a pre-built caller index (O(1) per
/// query) instead of scanning every instruction in the module on every call
/// (O(N) per query → O(N²) overall for context-insensitive analyses).
class LLVMInterCFG final : public InterCFG {
public:
  using GetCalleesFn = std::function<std::vector<f_t>(n_t)>;

  explicit LLVMInterCFG(m_t M, GetCalleesFn GetCallees = {});

  bool isCallSite(n_t Inst) const override;
  bool isExitInst(n_t Inst) const override;

  std::vector<n_t> getSuccsOf(n_t Inst, FlowDirection Dir) const override;
  std::vector<n_t> getPredsOf(n_t Inst, FlowDirection Dir) const override;

  std::vector<n_t> getAllInstructionsOf(f_t Function) const override;
  std::vector<std::pair<n_t, n_t>>
  getAllControlFlowEdges(f_t Function, FlowDirection Dir) const override;

  f_t getFunctionOf(n_t Inst) const override;
  std::vector<n_t> getStartPointsOf(f_t Function,
                                    FlowDirection Dir) const override;
  std::vector<n_t> getExitPointsOf(f_t Function,
                                   FlowDirection Dir) const override;
  bool isStartPoint(n_t Inst, FlowDirection Dir) const override;
  bool isExitInst(n_t Inst, FlowDirection Dir) const override;

  std::vector<n_t> getStartPointsOf(f_t Callee) const override;
  std::vector<n_t> getExitPointsOf(f_t Callee) const override;

  std::vector<n_t> getReturnSitesOfCallAt(n_t CallSite) const override;

  std::vector<f_t> getCalleesOfCallAt(n_t CallSite) const override;
  std::vector<n_t> getCallersOf(f_t Callee) const override;

  m_t getModule() const override { return Mod; }

private:
  /// Build the caller index lazily on first getCallersOf() query.
  void buildCallerIndex() const;
  void ensureCallerIndex() const {
    if (!CallerIndexBuilt) {
      buildCallerIndex();
      CallerIndexBuilt = true;
    }
  }

  m_t Mod = nullptr;
  GetCalleesFn GetCallees;
  LLVMIntraCFG Intra;
  mutable bool CallerIndexBuilt = false;
  mutable llvm::DenseMap<f_t, std::vector<n_t>> CallerIndex;
};

} // namespace controlflow
} // namespace dataflow

// ---- Header-only implementation ----

namespace dataflow {
namespace controlflow {

inline LLVMInterCFG::LLVMInterCFG(m_t M, GetCalleesFn GetCallees)
    : Mod(M), GetCallees(std::move(GetCallees)) {
  if (!this->GetCallees) {
    this->GetCallees = [](n_t Inst) -> std::vector<f_t> {
      std::vector<f_t> Callees;
      auto *Call = llvm::dyn_cast_or_null<llvm::CallBase>(Inst);
      if (Call == nullptr) {
        return Callees;
      }
      if (auto *Callee = Call->getCalledFunction()) {
        Callees.push_back(Callee);
        return Callees;
      }
      if (auto *Callee = llvm::dyn_cast<llvm::Function>(
              Call->getCalledOperand()->stripPointerCastsAndAliases())) {
        Callees.push_back(Callee);
      }
      return Callees;
    };
  }
}

inline void LLVMInterCFG::buildCallerIndex() const {
  CallerIndex.clear();
  if (Mod == nullptr) {
    return;
  }
  for (auto &F : *Mod) {
    if (F.isDeclaration()) {
      continue;
    }
    for (auto &BB : F) {
      for (auto &I : BB) {
        if (!isCallSite(&I)) {
          continue;
        }
        for (auto *Callee : getCalleesOfCallAt(&I)) {
          if (Callee != nullptr) {
            CallerIndex[Callee].push_back(&I);
          }
        }
      }
    }
  }
}

inline bool LLVMInterCFG::isCallSite(n_t Inst) const {
  return llvm::isa<llvm::CallBase>(Inst);
}

inline bool LLVMInterCFG::isExitInst(n_t Inst) const {
  return llvm::isa<llvm::ReturnInst>(Inst);
}

inline std::vector<LLVMInterCFG::n_t>
LLVMInterCFG::getSuccsOf(n_t Inst, FlowDirection Dir) const {
  return Intra.getSuccsOf(Inst, Dir);
}

inline std::vector<LLVMInterCFG::n_t>
LLVMInterCFG::getPredsOf(n_t Inst, FlowDirection Dir) const {
  return Intra.getPredsOf(Inst, Dir);
}

inline std::vector<LLVMInterCFG::n_t>
LLVMInterCFG::getAllInstructionsOf(f_t Function) const {
  return Intra.getAllInstructionsOf(Function);
}

inline std::vector<std::pair<LLVMInterCFG::n_t, LLVMInterCFG::n_t>>
LLVMInterCFG::getAllControlFlowEdges(f_t Function, FlowDirection Dir) const {
  return Intra.getAllControlFlowEdges(Function, Dir);
}

inline LLVMInterCFG::f_t LLVMInterCFG::getFunctionOf(n_t Inst) const {
  return Intra.getFunctionOf(Inst);
}

inline std::vector<LLVMInterCFG::n_t>
LLVMInterCFG::getStartPointsOf(f_t Function, FlowDirection Dir) const {
  return Intra.getStartPointsOf(Function, Dir);
}

inline std::vector<LLVMInterCFG::n_t>
LLVMInterCFG::getExitPointsOf(f_t Function, FlowDirection Dir) const {
  return Intra.getExitPointsOf(Function, Dir);
}

inline bool LLVMInterCFG::isStartPoint(n_t Inst, FlowDirection Dir) const {
  return Intra.isStartPoint(Inst, Dir);
}

inline bool LLVMInterCFG::isExitInst(n_t Inst, FlowDirection Dir) const {
  return Intra.isExitInst(Inst, Dir);
}

inline std::vector<LLVMInterCFG::n_t>
LLVMInterCFG::getStartPointsOf(f_t Callee) const {
  std::vector<n_t> Starts;
  if (auto *Entry = lotus::llvm_utils::getFunctionEntryInstruction(Callee)) {
    Starts.push_back(Entry);
  }
  return Starts;
}

inline std::vector<LLVMInterCFG::n_t>
LLVMInterCFG::getExitPointsOf(f_t Callee) const {
  std::vector<n_t> Exits;
  if (Callee == nullptr || Callee->isDeclaration()) {
    return Exits;
  }
  for (auto &BB : *Callee) {
    if (auto *Ret = llvm::dyn_cast<llvm::ReturnInst>(BB.getTerminator())) {
      Exits.push_back(Ret);
    }
  }
  return Exits;
}

inline std::vector<LLVMInterCFG::n_t>
LLVMInterCFG::getReturnSitesOfCallAt(n_t CallSite) const {
  return lotus::llvm_utils::getNormalCallContinuations(
      llvm::dyn_cast_or_null<llvm::CallBase>(CallSite));
}

inline std::vector<LLVMInterCFG::f_t>
LLVMInterCFG::getCalleesOfCallAt(n_t CallSite) const {
  return GetCallees ? GetCallees(CallSite) : std::vector<f_t>{};
}

inline std::vector<LLVMInterCFG::n_t>
LLVMInterCFG::getCallersOf(f_t Callee) const {
  // O(1) lookup via lazily built index instead of O(N) scan.
  if (Callee == nullptr) {
    return {};
  }
  ensureCallerIndex();
  auto It = CallerIndex.find(Callee);
  if (It == CallerIndex.end()) {
    return {};
  }
  return It->second;
}

} // namespace controlflow
} // namespace dataflow
