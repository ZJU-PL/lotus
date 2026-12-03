//===-- Verification/Plasma/Procedure/ProcedureGraphBuilder.h
//----------------===//
//
// Builds procedure graphs from LLVM functions.
//
// Optionally restricts the graph to nodes backward-reachable from exit and
// locations of interest. For future ICFG integration, enter-calls-of-interest
// can be supplied to add dead-end edges for "enter call without return".
// Interprocedural call splitting currently applies to direct implemented calls
// only; unresolved indirect calls stay inside the raw block transfer.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Verification/Plasma/Procedure/ProcedureGraph.h"
#include "Verification/Plasma/Statistics/PlasmaStats.h"

#include <vector>

namespace llvm {
class BasicBlock;
class Function;
} // namespace llvm

namespace lotus {
namespace plasma {

/// Builds ProcedureGraph from an LLVM function, optionally restricted to
/// backward-reachable nodes from exit and locations of interest (LOIs).
///
/// The "restricted" variant computes a backward slice of the CFG:
/// 1) Start from EXIT (nullptr) and all LOI blocks.
/// 2) Walk predecessors backwards until a fixpoint.
/// 3) Emit the induced subgraph on the reached set (including return-to-EXIT
/// edges).
class ProcedureGraphBuilder {
public:
  using Node = ProcedureGraph::Node;

  explicit ProcedureGraphBuilder(PlasmaStats &stats, const llvm::Function &F);

  /// Build a procedure graph containing entry, exit, LOIs, and all nodes/edges
  /// on backward paths from exit and LOIs. If \p locationsOfInterest is empty
  /// and \p restrictToReachable is false, the graph is the full CFG.
  ///
  /// This is a performance optimization: if you only care about reaching a
  /// small set of LOIs, it can be much cheaper to build regex/DAG resources on
  /// the restricted graph than on the full CFG.
  ProcedureGraph
  graphOfProcedure(const std::vector<llvm::BasicBlock *> &locationsOfInterest,
                   bool restrictToReachable = true);

  ProcedureGraph graphOfProcedure(
      const std::vector<llvm::BasicBlock *> &locationsOfInterest,
      const std::vector<const llvm::Function *> &enterCallsOfInterest,
      bool restrictToReachable = true);

private:
  PlasmaStats &stats_;
  const llvm::Function &F_;
};

} // namespace plasma
} // namespace lotus

