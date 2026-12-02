/**
 * @file Checks.cpp
 * @brief Assertion and runtime/memory-safety property checkers for SymAbsAI.
 *
 * Evaluates downstream safety properties (Assertions, DivisionByZero,
 * ShiftOutOfBounds, SignedIntOverflow, NullDereference, BufferOverflow,
 * UseAfterFree, DoubleFree, UninitializedRead, PointerAlignment,
 * PointerCompare, UnsignedIntOverflow) directly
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
#include "Verification/SymAbsAI/Core/Integration/HeapRegionOracle.h"
#include "Verification/SymAbsAI/Core/Integration/MemorySafetyTracker.h"
#include "Verification/SymAbsAI/Core/Integration/ModuleContext.h"
#include "Verification/SymAbsAI/Utils/Config.h"
#include "Verification/SymAbsAI/Utils/PrettyPrinter.h"
#include "Verification/SymAbsAI/Utils/Z3APIExtension.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_set>
#include <vector>

#include <llvm/ADT/SmallString.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DataLayout.h>
#include <llvm/IR/DebugInfoMetadata.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/GlobalValue.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/InstrTypes.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/ModuleSlotTracker.h>
#include <llvm/IR/Operator.h>
#include <llvm/Support/raw_ostream.h>

using namespace llvm;

namespace symabs_ai {

namespace {

const llvm::Module *getModuleForLocation(const llvm::Function *F,
                                         const llvm::BasicBlock *BB,
                                         const llvm::Instruction *I) {
  if (F && F->getParent())
    return F->getParent();
  if (BB && BB->getModule())
    return BB->getModule();
  if (I && I->getFunction() && I->getFunction()->getParent())
    return I->getFunction()->getParent();
  return nullptr;
}

void formatFastOperand(const llvm::Value *V, llvm::raw_ostream &os,
                       llvm::ModuleSlotTracker *mst) {
  if (!V) {
    os << "<null>";
    return;
  }
  if (llvm::isa<llvm::GlobalValue>(V)) {
    if (V->hasName()) {
      os << '@' << V->getName();
    } else if (mst) {
      V->printAsOperand(os, false, *mst);
    } else {
      os << "@global";
    }
    return;
  }
  if (const auto *CI = llvm::dyn_cast<llvm::ConstantInt>(V)) {
    if (CI->getBitWidth() == 1)
      os << (CI->isOne() ? "true" : "false");
    else
      CI->getValue().print(os, true);
    return;
  }
  if (llvm::isa<llvm::ConstantPointerNull>(V)) {
    os << "null";
    return;
  }
  if (llvm::isa<llvm::PoisonValue>(V)) {
    os << "poison";
    return;
  }
  if (llvm::isa<llvm::UndefValue>(V)) {
    os << "undef";
    return;
  }
  if (llvm::isa<llvm::ConstantAggregateZero>(V)) {
    os << "zeroinitializer";
    return;
  }
  if (const auto *CFP = llvm::dyn_cast<llvm::ConstantFP>(V)) {
    llvm::SmallString<32> buf;
    CFP->getValueAPF().toString(buf);
    os << buf;
    return;
  }
  if (llvm::isa<llvm::Constant>(V)) {
    os << "<const>";
    return;
  }
  if (V->hasName()) {
    os << '%' << V->getName();
    return;
  }
  if (mst) {
    const int slot = mst->getLocalSlot(V);
    if (slot >= 0) {
      os << '%' << slot;
      return;
    }
    V->printAsOperand(os, false, *mst);
    return;
  }
  os << "%tmp";
}

std::string formatInstructionText(const llvm::Instruction *I,
                                  llvm::ModuleSlotTracker *mst = nullptr) {
  if (!I)
    return "<null>";
  if (mst && I->getFunction())
    mst->incorporateFunction(*I->getFunction());
  std::string s;
  llvm::raw_string_ostream os(s);
  if (!I->getType()->isVoidTy()) {
    formatFastOperand(I, os, mst);
    os << " = ";
  }
  os << I->getOpcodeName();
  if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(I)) {
    os << ' ';
    if (const llvm::Function *callee = CB->getCalledFunction()) {
      formatFastOperand(callee, os, mst);
    } else {
      formatFastOperand(CB->getCalledOperand(), os, mst);
    }
    os << '(';
    for (unsigned i = 0, e = CB->arg_size(); i < e; ++i) {
      if (i)
        os << ", ";
      if (os.tell() >= 145) {
        os << "...";
        break;
      }
      formatFastOperand(CB->getArgOperand(i), os, mst);
    }
    os << ')';
  } else {
    const unsigned n = I->getNumOperands();
    if (n > 0)
      os << ' ';
    for (unsigned i = 0; i < n; ++i) {
      if (i)
        os << ", ";
      if (os.tell() >= 145) {
        os << "...";
        break;
      }
      formatFastOperand(I->getOperand(i), os, mst);
    }
  }
  std::string trimmed = llvm::StringRef(os.str()).trim().str();
  if (trimmed.size() > 140)
    trimmed = trimmed.substr(0, 137) + "...";
  return trimmed;
}

std::string formatLocationTag(const llvm::Function *F,
                              const llvm::BasicBlock *BB,
                              const llvm::Instruction *I,
                              llvm::ModuleSlotTracker *mst = nullptr) {
  std::string fName = F ? F->getName().str() : "<unknown>";
  std::string bbName =
      (BB && BB->hasName()) ? BB->getName().str() : "(unnamed)";
  return fName + "::" + bbName + " [" + formatInstructionText(I, mst) + "]";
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
  const llvm::Function *callee = symabs_ai::getDirectCalledFunction(CB);
  if (!callee)
    return false;
  llvm::StringRef name = callee->getName();
  if (name == "__assert_fail" || name == "__assert_rtn" ||
      name == "__assert_func" || name == "__VERIFIER_error" ||
      name == "__VERIFIER_abort" || name == "llvm.trap" ||
      name == "llvm.debugtrap" || name == "__builtin_trap" ||
      name == "verifier.error" || name == "seahorn.fail" ||
      name == "__seahorn_error" || name.startswith("__ubsan_handle_")) {
    return true;
  }
  return callee->doesNotReturn() &&
         name.contains_insensitive("assert") &&
         !isPredicateAssertName(name);
}

bool isAssumeCallName(llvm::StringRef name) {
  return name == "llvm.assume" || name == "__VERIFIER_assume" ||
         name == "__CPROVER_assume";
}

bool isAlwaysReturningDeclaration(const llvm::Function *callee) {
  if (!callee || !callee->isDeclaration() || callee->doesNotReturn())
    return false;
  llvm::StringRef n = callee->getName();
  return n.startswith("llvm.dbg.") || n.startswith("llvm.lifetime.") ||
         n.startswith("llvm.memcpy.") || n.startswith("llvm.memmove.") ||
         n.startswith("llvm.memset.") || n.startswith("__VERIFIER_nondet_") ||
         n.startswith("__cbmc_nondet_") || n.startswith("nondet_") ||
         n == "malloc" || n == "calloc" || n == "realloc" || n == "free";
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

  if (const auto *CB = llvm::dyn_cast_or_null<llvm::CallBase>(cur)) {
    if (const llvm::Function *callee = getDirectCalledFunction(*CB)) {
      if (callee->isDeclaration()) {
        llvm::StringRef cname = callee->getName();
        llvm::Value *szVal = nullptr;
        if ((cname == "malloc" || cname == "xmalloc" || cname == "xzalloc") &&
            CB->arg_size() >= 1)
          szVal = CB->getArgOperand(0);
        else if ((cname == "aligned_alloc" || cname == "realloc" ||
                  cname == "xrealloc" || cname == "reallocf") &&
                 CB->arg_size() >= 2)
          szVal = CB->getArgOperand(1);
        if (szVal && isSupportedScalarIntType(szVal->getType())) {
          if (const auto *CI = llvm::dyn_cast<llvm::ConstantInt>(szVal)) {
            if (CI->getBitWidth() <= 64) {
              target.hasExactSize = true;
              target.exactSizeBytes = CI->getZExtValue();
              return target;
            }
          } else {
            z3::expr szExpr = instSem.evaluateAt(szVal, beforeInst);
            extraAssumptions.push_back(instSem.takeAssumptions());
            if (szExpr.is_bv()) {
              target.dynamicAllocBytes =
                  extendToWidth(szExpr, wideBits, /*isSigned=*/false);
              return target;
            }
          }
        } else if (cname == "calloc" && CB->arg_size() >= 2 &&
                   isSupportedScalarIntType(CB->getArgOperand(0)->getType()) &&
                   isSupportedScalarIntType(CB->getArgOperand(1)->getType())) {
          llvm::Value *cntVal = CB->getArgOperand(0);
          llvm::Value *elemVal = CB->getArgOperand(1);
          auto *CI0 = llvm::dyn_cast<llvm::ConstantInt>(cntVal);
          auto *CI1 = llvm::dyn_cast<llvm::ConstantInt>(elemVal);
          if (CI0 && CI1 && CI0->getBitWidth() <= 64 &&
              CI1->getBitWidth() <= 64) {
            const uint64_t c0 = CI0->getZExtValue();
            const uint64_t c1 = CI1->getZExtValue();
            if (c0 == 0 || c1 <= std::numeric_limits<uint64_t>::max() / c0) {
              target.hasExactSize = true;
              target.exactSizeBytes = c0 * c1;
              return target;
            }
          } else if (CI1 && CI1->getZExtValue() <= 65536 &&
                     cntVal->getType()->getIntegerBitWidth() <= 32) {
            z3::expr cntExpr = instSem.evaluateAt(cntVal, beforeInst);
            extraAssumptions.push_back(instSem.takeAssumptions());
            if (cntExpr.is_bv()) {
              target.dynamicAllocBytes =
                  extendToWidth(cntExpr, wideBits, /*isSigned=*/false) *
                  ctx.bv_val(CI1->getZExtValue(), wideBits);
              return target;
            }
          }
        }
      }
    }
  }

  return std::nullopt;
}

