// FailureDirectedTrimmingPass: failure-directed program trimming (FDTrim).
// Ferles et al., ESEC/FSE'17.
//
// Inserts verifier.assume(...) that prune paths provably irrelevant to
// assertion failures while preserving equi-safety (paper §3 Def. Equi-safety,
// Def. Trimmed program).
//
// Core: infer safety condition SC(π) (φ ⇒ wp(s, true)); insert assume(¬SC(π))
// as trimming condition (necessary for failure; paper §5, Theorem 5.1).
//
// Paper §5 Program Instrumentation (modular):
//   1) Safe clone f.fdtrim.safe: assert→assume, error→assume(false); internal
//   calls→safe clones. 2) Wrap call f(args): if(⋆) call f.safe(args) else {
//   call f(args); assume(false); unreachable }. 3) Compute safety conditions
//   (paper §4 Fig. 3), negate, bound/simplify (paper §6), insert assumes.

#include "Alias/Infrastructure/AliasAnalysisWrapper/AliasAnalysisWrapper.h"
#include "Verification/Transform/FailureDirectedTrimming/FailureDirectedTrimming.h"
#include "Verification/Transform/FailureDirectedTrimming/FailureDirectedTrimmingImpl.h"

#include <iterator>

#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/Analysis/LoopInfo.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/PassManager.h>
#include <llvm/Pass.h>

using namespace llvm;

namespace {

static bool isSpecialVerifierCall(StringRef Name) {
  return isAssumeFunctionName(Name) || isAssumeNotFunctionName(Name) ||
         isAssertFunctionName(Name) || isErrorFunctionName(Name) ||
         isNondetFunctionName(Name);
}

static bool isFailContextCall(const CallBase &CB) {
  // A "failure-context" call is one created by wrapCallsInOriginalFunctions:
  // in the failure branch we emit:
  //   call f(...)
  //   assume(false)
  //   unreachable
  //
  // We use this predicate to detect functions that are ever called outside a
  // failure context; such functions are not instrumented because safe-clone
  // wrapping does not give us the same modular guarantee for their callees.
  const BasicBlock *BB = CB.getParent();
  if (!BB)
    return false;
  if (!isa<UnreachableInst>(BB->getTerminator()))
    return false;

  for (auto It = std::next(CB.getIterator()); It != BB->end(); ++It) {
    const Instruction *I = &*It;
    if (isa<DbgInfoIntrinsic>(I))
      continue;
    const auto *NextCB = dyn_cast<CallBase>(I);
    if (!NextCB)
      return false;
    Function *CF = getDirectCalledFunction(*NextCB);
    if (!CF || !isAssumeFunctionName(CF->getName()))
      return false;
    if (NextCB->arg_size() < 1)
      return false;
    if (auto *C = dyn_cast<ConstantInt>(NextCB->getArgOperand(0)))
      return C->isZero();
    return false;
  }
  return false;
}

static void collectInstrumentationPoints(
    Function &F, SmallVectorImpl<Instruction *> &Points) {
  SmallPtrSet<Instruction *, 32> Seen;
  auto addPoint = [&](Instruction *I) {
    if (I && Seen.insert(I).second)
      Points.push_back(I);
  };

  if (FDTrimInstrumentCalls) {
    for (Instruction &I : instructions(F)) {
      if (isa<DbgInfoIntrinsic>(&I))
        continue;
      auto *CB = dyn_cast<CallBase>(&I);
      if (!CB)
        continue;
      if (Function *CF = getDirectCalledFunction(*CB)) {
        if (isSpecialVerifierCall(CF->getName()))
          continue;
      }
      addPoint(&I);
    }
  }

  if (FDTrimInstrumentConditionals) {
    for (BasicBlock &BB : F) {
      Instruction *T = BB.getTerminator();
      if (isa<BranchInst>(T) || isa<SwitchInst>(T))
        addPoint(T);
    }
  }

  if (FDTrimInstrumentLoops && F.size() > 1) {
    DominatorTree DT;
    DT.recalculate(F);
    LoopInfo LI;
    LI.analyze(DT);
    for (Loop *L : LI.getLoopsInPreorder()) {
      if (BasicBlock *Header = L->getHeader())
        addPoint(firstNonPhiNonDbg(*Header));
    }
  }
}

} // namespace

