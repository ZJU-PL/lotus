//===-- Verification/Plasma/Graphs/ProcedureResources.h ------------------===//
//
// Procedure-level resources: RegexDag and overlays.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Verification/Plasma/Support/Transition.h"
#include "Verification/Plasma/Graphs/ProcedureGraph.h"
#include "Verification/Plasma/Graphs/RegexDag/BackwardClosedOverlay.h"
#include "Verification/Plasma/Graphs/RegexDag/RegexDag.h"
#include "Verification/Plasma/Support/PlasmaStats.h"

#include <vector>

namespace llvm {
class BasicBlock;
class Function;
} // namespace llvm

namespace lotus {
namespace plasma {

class ProcedureResources {
public:
  /// Build resources with LOIs only (no enter-call markers in overlay).
  ProcedureResources(
      PlasmaStats &stats, const llvm::Function &F,
      const std::vector<llvm::BasicBlock *> &locationsOfInterest);

  ProcedureResources(
      PlasmaStats &stats, const llvm::Function &F,
      const std::vector<llvm::BasicBlock *> &locationsOfInterest,
      const std::vector<const llvm::Function *> &enterCallsOfInterest);

  /// The regex DAG built from (entry -> LOI/EXIT[/enter-call]) path
  /// expressions.
  ///
  /// The DAG contains:
  /// - a path expression for each LOI, with a LocationMarkerTransition
  /// appended,
  /// - a path expression to the EXIT sentinel (`nullptr`), also marked, so that
  ///   "analyze to return" can be phrased as "interpret for the exit marker",
  /// - optionally, unmarked call-site path expressions used to represent
  ///   "enter call without return" (added as exclusive overlay nodes).
  const RegexDag<Transition> &getRegexDag() const;
  /// Backward-closed overlay including LOI markers (inclusive).
  const BackwardClosedOverlay<Transition> &getDagOverlayPathToLois() const;
  /// Backward-closed overlay including the EXIT marker (inclusive).
  const BackwardClosedOverlay<Transition> &getDagOverlayPathToReturn() const;
  /// Overlay including both LOI markers and return (for interprocedural
  /// interpretWithCalls).
  const BackwardClosedOverlay<Transition> &
  getDagOverlayPathToLoisAndReturn() const;
  const BackwardClosedOverlay<Transition> &
  getDagOverlayPathToLoisAndEnterCalls() const;

private:
  RegexDag<Transition> regexDag_;
  BackwardClosedOverlay<Transition> overlayToLois_;
  BackwardClosedOverlay<Transition> overlayToReturn_;
  BackwardClosedOverlay<Transition> overlayToLoisAndReturn_;
  /// Separate overlay for LOIs + enter-call markers (no EXIT marker).
  BackwardClosedOverlay<Transition> overlayToLoisAndEnterCalls_;
};

} // namespace plasma
} // namespace lotus

