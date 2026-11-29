/**
 * @file Checks.cpp
 * @brief Route-B assertion and runtime/memory-safety property checkers for SymAbsAI.
 *
 * Evaluates downstream safety properties (Assertions, DivisionByZero,
 * ShiftOutOfBounds, SignedIntOverflow, NullDereference, BufferOverflow) directly
 * against fixpoint invariants at each block entry by incrementally stepping an
 * SMT solver along block instructions—without splitting blocks or inflating the
 * control-flow / RegexDAG representation.
 */
#include "Verification/SymAbsAI/Core/Integration/Checks.h"

#include "Verification/SymAbsAI/Core/Engine/Analyzer.h"
#include "Verification/SymAbsAI/Core/Foundation/Fragment.h"
#include "Verification/SymAbsAI/Core/Foundation/FragmentDecomposition.h"
#include "Verification/SymAbsAI/Core/Foundation/InstructionSemantics.h"
#include "Verification/SymAbsAI/Core/Foundation/MemoryModel.h"
#include "Verification/SymAbsAI/Core/Foundation/Repr.h"
#include "Verification/SymAbsAI/Core/Foundation/ValueMapping.h"
#include "Verification/SymAbsAI/Core/Integration/FunctionContext.h"
#include "Verification/SymAbsAI/Core/Integration/ModuleContext.h"
#include "Verification/SymAbsAI/Utils/Config.h"
#include "Verification/SymAbsAI/Utils/PrettyPrinter.h"
#include "Verification/SymAbsAI/Utils/Z3APIExtension.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <set>
#include <string>
#include <unordered_set>
#include <vector>

#include <llvm/ADT/SmallVector.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DataLayout.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/GlobalValue.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/InstrTypes.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/Operator.h>
#include <llvm/Support/raw_ostream.h>

using namespace llvm;

