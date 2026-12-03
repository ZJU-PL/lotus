// Explicit instantiations for Interpreter types used by Plasma and PlasmaSymAbs.
#include "Verification/Plasma/Cfg/Transition.h"
#include "Verification/Plasma/Domain/Core/ReachabilityDomain.h"
#include "Verification/Plasma/Fluid/NeverFluid.h"
#include "Verification/Plasma/Interpreter/DagInterpreter.h"
#include "Verification/Plasma/Interpreter/IcfgInterpreter.h"
#include "Verification/Plasma/PlasmaSymAbs.h"
#include "Verification/Plasma/Summarizers/FixpointLoopSummarizer.h"
#include "Verification/Plasma/SymAbs/PlasmaSymAbsDomain.h"

template class lotus::plasma::DagInterpreter<lotus::plasma::Transition, bool>;
template class lotus::plasma::DagInterpreter<lotus::plasma::Transition,
                                           lotus::plasma::SymAbsState>;
template class lotus::plasma::IcfgInterpreter<bool>;