bool wantsProperty(llvm::ArrayRef<PropertyKind> properties, PropertyKind k) {
  return std::find(properties.begin(), properties.end(), k) != properties.end();
}

const llvm::Value *comparisonPointerRoot(const llvm::Value *V) {
  llvm::SmallPtrSet<const llvm::Value *, 16> seen;
  const llvm::Value *cur = V;
  while (cur && seen.insert(cur).second) {
    if (const auto *BC = llvm::dyn_cast<llvm::BitCastOperator>(cur)) {
      cur = BC->getOperand(0);
      continue;
    }
    if (const auto *ASC = llvm::dyn_cast<llvm::AddrSpaceCastOperator>(cur)) {
      cur = ASC->getOperand(0);
      continue;
    }
    if (const auto *GEP = llvm::dyn_cast<llvm::GEPOperator>(cur)) {
      cur = GEP->getPointerOperand();
      continue;
    }
    return cur;
  }
  return nullptr;
}

std::optional<bool> sameBackingObject(const llvm::Value *A,
                                      const llvm::Value *B) {
  const llvm::Value *ra = comparisonPointerRoot(A);
  const llvm::Value *rb = comparisonPointerRoot(B);
  if (!ra || !rb)
    return std::nullopt;
  if (ra == rb)
    return true;
  const bool knownA = llvm::isa<llvm::AllocaInst>(ra) ||
                      llvm::isa<llvm::GlobalValue>(ra) ||
                      llvm::isa<llvm::CallBase>(ra);
  const bool knownB = llvm::isa<llvm::AllocaInst>(rb) ||
                      llvm::isa<llvm::GlobalValue>(rb) ||
                      llvm::isa<llvm::CallBase>(rb);
  if (knownA && knownB)
    return false;
  return std::nullopt;
}

std::optional<uint64_t> requiredAlignment(const llvm::Instruction &I,
                                          const llvm::DataLayout &DL) {
  llvm::Type *accessTy = nullptr;
  llvm::MaybeAlign explicitAlign;
  if (const auto *LI = llvm::dyn_cast<llvm::LoadInst>(&I)) {
    accessTy = LI->getType();
    explicitAlign = LI->getAlign();
  } else if (const auto *SI = llvm::dyn_cast<llvm::StoreInst>(&I)) {
    accessTy = SI->getValueOperand()->getType();
    explicitAlign = SI->getAlign();
  } else if (const auto *AI = llvm::dyn_cast<llvm::AllocaInst>(&I)) {
    accessTy = AI->getAllocatedType();
    explicitAlign = AI->getAlign();
  } else if (const auto *RMW = llvm::dyn_cast<llvm::AtomicRMWInst>(&I)) {
    accessTy = RMW->getValOperand()->getType();
    explicitAlign = RMW->getAlign();
  } else if (const auto *CX = llvm::dyn_cast<llvm::AtomicCmpXchgInst>(&I)) {
    accessTy = CX->getCompareOperand()->getType();
    explicitAlign = CX->getAlign();
  }
  if (!accessTy || !accessTy->isSized())
    return std::nullopt;
  if (explicitAlign)
    return explicitAlign->value();
  return DL.getABITypeAlign(accessTy).value();
}

std::optional<bool> staticallyAligned(const llvm::Value *Ptr, uint64_t Align,
                                      const llvm::DataLayout &DL) {
  if (!Ptr || Align <= 1)
    return true;
  const llvm::Value *root = comparisonPointerRoot(Ptr);
  if (!root)
    return std::nullopt;
  uint64_t baseAlign = 0;
  if (const auto *AI = llvm::dyn_cast<llvm::AllocaInst>(root)) {
    baseAlign = AI->getAlign().value();
    if (baseAlign == 1 && AI->getAllocatedType()->isSized())
      baseAlign = DL.getABITypeAlign(AI->getAllocatedType()).value();
  } else if (const auto *GV = llvm::dyn_cast<llvm::GlobalVariable>(root)) {
    const llvm::MaybeAlign ga = GV->getAlign();
    baseAlign = ga ? ga->value() : DL.getPreferredAlign(GV).value();
  } else if (const auto *Arg = llvm::dyn_cast<llvm::Argument>(root)) {
    const llvm::MaybeAlign aa = Arg->getParamAlign();
    baseAlign = aa ? aa->value() : 1;
  } else {
    return std::nullopt;
  }
  if (baseAlign == 0 || baseAlign % Align != 0)
    return false;
  llvm::APInt off(DL.getIndexTypeSizeInBits(Ptr->getType()), 0);
  const llvm::Value *cur = Ptr;
  while (const auto *GEP = llvm::dyn_cast<llvm::GEPOperator>(cur)) {
    llvm::APInt gepOff(off.getBitWidth(), 0);
    if (!GEP->accumulateConstantOffset(DL, gepOff))
      return std::nullopt;
    off += gepOff;
    cur = GEP->getPointerOperand();
  }
  const llvm::APInt modulus(off.getBitWidth(), Align);
  const uint64_t mod = off.urem(modulus).getZExtValue();
  return mod == 0;
}

} // namespace

void PropertyCheckReport::addFinding(PropertyCheckFinding finding) {
  if (finding.instruction && finding.instruction->getDebugLoc()) {
    const llvm::DILocation *loc = finding.instruction->getDebugLoc();
    const std::string dir = loc->getDirectory().str();
    finding.sourceFile = dir.empty() ? loc->getFilename().str()
                                     : dir + "/" + loc->getFilename().str();
    finding.sourceLine = loc->getLine();
    finding.sourceColumn = loc->getColumn();
    for (const llvm::DILocation *inlineLoc = loc->getInlinedAt(); inlineLoc;
         inlineLoc = inlineLoc->getInlinedAt()) {
      std::string frame = inlineLoc->getFilename().str();
      if (inlineLoc->getScope() && !inlineLoc->getScope()->getName().empty())
        frame += "::" + inlineLoc->getScope()->getName().str();
      frame += ":" + std::to_string(inlineLoc->getLine());
      finding.callStack.push_back(std::move(frame));
    }
  }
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
  const llvm::Module *cachedModule = nullptr;
  std::unique_ptr<llvm::ModuleSlotTracker> mst;
  for (const auto &f : findings) {
    if (!includeSafeAndUnreachable &&
        (f.verdict == PropertyVerdict::Safe ||
         f.verdict == PropertyVerdict::Unreachable)) {
      continue;
    }
    const llvm::Module *M =
        getModuleForLocation(f.function, f.block, f.instruction);
    if (M) {
      if (M != cachedModule) {
        cachedModule = M;
        mst = std::make_unique<llvm::ModuleSlotTracker>(
            M, /*ShouldInitializeAllMetadata=*/false);
      }
    } else {
      cachedModule = nullptr;
      mst.reset();
    }
    out << "[" << propertyVerdictName(f.verdict) << "] "
        << propertyKindName(f.kind) << " at "
        << formatLocationTag(f.function, f.block, f.instruction, mst.get());
    if (!f.sourceFile.empty())
      out << " {" << f.sourceFile << ":" << f.sourceLine << ":"
          << f.sourceColumn << "}";
    if (!f.callStack.empty()) {
      out << " [inlined-at ";
      for (std::size_t i = 0; i < f.callStack.size(); ++i) {
        if (i)
          out << " <- ";
        out << f.callStack[i];
      }
      out << "]";
    }
    if (!f.contextVerdicts.empty()) {
      out << " [contexts: ";
      bool allSafeOrUnreach = true;
      for (std::size_t i = 0; i < f.contextVerdicts.size(); ++i) {
        if (i)
          out << ", ";
        const auto &cv = f.contextVerdicts[i];
        if (cv.verdict != PropertyVerdict::Safe &&
            cv.verdict != PropertyVerdict::Unreachable) {
          allSafeOrUnreach = false;
        }
        out << propertyVerdictName(cv.verdict) << "@(";
        for (std::size_t j = 0; j < cv.callStack.size(); ++j) {
          if (j)
            out << " -> ";
          out << cv.callStack[j];
        }
        out << ")";
      }
      if (!f.contextDiagnosisTruncated && f.contextVerdicts.size() > 1 &&
          allSafeOrUnreach)
        out << "; all contexts safe separately";
      else if (f.contextDiagnosisTruncated)
        out << "; truncated";
      out << "]";
    }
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
  case PropertyKind::UseAfterFree:
    return "UseAfterFree";
  case PropertyKind::DoubleFree:
    return "DoubleFree";
  case PropertyKind::UninitializedRead:
    return "UninitializedRead";
  case PropertyKind::PointerAlignment:
    return "PointerAlignment";
  case PropertyKind::PointerCompare:
    return "PointerCompare";
  case PropertyKind::UnsignedIntOverflow:
    return "UnsignedIntOverflow";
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
    } else if (tok.equals_insensitive("memory-all") ||
               tok.equals_insensitive("all-memory")) {
      addUnique(PropertyKind::NullDereference);
      addUnique(PropertyKind::BufferOverflow);
      addUnique(PropertyKind::UseAfterFree);
      addUnique(PropertyKind::DoubleFree);
      addUnique(PropertyKind::UninitializedRead);
      addUnique(PropertyKind::PointerAlignment);
      addUnique(PropertyKind::PointerCompare);
    } else if (tok.equals_insensitive("uoverflow") ||
               tok.equals_insensitive("unsigned-overflow") ||
               tok.equals_insensitive("unsigned-int-overflow")) {
      addUnique(PropertyKind::UnsignedIntOverflow);
    } else if (tok.equals_insensitive("uaf") ||
               tok.equals_insensitive("use-after-free")) {
      addUnique(PropertyKind::UseAfterFree);
    } else if (tok.equals_insensitive("double-free") ||
               tok.equals_insensitive("doublefree")) {
      addUnique(PropertyKind::DoubleFree);
    } else if (tok.equals_insensitive("uninit") ||
               tok.equals_insensitive("uninitialized") ||
               tok.equals_insensitive("uninitialized-read")) {
      addUnique(PropertyKind::UninitializedRead);
    } else if (tok.equals_insensitive("alignment") ||
               tok.equals_insensitive("pointer-alignment")) {
      addUnique(PropertyKind::PointerAlignment);
    } else if (tok.equals_insensitive("ptrcompare") ||
               tok.equals_insensitive("pointer-compare") ||
               tok.equals_insensitive("pointer-comparison")) {
      addUnique(PropertyKind::PointerCompare);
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
          "'. Supported: assert, divzero, shift, overflow, uoverflow, null, "
          "bof, uaf, double-free, uninitialized-read, alignment, ptrcompare, "
          "memsafety, memory-all, runtime, all.";
      return false;
    }
  }
  if (out.empty()) {
    errorMsg = "Empty property check specification.";
    return false;
  }
  return true;
}

