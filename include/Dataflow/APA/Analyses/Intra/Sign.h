#pragma once

#include "llvm/IR/Function.h"
#include "llvm/IR/Instruction.h"
#include "llvm/IR/Value.h"

#include "Dataflow/APA/APA.h"
#include "Dataflow/APA/Domains/SignDomain.h"
#include "Dataflow/APA/LLVM/AliasSupport.h"
#include "Dataflow/APA/LLVM/ForwardProblem.h"

namespace llvm {
class AAResults;
} // namespace llvm

namespace elimination {

using SignResult =
    DataFlowResultT<llvm::Instruction *, SignMap, llvm::Instruction *>;

SignResult runIntraElimSign(llvm::Function *F, EliminationOptions Opts = {});

SignResult runIntraElimSign(llvm::Function *F, llvm::AAResults *AA,
                            EliminationOptions Opts = {});

SignResult runIntraElimSign(llvm::Function *F, const AliasOracle &Alias,
                            EliminationOptions Opts = {});

} // namespace elimination
