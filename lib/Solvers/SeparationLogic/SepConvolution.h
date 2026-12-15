#pragma once

#include "HeapConvolution.h"
#include "Solvers/SeparationLogic/SepZ3Bridge.h"

#include <optional>

namespace lotus::sep::detail {

using HeapEntries = std::vector<std::pair<z3::expr, z3::expr>>;

struct ConvolutionOptions {
  size_t maxStates = 65536;
  bool sparse = false;
  bool singleton = true;
};

Result solveConvolution(Z3Bridge &tr, const Sort &loc, const Sort &data,
                        const std::vector<Term> &assertions,
                        const ConvolutionOptions &options, bool produceModels,
                        std::optional<z3::model> &model, HeapEntries &heap);

} // namespace lotus::sep::detail