bool runFailureDirectedTrimming(Module &M) {
  bool Changed = false;

  FunctionCallee AssumeFn = getVerifierAssume(M);
  NondetFactory Nondet(M);
  DerefUFFactory DerefUF(M);

  DenseMap<Function *, Function *> SafeOf = cloneSafeFunctions(M, AssumeFn);
  if (!SafeOf.empty())
    Changed = true;

  Changed |= wrapCallsInOriginalFunctions(M, AssumeFn, SafeOf, Nondet);

  if (SafeOf.empty() ||
      (!FDTrimInstrumentCalls && !FDTrimInstrumentConditionals &&
       !FDTrimInstrumentLoops))
    return Changed;

  DenseSet<const Function *> DoNotInstrument;
  DenseMap<Function *, SmallVector<Function *, 8>> DirectCallees;
  bool HasIndirectCalls = false;

  for (Function &F : M) {
    if (F.isDeclaration())
      continue;
    if (F.getName().endswith(".fdtrim.safe"))
      continue;

    SmallPtrSet<Function *, 8> SeenCallees;
    SmallVector<Function *, 8> Callees;
    for (Instruction &I : instructions(F)) {
      auto *CB = dyn_cast<CallBase>(&I);
      if (!CB)
        continue;
      Function *CF = getDirectCalledFunction(*CB);
      if (!CF) {
        if (!CB->isInlineAsm())
          HasIndirectCalls = true;
        continue;
      }
      if (SafeOf.count(CF) && !isFailContextCall(*CB))
        DoNotInstrument.insert(CF);
      if (!CF->isDeclaration() && !CF->getName().endswith(".fdtrim.safe") &&
          CB->getFunctionType() == CF->getFunctionType() &&
          !isSpecialVerifierCall(CF->getName()) &&
          SeenCallees.insert(CF).second) {
        Callees.push_back(CF);
      }
    }
    if (!Callees.empty())
      DirectCallees.try_emplace(&F, std::move(Callees));
  }

  if (HasIndirectCalls) {
    // If the module contains indirect calls, any function with its address
    // taken may be invoked without going through our call wrappers.
    // Conservatively skip instrumentation of such functions.
    for (auto &KV : SafeOf) {
      Function *F = KV.first;
      if (F && F->hasAddressTaken())
        DoNotInstrument.insert(F);
    }
  }

  // Collect instrumentation points up front; functions with no points need no
  // safety-condition instrumentation pass, and if no function has any points we
  // can skip HasAsrts, summaries, and alias analysis entirely.
  struct TargetInfo {
    Function *F = nullptr;
    SmallVector<Instruction *, 16> Points;
  };
  SmallVector<TargetInfo, 16> Targets;
  for (Function &F : M) {
    if (F.isDeclaration())
      continue;
    if (F.getName().endswith(".fdtrim.safe"))
      continue;
    if (!SafeOf.count(&F) || DoNotInstrument.count(&F))
      continue;

    TargetInfo TI;
    TI.F = &F;
    collectInstrumentationPoints(F, TI.Points);
    if (!TI.Points.empty())
      Targets.push_back(std::move(TI));
  }

  if (Targets.empty())
    return Changed;

  lotus::AAConfig AAConfig =
      lotus::parseAAConfigFromString(FDTrimAA, lotus::AAConfig::SeaDsa());
  LazyAliasAnalysis AA(M, AAConfig);

  HasAsrtsEnv Has = computeHasAsrts(M);

  ExprFactory EF(M.getContext());
  BoundVarManager BVM;
  SummaryEnv Env;

  if (FDTrimSummaryIterations > 0) {
    // Only compute summaries for functions actually called (directly or
    // transitively) by instrumented target functions, ordered bottom-up so
    // callees are summarized before their callers.
    SmallPtrSet<Function *, 32> Visited;
    SmallVector<Function *, 32> SummaryOrder;

    auto dfsPostOrder = [&](auto &Self, Function *F) -> void {
      if (!Visited.insert(F).second)
        return;
      auto It = DirectCallees.find(F);
      if (It != DirectCallees.end()) {
        for (Function *Callee : It->second)
          Self(Self, Callee);
      }
      SummaryOrder.push_back(F);
    };

    for (const TargetInfo &TI : Targets) {
      auto It = DirectCallees.find(TI.F);
      if (It == DirectCallees.end())
        continue;
      for (Function *Callee : It->second)
        dfsPostOrder(dfsPostOrder, Callee);
    }

    if (!SummaryOrder.empty()) {
      DenseMap<Function *, uint64_t> LastChangedEpoch;
      DenseMap<Function *, uint64_t> LastEvalEpoch;
      uint64_t Epoch = 0;

      for (unsigned It = 0; It < FDTrimSummaryIterations; ++It) {
        bool AnyChanged = false;
        for (Function *F : SummaryOrder) {
          if (It > 0) {
            uint64_t EvalEp = LastEvalEpoch.lookup(F);
            bool CalleeChanged = false;
            auto CIt = DirectCallees.find(F);
            if (CIt != DirectCallees.end()) {
              for (Function *C : CIt->second) {
                if (LastChangedEpoch.lookup(C) > EvalEp) {
                  CalleeChanged = true;
                  break;
                }
              }
            }
            if (!CalleeChanged)
              continue;
          }

          LastEvalEpoch[F] = Epoch;
          FunctionSCResult R = computeSafetyConditions(
              *F, EF, BVM, AA, Env, Has, /*RecordBeforeInst=*/false);
          ExprRef Prev = Env.Summaries.lookup(F);
          if (Prev != R.Summary) {
            Env.Summaries[F] = R.Summary;
            LastChangedEpoch[F] = ++Epoch;
            AnyChanged = true;
          }
        }
        if (!AnyChanged)
          break;
      }
    }
  }

  const bool UseZ3QE = (FDTrimQuantElim == "z3");
  std::unique_ptr<Z3QERunner> QERunner;
  const ExprRef FalseE = EF.boolConst(false);
  const ExprRef TrueE = EF.boolConst(true);

  for (TargetInfo &TI : Targets) {
    FunctionSCResult R = computeSafetyConditions(
        *TI.F, EF, BVM, AA, Env, Has, /*RecordBeforeInst=*/true);

    for (Instruction *P : TI.Points) {
      if (!P || !P->getParent())
        continue;
      auto It = R.BeforeInst.find(P);
      if (It == R.BeforeInst.end())
        continue;

      // Paper §5: TC(π) = ¬SC(π); paper §6: bound conjuncts (weaker = sound).
      ExprRef Safety = It->second;
      // ¬false = true, which is a trivial no-op assumption.
      if (!Safety || Safety == FalseE)
        continue;

      ExprRef TrimCond = negateForTrimming(EF, Safety);
      TrimCond = boundConjuncts(EF, TrimCond, FDTrimMaxConjuncts);

      if (UseZ3QE) {
        // Optional Z3 quantifier elimination on the trimming condition.
        // This can reduce the amount of nondeterminism introduced later.
        if (!QERunner)
          QERunner = std::make_unique<Z3QERunner>(EF, M);
        if (ExprRef QE = QERunner->run(TrimCond))
          TrimCond = QE;
      }

      if (!TrimCond || TrimCond == TrueE)
        continue;

      IRBuilder<> B(P);
      DenseMap<uint32_t, Value *> BoundVals;
      ExprRef NoExists =
          eliminateExistsByNondet(EF, TrimCond, B, M, Nondet, BoundVals);
      Value *CondV =
          codegenValue(EF, NoExists, B, BoundVals, M, Nondet, DerefUF);
      if (!CondV)
        continue;
      if (auto *C = dyn_cast<ConstantInt>(CondV)) {
        if (C->isOne())
          continue;
      }

      B.CreateCall(AssumeFn, CondV);
      Changed = true;
    }
  }

  return Changed;
}

PreservedAnalyses FailureDirectedTrimmingPass::run(Module &M,
                                                   ModuleAnalysisManager &) {
  bool Changed = runFailureDirectedTrimming(M);
  return Changed ? PreservedAnalyses::none() : PreservedAnalyses::all();
}

namespace {

class FailureDirectedTrimmingLegacyPass : public ModulePass {
public:
  static char ID;
  FailureDirectedTrimmingLegacyPass() : ModulePass(ID) {}

  bool runOnModule(Module &M) override { return runFailureDirectedTrimming(M); }
};

char FailureDirectedTrimmingLegacyPass::ID = 0;
static RegisterPass<FailureDirectedTrimmingLegacyPass>
    X("fdtrim", "Failure-directed program trimming", false, false);

} // namespace