const llvm::Function *getDirectCalledFunction(const llvm::CallBase &CB) {
  const llvm::Value *calleeOp = CB.getCalledOperand();
  if (!calleeOp)
    return nullptr;
  return llvm::dyn_cast<llvm::Function>(calleeOp->stripPointerCasts());
}

LibcMemoryOpKind classifyLibcMemoryOp(const llvm::CallBase &CB) {
  if (llvm::isa<llvm::AnyMemIntrinsic>(&CB) || CB.isInlineAsm())
    return LibcMemoryOpKind::None;
  const llvm::Function *callee = getDirectCalledFunction(CB);
  if (!callee || !callee->isDeclaration())
    return LibcMemoryOpKind::None;
  llvm::StringRef name = callee->getName();
  if (name == "free" || name == "xfree") {
    return (CB.arg_size() >= 1 && CB.getArgOperand(0)->getType()->isPointerTy())
               ? LibcMemoryOpKind::Free
               : LibcMemoryOpKind::None;
  }
  if (name == "realloc" || name == "xrealloc" || name == "reallocf") {
    return (CB.arg_size() >= 2 && CB.getArgOperand(0)->getType()->isPointerTy() &&
            CB.getArgOperand(1)->getType()->isIntegerTy())
               ? LibcMemoryOpKind::Realloc
               : LibcMemoryOpKind::None;
  }
  if (name == "strlen") {
    return (CB.arg_size() >= 1 && CB.getArgOperand(0)->getType()->isPointerTy())
               ? LibcMemoryOpKind::Strlen
               : LibcMemoryOpKind::None;
  }
  if (name == "strnlen") {
    return (CB.arg_size() >= 2 && CB.getArgOperand(0)->getType()->isPointerTy() &&
            CB.getArgOperand(1)->getType()->isIntegerTy())
               ? LibcMemoryOpKind::Strnlen
               : LibcMemoryOpKind::None;
  }
  if (name == "strchr" || name == "strrchr" || name == "index" ||
      name == "rindex") {
    return (CB.arg_size() >= 2 && CB.getArgOperand(0)->getType()->isPointerTy())
               ? LibcMemoryOpKind::Strchr
               : LibcMemoryOpKind::None;
  }
  if (name == "memchr" || name == "memrchr") {
    return (CB.arg_size() >= 3 && CB.getArgOperand(0)->getType()->isPointerTy() &&
            CB.getArgOperand(2)->getType()->isIntegerTy())
               ? LibcMemoryOpKind::Memchr
               : LibcMemoryOpKind::None;
  }
  if (name == "strstr" || name == "strcasestr") {
    return (CB.arg_size() >= 2 && CB.getArgOperand(0)->getType()->isPointerTy() &&
            CB.getArgOperand(1)->getType()->isPointerTy())
               ? LibcMemoryOpKind::Strstr
               : LibcMemoryOpKind::None;
  }
  if (name == "fgets" || name == "fgets_unlocked") {
    return (CB.arg_size() >= 3 && CB.getArgOperand(0)->getType()->isPointerTy() &&
            CB.getArgOperand(1)->getType()->isIntegerTy() &&
            CB.getArgOperand(2)->getType()->isPointerTy())
               ? LibcMemoryOpKind::Fgets
               : LibcMemoryOpKind::None;
  }
  if (name == "fread" || name == "fread_unlocked") {
    return (CB.arg_size() >= 4 && CB.getArgOperand(0)->getType()->isPointerTy() &&
            CB.getArgOperand(1)->getType()->isIntegerTy() &&
            CB.getArgOperand(2)->getType()->isIntegerTy() &&
            CB.getArgOperand(3)->getType()->isPointerTy())
               ? LibcMemoryOpKind::Fread
               : LibcMemoryOpKind::None;
  }
  if (name == "read") {
    return (CB.arg_size() >= 3 && CB.getArgOperand(1)->getType()->isPointerTy() &&
            CB.getArgOperand(2)->getType()->isIntegerTy())
               ? LibcMemoryOpKind::ReadFd
               : LibcMemoryOpKind::None;
  }
  if (name == "snprintf" || name == "vsnprintf" || name == "__snprintf_chk" ||
      name == "__vsnprintf_chk") {
    return (CB.arg_size() >= 3 && CB.getArgOperand(0)->getType()->isPointerTy() &&
            CB.getArgOperand(1)->getType()->isIntegerTy())
               ? LibcMemoryOpKind::Snprintf
               : LibcMemoryOpKind::None;
  }
  if (name == "atoi" || name == "atol" || name == "atoll") {
    return (CB.arg_size() >= 1 && CB.getArgOperand(0)->getType()->isPointerTy())
               ? LibcMemoryOpKind::Atoi
               : LibcMemoryOpKind::None;
  }
  if (name == "memcpy" || name == "memmove" || name == "memcmp" ||
      name == "__memcpy_chk" || name == "__memmove_chk") {
    return (CB.arg_size() >= 3 &&
            CB.getArgOperand(0)->getType()->isPointerTy() &&
            CB.getArgOperand(1)->getType()->isPointerTy() &&
            CB.getArgOperand(2)->getType()->isIntegerTy())
               ? LibcMemoryOpKind::MemcpyLike
               : LibcMemoryOpKind::None;
  }
  if (name == "memset" || name == "__memset_chk") {
    return (CB.arg_size() >= 3 &&
            CB.getArgOperand(0)->getType()->isPointerTy() &&
            CB.getArgOperand(2)->getType()->isIntegerTy())
               ? LibcMemoryOpKind::Memset
               : LibcMemoryOpKind::None;
  }
  if (name == "strcpy" || name == "__strcpy_chk") {
    return (CB.arg_size() >= 2 &&
            CB.getArgOperand(0)->getType()->isPointerTy() &&
            CB.getArgOperand(1)->getType()->isPointerTy())
               ? LibcMemoryOpKind::Strcpy
               : LibcMemoryOpKind::None;
  }
  if (name == "strncpy" || name == "__strncpy_chk") {
    return (CB.arg_size() >= 3 &&
            CB.getArgOperand(0)->getType()->isPointerTy() &&
            CB.getArgOperand(1)->getType()->isPointerTy() &&
            CB.getArgOperand(2)->getType()->isIntegerTy())
               ? LibcMemoryOpKind::Strncpy
               : LibcMemoryOpKind::None;
  }
  if (name == "strcat" || name == "__strcat_chk") {
    return (CB.arg_size() >= 2 &&
            CB.getArgOperand(0)->getType()->isPointerTy() &&
            CB.getArgOperand(1)->getType()->isPointerTy())
               ? LibcMemoryOpKind::Strcat
               : LibcMemoryOpKind::None;
  }
  if (name == "strncat" || name == "__strncat_chk") {
    return (CB.arg_size() >= 3 &&
            CB.getArgOperand(0)->getType()->isPointerTy() &&
            CB.getArgOperand(1)->getType()->isPointerTy() &&
            CB.getArgOperand(2)->getType()->isIntegerTy())
               ? LibcMemoryOpKind::Strncat
               : LibcMemoryOpKind::None;
  }
  if (name == "strcmp") {
    return (CB.arg_size() >= 2 &&
            CB.getArgOperand(0)->getType()->isPointerTy() &&
            CB.getArgOperand(1)->getType()->isPointerTy())
               ? LibcMemoryOpKind::Strcmp
               : LibcMemoryOpKind::None;
  }
  if (name == "strncmp") {
    return (CB.arg_size() >= 3 &&
            CB.getArgOperand(0)->getType()->isPointerTy() &&
            CB.getArgOperand(1)->getType()->isPointerTy() &&
            CB.getArgOperand(2)->getType()->isIntegerTy())
               ? LibcMemoryOpKind::Strncmp
               : LibcMemoryOpKind::None;
  }
  return LibcMemoryOpKind::None;
}

std::optional<uint64_t> getConstantCStringBytes(const llvm::Value *ptr) {
  if (!ptr || !ptr->getType()->isPointerTy())
    return std::nullopt;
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
      if (!GEP->hasAllZeroIndices())
        return std::nullopt;
      cur = GEP->getPointerOperand();
      continue;
    }
    break;
  }
  const auto *GV = llvm::dyn_cast_or_null<llvm::GlobalVariable>(cur);
  if (!GV || !GV->isConstant() || !GV->hasInitializer())
    return std::nullopt;
  const auto *CDS =
      llvm::dyn_cast<llvm::ConstantDataSequential>(GV->getInitializer());
  if (!CDS || !CDS->isCString())
    return std::nullopt;
  return static_cast<uint64_t>(CDS->getAsCString().size() + 1);
}

