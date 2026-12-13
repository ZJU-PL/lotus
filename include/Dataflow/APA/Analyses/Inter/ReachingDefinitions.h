#pragma once

#include "llvm/Analysis/AliasAnalysis.h"
#include "llvm/Analysis/MemorySSA.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instruction.h"

#include "Dataflow/APA/APA.h"
#include "Dataflow/APA/Domains/ReachingDefinitionsDomain.h"
#include "Dataflow/APA/LLVM/AliasSupport.h"

namespace elimination {

constexpr unsigned kDefaultInterElimReachingDefinitionsCallStringLength = 2;

using InterReachingDefinitionsResult =
    InterDataFlowResultT<kDefaultInterElimReachingDefinitionsCallStringLength,
                         ReachingDefinitionsFact, llvm::Instruction *>;

InterReachingDefinitionsResult runInterElimReachingDefinitions(
    llvm::Function *Entry, llvm::AAResults *AA = nullptr,
    llvm::MemorySSA *MSSA = nullptr,
    const dataflow::controlflow::InterCFG *ICF = nullptr,
    EliminationOptions Options = defaultContextOptions());

InterReachingDefinitionsResult runInterElimReachingDefinitions(
    llvm::Function *Entry, const AliasOracle &Alias,
    llvm::MemorySSA *MSSA = nullptr,
    const dataflow::controlflow::InterCFG *ICF = nullptr,
    EliminationOptions Options = defaultContextOptions());

InterReachingDefinitionsResult runInterSummaryElimReachingDefinitions(
    llvm::Function *Entry, llvm::AAResults *AA = nullptr,
    llvm::MemorySSA *MSSA = nullptr,
    const dataflow::controlflow::InterCFG *ICF = nullptr,
    PathSummaryEquationOptions Options = {});

InterReachingDefinitionsResult runInterSummaryElimReachingDefinitions(
    llvm::Function *Entry, const AliasOracle &Alias,
    llvm::MemorySSA *MSSA = nullptr,
    const dataflow::controlflow::InterCFG *ICF = nullptr,
    PathSummaryEquationOptions Options = {});

} // namespace elimination
