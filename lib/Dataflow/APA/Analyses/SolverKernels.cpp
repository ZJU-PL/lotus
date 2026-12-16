#include "SolverKernels.h"

namespace elimination {
template class PathExprFactory<llvm::Instruction *>;
template class detail::SparseElimination<llvm::Instruction *>;
template class PathExprFactory<detail::InstructionAtom>;
template class PathSummaryEquationSolver<detail::InstructionKey,
                                         detail::InstructionAtom>;

namespace ean {
template std::vector<PathExprFactory<llvm::Instruction *>::Ref>
ean<llvm::Instruction *>(
    const std::vector<PathExprFactory<llvm::Instruction *>::Ref> &,
    const LawProfile &, const CostModel &, const Budget &,
    PathExprFactory<llvm::Instruction *> &, SaturationStats *, ExtractOptions);

template std::vector<InstructionAtomFactory::Ref>
ean<elimination::detail::InstructionAtom>(
    const std::vector<InstructionAtomFactory::Ref> &, const LawProfile &,
    const CostModel &, const Budget &, InstructionAtomFactory &,
    SaturationStats *, ExtractOptions);
} // namespace ean
} // namespace elimination
