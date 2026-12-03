// Explicit instantiations for RegexDag types used by ProcedureResources and
// DagInterpreter.
#include "Verification/Plasma/Cfg/Transition.h"
#include "Verification/Plasma/RegexDag/BackwardClosedOverlay.h"
#include "Verification/Plasma/RegexDag/RegexDag.h"
#include "Verification/Plasma/RegexDag/RegexDagNode.h"

template class lotus::plasma::RegexDag<lotus::plasma::Transition>;
template class lotus::plasma::RegexDagNode<lotus::plasma::Transition>;
template class lotus::plasma::BackwardClosedOverlay<lotus::plasma::Transition>;
