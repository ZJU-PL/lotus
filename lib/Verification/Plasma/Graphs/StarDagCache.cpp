//===-- Verification/Plasma/Graphs/StarDagCache.cpp
//--------------------------===//
//
// Explicit instantiation for StarDagCache<Transition>.
//
//===----------------------------------------------------------------------===//

#include "Verification/Plasma/Graphs/StarDagCache.h"

#include "Verification/Plasma/Support/Transition.h"

template class lotus::plasma::StarDagCache<lotus::plasma::Transition>;
