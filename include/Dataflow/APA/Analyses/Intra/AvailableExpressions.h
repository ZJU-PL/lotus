#pragma once

#include "llvm/Analysis/AliasAnalysis.h"
#include "llvm/Analysis/MemorySSA.h"
#include "llvm/Analysis/TargetLibraryInfo.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instruction.h"

#include "Dataflow/APA/APA.h"
#include "Dataflow/APA/Domains/AvailableExpressionsDomain.h"
#include "Dataflow/APA/LLVM/AliasSupport.h"
#include "Dataflow/APA/LLVM/ForwardProblem.h"

namespace elimination {

using AvailableExpressionsResult =
    DataFlowResultT<llvm::Instruction *, AvailableExpressionsFact,
                    llvm::Instruction *>;

AvailableExpressionsResult
runIntraElimAvailableExpressions(llvm::Function *F,
                                 EliminationOptions Opts = {});

AvailableExpressionsResult
runIntraElimAvailableExpressions(llvm::Function *F, llvm::AAResults *AA,
                                 EliminationOptions Opts = {});

AvailableExpressionsResult runIntraElimAvailableExpressions(
    llvm::Function *F, llvm::AAResults *AA, llvm::DominatorTree *DT,
    llvm::TargetLibraryInfo *TLI, EliminationOptions Opts = {});

AvailableExpressionsResult runIntraElimAvailableExpressions(
    llvm::Function *F, llvm::AAResults *AA, llvm::DominatorTree *DT,
    llvm::TargetLibraryInfo *TLI, llvm::MemorySSA *MSSA,
    EliminationOptions Opts = {});

AvailableExpressionsResult runIntraElimAvailableExpressions(
    llvm::Function *F, const AliasOracle &Alias,
    llvm::DominatorTree *DT = nullptr, llvm::TargetLibraryInfo *TLI = nullptr,
    llvm::MemorySSA *MSSA = nullptr, EliminationOptions Opts = {});

} // namespace elimination
