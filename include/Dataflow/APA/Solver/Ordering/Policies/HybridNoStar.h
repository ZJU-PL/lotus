#pragma once

#include "Dataflow/APA/Core/Options.h"
#include "Dataflow/APA/Solver/Ordering/Policies/Normalization.h"

namespace elimination::order {

struct HybridNoStarPolicy final {
  static double score(const OrderSignals &Signals,
                      const OrderPolicyOptions &Options) {
    return normalize(Signals.structural, Options.StructuralCap) +
           normalize(Signals.expression, Options.ExpressionCap);
  }
};

} // namespace elimination::order
