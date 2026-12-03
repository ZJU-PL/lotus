//===-- Verification/Plasma/Graphs/RegexDag/RegexStatUtils.h ---------------------===//
//
// Regex/path-expression operations with PlasmaStats timing.
//
// Wraps PathExpressionComputer, RegexToDag, RegexDagCompressor with stats so
// timing and node counts are recorded in one place.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "Utils/Algorithms/PathExpressions/LabeledGraph.h"
#include "Utils/Algorithms/PathExpressions/PathExpressionComputer.h"
#include "Utils/Algorithms/PathExpressions/Regex.h"
#include "Verification/Plasma/Graphs/RegexDag/RegexDag.h"
#include "Verification/Plasma/Graphs/RegexDag/RegexDagCompressor.h"
#include "Verification/Plasma/Graphs/RegexDag/RegexToDag.h"
#include "Verification/Plasma/Support/PlasmaStats.h"

namespace lotus {
namespace plasma {

template <typename N, typename L>
lotus::pathexpressions::PathExpressionComputer<N, L>
createPEComputer(PlasmaStats &stats,
                 const lotus::pathexpressions::ILabeledGraph<N, L> &graph);

template <typename N, typename L>
lotus::pathexpressions::RegexRef<L>
exprBetween(PlasmaStats &stats,
            lotus::pathexpressions::PathExpressionComputer<N, L> &peComputer,
            const N &source, const N &target);

template <typename L> RegexToDag<L> createRegexToDag(PlasmaStats &stats);

template <typename L>
RegexDagNode<L> *addToDag(PlasmaStats &stats, RegexToDag<L> &regexToDag,
                          const lotus::pathexpressions::RegexRef<L> &regex);

template <typename L>
RegexDag<L> getDagAndReset(PlasmaStats &stats, RegexToDag<L> &regexToDag);

template <typename L> void compress(PlasmaStats &stats, RegexDag<L> &dag);

template <typename L>
RegexDag<L> regexToDag(PlasmaStats &stats,
                       const lotus::pathexpressions::RegexRef<L> &regex);

//--- Implementations ----------------------------------------------------------

template <typename N, typename L>
lotus::pathexpressions::PathExpressionComputer<N, L>
createPEComputer(PlasmaStats &stats,
                 const lotus::pathexpressions::ILabeledGraph<N, L> &graph) {
  stats.start(PlasmaStats::Key::PATH_EXPR_TIME);
  lotus::pathexpressions::PathExpressionComputer<N, L> result(graph);
  stats.stop(PlasmaStats::Key::PATH_EXPR_TIME);
  return result;
}

template <typename N, typename L>
lotus::pathexpressions::RegexRef<L>
exprBetween(PlasmaStats &stats,
            lotus::pathexpressions::PathExpressionComputer<N, L> &peComputer,
            const N &source, const N &target) {
  stats.start(PlasmaStats::Key::PATH_EXPR_TIME);
  auto result = peComputer.exprBetween(source, target);
  stats.stop(PlasmaStats::Key::PATH_EXPR_TIME);
  return result;
}

template <typename L> RegexToDag<L> createRegexToDag(PlasmaStats &stats) {
  stats.start(PlasmaStats::Key::REGEX_TO_DAG_TIME);
  RegexToDag<L> result;
  stats.stop(PlasmaStats::Key::REGEX_TO_DAG_TIME);
  return result;
}

template <typename L>
RegexDagNode<L> *addToDag(PlasmaStats &stats, RegexToDag<L> &regexToDag,
                          const lotus::pathexpressions::RegexRef<L> &regex) {
  stats.start(PlasmaStats::Key::REGEX_TO_DAG_TIME);
  RegexDagNode<L> *result = regexToDag.add(regex);
  stats.stop(PlasmaStats::Key::REGEX_TO_DAG_TIME);
  return result;
}

template <typename L>
RegexDag<L> getDagAndReset(PlasmaStats &stats, RegexToDag<L> &regexToDag) {
  stats.start(PlasmaStats::Key::REGEX_TO_DAG_TIME);
  RegexDag<L> result = regexToDag.getDagAndReset();
  stats.stop(PlasmaStats::Key::REGEX_TO_DAG_TIME);
  return result;
}

template <typename L> void compress(PlasmaStats &stats, RegexDag<L> &dag) {
  const std::size_t processed = dag.nodes().size();
  stats.add(PlasmaStats::Key::DAG_COMPRESSION_PROCESSED_NODES, processed);
  stats.start(PlasmaStats::Key::DAG_COMPRESSION_TIME);
  RegexDagCompressor<L> comp;
  comp.compress(dag);
  stats.stop(PlasmaStats::Key::DAG_COMPRESSION_TIME);
  stats.add(PlasmaStats::Key::DAG_COMPRESSION_RETAINED_NODES, dag.nodes().size());
}

template <typename L>
RegexDag<L> regexToDag(PlasmaStats &stats,
                       const lotus::pathexpressions::RegexRef<L> &regex) {
  RegexToDag<L> toDag = createRegexToDag<L>(stats);
  addToDag(stats, toDag, regex);
  return getDagAndReset(stats, toDag);
}

} // namespace plasma
} // namespace lotus

