#pragma once

// EAN top-level entry point: the compiler-style optimizer pass between
// path-expression construction and interpretation.
//
//   ean(R, L, C, B, F, stats, opts) : import R into a canonical e-graph, run
//   guarded/budgeted saturation, extract the cheapest equivalent shared DAG
//   under cost model C (reuse-aware, Eq. 5), and export it back into factory F
//   — one Ref per input root.
//
// Fail-safe (paper §III.D, requirement R2 / termination): if anything throws or
// the result shape is wrong, EAN returns the original root batch R unchanged.
// By root preservation (I3) this fallback is always available and never worse
// than the input for analysis semantics. An incorrect client law profile is a
// client bug and remains outside this guarantee.

#include <limits>
#include <optional>
#include <vector>

#include "Dataflow/APA/Core/PathExpr.h"
#include "Dataflow/APA/EAN/BatchExtract.h"
#include "Dataflow/APA/EAN/Budget.h"
#include "Dataflow/APA/EAN/CostFn.h"
#include "Dataflow/APA/EAN/CostModel.h"
#include "Dataflow/APA/EAN/DagStats.h"
#include "Dataflow/APA/EAN/Export.h"
#include "Dataflow/APA/EAN/ExtractOptions.h"
#include "Dataflow/APA/EAN/Import.h"
#include "Dataflow/APA/EAN/LawProfile.h"
#include "Dataflow/APA/EAN/Saturate.h"

namespace elimination {
namespace ean {

template <typename TransferT>
std::vector<typename PathExprFactory<TransferT>::Ref>
ean(const std::vector<typename PathExprFactory<TransferT>::Ref> &R,
    const LawProfile &L, const CostModel &C, const Budget &B,
    PathExprFactory<TransferT> &F, SaturationStats *stats = nullptr,
    ExtractOptions opts = {}) {
  // Invocation gate: below the raw-node threshold, saturation cannot repay its
  // overhead — return the input verbatim (root preservation, I3).
  std::optional<std::size_t> inputUniqueNodes;
  if (opts.gateMinNodes > 0) {
    inputUniqueNodes = computeDagStats<TransferT>(R).uniqueNodes;
    if (*inputUniqueNodes < opts.gateMinNodes) {
      return R;
    }
  }
  try {
    auto imp = importCanonical<TransferT>(R);

    // Plateau signal: cheap tree cost (M3) or the full reuse-aware Eq. 5 cost,
    // switchable via opts.plateauMode. When the caller does not inspect
    // SaturationStats and plateauLimit cannot trigger before roundLimit, skip
    // per-round extraction cleanly.
    const bool trackCost =
        (stats != nullptr) ||
        (B.plateauLimit != std::numeric_limits<std::size_t>::max() &&
         B.plateauLimit < B.roundLimit);
    PathCostFn tree_fn(C);
    SaturationStats st;
    if (opts.plateauMode == ExtractOptions::PlateauCost::Dag) {
      st = saturate(
          imp.g, imp.roots, L, B, opts,
          [&](Graph &g, const std::vector<Id> &roots) {
            return reuseAwareCost(g, roots, C, opts);
          },
          trackCost);
    } else {
      st = saturate(
          imp.g, imp.roots, L, B, opts,
          [&](Graph &g, const std::vector<Id> &roots) {
            return extractCost(g, roots, tree_fn);
          },
          trackCost);
    }
    if (stats) {
      *stats = st;
    }

    // Final export: reuse-aware best selection from the (grown) e-graph,
    // exporting directly from the dense selection without materializing an
    // intermediate unordered_map over unreachable e-classes.
    std::vector<typename PathExprFactory<TransferT>::Ref> out;
    reuseAwareExtractWith(
        imp.g, imp.roots, C, opts,
        [&](const detail::ExtractionGraph &graph,
            const std::vector<std::uint32_t> &best, double) {
          out = exportBatchWithVisitor<TransferT>(
              imp, F, [&](Id c, auto &&emit) {
                const std::uint32_t slot = graph.slotOf(c);
                graph.visitNode(best[slot], emit);
              });
        });
    if (out.size() != R.size()) {
      return R; // shape mismatch: fall back
    }
    // Monotone guard: never return a batch larger than the input (I3 extended
    // to output quality). Keeps EAN from degrading an already-compact input.
    if (opts.monotoneGuard) {
      const std::size_t baseNodes =
          inputUniqueNodes ? *inputUniqueNodes
                           : computeDagStats<TransferT>(R).uniqueNodes;
      if (computeDagStats<TransferT>(out).uniqueNodes > baseNodes) {
        return R;
      }
    }
    return out;
  } catch (...) {
    return R; // resource/internal failure: fall back to the original batch
  }
}

} // namespace ean
} // namespace elimination