namespace symabs_ai {

namespace {

std::string formatInstructionText(const llvm::Instruction *I) {
  if (!I)
    return "<null>";
  std::string s;
  llvm::raw_string_ostream os(s);
  I->print(os);
  std::string trimmed = llvm::StringRef(os.str()).trim().str();
  if (trimmed.size() > 140)
    trimmed = trimmed.substr(0, 137) + "...";
  return trimmed;
}

std::string formatLocationTag(const llvm::Function *F,
                              const llvm::BasicBlock *BB,
                              const llvm::Instruction *I) {
  std::string fName = F ? F->getName().str() : "<unknown>";
  std::string bbName =
      (BB && BB->hasName()) ? BB->getName().str() : "(unnamed)";
  return fName + "::" + bbName + " [" + formatInstructionText(I) + "]";
}

bool isSupportedScalarIntType(llvm::Type *ty) {
  return ty && ty->isIntegerTy() && ty->getIntegerBitWidth() >= 1 &&
         ty->getIntegerBitWidth() <= 64;
}

bool isRepresentableScalarOrPtrType(const FunctionContext &fctx, llvm::Type *ty) {
  if (!ty)
    return false;
  if (ty->isPointerTy())
    return true;
  if (isSupportedScalarIntType(ty))
    return true;
  return false;
}

bool isSafeInstructionToStep(const FunctionContext &fctx,
                             const llvm::Instruction &I) {
  if (I.isTerminator())
    return false;
  auto typeOk = [&](llvm::Type *ty) -> bool {
    if (!ty || ty->isVoidTy())
      return true;
    if (ty->isLabelTy() || ty->isMetadataTy() || ty->isTokenTy())
      return true;
    if (isSupportedScalarIntType(ty) || ty->isPointerTy())
      return true;
    return false;
  };
  if (!typeOk(I.getType()))
    return false;
  for (const auto &op : I.operands()) {
    llvm::Value *v = op.get();
    if (!v || !typeOk(v->getType()))
      return false;
    if (const auto *CI = llvm::dyn_cast<llvm::ConstantInt>(v)) {
      if (CI->getBitWidth() > 64)
        return false;
    }
  }
  if (const auto *GEP = llvm::dyn_cast<llvm::GetElementPtrInst>(&I)) {
    const unsigned ptrBits = static_cast<unsigned>(fctx.getPointerSize());
    for (const auto *idxIt = GEP->idx_begin(); idxIt != GEP->idx_end();
         ++idxIt) {
      llvm::Value *idx = idxIt->get();
      if (!idx)
        return false;
      if (idx->getType()->isIntegerTy() &&
          idx->getType()->getIntegerBitWidth() > ptrBits)
        return false;
    }
  }
  return true;
}

bool isPredicateAssertName(llvm::StringRef name) {
  return name == "__VERIFIER_assert" || name == "__ikos_assert" ||
         name == "__clam_assert" || name == "clam_assert" ||
         name == "verifier.assert";
}

bool isErrorTrapCall(const llvm::CallBase &CB) {
  const llvm::Function *callee = CB.getCalledFunction();
  if (!callee)
    return false;
  llvm::StringRef name = callee->getName();
  if (name == "__assert_fail" || name == "__assert_rtn" ||
      name == "__assert_func" || name == "__VERIFIER_error" ||
      name == "__VERIFIER_abort" || name == "abort" ||
      name == "llvm.trap" || name == "llvm.debugtrap" ||
      name == "__builtin_trap" || name == "verifier.error" ||
      name == "seahorn.fail" || name == "__seahorn_error" ||
      name.startswith("__ubsan_handle_")) {
    return true;
  }
  return callee->doesNotReturn() &&
         name.contains_insensitive("assert") &&
         !isPredicateAssertName(name);
}

bool isGuaranteedNonNullValue(const llvm::Value *V) {
  if (!V || !V->getType()->isPointerTy())
    return false;
  if (V->getType()->getPointerAddressSpace() != 0)
    return false;
  if (llvm::isa<llvm::AllocaInst>(V))
    return true;
  if (const auto *GV = llvm::dyn_cast<llvm::GlobalValue>(V))
    return !GV->hasExternalWeakLinkage();
  if (const auto *Arg = llvm::dyn_cast<llvm::Argument>(V)) {
    return Arg->hasNonNullAttr() || Arg->getDereferenceableBytes() > 0;
  }
  if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(V)) {
    if (CB->hasRetAttr(llvm::Attribute::NonNull) ||
        CB->getRetDereferenceableBytes() > 0)
      return true;
    if (const llvm::Function *callee = CB->getCalledFunction()) {
      return callee->hasRetAttribute(llvm::Attribute::NonNull) ||
             callee->getAttributes().getRetDereferenceableBytes() > 0;
    }
  }
  return false;
}

void injectIntrinsicNonNullFacts(const FunctionContext &fctx,
                                 const Fragment &frag,
                                 llvm::Instruction *beforeInst,
                                 const memory::BlockModel *bm,
                                 z3::solver &solver,
                                 std::unordered_set<const llvm::Value *> &seen,
                                 llvm::Value *val) {
  if (!val || !val->getType()->isPointerTy())
    return;
  if (frag.defines(val))
    return;
  if (!seen.insert(val).second)
    return;
  if (!isGuaranteedNonNullValue(val))
    return;
  if (!fctx.isRepresentedValue(val))
    return;
  ValueMapping vm = ValueMapping::before(fctx, frag, beforeInst);
  z3::expr e = vm.getFullRepresentation(val);
  if (bm)
    solver.add(!bm->is_null_block(e));
  else
    solver.add(e != fctx.getMemoryModel().make_nullptr());
}

PropertyVerdict evaluateSafeExpr(z3::solver &solver, const z3::expr &safeExpr) {
  solver.push();
  solver.add(!safeExpr);
  const z3::check_result negRes = solver.check();
  solver.pop();

  if (negRes == z3::unsat) {
    // Check whether base solver context is itself feasible; if not, the
    // instruction site is unreachable rather than merely safe.
    if (solver.check() == z3::unsat)
      return PropertyVerdict::Unreachable;
    return PropertyVerdict::Safe;
  }
  if (negRes == z3::unknown)
    return PropertyVerdict::Warning;

  // negRes == z3::sat guarantees current base constraints + !safeExpr is sat,
  // hence base constraints themselves are sat; if safeExpr is unsat, every
  // reachable execution reaching this point violates the property.
  solver.push();
  solver.add(safeExpr);
  const z3::check_result posRes = solver.check();
  solver.pop();

  if (posRes == z3::unsat)
    return PropertyVerdict::Error;
  return PropertyVerdict::Warning;
}

const llvm::Value *resolveNullDerivedBase(const llvm::Value *ptr) {
  const llvm::Value *cur = ptr;
  std::unordered_set<const llvm::Value *> visited;
  while (cur && visited.insert(cur).second) {
    if (const auto *BC = llvm::dyn_cast<llvm::BitCastOperator>(cur)) {
      cur = BC->getOperand(0);
      continue;
    }
    if (const auto *ASC = llvm::dyn_cast<llvm::AddrSpaceCastOperator>(cur)) {
      if (ASC->getSrcAddressSpace() == 0 && ASC->getDestAddressSpace() == 0) {
        cur = ASC->getOperand(0);
        continue;
      }
      break;
    }
    if (const auto *GEP = llvm::dyn_cast<llvm::GEPOperator>(cur)) {
      cur = GEP->getPointerOperand();
      continue;
    }
    break;
  }
  return cur;
}

bool hasGuaranteedNonNullBase(const llvm::Value *ptr) {
  const llvm::Value *cur = ptr;
  while (cur) {
    if (isGuaranteedNonNullValue(cur))
      return true;
    if (const auto *BC = llvm::dyn_cast<llvm::BitCastOperator>(cur)) {
      cur = BC->getOperand(0);
      continue;
    }
    if (const auto *ASC = llvm::dyn_cast<llvm::AddrSpaceCastOperator>(cur)) {
      if (ASC->getSrcAddressSpace() == 0 && ASC->getDestAddressSpace() == 0) {
        cur = ASC->getOperand(0);
        continue;
      }
      break;
    }
    if (const auto *GEP = llvm::dyn_cast<llvm::GEPOperator>(cur)) {
      if (GEP->hasAllZeroIndices() || GEP->isInBounds()) {
        cur = GEP->getPointerOperand();
        continue;
      }
      break;
    }
    break;
  }
  return false;
}

struct StaticObjectTarget {
  const llvm::Value *base = nullptr;
  bool hasExactSize = false;
  uint64_t exactSizeBytes = 0;
  bool hasLowerSize = false;
  uint64_t lowerSizeBytes = 0;
  std::optional<z3::expr> dynamicAllocBytes; // ptrBits+1 unsigned bytes
  std::optional<z3::expr> offsetBytes;       // ptrBits+1 signed bytes
};

z3::expr extendToWidth(const z3::expr &e, unsigned targetBits, bool isSigned) {
  const unsigned srcBits = e.get_sort().bv_size();
  if (srcBits == targetBits)
    return e;
  if (srcBits < targetBits) {
    return isSigned ? z3_ext::sext(targetBits - srcBits, e)
                    : z3_ext::zext(targetBits - srcBits, e);
  }
  return z3_ext::extract(targetBits - 1, 0, e);
}

std::optional<StaticObjectTarget>
resolveStaticTargetZ3(const FunctionContext &fctx, const llvm::Value *ptr,
                      const llvm::DataLayout &DL,
                      InstructionSemantics &instSem,
                      llvm::Instruction *beforeInst,
                      std::vector<z3::expr> &extraAssumptions) {
  if (!ptr || !ptr->getType()->isPointerTy())
    return std::nullopt;
  const unsigned ptrBits = static_cast<unsigned>(fctx.getPointerSize());
  const unsigned wideBits = ptrBits + 2; // prevent offset addition wrap-around
  z3::context &ctx = fctx.getZ3();
  z3::expr totalOffset = ctx.bv_val(0, wideBits);

  const llvm::Value *cur = ptr;
  std::unordered_set<const llvm::Value *> visited;
  while (cur && visited.insert(cur).second) {
    if (const auto *BC = llvm::dyn_cast<llvm::BitCastOperator>(cur)) {
      cur = BC->getOperand(0);
      continue;
    }
    if (const auto *ASC = llvm::dyn_cast<llvm::AddrSpaceCastOperator>(cur)) {
      if (ASC->getSrcAddressSpace() == 0 && ASC->getDestAddressSpace() == 0) {
        cur = ASC->getOperand(0);
        continue;
      }
      return std::nullopt;
    }
    if (const auto *GEP = llvm::dyn_cast<llvm::GEPOperator>(cur)) {
      llvm::Type *elemTy = GEP->getSourceElementType();
      z3::expr gepOffset = ctx.bv_val(0, wideBits);
      llvm::Type *curTy = elemTy;
      for (unsigned idxPos = 0, idxEnd = GEP->getNumIndices(); idxPos < idxEnd;
           ++idxPos) {
        llvm::Value *idxVal = GEP->getOperand(1 + idxPos);
        if (!idxVal || !isSupportedScalarIntType(idxVal->getType()))
          return std::nullopt;
        if (idxPos == 0) {
          if (!curTy || !curTy->isSized())
            return std::nullopt;
          const llvm::TypeSize ts = DL.getTypeAllocSize(curTy);
          if (ts.isScalable())
            return std::nullopt;
          const uint64_t elemBytes = ts.getFixedSize();
          if (const auto *CI = llvm::dyn_cast<llvm::ConstantInt>(idxVal)) {
            if (CI->getBitWidth() > 64)
              return std::nullopt;
            gepOffset = gepOffset +
                        ctx.bv_val(CI->getSExtValue(), wideBits) *
                            ctx.bv_val(elemBytes, wideBits);
          } else {
            z3::expr idxExpr =
                instSem.evaluateAt(idxVal, beforeInst);
            extraAssumptions.push_back(instSem.takeAssumptions());
            if (!idxExpr.is_bv())
              return std::nullopt;
            // LLVM GEP indices are sign-extended when narrower than pointer size.
            z3::expr idxPtr = extendToWidth(idxExpr, ptrBits, /*isSigned=*/true);
            z3::expr idxWide = extendToWidth(idxPtr, wideBits, /*isSigned=*/true);
            gepOffset =
                gepOffset + idxWide * ctx.bv_val(elemBytes, wideBits);
          }
          continue;
        }
        if (auto *ST = llvm::dyn_cast<llvm::StructType>(curTy)) {
          auto *CI = llvm::dyn_cast<llvm::ConstantInt>(idxVal);
          if (!CI || !ST->isSized())
            return std::nullopt;
          const unsigned fieldIdx = static_cast<unsigned>(CI->getZExtValue());
          if (fieldIdx >= ST->getNumElements())
            return std::nullopt;
          const uint64_t fieldOff =
              DL.getStructLayout(ST)->getElementOffset(fieldIdx);
          gepOffset = gepOffset + ctx.bv_val(fieldOff, wideBits);
          curTy = ST->getElementType(fieldIdx);
        } else if (auto *AT = llvm::dyn_cast<llvm::ArrayType>(curTy)) {
          curTy = AT->getElementType();
          if (!curTy || !curTy->isSized())
            return std::nullopt;
          const llvm::TypeSize ts = DL.getTypeAllocSize(curTy);
          if (ts.isScalable())
            return std::nullopt;
          const uint64_t elemBytes = ts.getFixedSize();
          if (const auto *CI = llvm::dyn_cast<llvm::ConstantInt>(idxVal)) {
            if (CI->getBitWidth() > 64)
              return std::nullopt;
            gepOffset = gepOffset +
                        ctx.bv_val(CI->getSExtValue(), wideBits) *
                            ctx.bv_val(elemBytes, wideBits);
          } else {
            z3::expr idxExpr = instSem.evaluateAt(idxVal, beforeInst);
            extraAssumptions.push_back(instSem.takeAssumptions());
            if (!idxExpr.is_bv())
              return std::nullopt;
            z3::expr idxPtr = extendToWidth(idxExpr, ptrBits, /*isSigned=*/true);
            z3::expr idxWide = extendToWidth(idxPtr, wideBits, /*isSigned=*/true);
            gepOffset =
                gepOffset + idxWide * ctx.bv_val(elemBytes, wideBits);
          }
        } else if (auto *VT = llvm::dyn_cast<llvm::VectorType>(curTy)) {
          curTy = VT->getElementType();
          if (!curTy || !curTy->isSized())
            return std::nullopt;
          const llvm::TypeSize ts = DL.getTypeAllocSize(curTy);
          if (ts.isScalable())
            return std::nullopt;
          const uint64_t elemBytes = ts.getFixedSize();
          if (const auto *CI = llvm::dyn_cast<llvm::ConstantInt>(idxVal)) {
            if (CI->getBitWidth() > 64)
              return std::nullopt;
            gepOffset = gepOffset +
                        ctx.bv_val(CI->getSExtValue(), wideBits) *
                            ctx.bv_val(elemBytes, wideBits);
          } else {
            z3::expr idxExpr = instSem.evaluateAt(idxVal, beforeInst);
            extraAssumptions.push_back(instSem.takeAssumptions());
            if (!idxExpr.is_bv())
              return std::nullopt;
            z3::expr idxPtr = extendToWidth(idxExpr, ptrBits, /*isSigned=*/true);
            z3::expr idxWide = extendToWidth(idxPtr, wideBits, /*isSigned=*/true);
            gepOffset =
                gepOffset + idxWide * ctx.bv_val(elemBytes, wideBits);
          }
        } else {
          return std::nullopt;
        }
      }
      totalOffset = gepOffset + totalOffset;
      cur = GEP->getPointerOperand();
      continue;
    }
    break;
  }

  StaticObjectTarget target;
  target.base = cur;
  target.offsetBytes = totalOffset;

  if (const auto *AI = llvm::dyn_cast_or_null<llvm::AllocaInst>(cur)) {
    llvm::Type *allocTy = AI->getAllocatedType();
    if (!allocTy || !allocTy->isSized())
      return std::nullopt;
    const llvm::TypeSize ts = DL.getTypeAllocSize(allocTy);
    if (ts.isScalable())
      return std::nullopt;
    const uint64_t elemBytes = ts.getFixedSize();
    const llvm::Value *cntVal = AI->getArraySize();
    if (const auto *CI = llvm::dyn_cast<llvm::ConstantInt>(cntVal)) {
      if (CI->getBitWidth() > 64)
        return std::nullopt;
      const uint64_t n = CI->getZExtValue();
      if (n == 0 || elemBytes <= std::numeric_limits<uint64_t>::max() / n) {
        target.hasExactSize = true;
        target.exactSizeBytes = n * elemBytes;
        return target;
      }
      return std::nullopt;
    }
    if (isSupportedScalarIntType(cntVal->getType())) {
      z3::expr cntExpr =
          instSem.evaluateAt(const_cast<llvm::Value *>(cntVal), beforeInst);
      extraAssumptions.push_back(instSem.takeAssumptions());
      if (cntExpr.is_bv()) {
        target.dynamicAllocBytes =
            extendToWidth(cntExpr, wideBits, /*isSigned=*/false) *
            ctx.bv_val(elemBytes, wideBits);
        return target;
      }
    }
    return std::nullopt;
  }

  if (const auto *GV = llvm::dyn_cast_or_null<llvm::GlobalVariable>(cur)) {
    if (!GV->isDeclaration() && GV->hasInitializer() &&
        !GV->isInterposable() && !GV->hasExternalWeakLinkage()) {
      llvm::Type *vt = GV->getValueType();
      if (vt && vt->isSized()) {
        const llvm::TypeSize ts = DL.getTypeAllocSize(vt);
        if (!ts.isScalable()) {
          target.hasExactSize = true;
          target.exactSizeBytes = ts.getFixedSize();
          return target;
        }
      }
    }
    return std::nullopt;
  }

  if (const auto *Arg = llvm::dyn_cast_or_null<llvm::Argument>(cur)) {
    const uint64_t deref = Arg->getDereferenceableBytes();
    if (deref > 0) {
      target.hasLowerSize = true;
      target.lowerSizeBytes = deref;
      return target;
    }
  }

  return std::nullopt;
}

bool wantsProperty(llvm::ArrayRef<PropertyKind> properties, PropertyKind k) {
  return std::find(properties.begin(), properties.end(), k) != properties.end();
}

} // namespace

