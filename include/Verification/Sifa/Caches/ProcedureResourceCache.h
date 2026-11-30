//===-- Verification/Sifa/Caches/ProcedureResourceCache.h
//------------------===//
//
// Cache for ProcedureResources per procedure.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/IR/Function.h"

#include "Verification/Sifa/CallGraph.h"
#include "Verification/Sifa/Procedure/ProcedureResources.h"
#include "Verification/Sifa/Statistics/SifaStats.h"

#include <unordered_map>
#include <vector>

namespace llvm {
class BasicBlock;
class Module;
} // namespace llvm

namespace lotus {
namespace sifa {

class ProcedureResourceCache {
public:
  explicit ProcedureResourceCache(SifaStats &stats)
      : stats_(stats), callGraph_(nullptr), M_(nullptr) {}

  ProcedureResourceCache(SifaStats &stats, const CallGraph &cg,
                         const llvm::Module &M)
      : stats_(stats), callGraph_(&cg), M_(&M) {}

  /// Returns (possibly cached) ProcedureResources for \p F.
  /// When constructed with CallGraph, uses cg.locationsOfInterest(F) and
  /// cg.successorsOfInterest(F). Otherwise use the overload with explicit LOIs.
  const ProcedureResources &resourcesOf(const llvm::Function &F);

  const ProcedureResources &resourcesOf(const std::string &procedureName);

  /// Overload: explicit \p locationsOfInterest (e.g. when not using CallGraph).
  const ProcedureResources &
  resourcesOf(const llvm::Function &F,
              const std::vector<llvm::BasicBlock *> &locationsOfInterest);

private:
  struct Key {
    const llvm::Function *F = nullptr;
    std::vector<llvm::BasicBlock *> LOIs;
    std::vector<const llvm::Function *> enterCalls;

    bool operator==(const Key &o) const;
  };

  struct KeyHash {
    std::size_t operator()(const Key &k) const;
  };

  SifaStats &stats_;
  const CallGraph *callGraph_ = nullptr;
  const llvm::Module *M_ = nullptr;
  std::unordered_map<Key, ProcedureResources, KeyHash> cache_;
};

} // namespace sifa
} // namespace lotus

