// Explicit instantiations for Fluid types used by Plasma and PlasmaSymAbs.
#include "Verification/Plasma/Fluid/NeverFluid.h"
#include "Verification/Plasma/PlasmaSymAbs.h"

template class lotus::plasma::NeverFluid<bool>;
template class lotus::plasma::NeverFluid<lotus::plasma::SymAbsState>;
