//===-- Verification/Plasma/Domain/Core/MachineIntDomain.h ------------------===//
//
// IR-agnostic machine-integer domain interface (MachineIntDomainOps) and
// shared LLVM-to-MachineInt transfer helpers (MachineIntTransferConfig,
// instruction classification, constant folding, and predicate evaluation).
//
//===----------------------------------------------------------------------===//

#pragma once

#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Operator.h"
#include "llvm/IR/Value.h"

#include "Verification/Plasma/Support/BlockTransferPolicy.h"
#include "Verification/Plasma/Support/Transition.h"
#include "Verification/Plasma/Domain/Core/AbstractDomain.h"
#include "Verification/Plasma/Domain/Primitives/MachineInt.h"

#include <optional>

namespace lotus {
namespace plasma {

/// IR-agnostic fixed-width machine-integer binary operations.
enum class MachineIntBinaryOp {
  Add,
  Sub,
  Mul,
  SDiv,
  UDiv,
  SRem,
  URem,
  Shl,
  LShr,
  AShr,
  And,
  Or,
  Xor,
};

/// IR-agnostic fixed-width machine-integer cast operations.
enum class MachineIntCastOp {
  Trunc,
  ZExt,
  SExt,
};

/// IR-agnostic fixed-width machine-integer comparison predicates.
enum class MachineIntPredicate {
  EQ,
  NE,
  UGT,
  UGE,
  ULT,
  ULE,
  SGT,
  SGE,
  SLT,
  SLE,
};

/// Shared configuration for LLVM-to-MachineInt abstract transfers.
struct MachineIntTransferConfig {
  WrapPolicy wrapPolicy = WrapPolicy::AssumeNoUB;
  const BlockTransferPolicy *blockTransferPolicy = nullptr;
  /// When true, guaranteed UB (division/remainder by zero, signed MIN/-1,
  /// shift amount >= bitwidth) prunes the state to bottom.
  bool strictUBPruning = false;
  /// Maximum integer bitwidth tracked by the domain (0 = arbitrary width).
  unsigned maxTrackedBitWidth = 64;

  MachineIntTransferConfig() = default;
  explicit MachineIntTransferConfig(
      WrapPolicy policy, const BlockTransferPolicy *blockPolicy = nullptr,
      bool strictUB = false, unsigned maxWidth = 64)
      : wrapPolicy(policy), blockTransferPolicy(blockPolicy),
        strictUBPruning(strictUB), maxTrackedBitWidth(maxWidth) {}

  bool tracksWidth(unsigned width) const noexcept {
    return width >= 1 && (maxTrackedBitWidth == 0 || width <= maxTrackedBitWidth);
  }
};

/// IR-agnostic interface for machine-integer abstract domain transfer
/// operations. Designed to complement AbstractDomain<Transition, StateT>
/// without virtual method name collisions.
template <typename StateT, typename VarT = const llvm::Value *>
class MachineIntDomainOps {
public:
  using State = StateT;
  using Variable = VarT;

  virtual ~MachineIntDomainOps() = default;

  virtual bool isStateBottom(const State &state) const = 0;
  virtual void setToBottom(State &state) const = 0;

  virtual void forgetVar(State &state, Variable var) const = 0;
  virtual void assignConstant(State &state, Variable dst,
                              const MachineInt &c) const = 0;
  virtual void assignVar(State &state, Variable dst, Variable src) const = 0;

  virtual void assignBinary(State &state, MachineIntBinaryOp op, Variable dst,
                            Variable lhs, Variable rhs, unsigned bitWidth,
                            bool hasNSW = false,
                            bool hasNUW = false) const = 0;

  virtual void assignBinaryConstant(State &state, MachineIntBinaryOp op,
                                    Variable dst, Variable lhs,
                                    const MachineInt &rhs, unsigned bitWidth,
                                    bool hasNSW = false,
                                    bool hasNUW = false) const = 0;

  virtual void assignCast(State &state, MachineIntCastOp op, Variable dst,
                          Variable src, unsigned srcWidth,
                          unsigned dstWidth) const = 0;

