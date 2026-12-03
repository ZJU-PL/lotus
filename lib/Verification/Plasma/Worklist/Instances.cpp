// Explicit instantiations for Worklist types used by DagInterpreter and
// IcfgInterpreter.
#include "llvm/IR/Function.h"

#include "Verification/Plasma/Cfg/Transition.h"
#include "Verification/Plasma/RegexDag/RegexDagNode.h"
#include "Verification/Plasma/PlasmaSymAbs.h"
#include "Verification/Plasma/Worklist/PriorityWorklist.h"

template class lotus::plasma::PriorityWorklist<
    lotus::plasma::RegexDagNode<lotus::plasma::Transition> *, bool>;
template class lotus::plasma::PriorityWorklist<
    lotus::plasma::RegexDagNode<lotus::plasma::Transition> *,
    lotus::plasma::SymAbsState>;
template class lotus::plasma::PriorityWorklist<const llvm::Function *, bool>;
