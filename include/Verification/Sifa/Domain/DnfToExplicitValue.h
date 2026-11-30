//===-- Verification/Sifa/Domain/DnfToExplicitValue.h
//----------------------===//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/IR/Constants.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Value.h"

#include <optional>
#include <stdexcept>
#include <utility>

namespace lotus {
namespace sifa {


class DnfToExplicitValue {
public:
  /// LLVM path: if \p V is a ConstantInt (fits in 64-bit), return its value.
  static std::optional<int64_t> tryGetConstant(const llvm::Value *V) {
    if (!V)
      return std::nullopt;
    const auto *C = llvm::dyn_cast<llvm::ConstantInt>(V);
    if (!C || C->getBitWidth() > 64)
      return std::nullopt;
    if (C->getBitWidth() == 1)
      return C->isZero() ? int64_t{0} : int64_t{1};
    return C->getSExtValue();
  }

  /// LLVM path: if \p V is an equality comparison (icmp eq x, c or c, x),
  /// return (variable, constant). Otherwise None.
  static std::optional<std::pair<const llvm::Value *, int64_t>>
  tryGetEqConstant(const llvm::Value *V) {
    const auto *I = llvm::dyn_cast<llvm::ICmpInst>(V);
    if (!I || I->getPredicate() != llvm::CmpInst::ICMP_EQ)
      return std::nullopt;
    auto c0 = tryGetConstant(I->getOperand(0));
    auto c1 = tryGetConstant(I->getOperand(1));
    if (c0 && !c1)
      return std::make_pair(I->getOperand(1), *c0);
    if (!c0 && c1)
      return std::make_pair(I->getOperand(0), *c1);
    return std::nullopt;
  }

  template <typename Term> void convert(const Term &) {
    throw std::runtime_error("DnfToExplicitValue::convert: SMT-only; use "
                             "tryGetConstant/tryGetEqConstant.");
  }
};

} // namespace sifa
} // namespace lotus

