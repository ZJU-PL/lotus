/*
 * LLVM IFDS flow-function helpers (Lotus counterpart to Phasar LLVM helpers)
 */

#pragma once

#include <algorithm>
#include <type_traits>

#include <llvm/IR/Constants.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/GlobalValue.h>
#include <llvm/IR/Instructions.h>

namespace ifds {
namespace flow {

namespace detail {

template <typename Fact> struct NeverZeroFact {
  bool operator()(const Fact &) const { return false; }
};

template <typename Fact> struct NeverGlobalFact {
  bool operator()(const Fact &) const { return false; }
};

struct NoPostProcess {
  template <typename FactSet> void operator()(FactSet &) const {}
};

struct NoVarArgMapping {
  template <typename FactSet, typename Fact>
  void operator()(const llvm::CallBase *, const llvm::Function *, unsigned,
                  const Fact &, FactSet &) const {}
};

} // namespace detail

template <typename FactSet, typename Fact, typename ShouldPropagate,
          typename MakeFact>
void map_facts_to_callee(const llvm::CallBase *Call,
                         const llvm::Function *Callee, const Fact &Source,
                         FactSet &Out, ShouldPropagate &&ShouldPropagateArg,
                         MakeFact &&MakeMappedFact) {
  if (!Call || !Callee || Callee->isDeclaration()) {
    return;
  }

  auto ParamIt = Callee->arg_begin();
  auto ParamEnd = Callee->arg_end();
  const unsigned CallArgs = Call->arg_size();
  for (unsigned I = 0; I < CallArgs && ParamIt != ParamEnd; ++I, ++ParamIt) {
    const llvm::Value *Actual = Call->getArgOperand(I);
    if (!Actual) {
      continue;
    }
    const llvm::Argument *Formal = &*ParamIt;

    if (ShouldPropagateArg(Actual, Formal, Source)) {
      Out.insert(MakeMappedFact(Actual, Formal, Source));
    }
  }
}

template <typename FactSet, typename Fact, typename ShouldPropagate,
          typename MakeFact, typename IsZero, typename IsGlobal,
          typename HandleVarArg = detail::NoVarArgMapping>
void map_facts_to_callee_with_policies(
    const llvm::CallBase *Call, const llvm::Function *Callee,
    const Fact &Source, FactSet &Out, ShouldPropagate &&ShouldPropagateArg,
    MakeFact &&MakeMappedFact, IsZero &&IsZeroFact, IsGlobal &&IsGlobalFact,
    bool PropagateGlobals = true, bool PropagateZero = true,
    HandleVarArg &&HandleVarArgs = {}) {
  if (!Call || !Callee || Callee->isDeclaration()) {
    return;
  }

  if (IsZeroFact(Source)) {
    if (PropagateZero) {
      Out.insert(Source);
    }
    return;
  }

  if (IsGlobalFact(Source) && PropagateGlobals) {
    Out.insert(Source);
  }

  unsigned ActualIndex = 0;
  for (const llvm::Argument &Formal : Callee->args()) {
    if (ActualIndex >= Call->arg_size()) {
      break;
    }

    if (Formal.hasStructRetAttr()) {
      ++ActualIndex;
      continue;
    }

    const llvm::Value *Actual = Call->getArgOperand(ActualIndex++);
    if (!Actual) {
      continue;
    }

    if (ShouldPropagateArg(Actual, &Formal, Source)) {
      Out.insert(MakeMappedFact(Actual, &Formal, Source));
    }
  }

  if (ActualIndex < Call->arg_size()) {
    HandleVarArgs(Call, Callee, ActualIndex, Source, Out);
  }
}

template <typename FactSet, typename Fact, typename ShouldPropagateParam,
          typename MakeMappedParamFact, typename ShouldPropagateRet,
          typename MakeMappedRetFact>
void map_facts_to_caller(const llvm::CallBase *Call,
                         const llvm::Function *Callee, const Fact &Source,
                         FactSet &Out,
                         ShouldPropagateParam &&ShouldPropagateParameter,
                         MakeMappedParamFact &&MakeParamFact,
                         ShouldPropagateRet &&ShouldPropagateReturn,
                         MakeMappedRetFact &&MakeReturnFact) {
  if (!Call || !Callee) {
    return;
  }

  if (!Callee->isDeclaration()) {
    auto ParamIt = Callee->arg_begin();
    auto ParamEnd = Callee->arg_end();
    const unsigned CallArgs = Call->arg_size();
    for (unsigned I = 0; I < CallArgs && ParamIt != ParamEnd; ++I, ++ParamIt) {
      const llvm::Value *Actual = Call->getArgOperand(I);
      if (!Actual) {
        continue;
      }
      const llvm::Argument *Formal = &*ParamIt;
      if (ShouldPropagateParameter(Formal, Actual, Source)) {
        Out.insert(MakeParamFact(Formal, Actual, Source));
      }
    }

    for (const llvm::BasicBlock &BB : *Callee) {
      const auto *Ret = llvm::dyn_cast_or_null<llvm::ReturnInst>(BB.getTerminator());
      if (!Ret) {
        continue;
      }
      const llvm::Value *RetVal = Ret->getReturnValue();
      if (ShouldPropagateReturn(RetVal, Source)) {
        Out.insert(MakeReturnFact(RetVal, Source));
      }
    }
  }
}

template <typename FactSet, typename Fact, typename ShouldPropagateParam,
          typename MakeMappedParamFact, typename ShouldPropagateRet,
          typename MakeMappedRetFact, typename IsZero, typename IsGlobal,
          typename PostProcess = detail::NoPostProcess>
void map_facts_to_caller_from_exit(
    const llvm::CallBase *Call, const llvm::Instruction *ExitInst,
    const Fact &Source, FactSet &Out,
    ShouldPropagateParam &&ShouldPropagateParameter,
    MakeMappedParamFact &&MakeParamFact,
    ShouldPropagateRet &&ShouldPropagateReturn,
    MakeMappedRetFact &&MakeReturnFact, IsZero &&IsZeroFact,
    IsGlobal &&IsGlobalFact, bool PropagateGlobals = true,
    bool PropagateZero = true, PostProcess &&PostProcessFacts = {}) {
  if (IsZeroFact(Source)) {
    if (PropagateZero) {
      Out.insert(Source);
    }
  } else if (IsGlobalFact(Source) && PropagateGlobals) {
    Out.insert(Source);
  }

  if (!Call || !ExitInst) {
    PostProcessFacts(Out);
    return;
  }

  const llvm::Function *Callee = ExitInst->getFunction();
  if (Callee && !Callee->isDeclaration()) {
    unsigned ActualIndex = 0;
    for (const llvm::Argument &Formal : Callee->args()) {
      if (ActualIndex >= Call->arg_size()) {
        break;
      }

      if (Formal.hasStructRetAttr()) {
        ++ActualIndex;
        continue;
      }

      const llvm::Value *Actual = Call->getArgOperand(ActualIndex++);
      if (!Actual) {
        continue;
      }

      if (ShouldPropagateParameter(&Formal, Actual, Source)) {
        Out.insert(MakeParamFact(&Formal, Actual, Source));
      }
    }
  }

  if (const auto *Ret = llvm::dyn_cast<llvm::ReturnInst>(ExitInst)) {
    const llvm::Value *RetVal = Ret->getReturnValue();
    if (RetVal && ShouldPropagateReturn(RetVal, Source)) {
      Out.insert(MakeReturnFact(RetVal, Source));
    }
  }

  PostProcessFacts(Out);
}

template <typename FactSet, typename Fact, typename ShouldKill>
void map_facts_alongside_callsite(const llvm::CallBase *Call,
                                  const Fact &Source, FactSet &Out,
                                  ShouldKill &&ShouldKillArg) {
  if (!Call) {
    return;
  }
  bool Killed = false;
  for (unsigned I = 0; I < Call->arg_size(); ++I) {
    const llvm::Value *Arg = Call->getArgOperand(I);
    if (Arg && ShouldKillArg(Arg, Source)) {
      Killed = true;
      break;
    }
  }
  if (!Killed) {
    Out.insert(Source);
  }
}

template <typename FactSet, typename Fact, typename ShouldKill, typename IsZero,
          typename IsGlobal>
void map_facts_alongside_callsite_with_policies(
    const llvm::CallBase *Call, const Fact &Source, FactSet &Out,
    ShouldKill &&ShouldKillArg, IsZero &&IsZeroFact, IsGlobal &&IsGlobalFact,
    bool PropagateGlobals = true, bool PropagateZero = true) {
  if (!Call) {
    return;
  }

  if (IsZeroFact(Source)) {
    if (PropagateZero) {
      Out.insert(Source);
    }
    return;
  }

  if (IsGlobalFact(Source)) {
    if (PropagateGlobals) {
      Out.insert(Source);
    }
    return;
  }

  bool Killed = false;
  for (unsigned I = 0; I < Call->arg_size(); ++I) {
    const llvm::Value *Arg = Call->getArgOperand(I);
    if (Arg && ShouldKillArg(Arg, Source)) {
      Killed = true;
      break;
    }
  }
  if (!Killed) {
    Out.insert(Source);
  }
}

} // namespace flow
} // namespace ifds
