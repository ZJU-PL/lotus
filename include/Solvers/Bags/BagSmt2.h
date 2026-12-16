#pragma once
#include "Solvers/Bags/BagTheory.h"

#include <iosfwd>

namespace lotus::bags {
/// Execute an SMT-LIB script. Returns nonzero on input or execution errors.
int runSmt2(std::istream &input, std::ostream &output, Options options = {});
} // namespace lotus::bags