  virtual void assumePredicate(State &state, MachineIntPredicate pred,
                               Variable lhs, Variable rhs,
                               unsigned bitWidth) const = 0;

  virtual void assumePredicateConstant(State &state, MachineIntPredicate pred,
                                       Variable lhs, const MachineInt &rhs,
                                       unsigned bitWidth) const = 0;

  /// Optional constant query for constant-folding and UB pruning.
  virtual std::optional<MachineInt> queryConstant(const State &state,
                                                  Variable var) const {
    (void)state;
    (void)var;
    return std::nullopt;
  }

  /// Optional backward transfer hook for a fixed-width binary operation
  /// `dst = lhs op rhs`: refines \p pre given target \p post. Default: no-op.
  virtual void backwardApply(MachineIntBinaryOp op, Variable dst, Variable lhs,
                             Variable rhs, State &pre,
                             const State &post) const {
    (void)op;
    (void)dst;
    (void)lhs;
    (void)rhs;
    (void)pre;
    (void)post;
  }

  /// Optional backward transfer hook for a fixed-width integer cast
  /// `dst = op(src)`: refines \p pre given target \p post. Default: no-op.
  virtual void backwardCast(MachineIntCastOp op, Variable dst, Variable src,
                            State &pre, const State &post) const {
    (void)op;
    (void)dst;
    (void)src;
    (void)pre;
    (void)post;
  }
};

namespace machine_int_transfer {

inline std::optional<MachineIntBinaryOp> classifyBinaryOp(unsigned opcode) {
  switch (opcode) {
  case llvm::Instruction::Add:
    return MachineIntBinaryOp::Add;
  case llvm::Instruction::Sub:
    return MachineIntBinaryOp::Sub;
  case llvm::Instruction::Mul:
    return MachineIntBinaryOp::Mul;
  case llvm::Instruction::SDiv:
    return MachineIntBinaryOp::SDiv;
  case llvm::Instruction::UDiv:
    return MachineIntBinaryOp::UDiv;
  case llvm::Instruction::SRem:
    return MachineIntBinaryOp::SRem;
  case llvm::Instruction::URem:
    return MachineIntBinaryOp::URem;
  case llvm::Instruction::Shl:
    return MachineIntBinaryOp::Shl;
  case llvm::Instruction::LShr:
    return MachineIntBinaryOp::LShr;
  case llvm::Instruction::AShr:
    return MachineIntBinaryOp::AShr;
  case llvm::Instruction::And:
    return MachineIntBinaryOp::And;
  case llvm::Instruction::Or:
    return MachineIntBinaryOp::Or;
  case llvm::Instruction::Xor:
    return MachineIntBinaryOp::Xor;
  default:
    return std::nullopt;
  }
}

inline std::optional<MachineIntBinaryOp>
classifyBinaryOp(const llvm::BinaryOperator &bo) {
  return classifyBinaryOp(bo.getOpcode());
}

inline std::optional<MachineIntCastOp> classifyCastOp(unsigned opcode) {
  switch (opcode) {
  case llvm::Instruction::Trunc:
    return MachineIntCastOp::Trunc;
  case llvm::Instruction::ZExt:
    return MachineIntCastOp::ZExt;
  case llvm::Instruction::SExt:
    return MachineIntCastOp::SExt;
  default:
    return std::nullopt;
  }
}

inline std::optional<MachineIntCastOp>
classifyCastOp(const llvm::CastInst &ci) {
  return classifyCastOp(ci.getOpcode());
}

inline std::optional<MachineIntPredicate>
classifyICmpPredicate(llvm::CmpInst::Predicate pred) {
  switch (pred) {
  case llvm::CmpInst::ICMP_EQ:
    return MachineIntPredicate::EQ;
  case llvm::CmpInst::ICMP_NE:
    return MachineIntPredicate::NE;
  case llvm::CmpInst::ICMP_UGT:
    return MachineIntPredicate::UGT;
  case llvm::CmpInst::ICMP_UGE:
    return MachineIntPredicate::UGE;
  case llvm::CmpInst::ICMP_ULT:
    return MachineIntPredicate::ULT;
  case llvm::CmpInst::ICMP_ULE:
    return MachineIntPredicate::ULE;
  case llvm::CmpInst::ICMP_SGT:
    return MachineIntPredicate::SGT;
  case llvm::CmpInst::ICMP_SGE:
    return MachineIntPredicate::SGE;
  case llvm::CmpInst::ICMP_SLT:
    return MachineIntPredicate::SLT;
  case llvm::CmpInst::ICMP_SLE:
    return MachineIntPredicate::SLE;
  default:
    return std::nullopt;
  }
}

inline MachineIntPredicate inversePredicate(MachineIntPredicate pred) noexcept {
  switch (pred) {
  case MachineIntPredicate::EQ:
    return MachineIntPredicate::NE;
  case MachineIntPredicate::NE:
    return MachineIntPredicate::EQ;
  case MachineIntPredicate::UGT:
    return MachineIntPredicate::ULE;
  case MachineIntPredicate::UGE:
    return MachineIntPredicate::ULT;
  case MachineIntPredicate::ULT:
    return MachineIntPredicate::UGE;
  case MachineIntPredicate::ULE:
    return MachineIntPredicate::UGT;
  case MachineIntPredicate::SGT:
    return MachineIntPredicate::SLE;
  case MachineIntPredicate::SGE:
    return MachineIntPredicate::SLT;
  case MachineIntPredicate::SLT:
    return MachineIntPredicate::SGE;
  case MachineIntPredicate::SLE:
    return MachineIntPredicate::SGT;
  }
  return MachineIntPredicate::EQ;
}

inline MachineIntPredicate swappedPredicate(MachineIntPredicate pred) noexcept {
  switch (pred) {
  case MachineIntPredicate::EQ:
    return MachineIntPredicate::EQ;
  case MachineIntPredicate::NE:
    return MachineIntPredicate::NE;
  case MachineIntPredicate::UGT:
    return MachineIntPredicate::ULT;
  case MachineIntPredicate::UGE:
    return MachineIntPredicate::ULE;
  case MachineIntPredicate::ULT:
    return MachineIntPredicate::UGT;
  case MachineIntPredicate::ULE:
    return MachineIntPredicate::UGE;
  case MachineIntPredicate::SGT:
    return MachineIntPredicate::SLT;
  case MachineIntPredicate::SGE:
    return MachineIntPredicate::SLE;
  case MachineIntPredicate::SLT:
    return MachineIntPredicate::SGT;
  case MachineIntPredicate::SLE:
    return MachineIntPredicate::SGE;
  }
  return MachineIntPredicate::EQ;
}

inline bool isSignedPredicate(MachineIntPredicate pred) noexcept {
  return pred == MachineIntPredicate::SGT || pred == MachineIntPredicate::SGE ||
         pred == MachineIntPredicate::SLT || pred == MachineIntPredicate::SLE;
}

inline bool isUnsignedPredicate(MachineIntPredicate pred) noexcept {
  return pred == MachineIntPredicate::UGT || pred == MachineIntPredicate::UGE ||
         pred == MachineIntPredicate::ULT || pred == MachineIntPredicate::ULE;
}

inline Signedness predicateSignedness(MachineIntPredicate pred) noexcept {
  return isSignedPredicate(pred) ? Signedness::Signed : Signedness::Unsigned;
}

/// Evaluate \p pred on two fixed-width MachineInts of equal width.
inline bool evaluatePredicate(MachineIntPredicate pred, const MachineInt &lhs,
                              const MachineInt &rhs) {
  const Signedness sign = predicateSignedness(pred);
  const MachineInt a = lhs.signCast(sign);
  const MachineInt b = rhs.signCast(sign);
  switch (pred) {
  case MachineIntPredicate::EQ:
    return a == b;
  case MachineIntPredicate::NE:
    return a != b;
  case MachineIntPredicate::UGT:
  case MachineIntPredicate::SGT:
    return a > b;
  case MachineIntPredicate::UGE:
  case MachineIntPredicate::SGE:
    return a >= b;
  case MachineIntPredicate::ULT:
  case MachineIntPredicate::SLT:
    return a < b;
  case MachineIntPredicate::ULE:
  case MachineIntPredicate::SLE:
    return a <= b;
  }
  return false;
}

/// True iff \p op on constant operands is guaranteed LLVM undefined behavior /
/// poison (division or remainder by zero, signed MIN / -1, or shift >= width).
inline bool isGuaranteedBinaryUB(MachineIntBinaryOp op,
                                 const std::optional<MachineInt> &lhs,
                                 const std::optional<MachineInt> &rhs) {
  if (!rhs.has_value()) {
    return false;
  }
  switch (op) {
  case MachineIntBinaryOp::UDiv:
  case MachineIntBinaryOp::URem:
    return rhs->isZero();
  case MachineIntBinaryOp::SDiv:
  case MachineIntBinaryOp::SRem: {
    if (rhs->isZero()) {
      return true;
    }
    if (lhs.has_value() && lhs->signCast(Signedness::Signed).isMin() &&
        rhs->isAllOnes()) {
      return true;
    }
    return false;
  }
  case MachineIntBinaryOp::Shl:
  case MachineIntBinaryOp::LShr:
  case MachineIntBinaryOp::AShr: {
    const MachineInt uRhs = rhs->signCast(Signedness::Unsigned);
    return uRhs.toAPInt().uge(uRhs.width());
  }
  default:
    return false;
  }
}

/// Constant-fold a machine-integer binary operation. Returns std::nullopt on
/// guaranteed UB (div/rem by zero, signed MIN/-1, or shift >= width).
inline std::optional<MachineInt>
evaluateConstantBinary(MachineIntBinaryOp op, const MachineInt &lhs,
                       const MachineInt &rhs) {
  if (lhs.width() != rhs.width()) {
    return std::nullopt;
  }
  if (isGuaranteedBinaryUB(op, lhs, rhs)) {
    return std::nullopt;
  }
  const Signedness outSign = lhs.signedness();
  switch (op) {
  case MachineIntBinaryOp::Add:
    return lhs.add(rhs.signCast(outSign));
  case MachineIntBinaryOp::Sub:
    return lhs.sub(rhs.signCast(outSign));
  case MachineIntBinaryOp::Mul:
    return lhs.mul(rhs.signCast(outSign));
  case MachineIntBinaryOp::SDiv:
    return lhs.signCast(Signedness::Signed)
        .div(rhs.signCast(Signedness::Signed))
        .signCast(outSign);
  case MachineIntBinaryOp::UDiv:
    return lhs.signCast(Signedness::Unsigned)
        .div(rhs.signCast(Signedness::Unsigned))
        .signCast(outSign);
  case MachineIntBinaryOp::SRem:
    return lhs.signCast(Signedness::Signed)
        .rem(rhs.signCast(Signedness::Signed))
        .signCast(outSign);
  case MachineIntBinaryOp::URem:
    return lhs.signCast(Signedness::Unsigned)
        .rem(rhs.signCast(Signedness::Unsigned))
        .signCast(outSign);
  case MachineIntBinaryOp::Shl:
    return lhs.shl(rhs);
  case MachineIntBinaryOp::LShr:
    return lhs.lshr(rhs);
  case MachineIntBinaryOp::AShr:
    return lhs.ashr(rhs);
  case MachineIntBinaryOp::And:
    return lhs.bitAnd(rhs.signCast(outSign));
  case MachineIntBinaryOp::Or:
    return lhs.bitOr(rhs.signCast(outSign));
  case MachineIntBinaryOp::Xor:
    return lhs.bitXor(rhs.signCast(outSign));
  }
  return std::nullopt;
}

inline std::optional<MachineInt> evaluateConstantCast(MachineIntCastOp op,
                                                      const MachineInt &src,
                                                      unsigned dstWidth) {
  if (dstWidth == 0) {
    return std::nullopt;
  }
  switch (op) {
  case MachineIntCastOp::Trunc:
    if (dstWidth > src.width()) {
      return std::nullopt;
    }
    return src.trunc(dstWidth);
  case MachineIntCastOp::ZExt:
    if (dstWidth < src.width()) {
      return std::nullopt;
    }
    return src.zext(dstWidth);
  case MachineIntCastOp::SExt:
    if (dstWidth < src.width()) {
      return std::nullopt;
    }
    return src.sext(dstWidth);
  }
  return std::nullopt;
}

/// Convert an LLVM ConstantInt of any bitwidth to a MachineInt.
inline std::optional<MachineInt>
constantToMachineInt(const llvm::Value *v,
                     Signedness sign = Signedness::Signed) {
  const auto *ci = llvm::dyn_cast_or_null<llvm::ConstantInt>(v);
  if (!ci) {
    return std::nullopt;
  }
  return MachineInt::fromAPInt(ci->getValue(), sign);
}

/// Extract LLVM nsw/nuw flags respecting \p policy (returns 0 under
/// WrapPolicy::StrictWrapping).
inline unsigned extractNoWrapFlags(const llvm::Instruction &inst,
                                   WrapPolicy policy) {
  if (policy == WrapPolicy::StrictWrapping) {
    return 0;
  }
  unsigned flags = 0;
  if (const auto *ob = llvm::dyn_cast<llvm::OverflowingBinaryOperator>(&inst)) {
    if (ob->hasNoSignedWrap()) {
      flags |= llvm::OverflowingBinaryOperator::NoSignedWrap;
    }
    if (ob->hasNoUnsignedWrap()) {
      flags |= llvm::OverflowingBinaryOperator::NoUnsignedWrap;
    }
  }
  return flags;
}

/// Apply an IR-agnostic transfer for a single LLVM instruction using \p ops.
template <typename StateT>
void applyInstructionTransfer(const MachineIntDomainOps<StateT> &ops,
                              StateT &state, const llvm::Instruction &inst,
                              const MachineIntTransferConfig &config = {}) {
  if (ops.isStateBottom(state)) {
    return;
  }
  llvm::Type *ty = inst.getType();
  if (!ty || !ty->isIntegerTy()) {
    return;
  }
  const unsigned bits = ty->getIntegerBitWidth();
  if (!config.tracksWidth(bits)) {
    ops.forgetVar(state, &inst);
    return;
  }

  if (const auto *bo = llvm::dyn_cast<llvm::BinaryOperator>(&inst)) {
    const auto op = classifyBinaryOp(*bo);
    if (!op) {
      ops.forgetVar(state, &inst);
      return;
    }
    const llvm::Value *lhsVal = bo->getOperand(0);
    const llvm::Value *rhsVal = bo->getOperand(1);
    const auto lhsConst = constantToMachineInt(lhsVal)
                              ? constantToMachineInt(lhsVal)
                              : ops.queryConstant(state, lhsVal);
    const auto rhsConst = constantToMachineInt(rhsVal)
                              ? constantToMachineInt(rhsVal)
                              : ops.queryConstant(state, rhsVal);
    if (config.strictUBPruning && isGuaranteedBinaryUB(*op, lhsConst, rhsConst)) {
      ops.setToBottom(state);
      return;
    }
    if (lhsConst && rhsConst) {
      if (auto folded = evaluateConstantBinary(*op, *lhsConst, *rhsConst)) {
        ops.assignConstant(state, &inst, *folded);
      } else {
        ops.forgetVar(state, &inst);
      }
      return;
    }
    const unsigned flags = extractNoWrapFlags(inst, config.wrapPolicy);
    const bool hasNSW =
        (flags & llvm::OverflowingBinaryOperator::NoSignedWrap) != 0;
    const bool hasNUW =
        (flags & llvm::OverflowingBinaryOperator::NoUnsignedWrap) != 0;
    if (rhsConst && !lhsConst) {
      ops.assignBinaryConstant(state, *op, &inst, lhsVal, *rhsConst, bits,
                               hasNSW, hasNUW);
      return;
    }
    if (lhsConst && !rhsConst &&
        (*op == MachineIntBinaryOp::Add || *op == MachineIntBinaryOp::Mul ||
         *op == MachineIntBinaryOp::And || *op == MachineIntBinaryOp::Or ||
         *op == MachineIntBinaryOp::Xor)) {
      ops.assignBinaryConstant(state, *op, &inst, rhsVal, *lhsConst, bits,
                               hasNSW, hasNUW);
      return;
    }
    ops.assignBinary(state, *op, &inst, lhsVal, rhsVal, bits, hasNSW, hasNUW);
    return;
  }

  if (const auto *ci = llvm::dyn_cast<llvm::CastInst>(&inst)) {
    const auto op = classifyCastOp(*ci);
    if (!op || !ci->getSrcTy()->isIntegerTy()) {
      ops.forgetVar(state, &inst);
      return;
    }
    const unsigned srcBits = ci->getSrcTy()->getIntegerBitWidth();
    const llvm::Value *srcVal = ci->getOperand(0);
    const auto srcConst = constantToMachineInt(srcVal)
                              ? constantToMachineInt(srcVal)
                              : ops.queryConstant(state, srcVal);
    if (srcConst) {
      if (auto folded = evaluateConstantCast(*op, *srcConst, bits)) {
        ops.assignConstant(state, &inst, *folded);
      } else {
        ops.forgetVar(state, &inst);
      }
      return;
    }
    ops.assignCast(state, *op, &inst, srcVal, srcBits, bits);
    return;
  }

  if (const auto *icmp = llvm::dyn_cast<llvm::ICmpInst>(&inst)) {
    const auto pred = classifyICmpPredicate(icmp->getPredicate());
    if (pred && icmp->getOperand(0)->getType()->isIntegerTy()) {
      const llvm::Value *lhsVal = icmp->getOperand(0);
      const llvm::Value *rhsVal = icmp->getOperand(1);
      const auto lhsConst = constantToMachineInt(lhsVal)
                                ? constantToMachineInt(lhsVal)
                                : ops.queryConstant(state, lhsVal);
      const auto rhsConst = constantToMachineInt(rhsVal)
                                ? constantToMachineInt(rhsVal)
                                : ops.queryConstant(state, rhsVal);
      if (lhsConst && rhsConst) {
        const bool res = evaluatePredicate(*pred, *lhsConst, *rhsConst);
        ops.assignConstant(
            state, &inst,
            MachineInt::fromUInt64(res ? 1 : 0, 1, Signedness::Unsigned));
        return;
      }
    }
    ops.forgetVar(state, &inst);
    return;
  }

  if (const auto *sel = llvm::dyn_cast<llvm::SelectInst>(&inst)) {
    const llvm::Value *condVal = sel->getCondition();
    const auto condConst = constantToMachineInt(condVal, Signedness::Unsigned)
                               ? constantToMachineInt(condVal,
                                                      Signedness::Unsigned)
                               : ops.queryConstant(state, condVal);
    if (condConst) {
      const llvm::Value *chosen =
          condConst->isZero() ? sel->getFalseValue() : sel->getTrueValue();
      if (auto c = constantToMachineInt(chosen)) {
        ops.assignConstant(state, &inst, *c);
      } else {
        ops.assignVar(state, &inst, chosen);
      }
      return;
    }
    ops.forgetVar(state, &inst);
    return;
  }

  ops.forgetVar(state, &inst);
}

/// Apply block segment transfer over instructions in [segmentStart, stopBefore),
/// honoring \p config.blockTransferPolicy.
template <typename StateT>
void applyBlockSegmentTransfer(const MachineIntDomainOps<StateT> &ops,
                               StateT &state, const llvm::BasicBlock &bb,
                               const llvm::Instruction *segmentStart,
                               const llvm::Instruction *stopBefore,
                               const MachineIntTransferConfig &config = {}) {
  if (ops.isStateBottom(state)) {
    return;
  }
  const bool blockWise =
      config.blockTransferPolicy && config.blockTransferPolicy->useBlockWise(&bb);
  llvm::BasicBlock::const_iterator it =
      segmentStart ? segmentStart->getIterator() : bb.begin();
  if (!segmentStart) {
    while (it != bb.end() && llvm::isa<llvm::PHINode>(&*it)) {
      ++it;
    }
  }
  for (; it != bb.end(); ++it) {
    const llvm::Instruction &inst = *it;
    if (stopBefore && &inst == stopBefore) {
      break;
    }
    if (inst.isTerminator()) {
      break;
    }
    if (blockWise) {
      if (inst.getType()->isIntegerTy()) {
        ops.forgetVar(state, &inst);
      }
    } else {
      applyInstructionTransfer(ops, state, inst, config);
      if (ops.isStateBottom(state)) {
        return;
      }
    }
  }
}

/// Refine \p state by assuming LLVM i1 \p condition evaluates to \p truthy.
template <typename StateT>
void applyConditionAssume(const MachineIntDomainOps<StateT> &ops, StateT &state,
                          const llvm::Value *condition, bool truthy = true) {
  if (ops.isStateBottom(state) || !condition) {
    return;
  }
  if (const auto *ci = llvm::dyn_cast<llvm::ConstantInt>(condition)) {
    const bool val = !ci->isZero();
    if (val != truthy) {
      ops.setToBottom(state);
    }
    return;
  }
  if (const auto *bo = llvm::dyn_cast<llvm::BinaryOperator>(condition)) {
    if (bo->getOpcode() == llvm::Instruction::Xor) {
      const auto *c0 = llvm::dyn_cast<llvm::ConstantInt>(bo->getOperand(0));
      const auto *c1 = llvm::dyn_cast<llvm::ConstantInt>(bo->getOperand(1));
      if (c1 && c1->isOne()) {
        applyConditionAssume(ops, state, bo->getOperand(0), !truthy);
        return;
      }
      if (c0 && c0->isOne()) {
        applyConditionAssume(ops, state, bo->getOperand(1), !truthy);
        return;
      }
    }
    if (bo->getOpcode() == llvm::Instruction::And && truthy) {
      applyConditionAssume(ops, state, bo->getOperand(0), true);
      applyConditionAssume(ops, state, bo->getOperand(1), true);
      return;
    }
    if (bo->getOpcode() == llvm::Instruction::Or && !truthy) {
      applyConditionAssume(ops, state, bo->getOperand(0), false);
      applyConditionAssume(ops, state, bo->getOperand(1), false);
      return;
    }
  }
  if (const auto *icmp = llvm::dyn_cast<llvm::ICmpInst>(condition)) {
    if (!icmp->getOperand(0)->getType()->isIntegerTy()) {
      return;
    }
    const auto rawPred = classifyICmpPredicate(icmp->getPredicate());
    if (!rawPred) {
      return;
    }
    const MachineIntPredicate pred =
        truthy ? *rawPred : inversePredicate(*rawPred);
    const unsigned bits = icmp->getOperand(0)->getType()->getIntegerBitWidth();
    const Signedness sign = predicateSignedness(pred);
    const llvm::Value *lhsVal = icmp->getOperand(0);
    const llvm::Value *rhsVal = icmp->getOperand(1);
    const auto lhsConst = constantToMachineInt(lhsVal, sign);
    const auto rhsConst = constantToMachineInt(rhsVal, sign);
    if (lhsConst && rhsConst) {
      if (!evaluatePredicate(pred, *lhsConst, *rhsConst)) {
        ops.setToBottom(state);
      }
      return;
    }
    if (rhsConst) {
      ops.assumePredicateConstant(state, pred, lhsVal, *rhsConst, bits);
      return;
    }
    if (lhsConst) {
      ops.assumePredicateConstant(state, swappedPredicate(pred), rhsVal,
                                  *lhsConst, bits);
      return;
    }
    ops.assumePredicate(state, pred, lhsVal, rhsVal, bits);
  }
}

} // namespace machine_int_transfer
} // namespace plasma
} // namespace lotus
