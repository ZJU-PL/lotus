//===-- Verification/Plasma/Domain/Numeric/BitVector/BitVectorMemoryInequalityDomain.h -===//
//
// BVMI = V[BVME, S, C_s, C_I]: nested view-product domain (TR-1789 Defn. 8).
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/IR/ConstantRange.h"
#include "llvm/IR/Instructions.h"
#include "llvm/Support/raw_ostream.h"

#include "Verification/Plasma/Domain/Core/AbstractDomain.h"
#include "Verification/Plasma/Domain/Core/DomainTransform.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorDetail.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorInequalityDomain.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorIntervalDomain.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/BitVectorMemoryEqualityDomain.h"
#include "Verification/Plasma/Domain/Numeric/BitVector/ViewProductDomain.h"
#include "Verification/Plasma/Domain/Primitives/Integer.h"
#include "Verification/Plasma/Domain/Primitives/IntervalValue.h"
#include "Verification/Plasma/Domain/Primitives/LinearConstraints.h"
#include "Verification/Plasma/Domain/Primitives/MachineInteger.h"
#include "Verification/Plasma/Support/Transition.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace lotus {
namespace plasma {

/// BVMI = V[BVME, S, C_s, C_I] (TR-1789 Defn. 8).
/// Composes two applications of the view-product combinator V: memory views U
/// in BVME and affine-inequality views S communicated to the interval layer I.
class BitVectorMemoryInequalityDomain final
    : public ViewProductDomain<BitVectorMemoryEqualityDomain,
                               BitVectorIntervalDomain> {
  using Parent =
      ViewProductDomain<BitVectorMemoryEqualityDomain, BitVectorIntervalDomain>;

public:
  using State = typename Parent::State;
  using LeftState = typename Parent::LeftState;
  using RightState = typename Parent::RightState;
  using Reducer = typename Parent::Reducer;

  explicit BitVectorMemoryInequalityDomain(
      BitVectorMemoryEndianness endianness = BitVectorMemoryEndianness::Little)
      : Parent(BitVectorMemoryEqualityDomain(endianness),
               BitVectorIntervalDomain()),
        endianness_(endianness) {
    installReducer();
  }

  BitVectorMemoryInequalityDomain(const BitVectorMemoryInequalityDomain &other)
      : Parent(other), endianness_(other.endianness_) {
    installReducer();
  }
  BitVectorMemoryInequalityDomain(
      BitVectorMemoryInequalityDomain &&other) noexcept
      : Parent(std::move(other)), endianness_(other.endianness_) {
    installReducer();
  }
  BitVectorMemoryInequalityDomain &
  operator=(const BitVectorMemoryInequalityDomain &other) {
    if (this != &other) {
      Parent::operator=(other);
      endianness_ = other.endianness_;
      installReducer();
    }
    return *this;
  }
  BitVectorMemoryInequalityDomain &
  operator=(BitVectorMemoryInequalityDomain &&other) noexcept {
    if (this != &other) {
      Parent::operator=(std::move(other));
      endianness_ = other.endianness_;
      installReducer();
    }
    return *this;
  }

  BitVectorMemoryEndianness endianness() const { return endianness_; }

  /// Add a memory view `u = mm[address]` into the inner BVME layer.
  const llvm::Value *addMemoryView(const std::string &name, llvm::Type *ty,
                                   LinearExpression address) {
    return this->leftDomain().addMemoryView(name, ty, std::move(address));
  }
  void addMemoryViewForVar(const llvm::Value *viewVar, LinearExpression address,
                           unsigned bitWidth) {
    this->leftDomain().addMemoryViewForVar(viewVar, std::move(address),
                                           bitWidth);
  }

  /// Add an affine view `s = expr (mod 2^w)` into BVMI's view-constraint C_s.
  const llvm::Value *addAffineView(const std::string &name, llvm::Type *ty,
                                   const LinearExpression &expr) {
    if (!ty || !ty->isIntegerTy())
      return nullptr;
    const unsigned width = ty->getIntegerBitWidth();
    if (!width || width > 64)
      return nullptr;
    const llvm::Value *s = this->viewPool()->createFresh(name, ty);
    addAffineViewForVar(s, expr, width);
    return s;
  }

  void addAffineViewForVar(const llvm::Value *viewVar,
                           const LinearExpression &expr, unsigned width) {
    if (!viewVar || !width || width > 64)
      return;
    LeftState cs = this->leftDomain().top();
    LinearExpression eq = bitvector_detail::valueExpression(viewVar);
    eq.add(expr, -1);
    cs.second.addEquality(std::move(eq), width);
    this->addViewConstraint(cs, viewVar);
  }

  /// TR-1789 Section 7 signedness views `s1 = reg`, `s2 = reg + 2^(w-1)`.
  std::pair<const llvm::Value *, const llvm::Value *>
  addSignednessViews(const llvm::Value *reg) {
    if (!reg || !reg->getType()->isIntegerTy())
      return {nullptr, nullptr};
    const unsigned w = reg->getType()->getIntegerBitWidth();
    if (!w || w > 64)
      return {nullptr, nullptr};
    llvm::Type *ty = reg->getType();
    const llvm::Value *s1 =
        this->viewPool()->getOrCreateForOrigin("view_u", reg, ty);
    const llvm::Value *s2 =
        this->viewPool()->getOrCreateForOrigin("view_s", reg, ty);
    LinearExpression e1 = bitvector_detail::valueExpression(reg);
    addAffineViewForVar(s1, e1, w);
    LinearExpression e2 = bitvector_detail::valueExpression(reg);
    e2.constant = e2.constant + Integer::powerOfTwo(w - 1);
    addAffineViewForVar(s2, e2, w);
    return {s1, s2};
  }

  static Reducer reducer(BitVectorMemoryEndianness endianness) {
    return [endianness](LeftState &memoryEquality, RightState &intervals) {
      reduceBitVectorMemoryEquality(memoryEquality.first, memoryEquality.second,
                                    endianness);
      if (memoryEquality.first.isBottom() || memoryEquality.second.isBottom()) {
        intervals.setBottom(true);
        return;
      }
      reduceBitVectorEqualityInterval(memoryEquality.second, intervals);
      if (intervals.isBottom() || memoryEquality.second.isBottom()) {
        memoryEquality.first.setBottom(true);
        memoryEquality.second.setBottom(true);
      }
    };
  }

private:
  void installReducer() {
    this->setReducer([this](LeftState &memoryEquality, RightState &intervals) {
      memoryEquality = this->leftDomain().reduce(std::move(memoryEquality));
      if (this->leftDomain().isBottom(memoryEquality)) {
        intervals.setBottom(true);
        return;
      }
      reduceBitVectorEqualityInterval(memoryEquality.second, intervals,
                                      this->viewVars(),
                                      this->restrictRightToViewVars());
      if (intervals.isBottom() || memoryEquality.second.isBottom()) {
        memoryEquality = this->leftDomain().bottom();
      }
    });
  }

  BitVectorMemoryEndianness endianness_;
};

using BVMI = BitVectorMemoryInequalityDomain;

} // namespace plasma
} // namespace lotus