FreeArgAnalysis inspectFreeArgument(const llvm::Value *ptr) {
  FreeArgAnalysis res;
  if (!ptr || !ptr->getType()->isPointerTy()) {
    res.hasUnknownSource = true;
    return res;
  }
  struct Node {
    const llvm::Value *v;
    bool nonZeroOffset;
  };
  std::vector<Node> work;
  work.push_back({ptr, false});
  std::unordered_set<const llvm::Value *> seen;
  constexpr unsigned kMaxVisited = 32;
  unsigned steps = 0;

  while (!work.empty()) {
    if (++steps > kMaxVisited) {
      res.hasUnknownSource = true;
      break;
    }
    Node n = work.back();
    work.pop_back();
    const llvm::Value *cur = n.v;
    if (!cur) {
      res.hasUnknownSource = true;
      continue;
    }
    if (llvm::isa<llvm::ConstantPointerNull>(cur)) {
      res.mayBeNull = true;
      continue;
    }
    if (!seen.insert(cur).second)
      continue;
    if (const auto *BC = llvm::dyn_cast<llvm::BitCastOperator>(cur)) {
      work.push_back({BC->getOperand(0), n.nonZeroOffset});
      continue;
    }
    if (const auto *ASC = llvm::dyn_cast<llvm::AddrSpaceCastOperator>(cur)) {
      if (ASC->getSrcAddressSpace() == 0 && ASC->getDestAddressSpace() == 0) {
        work.push_back({ASC->getOperand(0), n.nonZeroOffset});
      } else {
        res.hasUnknownSource = true;
      }
      continue;
    }
    if (const auto *GEP = llvm::dyn_cast<llvm::GEPOperator>(cur)) {
      work.push_back({GEP->getPointerOperand(),
                      n.nonZeroOffset || !GEP->hasAllZeroIndices()});
      continue;
    }
    if (const auto *PHI = llvm::dyn_cast<llvm::PHINode>(cur)) {
      for (const auto &inc : PHI->incoming_values())
        work.push_back({inc.get(), n.nonZeroOffset});
      continue;
    }
    if (const auto *SEL = llvm::dyn_cast<llvm::SelectInst>(cur)) {
      work.push_back({SEL->getTrueValue(), n.nonZeroOffset});
      work.push_back({SEL->getFalseValue(), n.nonZeroOffset});
      continue;
    }
    if (llvm::isa<llvm::AllocaInst>(cur) || llvm::isa<llvm::GlobalValue>(cur)) {
      res.mayBeNonHeap = true;
      continue;
    }
    if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(cur)) {
      if (const llvm::Function *callee = getDirectCalledFunction(*CB)) {
        llvm::StringRef cname = callee->getName();
        if (cname == "malloc" || cname == "calloc" || cname == "realloc" ||
            cname == "aligned_alloc" || cname == "valloc" ||
            cname == "strdup" || cname == "strndup") {
          if (n.nonZeroOffset)
            res.mayBeNonHeap = true;
          else
            res.mayBeHeap = true;
          continue;
        }
      }
    }
    res.hasUnknownSource = true;
  }

  res.onlyNonHeap =
      res.mayBeNonHeap && !res.mayBeHeap && !res.hasUnknownSource;
  return res;
}

bool isCallBarriersMustReachability(const llvm::CallBase &CB) {
  const llvm::Function *callee = getDirectCalledFunction(CB);
  if (!callee)
    return true;
  llvm::StringRef name = callee->getName();
  if (isAssumeCallName(name)) {
    if (CB.arg_size() >= 1) {
      if (const auto *CI =
              llvm::dyn_cast<llvm::ConstantInt>(CB.getArgOperand(0))) {
        return CI->isZero();
      }
    }
    return true;
  }
  if (isErrorTrapCall(CB) || CB.doesNotReturn())
    return true;
  if (isPredicateAssertName(name)) {
    if (CB.arg_size() >= 1) {
      if (const auto *CI =
              llvm::dyn_cast<llvm::ConstantInt>(CB.getArgOperand(0))) {
        return CI->isZero();
      }
    }
    return true;
  }
  if (callee->isDeclaration())
    return !isAlwaysReturningDeclaration(callee);
  return false;
}

std::unordered_set<const llvm::BasicBlock *>
computeMustReachableBlocks(llvm::ArrayRef<const llvm::Function *> entryFunctions) {
  std::unordered_set<const llvm::BasicBlock *> mustBlocks;
  if (entryFunctions.size() != 1 || !entryFunctions[0] ||
      entryFunctions[0]->isDeclaration() || entryFunctions[0]->empty()) {
    return mustBlocks;
  }

  std::unordered_set<const llvm::BasicBlock *> visitedBlocks;
  std::unordered_set<const llvm::Function *> activeFuncs;

  auto walkFn = [&](auto &self, const llvm::Function *F) -> bool {
    if (!F || F->isDeclaration() || F->empty())
      return false;
    if (!activeFuncs.insert(F).second)
      return false;

    const llvm::BasicBlock *cur = &F->getEntryBlock();
    bool returnedCleanly = false;
    while (cur && visitedBlocks.insert(cur).second) {
      mustBlocks.insert(cur);
      bool blocked = false;
      for (const llvm::Instruction &I : *cur) {
        if (I.isTerminator())
          break;
        if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
          if (CB->isInlineAsm()) {
            blocked = true;
            break;
          }
          if (isCallBarriersMustReachability(*CB)) {
            blocked = true;
            break;
          }
          const llvm::Value *calleeOp =
              CB->getCalledOperand()
                  ? CB->getCalledOperand()->stripPointerCasts()
                  : nullptr;
          const auto *callee =
              llvm::dyn_cast_or_null<llvm::Function>(calleeOp);
          if (callee && !callee->isDeclaration() && !callee->empty()) {
            if (!self(self, callee)) {
              blocked = true;
              break;
            }
          }
        }
      }
      if (blocked)
        break;
      const llvm::Instruction *term = cur->getTerminator();
      if (llvm::isa<llvm::ReturnInst>(term)) {
        returnedCleanly = true;
        break;
      }
      if (const auto *BI = llvm::dyn_cast<llvm::BranchInst>(term)) {
        if (!BI->isConditional()) {
          cur = BI->getSuccessor(0);
          continue;
        }
      }
      break;
    }

    activeFuncs.erase(F);
    return returnedCleanly;
  };

  walkFn(walkFn, entryFunctions[0]);
  return mustBlocks;
}

