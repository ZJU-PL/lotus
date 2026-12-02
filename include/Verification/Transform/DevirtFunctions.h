//===-- Verification/Transform/DevirtFunctions.h --------------------------===//
//
// Sound closed-target indirect-call devirtualization for verification.
//
// Converts indirect calls whose candidate target set is known closed (e.g. via
// SeaDsa CompleteCallGraph) into guarded direct calls so intraprocedural,
// interprocedural, and region analyses can inspect callees directly.
//
//===----------------------------------------------------------------------===//

#pragma once

#include <functional>
#include <vector>

namespace llvm {
class CallBase;
class Function;
class Instruction;
class Module;
} // namespace llvm

namespace lotus {
namespace verification {
namespace transform {

struct DevirtStats {
  unsigned numIndirectCalls = 0;
  unsigned numResolvedCalls = 0;
  unsigned numPromotedSingle = 0;
  unsigned numPromotedMulti = 0;
  unsigned numSkipped = 0;
};

/// Callback querying candidate callees for \p CB.
/// Must populate \p outTargets, \p outIsClosed, and \p outMayBeNull and return
/// true if resolution info is available.
using IndirectCallTargetResolver = std::function<bool(
    llvm::CallBase &CB, std::vector<llvm::Function *> &outTargets,
    bool &outIsClosed, bool &outMayBeNull)>;

/// Optional callback invoked when devirtualization introduces a new call,
/// cast, or PHI node representing the result of \p origCB.
using DerivedValueCallback =
    std::function<void(llvm::CallBase &origCB, llvm::Instruction &derivedInst)>;

/// Devirtualize closed indirect call sites in \p M with up to \p maxTargets
/// type-compatible candidate callees. Returns true if \p M was modified.
bool devirtualizeIndirectCalls(
    llvm::Module &M, const IndirectCallTargetResolver &resolver,
    unsigned maxTargets = 16, DevirtStats *stats = nullptr,
    const DerivedValueCallback &onDerivedValue = {});

} // namespace transform
} // namespace verification
} // namespace lotus