void PropertyCheckReport::addFinding(PropertyCheckFinding finding) {
  auto &c = byProperty[finding.kind];
  switch (finding.verdict) {
  case PropertyVerdict::Safe:
    ++c.safe;
    ++totals.safe;
    break;
  case PropertyVerdict::Warning:
    ++c.warning;
    ++totals.warning;
    break;
  case PropertyVerdict::Error:
    ++c.error;
    ++totals.error;
    break;
  case PropertyVerdict::Unreachable:
    ++c.unreachable;
    ++totals.unreachable;
    break;
  }
  findings.push_back(std::move(finding));
}

void PropertyCheckReport::print(llvm::raw_ostream &out,
                                bool includeSafeAndUnreachable) const {
  for (const auto &f : findings) {
    if (!includeSafeAndUnreachable &&
        (f.verdict == PropertyVerdict::Safe ||
         f.verdict == PropertyVerdict::Unreachable)) {
      continue;
    }
    out << "[" << propertyVerdictName(f.verdict) << "] "
        << propertyKindName(f.kind) << " at "
        << formatLocationTag(f.function, f.block, f.instruction);
    if (!f.detail.empty())
      out << " (" << f.detail << ")";
    out << "\n";
  }

  out << "Property check summary:\n";
  for (PropertyKind k : properties) {
    auto it = byProperty.find(k);
    const PropertyKindCounts c =
        (it != byProperty.end()) ? it->second : PropertyKindCounts{};
    out << "  " << propertyKindName(k) << ": total=" << c.total()
        << ", safe=" << c.safe << ", warning=" << c.warning
        << ", error=" << c.error << ", unreachable=" << c.unreachable << "\n";
  }
  out << "  Total: sites=" << totals.total() << ", safe=" << totals.safe
      << ", warning=" << totals.warning << ", error=" << totals.error
      << ", unreachable=" << totals.unreachable << "\n";
}