void checkBlockWithSymAbsState(
    const FunctionContext &fctx, llvm::BasicBlock *bb,
    const AbstractValue *entryState, llvm::ArrayRef<PropertyKind> properties,
    PropertyCheckReport &report,
    const SymAbsCallAssumptionHook &callAssumptionHook,
    bool blockMustReachable, const HeapRegionOracle *oracle,
    const MemorySafetyState *memoryState) {
  if (!bb || properties.empty())
    return;
  const llvm::Function *F = bb->getParent();
  const HeapRegionOracle *effectiveOracle =
      oracle ? oracle : fctx.getModuleContext().getHeapRegionOracle();
  const bool wantAssert = wantsProperty(properties, PropertyKind::Assertion);
  const bool wantDivZero =
      wantsProperty(properties, PropertyKind::DivisionByZero);
  const bool wantShift =
      wantsProperty(properties, PropertyKind::ShiftOutOfBounds);
  const bool wantOverflow =
      wantsProperty(properties, PropertyKind::SignedIntOverflow);
  const bool wantNull = wantsProperty(properties, PropertyKind::NullDereference);
  const bool wantBof = wantsProperty(properties, PropertyKind::BufferOverflow);
  const bool wantUaf = wantsProperty(properties, PropertyKind::UseAfterFree);
  const bool wantDoubleFree =
      wantsProperty(properties, PropertyKind::DoubleFree);
  const bool wantUninit =
      wantsProperty(properties, PropertyKind::UninitializedRead);
  const bool wantAlign =
      wantsProperty(properties, PropertyKind::PointerAlignment);
  const bool wantPtrCompare =
      wantsProperty(properties, PropertyKind::PointerCompare);
  const bool wantUnsignedOverflow =
      wantsProperty(properties, PropertyKind::UnsignedIntOverflow);

  MemorySafetyState currentMemory =
      memoryState ? *memoryState : MemorySafetyState(false);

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
          if (const llvm::Function *callee = getDirectCalledFunction(*CB)) {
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
      if (wantUnsignedOverflow) {
        if (const auto *BO = llvm::dyn_cast<llvm::BinaryOperator>(&I)) {
          const unsigned op = BO->getOpcode();
          if (op == llvm::Instruction::Add || op == llvm::Instruction::Sub ||
              op == llvm::Instruction::Mul)
            recordUnreachableSite(PropertyKind::UnsignedIntOverflow, &I,
                                  I.getOpcodeName());
        }
      }
      if (wantPtrCompare) {
        if (const auto *IC = llvm::dyn_cast<llvm::ICmpInst>(&I)) {
          if (IC->getOperand(0)->getType()->isPointerTy() && IC->isRelational())
            recordUnreachableSite(PropertyKind::PointerCompare, &I,
                                  "ordered pointer comparison");
        } else if (const auto *BO = llvm::dyn_cast<llvm::BinaryOperator>(&I)) {
          if (BO->getOpcode() == llvm::Instruction::Sub &&
              llvm::isa<llvm::PtrToIntInst>(BO->getOperand(0)) &&
              llvm::isa<llvm::PtrToIntInst>(BO->getOperand(1)))
            recordUnreachableSite(PropertyKind::PointerCompare, &I,
                                  "pointer subtraction");
        }
      }
      if (wantUaf || wantUninit || wantAlign) {
        const bool memorySite = llvm::isa<llvm::LoadInst>(&I) ||
                                llvm::isa<llvm::StoreInst>(&I) ||
                                llvm::isa<llvm::AtomicRMWInst>(&I) ||
                                llvm::isa<llvm::AtomicCmpXchgInst>(&I) ||
                                llvm::isa<llvm::AllocaInst>(&I) ||
                                llvm::isa<llvm::AnyMemIntrinsic>(&I);
        if (memorySite) {
          if (wantUaf)
            recordUnreachableSite(PropertyKind::UseAfterFree, &I,
                                  "memory access");
          if (wantUninit)
            recordUnreachableSite(PropertyKind::UninitializedRead, &I,
                                  "memory access");
          if (wantAlign)
            recordUnreachableSite(PropertyKind::PointerAlignment, &I,
                                  "memory access");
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
      } else if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
        switch (classifyLibcMemoryOp(*CB)) {
        case LibcMemoryOpKind::MemcpyLike:
          emitMemUnreachable(CB->getArgOperand(0), "mem-dest");
          emitMemUnreachable(CB->getArgOperand(1), "mem-src");
          break;
        case LibcMemoryOpKind::Memset:
          emitMemUnreachable(CB->getArgOperand(0), "memset-dest");
          break;
        case LibcMemoryOpKind::Strcpy:
        case LibcMemoryOpKind::Strncpy:
        case LibcMemoryOpKind::Strcat:
        case LibcMemoryOpKind::Strncat:
        case LibcMemoryOpKind::Strcmp:
        case LibcMemoryOpKind::Strncmp:
          emitMemUnreachable(CB->getArgOperand(0), "str-arg0");
          emitMemUnreachable(CB->getArgOperand(1), "str-arg1");
          break;
        case LibcMemoryOpKind::Strlen:
        case LibcMemoryOpKind::Strnlen:
          emitMemUnreachable(CB->getArgOperand(0), "strlen");
          break;
        case LibcMemoryOpKind::Strchr:
          emitMemUnreachable(CB->getArgOperand(0), "strchr");
          break;
        case LibcMemoryOpKind::Memchr:
          emitMemUnreachable(CB->getArgOperand(0), "memchr");
          break;
        case LibcMemoryOpKind::Strstr:
          emitMemUnreachable(CB->getArgOperand(0), "strstr-haystack");
          emitMemUnreachable(CB->getArgOperand(1), "strstr-needle");
          break;
        case LibcMemoryOpKind::Fgets:
          emitMemUnreachable(CB->getArgOperand(0), "fgets-buf");
          if (wantNull)
            recordUnreachableSite(PropertyKind::NullDereference, &I,
                                  "fgets-stream");
          break;
        case LibcMemoryOpKind::Fread:
          emitMemUnreachable(CB->getArgOperand(0), "fread-buf");
          if (wantNull)
            recordUnreachableSite(PropertyKind::NullDereference, &I,
                                  "fread-stream");
          break;
        case LibcMemoryOpKind::ReadFd:
          emitMemUnreachable(CB->getArgOperand(1), "read-buf");
          break;
        case LibcMemoryOpKind::Snprintf:
          emitMemUnreachable(CB->getArgOperand(0), "snprintf-dst");
          break;
        case LibcMemoryOpKind::Atoi:
          emitMemUnreachable(CB->getArgOperand(0), "atoi");
          break;
        case LibcMemoryOpKind::Free:
          if (wantBof)
            recordUnreachableSite(PropertyKind::BufferOverflow, &I, "free");
          break;
        case LibcMemoryOpKind::Realloc:
          break;
        case LibcMemoryOpKind::None:
          if (wantNull && !CB->isInlineAsm() && CB->getCalledOperand() &&
              !getDirectCalledFunction(*CB)) {
            recordUnreachableSite(PropertyKind::NullDereference, &I,
                                  "indirect-call");
          }
          break;
        }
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
  bool stillMustReachable = blockMustReachable;
  auto finalizeVerdict = [&](PropertyVerdict v) -> PropertyVerdict {
    if (v == PropertyVerdict::Error && !stillMustReachable)
      return PropertyVerdict::Warning;
    return v;
  };
  auto recordFinding = [&](PropertyKind kind, PropertyVerdict rawVerdict,
                           const llvm::Instruction &I, std::string detail) {
    report.addFinding({kind, finalizeVerdict(rawVerdict), F, bb, &I,
                       std::move(detail)});
  };

  auto recordMemoryProperty = [&](PropertyKind kind, PropertyVerdict verdict,
                                  const llvm::Instruction &I,
                                  llvm::StringRef role) {
    recordFinding(kind, verdict, I, role.str());
  };

  auto lifetimeVerdict = [&](const llvm::Value *ptr) {
    const RegionLifetime life = currentMemory.queryPointerLifetime(
        *F, nullptr, ptr, effectiveOracle);
    if (life == RegionLifetime::Freed || life == RegionLifetime::DeadStack)
      return PropertyVerdict::Error;
    if (life == RegionLifetime::MayInvalid ||
        life == RegionLifetime::Unknown)
      return PropertyVerdict::Warning;
    return PropertyVerdict::Safe;
  };

  auto initVerdict = [&](const llvm::Instruction &I, const llvm::Value *ptr,
                         uint64_t bytes, llvm::Type *ty) {
    const InitState init = currentMemory.queryPointerInit(
        *F, &I, ptr, bytes, ty, effectiveOracle, DL);
    if (init == InitState::MustUninit)
      return PropertyVerdict::Error;
    if (init == InitState::MayUninit || init == InitState::Unknown)
      return PropertyVerdict::Warning;
    return PropertyVerdict::Safe;
  };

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
        recordFinding(PropertyKind::NullDereference, PropertyVerdict::Error, I,
                      std::string(role) + " (null base)");
        return;
      }
    }
    if (hasGuaranteedNonNullBase(ptr)) {
      report.addFinding({PropertyKind::NullDereference, PropertyVerdict::Safe,
                         F, bb, &I, std::string(role) + " (non-null object)"});
      return;
    }
    if (effectiveOracle && F) {
      const PointerObjectFacts facts =
          effectiveOracle->getPointerObjectFacts(*F, ptr);
      if (facts.knownValidObject && !facts.mayBeNull) {
        report.addFinding({PropertyKind::NullDereference, PropertyVerdict::Safe,
                           F, bb, &I, std::string(role) + " (oracle non-null)"});
        return;
      }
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
    recordFinding(PropertyKind::NullDereference, v, I, role);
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
        recordFinding(PropertyKind::BufferOverflow, v, I, role);
        return;
      }
      if (targetOpt->dynamicAllocBytes) {
        const z3::expr safeBounds =
            !nonZeroLen || ((off >= zero) &&
                            z3::ule(off + *accessLenExpr,
                                    *targetOpt->dynamicAllocBytes));
        const PropertyVerdict v = evaluateSafeExpr(solver, safeBounds);
        recordFinding(PropertyKind::BufferOverflow, v, I, role);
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
        recordFinding(PropertyKind::BufferOverflow, v, I, role);
        return;
      }
    }

    if (const auto *nullBase = resolveNullDerivedBase(ptr);
        llvm::isa_and_nonnull<llvm::ConstantPointerNull>(nullBase)) {
      report.addFinding({PropertyKind::BufferOverflow, PropertyVerdict::Warning,
                         F, bb, &I, std::string(role) + " (null pointer)"});
      return;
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
      if (v == PropertyVerdict::Error &&
          evaluateSafeExpr(solver, !bm->is_null_block(ptrExpr)) ==
              PropertyVerdict::Error) {
        report.addFinding({PropertyKind::BufferOverflow,
                           PropertyVerdict::Warning, F, bb, &I,
                           std::string(role) + " (null pointer)"});
        return;
      }
      if (v != PropertyVerdict::Warning || !effectiveOracle || !F) {
        recordFinding(PropertyKind::BufferOverflow, v, I, role);
        return;
      }
    }

    if (effectiveOracle && F) {
      const PointerObjectFacts facts =
          effectiveOracle->getPointerObjectFacts(*F, ptr);
      const z3::expr zero = ctx.bv_val(0, wideBits);
      if (facts.exactRemainingBytes.has_value()) {
        const z3::expr remExpr = ctx.bv_val(*facts.exactRemainingBytes, wideBits);
        const z3::expr safeRem =
            (*accessLenExpr == zero) || z3::ule(*accessLenExpr, remExpr);
        const PropertyVerdict ov = evaluateSafeExpr(solver, safeRem);
        if (ov != PropertyVerdict::Warning) {
          recordFinding(PropertyKind::BufferOverflow, ov, I, role);
          return;
        }
      } else if (facts.minRemainingBytes.has_value()) {
        const z3::expr remExpr = ctx.bv_val(*facts.minRemainingBytes, wideBits);
        const z3::expr safeRem =
            (*accessLenExpr == zero) || z3::ule(*accessLenExpr, remExpr);
        PropertyVerdict ov = evaluateSafeExpr(solver, safeRem);
        if (ov == PropertyVerdict::Error)
          ov = PropertyVerdict::Warning;
        if (ov != PropertyVerdict::Warning) {
          recordFinding(PropertyKind::BufferOverflow, ov, I, role);
          return;
        }
      }
    }

    report.addFinding({PropertyKind::BufferOverflow, PropertyVerdict::Warning,
                       F, bb, &I, std::string(role) + " (unknown object size)"});
  };

  auto checkTrackedRead = [&](llvm::Instruction &I, const llvm::Value *ptr,
                              uint64_t bytes, llvm::Type *ty,
                              llvm::StringRef role) {
    if (!ptr)
      return;
    if (wantUaf)
      recordMemoryProperty(PropertyKind::UseAfterFree,
                           lifetimeVerdict(ptr), I, role);
    if (wantUninit)
      recordMemoryProperty(PropertyKind::UninitializedRead,
                           initVerdict(I, ptr, bytes, ty), I, role);
  };

  auto checkTrackedWrite = [&](llvm::Instruction &I, const llvm::Value *ptr,
                               llvm::StringRef role) {
    if (wantUaf && ptr)
      recordMemoryProperty(PropertyKind::UseAfterFree, lifetimeVerdict(ptr), I,
                           role);
  };

  auto checkAlignment = [&](llvm::Instruction &I, const llvm::Value *ptr,
                            llvm::StringRef role) {
    if (!wantAlign || !ptr)
      return;
    const auto align = requiredAlignment(I, DL);
    if (!align || *align <= 1)
      recordMemoryProperty(PropertyKind::PointerAlignment,
                           PropertyVerdict::Safe, I, role);
    else {
      const auto known = staticallyAligned(ptr, *align, DL);
      recordMemoryProperty(
          PropertyKind::PointerAlignment,
          known ? (*known ? PropertyVerdict::Safe : PropertyVerdict::Error)
                : PropertyVerdict::Warning,
          I, role);
    }
  };

  for (auto it = bb->begin(), end = bb->end(); it != end; ++it) {
    llvm::Instruction &I = *it;
    if (llvm::isa<llvm::PHINode>(&I))
      continue;

    bool forceRemainingUnreachable = false;

    // 1. Assertion checking & intrinsic assumption handling
    if (auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
      if (const llvm::Function *callee = getDirectCalledFunction(*CB)) {
        llvm::StringRef cname = callee->getName();
        if (isAssumeCallName(cname) && CB->arg_size() >= 1 &&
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
              recordFinding(PropertyKind::Assertion, v, I, cname.str());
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
            recordFinding(PropertyKind::Assertion, PropertyVerdict::Error, I,
                          cname.str());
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
        recordFinding(PropertyKind::DivisionByZero, v, I, I.getOpcodeName());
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
        recordFinding(PropertyKind::ShiftOutOfBounds, v, I, I.getOpcodeName());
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
            recordFinding(PropertyKind::SignedIntOverflow, v, I,
                          I.getOpcodeName());
            if (v == PropertyVerdict::Unreachable) {
              emitAllUnreachableInBlock(std::next(it));
              return;
            }
          }
        }
      }
    }

    // 4b. Optional unsigned overflow. LLVM's nuw flag is the precise
    // contract for unsigned arithmetic; the explicit checker is also useful
    // for source-level C arithmetic, so it checks add/sub/mul sites directly.
    if (wantUnsignedOverflow) {
      if (const auto *BO = llvm::dyn_cast<llvm::BinaryOperator>(&I)) {
        const unsigned op = BO->getOpcode();
        if ((op == llvm::Instruction::Add || op == llvm::Instruction::Sub ||
             op == llvm::Instruction::Mul) &&
            isSupportedScalarIntType(BO->getType())) {
          z3::expr lhs = instSem.evaluateAt(BO->getOperand(0), &I);
          solver.add(instSem.takeAssumptions());
          z3::expr rhs = instSem.evaluateAt(BO->getOperand(1), &I);
          solver.add(instSem.takeAssumptions());
          z3::expr noOvf = ctx.bool_val(true);
          if (op == llvm::Instruction::Add)
            noOvf = z3_ext::add_nof(lhs, rhs, false) &&
                    z3_ext::add_nuf(lhs, rhs);
          else if (op == llvm::Instruction::Sub)
            noOvf = z3_ext::sub_nof(lhs, rhs) &&
                    z3_ext::sub_nuf(lhs, rhs, false);
          else
            noOvf = z3_ext::mul_nof(lhs, rhs, false) &&
                    z3_ext::mul_nuf(lhs, rhs);
          recordFinding(PropertyKind::UnsignedIntOverflow,
                        evaluateSafeExpr(solver, noOvf), I, I.getOpcodeName());
        } else if ((op == llvm::Instruction::Add ||
                    op == llvm::Instruction::Sub ||
                    op == llvm::Instruction::Mul) &&
                   !isSupportedScalarIntType(BO->getType())) {
          recordFinding(PropertyKind::UnsignedIntOverflow,
                        PropertyVerdict::Warning, I, I.getOpcodeName());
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
    } else if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
      if (!CB->isInlineAsm() && CB->getCalledOperand() &&
          !getDirectCalledFunction(*CB)) {
        checkDerefNull(I, CB->getCalledOperand(), "indirect-call", nullptr);
      }
      const LibcMemoryOpKind libKind = classifyLibcMemoryOp(*CB);
      auto checkUnboundedCStringPtr = [&](llvm::Value *ptr, const char *role) {
        if (!wantBof)
          return;
        std::vector<z3::expr> extra;
        auto targetOpt =
            resolveStaticTargetZ3(fctx, ptr, DL, instSem, &I, extra);
        for (const auto &ea : extra)
          solver.add(ea);
        if (targetOpt && targetOpt->offsetBytes && targetOpt->hasExactSize) {
          const unsigned wideBits = ptrBits + 2;
          const z3::expr zero = ctx.bv_val(0, wideBits);
          const z3::expr off = *targetOpt->offsetBytes;
          const z3::expr sizeExpr =
              ctx.bv_val(targetOpt->exactSizeBytes, wideBits);
          const z3::expr safeAtZero =
              (off >= zero) && z3::ule(off + ctx.bv_val(1, wideBits), sizeExpr);
          if (evaluateSafeExpr(solver, safeAtZero) == PropertyVerdict::Error) {
            recordFinding(PropertyKind::BufferOverflow, PropertyVerdict::Error,
                          I, role);
            return;
          }
        }
        report.addFinding({PropertyKind::BufferOverflow,
                           PropertyVerdict::Warning, F, bb, &I,
                           std::string(role) + " (unbounded c-string)"});
      };

      switch (libKind) {
      case LibcMemoryOpKind::MemcpyLike: {
        llvm::Value *dst = CB->getArgOperand(0);
        llvm::Value *src = CB->getArgOperand(1);
        llvm::Value *len = CB->getArgOperand(2);
        checkDerefNull(I, dst, "memcpy-dest", len);
        if (wantBof)
          checkDerefBounds(I, dst, 0, len, "memcpy-dest");
        checkDerefNull(I, src, "memcpy-src", len);
        if (wantBof)
          checkDerefBounds(I, src, 0, len, "memcpy-src");
        break;
      }
      case LibcMemoryOpKind::Memset: {
        llvm::Value *dst = CB->getArgOperand(0);
        llvm::Value *len = CB->getArgOperand(2);
        checkDerefNull(I, dst, "memset-dest", len);
        if (wantBof)
          checkDerefBounds(I, dst, 0, len, "memset-dest");
        break;
      }
      case LibcMemoryOpKind::Strcpy: {
        llvm::Value *dst = CB->getArgOperand(0);
        llvm::Value *src = CB->getArgOperand(1);
        checkDerefNull(I, dst, "strcpy-dest", nullptr);
        checkDerefNull(I, src, "strcpy-src", nullptr);
        if (wantBof) {
          if (auto srcBytes = getConstantCStringBytes(src)) {
            checkDerefBounds(I, dst, *srcBytes, nullptr, "strcpy-dest");
            checkDerefBounds(I, src, *srcBytes, nullptr, "strcpy-src");
          } else {
            checkUnboundedCStringPtr(dst, "strcpy-dest");
            checkUnboundedCStringPtr(src, "strcpy-src");
          }
        }
        break;
      }
      case LibcMemoryOpKind::Strncpy: {
        llvm::Value *dst = CB->getArgOperand(0);
        llvm::Value *src = CB->getArgOperand(1);
        llvm::Value *len = CB->getArgOperand(2);
        checkDerefNull(I, dst, "strncpy-dest", len);
        checkDerefNull(I, src, "strncpy-src", len);
        if (wantBof) {
          checkDerefBounds(I, dst, 0, len, "strncpy-dest");
          if (auto srcBytes = getConstantCStringBytes(src)) {
            checkDerefBounds(I, src, *srcBytes, nullptr, "strncpy-src");
          } else {
            checkUnboundedCStringPtr(src, "strncpy-src");
          }
        }
        break;
      }
      case LibcMemoryOpKind::Strcat: {
        llvm::Value *dst = CB->getArgOperand(0);
        llvm::Value *src = CB->getArgOperand(1);
        checkDerefNull(I, dst, "strcat-dest", nullptr);
        checkDerefNull(I, src, "strcat-src", nullptr);
        if (wantBof) {
          checkUnboundedCStringPtr(dst, "strcat-dest");
          if (auto srcBytes = getConstantCStringBytes(src))
            checkDerefBounds(I, src, *srcBytes, nullptr, "strcat-src");
          else
            checkUnboundedCStringPtr(src, "strcat-src");
        }
        break;
      }
      case LibcMemoryOpKind::Strncat: {
        llvm::Value *dst = CB->getArgOperand(0);
        llvm::Value *src = CB->getArgOperand(1);
        llvm::Value *len = CB->getArgOperand(2);
        checkDerefNull(I, dst, "strncat-dest", nullptr);
        checkDerefNull(I, src, "strncat-src", len);
        if (wantBof) {
          checkUnboundedCStringPtr(dst, "strncat-dest");
          if (auto srcBytes = getConstantCStringBytes(src))
            checkDerefBounds(I, src, *srcBytes, nullptr, "strncat-src");
          else
            checkUnboundedCStringPtr(src, "strncat-src");
        }
        break;
      }
      case LibcMemoryOpKind::Strlen: {
        llvm::Value *s = CB->getArgOperand(0);
        checkDerefNull(I, s, "strlen", nullptr);
        if (wantBof) {
          if (auto sBytes = getConstantCStringBytes(s))
            checkDerefBounds(I, s, *sBytes, nullptr, "strlen");
          else
            checkUnboundedCStringPtr(s, "strlen");
        }
        break;
      }
      case LibcMemoryOpKind::Strnlen: {
        llvm::Value *s = CB->getArgOperand(0);
        llvm::Value *maxlen = CB->getArgOperand(1);
        checkDerefNull(I, s, "strnlen", maxlen);
        if (wantBof) {
          if (auto sBytes = getConstantCStringBytes(s)) {
            if (const auto *CI = llvm::dyn_cast<llvm::ConstantInt>(maxlen);
                CI && CI->getBitWidth() <= 64) {
              checkDerefBounds(I, s, std::min<uint64_t>(*sBytes, CI->getZExtValue()),
                               nullptr, "strnlen");
            } else {
              checkDerefBounds(I, s, *sBytes, nullptr, "strnlen");
            }
          } else {
            checkUnboundedCStringPtr(s, "strnlen");
          }
        }
        break;
      }
      case LibcMemoryOpKind::Strchr: {
        llvm::Value *s = CB->getArgOperand(0);
        checkDerefNull(I, s, "strchr", nullptr);
        if (wantBof) {
          if (auto sBytes = getConstantCStringBytes(s))
            checkDerefBounds(I, s, *sBytes, nullptr, "strchr");
          else
            checkUnboundedCStringPtr(s, "strchr");
        }
        break;
      }
      case LibcMemoryOpKind::Memchr: {
        llvm::Value *s = CB->getArgOperand(0);
        llvm::Value *len = CB->getArgOperand(2);
        checkDerefNull(I, s, "memchr", len);
        if (wantBof)
          checkDerefBounds(I, s, 0, len, "memchr");
        break;
      }
      case LibcMemoryOpKind::Strstr: {
        llvm::Value *h = CB->getArgOperand(0);
        llvm::Value *n = CB->getArgOperand(1);
        checkDerefNull(I, h, "strstr-haystack", nullptr);
        checkDerefNull(I, n, "strstr-needle", nullptr);
        if (wantBof) {
          if (auto hb = getConstantCStringBytes(h))
            checkDerefBounds(I, h, *hb, nullptr, "strstr-haystack");
          else
            checkUnboundedCStringPtr(h, "strstr-haystack");
          if (auto nb = getConstantCStringBytes(n))
            checkDerefBounds(I, n, *nb, nullptr, "strstr-needle");
          else
            checkUnboundedCStringPtr(n, "strstr-needle");
        }
        break;
      }
      case LibcMemoryOpKind::Fgets: {
        llvm::Value *buf = CB->getArgOperand(0);
        llvm::Value *sz = CB->getArgOperand(1);
        llvm::Value *stream = CB->getArgOperand(2);
        checkDerefNull(I, buf, "fgets-buf", sz);
        checkDerefNull(I, stream, "fgets-stream", nullptr);
        if (wantBof)
          checkDerefBounds(I, buf, 0, sz, "fgets-buf");
        break;
      }
      case LibcMemoryOpKind::Fread: {
        llvm::Value *buf = CB->getArgOperand(0);
        llvm::Value *es = CB->getArgOperand(1);
        llvm::Value *nm = CB->getArgOperand(2);
        llvm::Value *stream = CB->getArgOperand(3);
        const llvm::Value *nonNullLen = nullptr;
        if (const auto *C1 = llvm::dyn_cast<llvm::ConstantInt>(es);
            C1 && C1->isZero())
          nonNullLen = es;
        else if (const auto *C2 = llvm::dyn_cast<llvm::ConstantInt>(nm);
                 C2 && C2->isZero())
          nonNullLen = nm;
        checkDerefNull(I, buf, "fread-buf", nonNullLen);
        checkDerefNull(I, stream, "fread-stream", nullptr);
        if (wantBof) {
          if (const auto *C1 = llvm::dyn_cast<llvm::ConstantInt>(es);
              C1 && C1->getBitWidth() <= 64 && C1->getZExtValue() == 1) {
            checkDerefBounds(I, buf, 0, nm, "fread-buf");
          } else if (const auto *C2 = llvm::dyn_cast<llvm::ConstantInt>(nm);
                     C2 && C2->getBitWidth() <= 64 && C2->getZExtValue() == 1) {
            checkDerefBounds(I, buf, 0, es, "fread-buf");
          } else if (const auto *C1b = llvm::dyn_cast<llvm::ConstantInt>(es),
                     *C2b = llvm::dyn_cast<llvm::ConstantInt>(nm);
                     C1b && C2b && C1b->getBitWidth() <= 32 &&
                     C2b->getBitWidth() <= 32) {
            checkDerefBounds(I, buf, C1b->getZExtValue() * C2b->getZExtValue(),
                             nullptr, "fread-buf");
          } else {
            report.addFinding({PropertyKind::BufferOverflow,
                               PropertyVerdict::Warning, F, bb, &I,
                               "fread-buf (symbolic element*count)"});
          }
        }
        break;
      }
      case LibcMemoryOpKind::ReadFd: {
        llvm::Value *buf = CB->getArgOperand(1);
        llvm::Value *cnt = CB->getArgOperand(2);
        checkDerefNull(I, buf, "read-buf", cnt);
        if (wantBof)
          checkDerefBounds(I, buf, 0, cnt, "read-buf");
        break;
      }
      case LibcMemoryOpKind::Snprintf: {
        llvm::Value *dst = CB->getArgOperand(0);
        llvm::Value *sz = CB->getArgOperand(1);
        checkDerefNull(I, dst, "snprintf-dst", sz);
        if (wantBof)
          checkDerefBounds(I, dst, 0, sz, "snprintf-dst");
        break;
      }
      case LibcMemoryOpKind::Atoi: {
        llvm::Value *s = CB->getArgOperand(0);
        checkDerefNull(I, s, "atoi", nullptr);
        if (wantBof) {
          if (auto sb = getConstantCStringBytes(s))
            checkDerefBounds(I, s, *sb, nullptr, "atoi");
          else
            checkUnboundedCStringPtr(s, "atoi");
        }
        break;
      }
      case LibcMemoryOpKind::Realloc:
        // realloc(NULL, size) is valid C semantics; non-heap argument checks are
        // handled conservatively without flagging null inputs.
        break;
      case LibcMemoryOpKind::Strcmp: {
        llvm::Value *s1 = CB->getArgOperand(0);
        llvm::Value *s2 = CB->getArgOperand(1);
        checkDerefNull(I, s1, "strcmp-s1", nullptr);
        checkDerefNull(I, s2, "strcmp-s2", nullptr);
        if (wantBof) {
          if (auto b1 = getConstantCStringBytes(s1))
            checkDerefBounds(I, s1, *b1, nullptr, "strcmp-s1");
          else
            checkUnboundedCStringPtr(s1, "strcmp-s1");
          if (auto b2 = getConstantCStringBytes(s2))
            checkDerefBounds(I, s2, *b2, nullptr, "strcmp-s2");
          else
            checkUnboundedCStringPtr(s2, "strcmp-s2");
        }
        break;
      }
      case LibcMemoryOpKind::Strncmp: {
        llvm::Value *s1 = CB->getArgOperand(0);
        llvm::Value *s2 = CB->getArgOperand(1);
        llvm::Value *len = CB->getArgOperand(2);
        checkDerefNull(I, s1, "strncmp-s1", len);
        checkDerefNull(I, s2, "strncmp-s2", len);
        if (wantBof) {
          if (auto b1 = getConstantCStringBytes(s1))
            checkDerefBounds(I, s1, *b1, nullptr, "strncmp-s1");
          else
            checkUnboundedCStringPtr(s1, "strncmp-s1");
          if (auto b2 = getConstantCStringBytes(s2))
            checkDerefBounds(I, s2, *b2, nullptr, "strncmp-s2");
          else
            checkUnboundedCStringPtr(s2, "strncmp-s2");
        }
        break;
      }
      case LibcMemoryOpKind::Free: {
        if (!wantBof)
          break;
        llvm::Value *ptr = CB->getArgOperand(0);
        z3::expr ptrExpr = instSem.evaluateAt(ptr, &I);
        solver.add(instSem.takeAssumptions());
        const z3::expr isNullExpr =
            bm ? bm->is_null_block(ptrExpr)
               : (ptrExpr == fctx.getMemoryModel().make_nullptr());
        if (evaluateSafeExpr(solver, isNullExpr) == PropertyVerdict::Safe) {
          report.addFinding({PropertyKind::BufferOverflow, PropertyVerdict::Safe,
                             F, bb, &I, "free (null)"});
          break;
        }
        const FreeArgAnalysis fa = inspectFreeArgument(ptr);
        if (fa.onlyNonHeap && !fa.mayBeNull) {
          recordFinding(PropertyKind::BufferOverflow, PropertyVerdict::Error, I,
                        "free (non-heap object)");
        } else if (fa.mayBeNonHeap) {
          report.addFinding({PropertyKind::BufferOverflow,
                             PropertyVerdict::Warning, F, bb, &I,
                             "free (possible non-heap object)"});
        } else {
          bool resolvedByOracle = false;
          if (effectiveOracle && F && fa.hasUnknownSource) {
            const ResolvedAccess ra =
                effectiveOracle->resolveAccess(*F, &I, ptr, 0);
            if (ra.kind == AccessResolutionKind::ExactTargets &&
                !ra.targets.empty()) {
              bool allNonHeap = true;
              bool anyNonHeap = false;
              for (const RegionKey &rk : ra.targets) {
                const RegionMeta *meta =
                    effectiveOracle->getRegionMeta(rk.regionId);
                if (!meta || meta->isHeap) {
                  allNonHeap = false;
                } else {
                  anyNonHeap = true;
                }
              }
              if (allNonHeap && !fa.mayBeNull) {
                const PointerObjectFacts pof =
                    effectiveOracle->getPointerObjectFacts(*F, ptr);
                if (!pof.mayBeNull && pof.knownValidObject) {
                  recordFinding(PropertyKind::BufferOverflow,
                                PropertyVerdict::Error, I,
                                "free (non-heap object)");
                  resolvedByOracle = true;
                } else {
                  report.addFinding({PropertyKind::BufferOverflow,
                                     PropertyVerdict::Warning, F, bb, &I,
                                     "free (possible non-heap object)"});
                  resolvedByOracle = true;
                }
              } else if (anyNonHeap) {
                report.addFinding({PropertyKind::BufferOverflow,
                                   PropertyVerdict::Warning, F, bb, &I,
                                   "free (possible non-heap object)"});
                resolvedByOracle = true;
              }
            }
          }
          if (!resolvedByOracle) {
            report.addFinding({PropertyKind::BufferOverflow,
                               PropertyVerdict::Warning, F, bb, &I,
                               "free (heap lifetime/ownership unverified)"});
          }
        }
        break;
      }
      case LibcMemoryOpKind::None:
        break;
      }
    }

    // Lifetime, initialization, alignment, and pointer provenance checks use
    // the shared region tracker in parallel with the SMT-backed checks above.
    if (const auto *LI = llvm::dyn_cast<llvm::LoadInst>(&I)) {
      const uint64_t bytes = LI->getType()->isSized()
                                 ? DL.getTypeStoreSize(LI->getType()).getFixedSize()
                                 : 0;
      checkTrackedRead(I, LI->getPointerOperand(), bytes, LI->getType(), "load");
      checkAlignment(I, LI->getPointerOperand(), "load");
    } else if (const auto *SI = llvm::dyn_cast<llvm::StoreInst>(&I)) {
      checkTrackedWrite(I, SI->getPointerOperand(), "store");
      checkAlignment(I, SI->getPointerOperand(), "store");
    } else if (const auto *RMW = llvm::dyn_cast<llvm::AtomicRMWInst>(&I)) {
      const uint64_t bytes = RMW->getValOperand()->getType()->isSized()
                                 ? DL.getTypeStoreSize(RMW->getValOperand()->getType()).getFixedSize()
                                 : 0;
      checkTrackedRead(I, RMW->getPointerOperand(), bytes,
                       RMW->getValOperand()->getType(), "atomicrmw");
      checkAlignment(I, RMW->getPointerOperand(), "atomicrmw");
    } else if (const auto *CX = llvm::dyn_cast<llvm::AtomicCmpXchgInst>(&I)) {
      const uint64_t bytes = CX->getCompareOperand()->getType()->isSized()
                                 ? DL.getTypeStoreSize(CX->getCompareOperand()->getType()).getFixedSize()
                                 : 0;
      checkTrackedRead(I, CX->getPointerOperand(), bytes,
                       CX->getCompareOperand()->getType(), "cmpxchg");
      checkAlignment(I, CX->getPointerOperand(), "cmpxchg");
    } else if (const auto *AI = llvm::dyn_cast<llvm::AllocaInst>(&I)) {
      checkAlignment(I, AI, "alloca");
    } else if (const auto *MI = llvm::dyn_cast<llvm::AnyMemIntrinsic>(&I)) {
      if (const auto *MT = llvm::dyn_cast<llvm::MemTransferInst>(MI)) {
        uint64_t bytes = 0;
        if (const auto *CI = llvm::dyn_cast<llvm::ConstantInt>(MT->getLength()))
          bytes = CI->getLimitedValue();
        checkTrackedRead(I, MT->getRawSource(), bytes, nullptr, "mem-src");
      }
      checkTrackedWrite(I, MI->getRawDest(), "mem-dest");
    } else if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
      const LibcMemoryOpKind kind = classifyLibcMemoryOp(*CB);
      auto readArg = [&](unsigned idx, llvm::StringRef role,
                         uint64_t bytes = 0) {
        if (idx < CB->arg_size())
          checkTrackedRead(I, CB->getArgOperand(idx), bytes, nullptr, role);
      };
      auto writeArg = [&](unsigned idx, llvm::StringRef role) {
        if (idx < CB->arg_size())
          checkTrackedWrite(I, CB->getArgOperand(idx), role);
      };
      switch (kind) {
      case LibcMemoryOpKind::MemcpyLike:
        readArg(1, "memcpy-src");
        writeArg(0, "memcpy-dest");
        break;
      case LibcMemoryOpKind::Memset:
        writeArg(0, "memset-dest");
        break;
      case LibcMemoryOpKind::Strcpy:
      case LibcMemoryOpKind::Strncpy:
      case LibcMemoryOpKind::Strcat:
      case LibcMemoryOpKind::Strncat:
      case LibcMemoryOpKind::Strcmp:
      case LibcMemoryOpKind::Strncmp:
        readArg(0, "str-arg0");
        readArg(1, "str-arg1");
        if (kind == LibcMemoryOpKind::Strcpy ||
            kind == LibcMemoryOpKind::Strncpy ||
            kind == LibcMemoryOpKind::Strcat ||
            kind == LibcMemoryOpKind::Strncat)
          writeArg(0, "str-dest");
        break;
      case LibcMemoryOpKind::Strlen:
      case LibcMemoryOpKind::Strnlen:
      case LibcMemoryOpKind::Strchr:
      case LibcMemoryOpKind::Memchr:
      case LibcMemoryOpKind::Strstr:
      case LibcMemoryOpKind::Atoi:
        readArg(0, "string-arg");
        if (kind == LibcMemoryOpKind::Strstr)
          readArg(1, "string-needle");
        break;
      case LibcMemoryOpKind::Fgets:
      case LibcMemoryOpKind::Fread:
      case LibcMemoryOpKind::ReadFd:
      case LibcMemoryOpKind::Snprintf:
        writeArg(0, "call-dest");
        break;
      case LibcMemoryOpKind::Free:
        if (wantDoubleFree && CB->arg_size() > 0) {
          const RegionLifetime life = currentMemory.queryPointerLifetime(
              *F, &I, CB->getArgOperand(0), effectiveOracle);
          if (life == RegionLifetime::Freed ||
              life == RegionLifetime::DeadStack)
            recordMemoryProperty(PropertyKind::DoubleFree,
                                 PropertyVerdict::Error, I, "free");
          else if (life == RegionLifetime::MayInvalid ||
                   life == RegionLifetime::Unknown)
            recordMemoryProperty(PropertyKind::DoubleFree,
                                 PropertyVerdict::Warning, I, "free");
          else
            recordMemoryProperty(PropertyKind::DoubleFree,
                                 PropertyVerdict::Safe, I, "free");
        }
        break;
      case LibcMemoryOpKind::Realloc:
      case LibcMemoryOpKind::None:
        break;
      }
    }

    if (wantPtrCompare) {
      if (const auto *IC = llvm::dyn_cast<llvm::ICmpInst>(&I)) {
        if (IC->getOperand(0)->getType()->isPointerTy() &&
            IC->isRelational()) {
          const auto same = sameBackingObject(IC->getOperand(0),
                                              IC->getOperand(1));
          recordMemoryProperty(PropertyKind::PointerCompare,
                               same ? (*same ? PropertyVerdict::Safe
                                             : PropertyVerdict::Error)
                                    : PropertyVerdict::Warning,
                               I, "ordered pointer comparison");
        }
      } else if (const auto *BO = llvm::dyn_cast<llvm::BinaryOperator>(&I)) {
        if (BO->getOpcode() == llvm::Instruction::Sub) {
          const auto *P0 = llvm::dyn_cast<llvm::PtrToIntInst>(BO->getOperand(0));
          const auto *P1 = llvm::dyn_cast<llvm::PtrToIntInst>(BO->getOperand(1));
          if (P0 && P1) {
            const auto same = sameBackingObject(P0->getPointerOperand(),
                                                P1->getPointerOperand());
            recordMemoryProperty(PropertyKind::PointerCompare,
                                 same ? (*same ? PropertyVerdict::Safe
                                               : PropertyVerdict::Error)
                                      : PropertyVerdict::Warning,
                                 I, "pointer subtraction");
          }
        }
      }
    }

    if (forceRemainingUnreachable) {
      emitAllUnreachableInBlock(std::next(it));
      return;
    }

    if (stillMustReachable) {
      if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
        if (CB->isInlineAsm() || isCallBarriersMustReachability(*CB))
          stillMustReachable = false;
      }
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
    if (effectiveOracle)
      currentMemory.applyInstruction(*F, I, effectiveOracle, DL);
  }
}

