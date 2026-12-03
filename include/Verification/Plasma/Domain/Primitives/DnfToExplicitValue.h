//===-- Verification/Plasma/Domain/Primitives/DnfToExplicitValue.h ----------===//
//
// Helpers for extracting ExplicitValue facts from LLVM IR boolean / DNF
// expressions.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/ADT/APInt.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Value.h"

#include "Verification/Plasma/Domain/Symbolic/ExplicitValueDomain.h"

#include <cstdint>
#include <optional>
#include <type_traits>
#include <utility>

namespace lotus {
namespace plasma {

class DnfToExplicitValue {
public:
  /// LLVM path: if \p V is a ConstantInt whose signed value fits in 64 bits,
  /// return its value (canonicalizing i1 to {0, 1}).
  static std::optional<int64_t> tryGetConstant(const llvm::Value *V) {
    if (!V)
      return std::nullopt;
    const auto *C = llvm::dyn_cast<llvm::ConstantInt>(V);
    if (!C)
      return std::nullopt;
    if (C->getBitWidth() == 1)
      return C->isZero() ? int64_t{0} : int64_t{1};
    if (C->getValue().getSignificantBits() > 64)
      return std::nullopt;
    return C->getSExtValue();
  }

  /// LLVM path: if \p V is a ConstantInt of any bitwidth, return its APInt.
  static std::optional<llvm::APInt> tryGetAPIntConstant(const llvm::Value *V) {
    if (!V)
      return std::nullopt;
    const auto *C = llvm::dyn_cast<llvm::ConstantInt>(V);
    if (!C)
      return std::nullopt;
    return C->getValue();
  }

  /// LLVM path: if \p V is an equality comparison (icmp eq x, c or c, x)
  /// with a 64-bit-representable constant, return (variable, constant).
  static std::optional<std::pair<const llvm::Value *, int64_t>>
  tryGetEqConstant(const llvm::Value *V) {
    const auto *I = llvm::dyn_cast_or_null<llvm::ICmpInst>(V);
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

  /// LLVM path: if \p V is an equality comparison (icmp eq x, c or c, x)
  /// of arbitrary bitwidth, return (variable, APInt constant).
  static std::optional<std::pair<const llvm::Value *, llvm::APInt>>
  tryGetEqAPIntConstant(const llvm::Value *V) {
    const auto *I = llvm::dyn_cast_or_null<llvm::ICmpInst>(V);
    if (!I || I->getPredicate() != llvm::CmpInst::ICMP_EQ)
      return std::nullopt;
    auto c0 = tryGetAPIntConstant(I->getOperand(0));
    auto c1 = tryGetAPIntConstant(I->getOperand(1));
    if (c0 && !c1)
      return std::make_pair(I->getOperand(1), *c0);
    if (!c0 && c1)
      return std::make_pair(I->getOperand(0), *c1);
    return std::nullopt;
  }

  /// Extract explicit equality facts from an LLVM boolean / DNF expression
  /// into an ExplicitValueState without throwing.
  static ExplicitValueState convert(const llvm::Value *V, bool truthy = true) {
    return convertImpl(V, truthy, /*depth=*/0);
  }

  /// Generic fallback for non-LLVM terms: returns sound Top instead of
  /// throwing.
  template <typename Term,
            typename std::enable_if_t<
                !std::is_convertible<Term, const llvm::Value *>::value, int> = 0>
  static ExplicitValueState convert(const Term &) {
    return ExplicitValueState(false);
  }

private:
  static ExplicitValueState convertImpl(const llvm::Value *V, bool truthy,
                                        unsigned depth) {
    ExplicitValueState topState(false);
    if (!V || depth >= 16)
      return topState;

    if (const auto *C = llvm::dyn_cast<llvm::ConstantInt>(V))
      return ((!C->isZero()) == truthy) ? topState : ExplicitValueState(true);

    if (const auto *BO = llvm::dyn_cast<llvm::BinaryOperator>(V)) {
      if (BO->getType()->isIntegerTy(1)) {
        const llvm::Value *op0 = BO->getOperand(0);
        const llvm::Value *op1 = BO->getOperand(1);
        if (BO->getOpcode() == llvm::Instruction::And) {
          if (truthy) {
            return convertImpl(op0, true, depth + 1)
                .meet(convertImpl(op1, true, depth + 1));
          }
          ExplicitValueDomain domain;
          return domain.join(convertImpl(op0, false, depth + 1),
                             convertImpl(op1, false, depth + 1));
        }
        if (BO->getOpcode() == llvm::Instruction::Or) {
          if (!truthy) {
            return convertImpl(op0, false, depth + 1)
                .meet(convertImpl(op1, false, depth + 1));
          }
          ExplicitValueDomain domain;
          return domain.join(convertImpl(op0, true, depth + 1),
                             convertImpl(op1, true, depth + 1));
        }
        if (BO->getOpcode() == llvm::Instruction::Xor) {
          if (auto c0 = tryGetAPIntConstant(op0)) {
            return convertImpl(op1, !c0->isZero() ? !truthy : truthy,
                               depth + 1);
          }
          if (auto c1 = tryGetAPIntConstant(op1)) {
            return convertImpl(op0, !c1->isZero() ? !truthy : truthy,
                               depth + 1);
          }
        }
      }
    }

    if (const auto *ZE = llvm::dyn_cast<llvm::ZExtInst>(V)) {
      if (ZE->getSrcTy()->isIntegerTy(1))
        return convertImpl(ZE->getOperand(0), truthy, depth + 1);
    }
    if (const auto *SE = llvm::dyn_cast<llvm::SExtInst>(V)) {
      if (SE->getSrcTy()->isIntegerTy(1))
        return convertImpl(SE->getOperand(0), truthy, depth + 1);
    }

    ExplicitValueDomain domain;
    return domain.assumeCondition(topState, V, truthy);
  }
};

} // namespace plasma
} // namespace lotus

