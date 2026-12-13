#pragma once

#include "llvm/IR/Function.h"
#include "llvm/IR/Instruction.h"

#include "Dataflow/APA/APA.h"
#include "Dataflow/APA/Domains/KnownBitsDomain.h"
#include "Dataflow/APA/LLVM/AliasSupport.h"
#include "Dataflow/APA/LLVM/ForwardProblem.h"

namespace llvm {
class AAResults;
} // namespace llvm

namespace elimination {

using KnownBitsResult =
    DataFlowResultT<llvm::Instruction *, KnownBitsState, KnownBitsEdgeTransfer>;

KnownBitsResult runIntraElimKnownBits(llvm::Function *F,
                                        EliminationOptions Opts = {});

KnownBitsResult runIntraElimKnownBits(llvm::Function *F, llvm::AAResults *AA,
                                        EliminationOptions Opts = {});

KnownBitsResult runIntraElimKnownBits(llvm::Function *F,
                                        const AliasOracle &Alias,
                                        EliminationOptions Opts = {});

} // namespace elimination