PropertyCheckReport
checkFunctionProperties(Analyzer *analyzer, llvm::Function *targetFunc,
                        llvm::ArrayRef<PropertyKind> properties,
                        const HeapRegionOracle *oracle) {
  PropertyCheckReport report;
  report.properties.assign(properties.begin(), properties.end());
  if (!analyzer || !targetFunc || properties.empty())
    return report;
  const FunctionContext &fctx = analyzer->getFunctionContext();
  const std::unordered_set<const llvm::BasicBlock *> mustBlocks =
      computeMustReachableBlocks(llvm::ArrayRef<const llvm::Function *>{targetFunc});
  const llvm::DataLayout *dl = fctx.getModuleContext().getDataLayout();
  std::map<const llvm::BasicBlock *, MemorySafetyState> memoryStates;
  if (oracle && dl)
    memoryStates = computeFunctionMemorySafetyStates(*targetFunc, oracle, *dl);
  for (auto &bb : *targetFunc) {
    const MemorySafetyState *memoryState = nullptr;
    if (auto it = memoryStates.find(&bb); it != memoryStates.end())
      memoryState = &it->second;
    checkBlockWithSymAbsState(fctx, &bb, analyzer->at(&bb), properties, report,
                              {}, mustBlocks.count(&bb) > 0, oracle,
                              memoryState);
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
