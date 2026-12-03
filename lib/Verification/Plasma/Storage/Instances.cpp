// Explicit instantiations for Storage types used by Plasma and PlasmaSymAbs.
#include "llvm/IR/BasicBlock.h"

#include "Verification/Plasma/PlasmaSymAbs.h"
#include "Verification/Plasma/Storage/MapBasedStorage.h"

template class lotus::plasma::MapBasedStorage<const llvm::BasicBlock *, bool>;
template class lotus::plasma::MapBasedStorage<const llvm::BasicBlock *,
                                            lotus::plasma::SymAbsState>;
