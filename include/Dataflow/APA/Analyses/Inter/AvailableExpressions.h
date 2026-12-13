#pragma once

#include "llvm/IR/Function.h"
#include "llvm/IR/Instruction.h"

#include "Dataflow/APA/APA.h"
#include "Dataflow/APA/Domains/AvailableExpressionsDomain.h"
#include "Dataflow/APA/LLVM/AliasSupport.h"

namespace llvm {
class AAResults;
} // namespace llvm

namespace elimination {

constexpr unsigned kDefaultInterElimAvailableExpressionsCallStringLength = 2;

using InterAvailableExpressionsResult =
    InterDataFlowResultT<kDefaultInterElimAvailableExpressionsCallStringLength,
                         AvailableExpressionsFact, llvm::Instruction *>;

InterAvailableExpressionsResult runInterElimAvailableExpressions(
    llvm::Function *Entry,
    const dataflow::controlflow::InterCFG *ICF = nullptr,
    EliminationOptions Options = defaultContextOptions());

InterAvailableExpressionsResult runInterElimAvailableExpressions(
    llvm::Function *Entry, llvm::AAResults *AA,
    const dataflow::controlflow::InterCFG *ICF = nullptr,
    EliminationOptions Options = defaultContextOptions());

InterAvailableExpressionsResult runInterElimAvailableExpressions(
    llvm::Function *Entry, const AliasOracle &Alias,
    const dataflow::controlflow::InterCFG *ICF = nullptr,
    EliminationOptions Options = defaultContextOptions());

InterAvailableExpressionsResult runInterSummaryElimAvailableExpressions(
    llvm::Function *Entry, const dataflow::controlflow::InterCFG *ICF = nullptr,
    PathSummaryEquationOptions Options = {});

InterAvailableExpressionsResult runInterSummaryElimAvailableExpressions(
    llvm::Function *Entry, llvm::AAResults *AA,
    const dataflow::controlflow::InterCFG *ICF = nullptr,
    PathSummaryEquationOptions Options = {});

InterAvailableExpressionsResult runInterSummaryElimAvailableExpressions(
    llvm::Function *Entry, const AliasOracle &Alias,
    const dataflow::controlflow::InterCFG *ICF = nullptr,
    PathSummaryEquationOptions Options = {});

} // namespace elimination
