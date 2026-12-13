#pragma once

#include "llvm/IR/Function.h"
#include "llvm/IR/Instruction.h"

#include "Dataflow/APA/APA.h"
#include "Dataflow/APA/Domains/KnownBitsDomain.h"
#include "Dataflow/APA/LLVM/AliasSupport.h"

namespace llvm {
class AAResults;
} // namespace llvm

namespace elimination {

constexpr unsigned kDefaultInterElimKnownBitsCallStringLength = 2;

using InterKnownBitsResult =
    InterDataFlowResultT<kDefaultInterElimKnownBitsCallStringLength,
                         KnownBitsState, KnownBitsEdgeTransfer>;

InterKnownBitsResult
runInterElimKnownBits(llvm::Function *Entry,
                      const dataflow::controlflow::InterCFG *ICF = nullptr,
                      EliminationOptions Options = defaultContextOptions());

InterKnownBitsResult
runInterElimKnownBits(llvm::Function *Entry, llvm::AAResults *AA,
                      const dataflow::controlflow::InterCFG *ICF = nullptr,
                      EliminationOptions Options = defaultContextOptions());

InterKnownBitsResult
runInterElimKnownBits(llvm::Function *Entry, const AliasOracle &Alias,
                      const dataflow::controlflow::InterCFG *ICF = nullptr,
                      EliminationOptions Options = defaultContextOptions());

InterKnownBitsResult
runInterSummaryElimKnownBits(llvm::Function *Entry,
                             const dataflow::controlflow::InterCFG *ICF = nullptr,
                             PathSummaryEquationOptions Options = {});

InterKnownBitsResult
runInterSummaryElimKnownBits(llvm::Function *Entry, llvm::AAResults *AA,
                             const dataflow::controlflow::InterCFG *ICF = nullptr,
                             PathSummaryEquationOptions Options = {});

InterKnownBitsResult
runInterSummaryElimKnownBits(llvm::Function *Entry, const AliasOracle &Alias,
                             const dataflow::controlflow::InterCFG *ICF = nullptr,
                             PathSummaryEquationOptions Options = {});

} // namespace elimination
