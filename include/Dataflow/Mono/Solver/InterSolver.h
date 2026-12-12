#pragma once

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/raw_ostream.h"

#include "Dataflow/ControlFlow/InterCFG.h"
#include "Dataflow/ControlFlow/IntraCFG.h"
#include "Dataflow/Mono/LLVM/Problem.h"
#include "Dataflow/Mono/Solver/CallStringSolver.h"
#include "Utils/LLVM/CallUtils.h"
#include "Utils/LLVM/FunctionUtils.h"

#include <algorithm>
#include <map>
#include <memory>
#include <set>
#include <vector>

namespace mono {

template <typename AnalysisTypesT, unsigned K> class InterMonoSolver {
public:
  using ProblemTy = InterMonoProblem<AnalysisTypesT>;
  using mono_container_t = typename AnalysisTypesT::mono_container_t;
  using ResultTy =
      dataflow::ContextSensitiveDataFlowResult<K, mono_container_t>;
  using Context = typename ResultTy::Context;
  using ContextKey = typename ResultTy::ContextKey;
  using ICFG = dataflow::controlflow::InterCFG;

  explicit InterMonoSolver(ProblemTy &Problem) : Problem(Problem) {}

  void solve() {
    auto &Entries = Problem.getEntryPoints();
    const auto Seeds = Problem.initialSeeds();
    if (Entries.empty() && Seeds.empty()) {
      Result.reset();
      return;
    }

    dataflow::CallStringInterProceduralDataFlowEngine<K, mono_container_t>
        Engine;

    mono_container_t IncomingScratch;
    auto ComputeGEN = [](llvm::Instruction *, ResultTy *) {};
    auto ComputeKILL = [](llvm::Instruction *, ResultTy *) {};
    auto InitializeIN = [this](llvm::Instruction *Inst, mono_container_t &IN) {
      initializeIN(Inst, IN);
    };
    auto InitializeOUT = [this](llvm::Instruction *Inst,
                                mono_container_t &OUT) {
      initializeOUT(Inst, OUT);
    };
    auto MergePred = [this, &IncomingScratch](
                         llvm::Instruction *Inst, llvm::Instruction *PredInst,
                         const Context &PredCtx, const Context &CurrentCtx,
                         const mono_container_t &PredOut, mono_container_t &IN,
                         bool FirstPred, ResultTy *) {
      mergePred(Inst, PredInst, PredCtx, CurrentCtx, PredOut, IN, FirstPred,
                IncomingScratch);
    };
    auto ComputeOUT = [this](llvm::Instruction *Inst, const Context &,
                             const mono_container_t &CurIn,
                             mono_container_t &OUT, ResultTy *) {
      Problem.normalFlowInPlace(Inst, CurIn, OUT);
    };
    auto Equal = [this](const mono_container_t &Lhs,
                        const mono_container_t &Rhs) {
      return Problem.equal(Lhs, Rhs);
    };

    std::vector<ContextKey> RootKeys;
    std::map<ContextKey, mono_container_t> SeedIns;

    Context EmptyCtx;
    for (const auto &Seed : Seeds) {
      RootKeys.push_back(ContextKey{Seed.first, EmptyCtx});
      SeedIns[ContextKey{Seed.first, EmptyCtx}] = Seed.second;
    }

    const auto Dir = Problem.direction();
    if (RootKeys.empty()) {
      for (auto *Entry : Entries) {
        if (Entry == nullptr || Entry->isDeclaration() || Entry->empty()) {
          continue;
        }
        if (Dir == ::dataflow::controlflow::FlowDirection::Backward) {
          if (auto *BackTerm = Entry->getBasicBlockList().back().getTerminator()) {
            RootKeys.push_back(ContextKey{BackTerm, EmptyCtx});
          }
          for (auto &BB : *Entry) {
            if (auto *Ret =
                    llvm::dyn_cast<llvm::ReturnInst>(BB.getTerminator())) {
              RootKeys.push_back(ContextKey{Ret, EmptyCtx});
            }
          }
        } else {
          RootKeys.push_back(
              ContextKey{&*Entry->getEntryBlock().begin(), EmptyCtx});
        }
      }
    }

    llvm::Module *M = nullptr;
    if (!RootKeys.empty() && RootKeys.front().Inst != nullptr) {
      M = RootKeys.front().Inst->getModule();
    }

    CachedCallees.clear();
    OwnedICF.reset();
    ICF = nullptr;
    if (auto *Provided = Problem.getICFG()) {
      ICF = Provided;
    } else {
      OwnedICF = std::make_unique<LazyProblemInterCFG>(M, Problem);
      ICF = OwnedICF.get();
    }

    Result = Engine.applyFromSeedsImpl(
        M, RootKeys, ICF, SeedIns, Dir, ComputeGEN, ComputeKILL, InitializeIN,
        InitializeOUT, MergePred, ComputeOUT, Equal, /*RunGenKill=*/false,
        /*PureComputeOut=*/true);

    if (Result) {
      Result->setMissingFactFallback(Problem.bottom());
    }
  }

  const ResultTy *getResults() const { return Result.get(); }

  std::unique_ptr<ResultTy> takeResults() { return std::move(Result); }

  /// Returns the IN facts at \p Stmt merged across all call-string contexts.
  /// This is a convenience query; use the raw IN/OUT maps below when checking
  /// context-sensitive behaviour because they preserve the per-context split.
  /// Uses the problem's join to combine per-context facts. Returns
  /// `Problem.bottom()` if no results or \p Stmt has no entries.
  mono_container_t getResultsAt(llvm::Instruction *Stmt) const {
    if (!Result) {
      return Problem.bottom();
    }
    const auto &INMap = Result->getINMap();
    auto It = INMap.lower_bound(ContextKey{Stmt, Context{}});
    if (It == INMap.end() || It->first.Inst != Stmt) {
      return Problem.bottom();
    }
    mono_container_t Merged = It->second;
    for (++It; It != INMap.end() && It->first.Inst == Stmt; ++It) {
      Merged = Problem.join(Merged, It->second);
    }
    return Merged;
  }

  /// Raw IN map: (Instruction, Context) -> facts. Null if solve() not run or
  /// produced no results.
  const std::map<ContextKey, mono_container_t> *getAnalysisINMap() const {
    return Result ? &Result->getINMap() : nullptr;
  }

  /// Raw OUT map: (Instruction, Context) -> facts. Null if solve() not run or
  /// produced no results.
  const std::map<ContextKey, mono_container_t> *getAnalysisOUTMap() const {
    return Result ? &Result->getOUTMap() : nullptr;
  }

  void dumpResults(llvm::raw_ostream &OS = llvm::outs()) const {
    OS << "\n================ InterMonoSolver results ================\n";
    if (!Result) {
      OS << "No results computed!\n";
      return;
    }
    for (const auto &Cell : Result->getINMap()) {
      const auto &Key = Cell.first;
      const auto &Facts = Cell.second;
      OS << "Instruction: ";
      if (Key.Inst != nullptr) {
        OS << *Key.Inst;
      } else {
        OS << "<null>";
      }
      OS << "\n";
      Key.Ctx.print(OS) << "\n";
      OS << "Facts: ";
      if (Facts.empty()) {
        OS << "EMPTY\n";
      } else {
        Problem.printContainer(OS, Facts);
        OS << "\n";
      }
    }
  }

  void emitTextReport(llvm::raw_ostream & /*OS*/ = llvm::outs()) const {}
  void emitGraphicalReport(llvm::raw_ostream & /*OS*/ = llvm::outs()) const {}

private:
  class LazyProblemInterCFG final : public ICFG {
  public:
    LazyProblemInterCFG(llvm::Module *M, const ProblemTy &Problem)
        : Mod(M), Problem(Problem) {}

    bool isCallSite(n_t Inst) const override {
      return Inst != nullptr && llvm::isa<llvm::CallBase>(Inst);
    }

    bool isExitInst(n_t Inst) const override {
      return Inst != nullptr && llvm::isa<llvm::ReturnInst>(Inst);
    }

    std::vector<n_t>
    getSuccsOf(n_t Inst,
               ::dataflow::controlflow::FlowDirection Dir) const override {
      return Intra.getSuccsOf(Inst, Dir);
    }

    std::vector<n_t>
    getPredsOf(n_t Inst,
               ::dataflow::controlflow::FlowDirection Dir) const override {
      return Intra.getPredsOf(Inst, Dir);
    }

    std::vector<n_t> getAllInstructionsOf(f_t Function) const override {
      return Intra.getAllInstructionsOf(Function);
    }

    std::vector<std::pair<n_t, n_t>> getAllControlFlowEdges(
        f_t Function,
        ::dataflow::controlflow::FlowDirection Dir) const override {
      return Intra.getAllControlFlowEdges(Function, Dir);
    }

    f_t getFunctionOf(n_t Inst) const override {
      return Intra.getFunctionOf(Inst);
    }

    std::vector<n_t> getStartPointsOf(
        f_t Function,
        ::dataflow::controlflow::FlowDirection Dir) const override {
      return Intra.getStartPointsOf(Function, Dir);
    }

    std::vector<n_t> getExitPointsOf(
        f_t Function,
        ::dataflow::controlflow::FlowDirection Dir) const override {
      return Intra.getExitPointsOf(Function, Dir);
    }

    bool
    isStartPoint(n_t Inst,
                 ::dataflow::controlflow::FlowDirection Dir) const override {
      if (Inst == nullptr) {
        return false;
      }
      if (Dir == ::dataflow::controlflow::FlowDirection::Forward) {
        return lotus::llvm_utils::isFunctionEntryInstruction(Inst);
      }
      return Inst->isTerminator() &&
             llvm::succ_empty(Inst->getParent());
    }

    bool isExitInst(n_t Inst,
                    ::dataflow::controlflow::FlowDirection Dir) const override {
      if (Inst == nullptr) {
        return false;
      }
      if (Dir == ::dataflow::controlflow::FlowDirection::Forward) {
        return Inst->isTerminator() &&
               llvm::succ_empty(Inst->getParent());
      }
      return lotus::llvm_utils::isFunctionEntryInstruction(Inst);
    }

    std::vector<n_t> getStartPointsOf(f_t Callee) const override {
      std::vector<n_t> Starts;
      if (auto *Entry = lotus::llvm_utils::getFunctionEntryInstruction(Callee)) {
        Starts.push_back(Entry);
      }
      return Starts;
    }

    std::vector<n_t> getExitPointsOf(f_t Callee) const override {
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

    std::vector<n_t> getReturnSitesOfCallAt(n_t CallSite) const override {
      return lotus::llvm_utils::getNormalCallContinuations(
          llvm::dyn_cast_or_null<llvm::CallBase>(CallSite));
    }

    std::vector<f_t> getCalleesOfCallAt(n_t CallSite) const override {
      if (CallSite == nullptr) {
        return {};
      }
      auto It = CalleeCache.find(CallSite);
      if (It != CalleeCache.end()) {
        return It->second;
      }
      auto &Cached = CalleeCache[CallSite];
      Cached = Problem.getCalleesOfCallAt(CallSite);
      return Cached;
    }

    std::vector<n_t> getCallersOf(f_t Callee) const override {
      if (Callee == nullptr) {
        return {};
      }
      if (!CallersBuilt) {
        buildCallerIndex();
      }
      auto It = CallerIndex.find(Callee);
      return It == CallerIndex.end() ? std::vector<n_t>{} : It->second;
    }

    llvm::Module *getModule() const override { return Mod; }

  private:
    void buildCallerIndex() const {
      CallersBuilt = true;
      if (Mod == nullptr) {
        return;
      }
      for (auto &F : *Mod) {
        if (F.isDeclaration()) {
          continue;
        }
        for (auto &BB : F) {
          for (auto &I : BB) {
            if (!llvm::isa<llvm::CallBase>(&I)) {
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

    llvm::Module *Mod = nullptr;
    const ProblemTy &Problem;
    ::dataflow::controlflow::LLVMIntraCFG Intra;
    mutable llvm::DenseMap<const llvm::Instruction *, std::vector<f_t>>
        CalleeCache;
    mutable bool CallersBuilt = false;
    mutable llvm::DenseMap<const llvm::Function *, std::vector<n_t>> CallerIndex;
  };

  static bool isContinuationOfCall(const llvm::Instruction *Inst,
                                   const llvm::Instruction *CallInst) {
    auto *Call = llvm::dyn_cast_or_null<llvm::CallBase>(CallInst);
    if (Call == nullptr || Inst == nullptr) {
      return false;
    }
    if (const auto *Invoke = llvm::dyn_cast<llvm::InvokeInst>(Call)) {
      const auto *NormalDest = Invoke->getNormalDest();
      return !NormalDest->empty() && &NormalDest->front() == Inst;
    }
    if (const auto *CallBr = llvm::dyn_cast<llvm::CallBrInst>(Call)) {
      for (unsigned I = 0, E = CallBr->getNumSuccessors(); I < E; ++I) {
        const auto *Succ = CallBr->getSuccessor(I);
        if (!Succ->empty() && &Succ->front() == Inst) {
          return true;
        }
      }
      return false;
    }
    return Call->getNextNode() == Inst;
  }

  void initializeIN(llvm::Instruction *, mono_container_t &IN) {
    IN = Problem.bottom();
  }

  void initializeOUT(llvm::Instruction *, mono_container_t &OUT) {
    OUT = Problem.bottom();
  }

  void mergePred(llvm::Instruction *Inst, llvm::Instruction *PredInst,
                 const Context &PredCtx, const Context &CurrentCtx,
                 const mono_container_t &PredOut, mono_container_t &IN,
                 bool FirstPred, mono_container_t &Incoming) {
    bool HasIncoming = false;

    if (Problem.direction() ==
        ::dataflow::controlflow::FlowDirection::Backward) {
      if (llvm::isa<llvm::CallBase>(Inst) &&
          lotus::llvm_utils::isFunctionEntryInstruction(PredInst)) {
        const auto Callees = getCalleesForCall(Inst);
        bool Matches = false;
        for (auto *Callee : Callees) {
          if (Callee == PredInst->getFunction()) {
            Matches = true;
            break;
          }
        }
        Incoming =
            Matches ? Problem.callFlow(Inst, PredInst->getFunction(), PredOut)
                    : Problem.bottom();
        HasIncoming = true;
      } else if (llvm::isa<llvm::CallBase>(Inst) &&
                 isContinuationOfCall(PredInst, Inst)) {
        const auto Callees = getCalleesForCall(Inst);
        Incoming = Problem.callToRetFlow(Inst, PredInst, Callees, PredOut);
        HasIncoming = true;
      } else if (llvm::isa<llvm::ReturnInst>(Inst)) {
        if (!CurrentCtx.empty()) {
          auto ExitCtx = CurrentCtx;
          auto *CallSite = ExitCtx.pop_back();
          Incoming = Problem.returnFlow(CallSite, Inst->getFunction(), Inst,
                                        PredInst, PredOut);
        } else if (K == 0) {
          Incoming = Problem.bottom();
          if (ICF != nullptr) {
            bool FirstCaller = true;
            for (auto *Caller : ICF->getCallersOf(Inst->getFunction())) {
              auto RetFacts = Problem.returnFlow(Caller, Inst->getFunction(),
                                                 Inst, PredInst, PredOut);
              if (FirstCaller) {
                Incoming = std::move(RetFacts);
                FirstCaller = false;
              } else {
                Problem.joinInPlace(Incoming, RetFacts);
              }
            }
          }
        } else {
          Incoming = Problem.bottom();
        }
        HasIncoming = true;
      }
    } else if (lotus::llvm_utils::isFunctionEntryInstruction(Inst) &&
               llvm::isa<llvm::CallBase>(PredInst)) {
      const auto Callees = getCalleesForCall(PredInst);
      bool Matches = false;
      for (auto *Callee : Callees) {
        if (Callee == Inst->getFunction()) {
          Matches = true;
          break;
        }
      }
      if (Matches) {
        Incoming = Problem.callFlow(PredInst, Inst->getFunction(), PredOut);
      } else {
        Incoming = Problem.bottom();
      }
      HasIncoming = true;
    } else if (llvm::isa<llvm::ReturnInst>(PredInst)) {
      if (!PredCtx.empty()) {
        Context CallerCtx = PredCtx;
        auto *CallSite = CallerCtx.pop_back();
        Incoming = Problem.returnFlow(CallSite, PredInst->getFunction(),
                                      PredInst, Inst, PredOut);
      } else if (K == 0) {
        Incoming = Problem.bottom();
        if (ICF != nullptr) {
          bool FirstCaller = true;
          for (auto *Caller : ICF->getCallersOf(PredInst->getFunction())) {
            auto RetFacts = Problem.returnFlow(Caller, PredInst->getFunction(),
                                               PredInst, Inst, PredOut);
            if (FirstCaller) {
              Incoming = std::move(RetFacts);
              FirstCaller = false;
            } else {
              Problem.joinInPlace(Incoming, RetFacts);
            }
          }
        }
      } else {
        Incoming = Problem.bottom();
      }
      HasIncoming = true;
    } else if (llvm::isa<llvm::CallBase>(PredInst) &&
               isContinuationOfCall(Inst, PredInst)) {
      const auto Callees = getCalleesForCall(PredInst);
      Incoming = Problem.callToRetFlow(PredInst, Inst, Callees, PredOut);
      HasIncoming = true;
    }

    if (!HasIncoming) {
      if (FirstPred) {
        IN = PredOut;
      } else {
        Problem.joinInPlace(IN, PredOut);
      }
      return;
    }

    if (FirstPred) {
      std::swap(IN, Incoming);
    } else {
      Problem.joinInPlace(IN, Incoming);
    }
  }

  llvm::ArrayRef<llvm::Function *>
  getCalleesForCall(llvm::Instruction *Inst) const {
    if (Inst == nullptr) {
      return {};
    }
    auto It = CachedCallees.find(Inst);
    if (It != CachedCallees.end()) {
      return It->second;
    }
    auto &Entry = CachedCallees[Inst];
    if (ICF == nullptr) {
      for (auto *Callee : Problem.getCalleesOfCallAt(Inst)) {
        if (Callee != nullptr) {
          Entry.push_back(Callee);
        }
      }
    } else {
      for (auto *Callee : ICF->getCalleesOfCallAt(Inst)) {
        if (Callee != nullptr) {
          Entry.push_back(Callee);
        }
      }
    }
    return Entry;
  }

  ProblemTy &Problem;
  std::unique_ptr<ResultTy> Result;
  std::unique_ptr<LazyProblemInterCFG> OwnedICF;
  const ICFG *ICF = nullptr;
  mutable llvm::DenseMap<const llvm::Instruction *,
                         llvm::SmallVector<llvm::Function *, 2>>
      CachedCallees;
};

template <typename Problem, unsigned K>
using InterMonoSolver_P =
    InterMonoSolver<typename Problem::ProblemAnalysisTypes, K>;

} // namespace mono

