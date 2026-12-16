#pragma once

#include "Dataflow/APA/APA.h"

namespace elimination {
namespace detail {
// These LLVM analyses all label edges with instructions. Neither the equation
// solver nor EAN needs the client-specific fact type or abstract domain.
struct InstructionTransferTypes {
  using n_t = llvm::Instruction *;
  using f_t = llvm::Function *;
  using transfer_t = llvm::Instruction *;
};
using InstructionAtom = InterSummaryTransferAtom<InstructionTransferTypes>;
// This matches the default call-string length of the built-in analyses.
// Other lengths still instantiate their own equation solver as usual.
using InstructionKey = SummaryContext<llvm::Instruction *, 2>::ContextKey;
} // namespace detail

template <typename AnalysisTypesT, unsigned K>
using InstructionSummarySolver =
    ForwardInterSummarySolver<AnalysisTypesT, K, detail::InstructionAtom>;

// Keep these declarations private to APADataFlow. Standalone users of the
// generic headers can still instantiate their own solvers without this library.
extern template class PathExprFactory<llvm::Instruction *>;
extern template class detail::SparseElimination<llvm::Instruction *>;
extern template class PathExprFactory<detail::InstructionAtom>;
extern template class PathSummaryEquationSolver<detail::InstructionKey,
                                                detail::InstructionAtom>;

namespace ean {
extern template std::vector<PathExprFactory<llvm::Instruction *>::Ref>
ean<llvm::Instruction *>(
    const std::vector<PathExprFactory<llvm::Instruction *>::Ref> &,
    const LawProfile &, const CostModel &, const Budget &,
    PathExprFactory<llvm::Instruction *> &, SaturationStats *, ExtractOptions);

using InstructionAtomFactory =
    PathExprFactory<elimination::detail::InstructionAtom>;
extern template std::vector<InstructionAtomFactory::Ref>
ean<elimination::detail::InstructionAtom>(
    const std::vector<InstructionAtomFactory::Ref> &, const LawProfile &,
    const CostModel &, const Budget &, InstructionAtomFactory &,
    SaturationStats *, ExtractOptions);
} // namespace ean
} // namespace elimination
