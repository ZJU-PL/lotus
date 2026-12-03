//===-- Verification/Plasma/Caches/TopsortCache.cpp ------------------------===//
//
// Explicit instantiation for TopsortCache<Transition>.
//
//===----------------------------------------------------------------------===//

#include "Verification/Plasma/Caches/TopsortCache.h"

#include "Verification/Plasma/Cfg/Transition.h"

template class lotus::plasma::TopsortCache<lotus::plasma::Transition>;
