// Explicit instantiations for Summarizer types used by Plasma and PlasmaSymAbs.
#include "Verification/Plasma/Cfg/Transition.h"
#include "Verification/Plasma/Domain/Core/ReachabilityDomain.h"
#include "Verification/Plasma/Fluid/NeverFluid.h"
#include "Verification/Plasma/Interpreter/DagInterpreter.h"
#include "Verification/Plasma/PlasmaSymAbs.h"
#include "Verification/Plasma/Summarizers/FixpointLoopSummarizer.h"
#include "Verification/Plasma/SymAbs/PlasmaSymAbsDomain.h"

template class lotus::plasma::FixpointLoopSummarizer<lotus::plasma::Transition,
                                                   bool>;
template class lotus::plasma::FixpointLoopSummarizer<lotus::plasma::Transition,
                                                   lotus::plasma::SymAbsState>;
