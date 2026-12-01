//===-- Verification/Sifa/Domain/TermToInterval.h -------------------------===//
//
// Term/Value to interval conversion.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/IR/Constants.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Value.h"

#include "Verification/Sifa/Domain/Numeric/IntervalDomain.h"
#include "Verification/Sifa/Domain/Primitives/MachineInteger.h"

#include <stdexcept>
#include <unordered_map>

namespace lotus {
namespace sifa {

struct TermToInterval {
  static Interval evaluate(
      const llvm::Value *V,
      const std::unordered_map<const llvm::Value *, Interval> &varToInterval) {
    if (!V)
      return Interval::top();
    if (const auto *C = llvm::dyn_cast<llvm::ConstantInt>(V)) {
      if (C->getBitWidth() > 64)
        return Interval::top();
      int64_t val =
          C->getBitWidth() == 1 ? (C->isZero() ? 0 : 1) : C->getSExtValue();
      Interval i;
      i.lo = val;
      i.hi = val;
      i.isBottom_ = false;
      return i;
    }
    auto it = varToInterval.find(V);
    if (it != varToInterval.end())
      return it->second;

    if (const auto *I = llvm::dyn_cast<llvm::Instruction>(V)) {
      // Reuse the LLVM ConstantRange transfer so this helper has the same
      // machine-width, signed/unsigned, poison-safe arithmetic as the native
      // Sifa domains.  The recursive callback supplies intervals for operands.
      if (auto scalar = machine_integer::transfer(
              *I, [&](const llvm::Value *operand) {
                return evaluate(operand, varToInterval);
              }))
        return *scalar;

      if (const auto *select = llvm::dyn_cast<llvm::SelectInst>(I)) {
        const Interval condition =
            evaluate(select->getCondition(), varToInterval);
        const Interval trueValue =
            evaluate(select->getTrueValue(), varToInterval);
        const Interval falseValue =
            evaluate(select->getFalseValue(), varToInterval);
        if (condition.isBottom() || trueValue.isBottom() ||
            falseValue.isBottom())
          return Interval::bottom();
        if (condition.isPoint() && condition.lo)
          return *condition.lo == 0 ? falseValue : trueValue;
        return trueValue.join(falseValue);
      }

      if (const auto *phi = llvm::dyn_cast<llvm::PHINode>(I)) {
        Interval result = Interval::bottom();
        for (const llvm::Value *incoming : phi->incoming_values())
          result = result.isBottom()
                       ? evaluate(incoming, varToInterval)
                       : result.join(evaluate(incoming, varToInterval));
        return result.isBottom() ? Interval::top() : result;
      }
    }
    return Interval::top();
  }
  template <typename Term>
  static Interval evaluate(const Term &,
                           const std::unordered_map<const void *, Interval> &) {
    throw std::runtime_error(
        "TermToInterval::evaluate(SMT): SMT-only; use evaluate(Value*, ...).");
  }
};

} // namespace sifa
} // namespace lotus