const char *propertyKindName(PropertyKind kind) {
  switch (kind) {
  case PropertyKind::Assertion:
    return "Assertion";
  case PropertyKind::DivisionByZero:
    return "DivisionByZero";
  case PropertyKind::ShiftOutOfBounds:
    return "ShiftOutOfBounds";
  case PropertyKind::SignedIntOverflow:
    return "SignedIntOverflow";
  case PropertyKind::NullDereference:
    return "NullDereference";
  case PropertyKind::BufferOverflow:
    return "BufferOverflow";
  }
  return "Unknown";
}

const char *propertyVerdictName(PropertyVerdict verdict) {
  switch (verdict) {
  case PropertyVerdict::Safe:
    return "SAFE";
  case PropertyVerdict::Warning:
    return "WARNING";
  case PropertyVerdict::Error:
    return "ERROR";
  case PropertyVerdict::Unreachable:
    return "UNREACHABLE";
  }
  return "UNKNOWN";
}

bool parseSymAbsPropertySpecs(llvm::StringRef spec,
                              std::vector<PropertyKind> &out,
                              std::string &errorMsg) {
  out.clear();
  auto addUnique = [&](PropertyKind k) {
    if (std::find(out.begin(), out.end(), k) == out.end())
      out.push_back(k);
  };
  llvm::SmallVector<llvm::StringRef, 8> pieces;
  spec.split(pieces, ',');
  for (llvm::StringRef piece : pieces) {
    llvm::StringRef tok = piece.trim();
    if (tok.empty())
      continue;
    if (tok.equals_insensitive("all")) {
      addUnique(PropertyKind::Assertion);
      addUnique(PropertyKind::DivisionByZero);
      addUnique(PropertyKind::ShiftOutOfBounds);
      addUnique(PropertyKind::SignedIntOverflow);
      addUnique(PropertyKind::NullDereference);
      addUnique(PropertyKind::BufferOverflow);
    } else if (tok.equals_insensitive("runtime") ||
               tok.equals_insensitive("rte")) {
      addUnique(PropertyKind::DivisionByZero);
      addUnique(PropertyKind::ShiftOutOfBounds);
      addUnique(PropertyKind::SignedIntOverflow);
      addUnique(PropertyKind::NullDereference);
      addUnique(PropertyKind::BufferOverflow);
    } else if (tok.equals_insensitive("memsafety") ||
               tok.equals_insensitive("mem")) {
      addUnique(PropertyKind::NullDereference);
      addUnique(PropertyKind::BufferOverflow);
    } else if (tok.equals_insensitive("assert") ||
               tok.equals_insensitive("assertion") ||
               tok.equals_insensitive("assertions") ||
               tok.equals_insensitive("reachability")) {
      addUnique(PropertyKind::Assertion);
    } else if (tok.equals_insensitive("divzero") ||
               tok.equals_insensitive("div-zero") ||
               tok.equals_insensitive("division-by-zero") ||
               tok.equals_insensitive("dbz")) {
      addUnique(PropertyKind::DivisionByZero);
    } else if (tok.equals_insensitive("shift") ||
               tok.equals_insensitive("shiftoob") ||
               tok.equals_insensitive("shift-oob") ||
               tok.equals_insensitive("shift-out-of-bounds")) {
      addUnique(PropertyKind::ShiftOutOfBounds);
    } else if (tok.equals_insensitive("overflow") ||
               tok.equals_insensitive("signed-overflow") ||
               tok.equals_insensitive("signed-int-overflow") ||
               tok.equals_insensitive("soverflow")) {
      addUnique(PropertyKind::SignedIntOverflow);
    } else if (tok.equals_insensitive("null") ||
               tok.equals_insensitive("nullderef") ||
               tok.equals_insensitive("null-deref") ||
               tok.equals_insensitive("null-dereference")) {
      addUnique(PropertyKind::NullDereference);
    } else if (tok.equals_insensitive("bof") ||
               tok.equals_insensitive("bounds") ||
               tok.equals_insensitive("buffer-overflow")) {
      addUnique(PropertyKind::BufferOverflow);
    } else {
      errorMsg =
          "Unknown property check '" + tok.str() +
          "'. Supported: assert, divzero, shift, overflow, null, bof, "
          "memsafety, runtime, all.";
      return false;
    }
  }
  if (out.empty()) {
    errorMsg = "Empty property check specification.";
    return false;
  }
  return true;
}

