//===-- Verification/Plasma/Caches/StarDagCache.cpp
//--------------------------===//
//
// Explicit instantiation for StarDagCache<Transition>.
//
//===----------------------------------------------------------------------===//

#include "Verification/Plasma/Caches/StarDagCache.h"

#include "Verification/Plasma/Cfg/Transition.h"

template class lotus::plasma::StarDagCache<lotus::plasma::Transition>;
