// Explicit instantiations for Interpreter types used by Sifa and SifaSymAbs.
#include "Verification/Sifa/Cfg/Transition.h"
#include "Verification/Sifa/Domain/Core/ReachabilityDomain.h"
#include "Verification/Sifa/Fluid/NeverFluid.h"
#include "Verification/Sifa/Interpreter/DagInterpreter.h"
#include "Verification/Sifa/Interpreter/IcfgInterpreter.h"
#include "Verification/Sifa/SifaSymAbs.h"
#include "Verification/Sifa/Summarizers/FixpointLoopSummarizer.h"
#include "Verification/Sifa/SymAbs/SifaSymAbsDomain.h"

template class lotus::sifa::DagInterpreter<lotus::sifa::Transition, bool>;
template class lotus::sifa::DagInterpreter<lotus::sifa::Transition,
                                           lotus::sifa::SymAbsState>;
template class lotus::sifa::IcfgInterpreter<bool>;