void checkBlockWithSymAbsState(
    const FunctionContext &fctx, llvm::BasicBlock *bb,
    const AbstractValue *entryState, llvm::ArrayRef<PropertyKind> properties,
    PropertyCheckReport &report,
    const SymAbsCallAssumptionHook &callAssumptionHook) {
  if (!bb || properties.empty())
    return;
  const llvm::Function *F = bb->getParent();
  const bool wantAssert = wantsProperty(properties, PropertyKind::Assertion);
  const bool wantDivZero =
      wantsProperty(properties, PropertyKind::DivisionByZero);
  const bool wantShift =
      wantsProperty(properties, PropertyKind::ShiftOutOfBounds);
  const bool wantOverflow =
      wantsProperty(properties, PropertyKind::SignedIntOverflow);
  const bool wantNull = wantsProperty(properties, PropertyKind::NullDereference);
  const bool wantBof = wantsProperty(properties, PropertyKind::BufferOverflow);

  auto recordUnreachableSite = [&](PropertyKind kind,
                                   const llvm::Instruction *I,
                                   std::string detail = {}) {
    report.addFinding({kind, PropertyVerdict::Unreachable, F, bb, I,
                       std::move(detail)});
  };

  auto emitAllUnreachableInBlock = [&](llvm::BasicBlock::iterator startIt) {
    for (auto it = startIt, end = bb->end(); it != end; ++it) {
      const llvm::Instruction &I = *it;
      if (llvm::isa<llvm::PHINode>(&I))
        continue;
      if (wantAssert) {
        if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
          if (const llvm::Function *callee = CB->getCalledFunction()) {
            if (isPredicateAssertName(callee->getName()) &&
                CB->arg_size() >= 1) {
              recordUnreachableSite(PropertyKind::Assertion, &I,
                                    callee->getName().str());
            } else if (isErrorTrapCall(*CB)) {
              recordUnreachableSite(PropertyKind::Assertion, &I,
                                    callee->getName().str());
            }
          }
        }
      }
      if (wantDivZero && (I.getOpcode() == llvm::Instruction::SDiv ||
                          I.getOpcode() == llvm::Instruction::UDiv ||
                          I.getOpcode() == llvm::Instruction::SRem ||
                          I.getOpcode() == llvm::Instruction::URem)) {
        recordUnreachableSite(PropertyKind::DivisionByZero, &I,
                              I.getOpcodeName());
      }
      if (wantShift && (I.getOpcode() == llvm::Instruction::Shl ||
                        I.getOpcode() == llvm::Instruction::LShr ||
                        I.getOpcode() == llvm::Instruction::AShr)) {
        recordUnreachableSite(PropertyKind::ShiftOutOfBounds, &I,
                              I.getOpcodeName());
      }
      if (wantOverflow) {
        if (const auto *BO = llvm::dyn_cast<llvm::BinaryOperator>(&I)) {
          const unsigned op = BO->getOpcode();
          if (((op == llvm::Instruction::Add || op == llvm::Instruction::Sub ||
                op == llvm::Instruction::Mul) &&
               BO->hasNoSignedWrap()) ||
              op == llvm::Instruction::SDiv || op == llvm::Instruction::SRem) {
            recordUnreachableSite(PropertyKind::SignedIntOverflow, &I,
                                  I.getOpcodeName());
          }
        }
      }
      auto emitMemUnreachable = [&](const llvm::Value *ptr, const char *role) {
        if (!ptr)
          return;
        if (wantNull)
          recordUnreachableSite(PropertyKind::NullDereference, &I, role);
        if (wantBof)
          recordUnreachableSite(PropertyKind::BufferOverflow, &I, role);
      };
      if (const auto *LI = llvm::dyn_cast<llvm::LoadInst>(&I))
        emitMemUnreachable(LI->getPointerOperand(), "load");
      else if (const auto *SI = llvm::dyn_cast<llvm::StoreInst>(&I))
        emitMemUnreachable(SI->getPointerOperand(), "store");
      else if (const auto *RMW = llvm::dyn_cast<llvm::AtomicRMWInst>(&I))
        emitMemUnreachable(RMW->getPointerOperand(), "atomicrmw");
      else if (const auto *CX = llvm::dyn_cast<llvm::AtomicCmpXchgInst>(&I))
        emitMemUnreachable(CX->getPointerOperand(), "cmpxchg");
      else if (const auto *MI = llvm::dyn_cast<llvm::AnyMemIntrinsic>(&I)) {
        emitMemUnreachable(MI->getRawDest(), "mem-dest");
        if (const auto *MT = llvm::dyn_cast<llvm::MemTransferInst>(MI))
          emitMemUnreachable(MT->getRawSource(), "mem-src");
      }
    }
  };

  if (!entryState || entryState->isBottom()) {
    emitAllUnreachableInBlock(bb->begin());
    return;
  }

  llvm::Instruction *firstNonPhi = bb->getFirstNonPHI();
  if (!firstNonPhi)
    return;

  z3::context &ctx = fctx.getZ3();
  const Fragment frag = FragmentDecomposition::FragmentForBody(
      fctx, const_cast<llvm::BasicBlock *>(bb));
  z3::solver solver(ctx, z3::solver::simple());
  const int timeoutMs =
      fctx.getConfig().get<int>("Analyzer", "SolverTimeoutMs", 1000);
  if (timeoutMs > 0) {
    z3::params p(ctx);
    p.set("timeout", static_cast<unsigned>(timeoutMs));
    solver.set(p);
  }

  ValueMapping vmEntry = ValueMapping::atLocation(fctx, frag, bb);
  solver.add(entryState->toFormula(vmEntry, ctx));

  const auto *bm =
      dynamic_cast<const memory::BlockModel *>(&fctx.getMemoryModel());
  if (bm)
    solver.add(bm->init_memory(vmEntry.memory()));

  // Inject structural non-null invariants for arguments/allocas/globals so
  // solver doesn't invent impossible null values when NoMemory or partial domains
  // are used.
  std::unordered_set<const llvm::Value *> injectedNonNull;
  for (const auto &rv : fctx.representedValues()) {
    injectIntrinsicNonNullFacts(fctx, frag, firstNonPhi, bm, solver,
                                injectedNonNull, static_cast<llvm::Value *>(rv));
  }

  if (solver.check() == z3::unsat) {
    emitAllUnreachableInBlock(bb->begin());
    return;
  }

  InstructionSemantics instSem(fctx, frag);
  const llvm::DataLayout &DL = fctx.getModuleContext().getDataLayout()
                                   ? *fctx.getModuleContext().getDataLayout()
                                   : F->getParent()->getDataLayout();
  const unsigned ptrBits = static_cast<unsigned>(fctx.getPointerSize());
  const bool isEntryBlock = (F && bb == &F->getEntryBlock());

  auto checkDerefNull = [&](llvm::Instruction &I, const llvm::Value *ptr,
                            const char *role, const llvm::Value *memLenVal) {
    if (!wantNull || !ptr)
      return;
    if (memLenVal) {
      if (const auto *CI = llvm::dyn_cast<llvm::ConstantInt>(memLenVal)) {
        if (CI->isZero()) {
          report.addFinding({PropertyKind::NullDereference, PropertyVerdict::Safe,
                             F, bb, &I, std::string(role) + " (0 bytes)"});
          return;
        }
      }
    }
    if (const auto *PT = llvm::dyn_cast<llvm::PointerType>(ptr->getType())) {
      if (PT->getAddressSpace() != 0) {
        report.addFinding({PropertyKind::NullDereference,
                           PropertyVerdict::Warning, F, bb, &I,
                           std::string(role) + " (non-zero addrspace)"});
        return;
      }
    }

    if (const auto *nullBase = resolveNullDerivedBase(ptr)) {
      if (llvm::isa<llvm::ConstantPointerNull>(nullBase)) {
        report.addFinding({PropertyKind::NullDereference,
                           PropertyVerdict::Error, F, bb, &I,
                           std::string(role) + " (null base)"});
        return;
      }
    }
    if (hasGuaranteedNonNullBase(ptr)) {
      report.addFinding({PropertyKind::NullDereference, PropertyVerdict::Safe,
                         F, bb, &I, std::string(role) + " (non-null object)"});
      return;
    }

    z3::expr ptrExpr = instSem.evaluateAt(const_cast<llvm::Value *>(ptr), &I);
    solver.add(instSem.takeAssumptions());

    z3::expr safeNull =
        bm ? !bm->is_null_block(ptrExpr)
           : (ptrExpr != fctx.getMemoryModel().make_nullptr());

    // Also test dereferenced GEP base if ptr was obtained via GEP (so ((S*)0)->f
    // is diagnosed as Error even under NoMemory).
    if (const auto *GEP = llvm::dyn_cast<llvm::GEPOperator>(ptr)) {
      const llvm::Value *basePtr = GEP->getPointerOperand();
      if (basePtr && basePtr->getType()->isPointerTy()) {
        z3::expr baseExpr =
            instSem.evaluateAt(const_cast<llvm::Value *>(basePtr), &I);
        solver.add(instSem.takeAssumptions());
        z3::expr baseNonNull =
            bm ? !bm->is_null_block(baseExpr)
               : (baseExpr != fctx.getMemoryModel().make_nullptr());
        safeNull = safeNull && baseNonNull;
      }
    }

    const PropertyVerdict v = evaluateSafeExpr(solver, safeNull);
    report.addFinding({PropertyKind::NullDereference, v, F, bb, &I, role});
  };

  auto checkDerefBounds = [&](llvm::Instruction &I, const llvm::Value *ptr,
                              uint64_t fixedBytes, const llvm::Value *dynLenVal,
                              const char *role) {
    if (!wantBof || !ptr)
      return;
    if (dynLenVal) {
      if (const auto *CI = llvm::dyn_cast<llvm::ConstantInt>(dynLenVal)) {
        if (CI->isZero()) {
          report.addFinding({PropertyKind::BufferOverflow, PropertyVerdict::Safe,
                             F, bb, &I, std::string(role) + " (0 bytes)"});
          return;
        }
      }
    }

    const unsigned wideBits = ptrBits + 2;
    std::optional<z3::expr> accessLenExpr;
    if (dynLenVal) {
      if (!isSupportedScalarIntType(dynLenVal->getType())) {
        report.addFinding({PropertyKind::BufferOverflow,
                           PropertyVerdict::Warning, F, bb, &I,
                           std::string(role) + " (unsupported length width)"});
        return;
      }
      z3::expr lenRaw =
          instSem.evaluateAt(const_cast<llvm::Value *>(dynLenVal), &I);
      solver.add(instSem.takeAssumptions());
      if (!lenRaw.is_bv()) {
        report.addFinding({PropertyKind::BufferOverflow,
                           PropertyVerdict::Warning, F, bb, &I, role});
        return;
      }
      accessLenExpr = extendToWidth(lenRaw, wideBits, /*isSigned=*/false);
    } else {
      accessLenExpr = ctx.bv_val(fixedBytes, wideBits);
    }

    std::vector<z3::expr> extraAssumptions;
    auto targetOpt =
        resolveStaticTargetZ3(fctx, ptr, DL, instSem, &I, extraAssumptions);
    for (const auto &ea : extraAssumptions)
      solver.add(ea);

    if (targetOpt && targetOpt->offsetBytes) {
      const z3::expr zero = ctx.bv_val(0, wideBits);
      const z3::expr off = *targetOpt->offsetBytes;
      const z3::expr nonZeroLen = (*accessLenExpr != zero);

      if (targetOpt->hasExactSize) {
        const z3::expr sizeExpr = ctx.bv_val(targetOpt->exactSizeBytes, wideBits);
        const z3::expr safeBounds =
            !nonZeroLen ||
            ((off >= zero) && z3::ule(off + *accessLenExpr, sizeExpr));
        const PropertyVerdict v = evaluateSafeExpr(solver, safeBounds);
        report.addFinding({PropertyKind::BufferOverflow, v, F, bb, &I, role});
        return;
      }
      if (targetOpt->dynamicAllocBytes) {
        const z3::expr safeBounds =
            !nonZeroLen || ((off >= zero) &&
                            z3::ule(off + *accessLenExpr,
                                    *targetOpt->dynamicAllocBytes));
        const PropertyVerdict v = evaluateSafeExpr(solver, safeBounds);
        report.addFinding({PropertyKind::BufferOverflow, v, F, bb, &I, role});
        return;
      }
      if (targetOpt->hasLowerSize) {
        const z3::expr minSizeExpr =
            ctx.bv_val(targetOpt->lowerSizeBytes, wideBits);
        const z3::expr safeBounds =
            !nonZeroLen ||
            ((off >= zero) && z3::ule(off + *accessLenExpr, minSizeExpr));
        PropertyVerdict v = evaluateSafeExpr(solver, safeBounds);
        // dereferenceable(N) only gives a lower bound on allocation size.
        if (v == PropertyVerdict::Error)
          v = PropertyVerdict::Warning;
        report.addFinding({PropertyKind::BufferOverflow, v, F, bb, &I, role});
        return;
      }
    }

    if (bm && ptr->getType()->isPointerTy()) {
      ValueMapping vm = ValueMapping::before(fctx, frag, &I);
      z3::expr ptrExpr = instSem.evaluateAt(const_cast<llvm::Value *>(ptr), &I);
      solver.add(instSem.takeAssumptions());
      const z3::expr regSize =
          extendToWidth(bm->region_size(vm.memory(), ptrExpr), wideBits, false);
      const z3::expr safeBounds =
          (*accessLenExpr == ctx.bv_val(0, wideBits)) ||
          (bm->valid_region(vm.memory(), ptrExpr) &&
           z3::uge(regSize, *accessLenExpr));
      const PropertyVerdict v = evaluateSafeExpr(solver, safeBounds);
      report.addFinding({PropertyKind::BufferOverflow, v, F, bb, &I, role});
      return;
    }

    report.addFinding({PropertyKind::BufferOverflow, PropertyVerdict::Warning,
                       F, bb, &I, std::string(role) + " (unknown object size)"});
  };

  for (auto it = bb->begin(), end = bb->end(); it != end; ++it) {
    llvm::Instruction &I = *it;
    if (llvm::isa<llvm::PHINode>(&I))
      continue;

    bool forceRemainingUnreachable = false;

    // 1. Assertion checking & intrinsic assumption handling
    if (auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
      if (const llvm::Function *callee = CB->getCalledFunction()) {
        llvm::StringRef cname = callee->getName();
        if (cname == "llvm.assume" && CB->arg_size() >= 1 &&
            isSupportedScalarIntType(CB->getArgOperand(0)->getType())) {
          z3::expr cExpr = instSem.evaluateAt(CB->getArgOperand(0), &I);
          solver.add(instSem.takeAssumptions());
          const unsigned bw = CB->getArgOperand(0)->getType()->getIntegerBitWidth();
          solver.add(cExpr != ctx.bv_val(0, bw));
        } else if (isPredicateAssertName(cname) && CB->arg_size() >= 1) {
          llvm::Value *condVal = CB->getArgOperand(0);
          if (wantAssert) {
            if (!isSupportedScalarIntType(condVal->getType())) {
              report.addFinding({PropertyKind::Assertion,
                                 PropertyVerdict::Warning, F, bb, &I,
                                 cname.str()});
            } else {
              z3::expr cExpr = instSem.evaluateAt(condVal, &I);
              solver.add(instSem.takeAssumptions());
              const unsigned bw = condVal->getType()->getIntegerBitWidth();
              const z3::expr safeAssert = (cExpr != ctx.bv_val(0, bw));
              const PropertyVerdict v = evaluateSafeExpr(solver, safeAssert);
              report.addFinding({PropertyKind::Assertion, v, F, bb, &I,
                                 cname.str()});
              if (v == PropertyVerdict::Unreachable) {
                emitAllUnreachableInBlock(std::next(it));
                return;
              }
              solver.add(safeAssert);
              if (v == PropertyVerdict::Error)
                forceRemainingUnreachable = true;
            }
          } else if (isSupportedScalarIntType(condVal->getType())) {
            z3::expr cExpr = instSem.evaluateAt(condVal, &I);
            solver.add(instSem.takeAssumptions());
            const unsigned bw = condVal->getType()->getIntegerBitWidth();
            solver.add(cExpr != ctx.bv_val(0, bw));
          }
        } else if (isErrorTrapCall(*CB)) {
          if (wantAssert) {
            const bool feasible = (solver.check() != z3::unsat);
            if (!feasible) {
              report.addFinding({PropertyKind::Assertion,
                                 PropertyVerdict::Unreachable, F, bb, &I,
                                 cname.str()});
              emitAllUnreachableInBlock(std::next(it));
              return;
            }
            const PropertyVerdict v =
                isEntryBlock ? PropertyVerdict::Error : PropertyVerdict::Warning;
            report.addFinding(
                {PropertyKind::Assertion, v, F, bb, &I, cname.str()});
          }
          if (CB->doesNotReturn() || isErrorTrapCall(*CB))
            forceRemainingUnreachable = true;
        }
      }
      if (CB->doesNotReturn())
        forceRemainingUnreachable = true;
    }

    // 2. DivisionByZero
    if (wantDivZero && (I.getOpcode() == llvm::Instruction::SDiv ||
                        I.getOpcode() == llvm::Instruction::UDiv ||
                        I.getOpcode() == llvm::Instruction::SRem ||
                        I.getOpcode() == llvm::Instruction::URem)) {
      llvm::Value *divisor = I.getOperand(1);
      if (!isSupportedScalarIntType(divisor->getType())) {
        report.addFinding({PropertyKind::DivisionByZero,
                           PropertyVerdict::Warning, F, bb, &I,
                           I.getOpcodeName()});
      } else {
        const unsigned bw = divisor->getType()->getIntegerBitWidth();
        z3::expr dExpr = instSem.evaluateAt(divisor, &I);
        solver.add(instSem.takeAssumptions());
        const PropertyVerdict v =
            evaluateSafeExpr(solver, dExpr != ctx.bv_val(0, bw));
        report.addFinding(
            {PropertyKind::DivisionByZero, v, F, bb, &I, I.getOpcodeName()});
        if (v == PropertyVerdict::Unreachable) {
          emitAllUnreachableInBlock(std::next(it));
          return;
        }
      }
    }

    // 3. ShiftOutOfBounds
    if (wantShift && (I.getOpcode() == llvm::Instruction::Shl ||
                      I.getOpcode() == llvm::Instruction::LShr ||
                      I.getOpcode() == llvm::Instruction::AShr)) {
      llvm::Value *amt = I.getOperand(1);
      if (!isSupportedScalarIntType(amt->getType())) {
        report.addFinding({PropertyKind::ShiftOutOfBounds,
                           PropertyVerdict::Warning, F, bb, &I,
                           I.getOpcodeName()});
      } else {
        const unsigned bw = amt->getType()->getIntegerBitWidth();
        z3::expr amtExpr = instSem.evaluateAt(amt, &I);
        solver.add(instSem.takeAssumptions());
        const PropertyVerdict v =
            evaluateSafeExpr(solver, z3::ult(amtExpr, ctx.bv_val(bw, bw)));
        report.addFinding(
            {PropertyKind::ShiftOutOfBounds, v, F, bb, &I, I.getOpcodeName()});
        if (v == PropertyVerdict::Unreachable) {
          emitAllUnreachableInBlock(std::next(it));
          return;
        }
      }
    }

    // 4. SignedIntOverflow
    if (wantOverflow) {
      if (const auto *BO = llvm::dyn_cast<llvm::BinaryOperator>(&I)) {
        const unsigned op = BO->getOpcode();
        const bool isSignedArith =
            ((op == llvm::Instruction::Add || op == llvm::Instruction::Sub ||
              op == llvm::Instruction::Mul) &&
             BO->hasNoSignedWrap()) ||
            op == llvm::Instruction::SDiv || op == llvm::Instruction::SRem;
        if (isSignedArith) {
          if (!isSupportedScalarIntType(BO->getType())) {
            report.addFinding({PropertyKind::SignedIntOverflow,
                               PropertyVerdict::Warning, F, bb, &I,
                               I.getOpcodeName()});
          } else {
            z3::expr lhs = instSem.evaluateAt(BO->getOperand(0), &I);
            solver.add(instSem.takeAssumptions());
            z3::expr rhs = instSem.evaluateAt(BO->getOperand(1), &I);
            solver.add(instSem.takeAssumptions());
            z3::expr noOvf = ctx.bool_val(true);
            if (op == llvm::Instruction::Add)
              noOvf = z3_ext::add_nof(lhs, rhs, true) &&
                      z3_ext::add_nuf(lhs, rhs);
            else if (op == llvm::Instruction::Sub)
              noOvf = z3_ext::sub_nof(lhs, rhs) &&
                      z3_ext::sub_nuf(lhs, rhs, true);
            else if (op == llvm::Instruction::Mul)
              noOvf = z3_ext::mul_nof(lhs, rhs, true) &&
                      z3_ext::mul_nuf(lhs, rhs);
            else
              noOvf = z3_ext::sdiv_nof(lhs, rhs);
            const PropertyVerdict v = evaluateSafeExpr(solver, noOvf);
            report.addFinding({PropertyKind::SignedIntOverflow, v, F, bb, &I,
                               I.getOpcodeName()});
            if (v == PropertyVerdict::Unreachable) {
              emitAllUnreachableInBlock(std::next(it));
              return;
            }
          }
        }
      }
    }

    // 5 & 6. NullDereference & BufferOverflow
    auto resolveTypeStoreBytes = [&](llvm::Type *ty,
                                     uint64_t &outBytes) -> bool {
      if (!ty || !ty->isSized())
        return false;
      const llvm::TypeSize ts = DL.getTypeStoreSize(ty);
      if (ts.isScalable())
        return false;
      outBytes = ts.getFixedSize();
      return true;
    };

    if (const auto *LI = llvm::dyn_cast<llvm::LoadInst>(&I)) {
      checkDerefNull(I, LI->getPointerOperand(), "load", nullptr);
      if (wantBof) {
        uint64_t bytes = 0;
        if (resolveTypeStoreBytes(LI->getType(), bytes))
          checkDerefBounds(I, LI->getPointerOperand(), bytes, nullptr, "load");
        else
          report.addFinding({PropertyKind::BufferOverflow,
                             PropertyVerdict::Warning, F, bb, &I,
                             "load (unsized type)"});
      }
    } else if (const auto *SI = llvm::dyn_cast<llvm::StoreInst>(&I)) {
      checkDerefNull(I, SI->getPointerOperand(), "store", nullptr);
      if (wantBof) {
        uint64_t bytes = 0;
        if (resolveTypeStoreBytes(SI->getValueOperand()->getType(), bytes))
          checkDerefBounds(I, SI->getPointerOperand(), bytes, nullptr, "store");
        else
          report.addFinding({PropertyKind::BufferOverflow,
                             PropertyVerdict::Warning, F, bb, &I,
                             "store (unsized type)"});
      }
    } else if (const auto *RMW = llvm::dyn_cast<llvm::AtomicRMWInst>(&I)) {
      checkDerefNull(I, RMW->getPointerOperand(), "atomicrmw", nullptr);
      if (wantBof) {
        uint64_t bytes = 0;
        if (resolveTypeStoreBytes(RMW->getValOperand()->getType(), bytes))
          checkDerefBounds(I, RMW->getPointerOperand(), bytes, nullptr,
                           "atomicrmw");
        else
          report.addFinding({PropertyKind::BufferOverflow,
                             PropertyVerdict::Warning, F, bb, &I, "atomicrmw"});
      }
    } else if (const auto *CX = llvm::dyn_cast<llvm::AtomicCmpXchgInst>(&I)) {
      checkDerefNull(I, CX->getPointerOperand(), "cmpxchg", nullptr);
      if (wantBof) {
        uint64_t bytes = 0;
        if (resolveTypeStoreBytes(CX->getCompareOperand()->getType(), bytes))
          checkDerefBounds(I, CX->getPointerOperand(), bytes, nullptr,
                           "cmpxchg");
        else
          report.addFinding({PropertyKind::BufferOverflow,
                             PropertyVerdict::Warning, F, bb, &I, "cmpxchg"});
      }
    } else if (const auto *MI = llvm::dyn_cast<llvm::AnyMemIntrinsic>(&I)) {
      llvm::Value *len = MI->getLength();
      checkDerefNull(I, MI->getRawDest(), "mem-dest", len);
      if (wantBof)
        checkDerefBounds(I, MI->getRawDest(), 0, len, "mem-dest");
      if (const auto *MT = llvm::dyn_cast<llvm::MemTransferInst>(MI)) {
        checkDerefNull(I, MT->getRawSource(), "mem-src", len);
        if (wantBof)
          checkDerefBounds(I, MT->getRawSource(), 0, len, "mem-src");
      }
    }

    if (forceRemainingUnreachable) {
      emitAllUnreachableInBlock(std::next(it));
      return;
    }

    // Step across non-terminator instruction I in the incremental solver.
    if (!I.isTerminator()) {
      if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
        if (callAssumptionHook) {
          ValueMapping vmCall = ValueMapping::before(fctx, frag, &I);
          callAssumptionHook(*CB, solver, instSem, frag, vmCall);
        } else if (isSafeInstructionToStep(fctx, I)) {
          solver.add(instSem.visit(I));
        }
      } else if (isSafeInstructionToStep(fctx, I)) {
        solver.add(instSem.visit(I));
      }

      if (I.getType()->isPointerTy()) {
        ValueMapping vmAfter = ValueMapping::after(fctx, frag, &I);
        if (fctx.isRepresentedValue(&I) && isGuaranteedNonNullValue(&I)) {
          z3::expr resExpr = vmAfter.getFullRepresentation(&I);
          if (bm)
            solver.add(!bm->is_null_block(resExpr));
          else
            solver.add(resExpr != fctx.getMemoryModel().make_nullptr());
        }
      }
    }
  }
}

