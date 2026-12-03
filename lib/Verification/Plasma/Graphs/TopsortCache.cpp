//===-- Verification/Plasma/Graphs/TopsortCache.cpp ------------------------===//
//
// Explicit instantiation for TopsortCache<Transition>.
//
//===----------------------------------------------------------------------===//

#include "Verification/Plasma/Graphs/TopsortCache.h"

#include "Verification/Plasma/Support/Transition.h"

template class lotus::plasma::TopsortCache<lotus::plasma::Transition>;