PropertyCheckReport
checkFunctionProperties(Analyzer *analyzer, llvm::Function *targetFunc,
                        llvm::ArrayRef<PropertyKind> properties) {
  PropertyCheckReport report;
  report.properties.assign(properties.begin(), properties.end());
  if (!analyzer || !targetFunc || properties.empty())
    return report;
  const FunctionContext &fctx = analyzer->getFunctionContext();
  for (auto &bb : *targetFunc) {
    checkBlockWithSymAbsState(fctx, &bb, analyzer->at(&bb), properties, report);
  }
  return report;
}

} // namespace symabs_ai

int runAssertionCheck(symabs_ai::Analyzer *analyzer,
                      llvm::Function *targetFunc) {
  if (!analyzer || !targetFunc)
    return 0;
  const symabs_ai::PropertyCheckReport report =
      symabs_ai::checkFunctionProperties(
          analyzer, targetFunc, {symabs_ai::PropertyKind::Assertion});
  report.print(llvm::outs(), /*includeSafeAndUnreachable=*/true);
  const std::size_t violations = report.totals.potentialViolations();
  return (violations < 128) ? static_cast<int>(violations) : 1;
}

int runMemSafetyCheck(symabs_ai::Analyzer *analyzer,
                      llvm::Function *targetFunc) {
  if (!analyzer || !targetFunc)
    return 0;
  const symabs_ai::PropertyCheckReport report =
      symabs_ai::checkFunctionProperties(
          analyzer, targetFunc,
          {symabs_ai::PropertyKind::NullDereference,
           symabs_ai::PropertyKind::BufferOverflow});
  report.print(llvm::outs(), /*includeSafeAndUnreachable=*/false);
  const std::size_t violations = report.totals.potentialViolations();
  return (violations < 128) ? static_cast<int>(violations) : 1;
}
