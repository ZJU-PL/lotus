/**
 * @file ExternalLibrary.cpp
 * @brief Handling of external library function calls in constraint collection.
 *
 * This file provides support for modeling the effects of external library
 * functions (malloc, memcpy, etc.) by adding appropriate constraints based
 * on function specifications. Uses AliasSpecManager to determine function
 * categories and effects.
 *
 * @author rainoftime
 */
#include "Alias/InclusionBased/SparrowAA/Andersen.h"
#include "Alias/InclusionBased/SparrowAA/Log.h"
#include "Alias/Infrastructure/Spec/AliasSpecManager.h"

#include <llvm/ADT/STLExtras.h>
#include <llvm/Analysis/ValueTracking.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/InstrTypes.h> // For CallBase
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/Module.h>
#include <llvm/Support/raw_ostream.h>

using namespace llvm;

namespace {
const lotus::alias::AliasSpecManager &getSpecMgr() {
  // Loads default config/{ptr,modref}.spec via AliasSpecManager.
  static lotus::alias::AliasSpecManager mgr;
  return mgr;
}

bool isEmptyModRef(const lotus::alias::ModRefInfo &mr) {
  return mr.modifiedArgs.empty() && mr.referencedArgs.empty() &&
         !mr.modifiesReturn && !mr.referencesReturn;
}

bool isNoEffectAnnotationIntrinsic(const Function *f) {
  if (!f || !f->isIntrinsic())
    return false;
  switch (f->getIntrinsicID()) {
  case Intrinsic::lifetime_start:
  case Intrinsic::lifetime_end:
  case Intrinsic::invariant_start:
  case Intrinsic::invariant_end:
  case Intrinsic::dbg_declare:
  case Intrinsic::dbg_value:
  case Intrinsic::dbg_label:
  case Intrinsic::dbg_addr:
  case Intrinsic::assume:
  case Intrinsic::expect:
  case Intrinsic::donothing:
  case Intrinsic::sideeffect:
  case Intrinsic::is_constant:
  case Intrinsic::objectsize:
  case Intrinsic::bswap:
  case Intrinsic::ctlz:
  case Intrinsic::cttz:
  case Intrinsic::ctpop:
  case Intrinsic::bitreverse:
  case Intrinsic::sadd_with_overflow:
  case Intrinsic::uadd_with_overflow:
  case Intrinsic::ssub_with_overflow:
  case Intrinsic::usub_with_overflow:
  case Intrinsic::smul_with_overflow:
  case Intrinsic::umul_with_overflow:
  case Intrinsic::sadd_sat:
  case Intrinsic::uadd_sat:
  case Intrinsic::ssub_sat:
  case Intrinsic::usub_sat:
  case Intrinsic::vaend:
    return true;
  default:
    return false;
  }
}

bool isKnownNoEffectVerifierHelper(const CallBase *cs, const Function *f) {
  if (!cs || !f || cs->getType()->isPointerTy())
    return false;
  StringRef name = f->getName();
  if (name == "__VERIFIER_assert" || name == "__VERIFIER_assume" ||
      name == "__VERIFIER_error" || name == "__VERIFIER_abort" ||
      name == "__VERIFIER_reach_error" || name == "reach_error" ||
      name == "__CPROVER_assume" || name == "__CPROVER_assert" ||
      name == "__CPROVER_input" || name == "__CPROVER_output" ||
      name == "__ikos_assert" || name == "__clam_assert" ||
      name == "__seahorn_error" || name == "seahorn.fail" ||
      name == "__assert_fail" || name == "__assert_rtn" ||
      name == "__assert_func" || name == "_wassert" || name == "abort" ||
      name == "_abort" || name == "exit" || name == "_exit" ||
      name == "_Exit" || name == "quick_exit") {
    return true;
  }
  return name.startswith("verifier.") ||
         name.startswith("__VERIFIER_nondet_") || name.startswith("nondet_") ||
         name.startswith("__cbmc_nondet_") ||
         name.startswith("__ubsan_handle_");
}

bool isKnownFallbackAllocator(StringRef name, bool &isReallocLike) {
  isReallocLike = false;
  if (name == "malloc" || name == "calloc" || name == "aligned_alloc" ||
      name == "valloc" || name == "pvalloc" || name == "memalign" ||
      name == "xmalloc" || name == "xzalloc" || name == "xcalloc" ||
      name == "strdup" || name == "strndup") {
    return true;
  }
  if (name == "realloc" || name == "reallocf" || name == "reallocarray" ||
      name == "xrealloc") {
    isReallocLike = true;
    return true;
  }
  return false;
}

bool isKnownFallbackDeallocator(StringRef name) {
  return name == "free" || name == "cfree";
}

bool isKnownReadOnlyNonPtrFunction(StringRef name) {
  return name == "strlen" || name == "strnlen" || name == "wcslen" ||
         name == "strcmp" || name == "strncmp" || name == "strcasecmp" ||
         name == "strncasecmp" || name == "memcmp" || name == "bcmp" ||
         name == "strspn" || name == "strcspn" || name == "atoi" ||
         name == "atol" || name == "atoll" || name == "atof" ||
         name == "puts" || name == "fputs" || name == "fwrite";
}

bool hasFunctionPointerArg(const CallBase *cs) {
  for (const Use &arg : cs->args()) {
    Type *ty = arg.get() ? arg.get()->getType() : nullptr;
    if (ty && ty->isPointerTy() && ty->getPointerElementType()->isFunctionTy())
      return true;
  }
  return false;
}
} // namespace

/**
 * @brief Add constraints for an external library function call.
 *
 * Identifies if the external call site is a library function call and adds
 * constraints accordingly. Handles allocators, memory copy functions, and
 * other known library functions based on specifications.
 *
 * If this is a call to a "known" function, adds the constraints and returns
 * true. If this is a call to an unknown function, returns false.
 *
 * @param cs The call site instruction
 * @param f The called external function
 * @param callerCtx The context of the calling function
 * @return true if the function was handled, false if unknown
 */
bool Andersen::addConstraintForExternalLibrary(
    const CallBase *cs, const Function *f,
    AndersNodeFactory::CtxKey callerCtx) {
  assert(f != nullptr && "called function is nullptr!");
  assert((f->isDeclaration() || f->isIntrinsic()) &&
         "Not an external function!");

  if (isNoEffectAnnotationIntrinsic(f) || isKnownNoEffectVerifierHelper(cs, f)) {
    return true;
  }

  const auto &specMgr = getSpecMgr();

  // Quick exit: no pointer-producing effects
  auto cat = specMgr.getCategory(f);
  if ((cat == lotus::alias::FunctionCategory::NoEffect ||
       cat == lotus::alias::FunctionCategory::ExitFunction ||
       cat == lotus::alias::FunctionCategory::Deallocator ||
       (!cs->getType()->isPointerTy() &&
        (f->doesNotAccessMemory() ||
         isKnownFallbackDeallocator(f->getName())))) &&
      !cs->getType()->isPointerTy()) {
    return true;
  }

  bool handled = false;

  // Allocators (malloc/calloc/new/posix_memalign/...)
  if (auto allocInfo = specMgr.getAllocatorInfo(f)) {
    const Instruction *inst = cs;
    NodeIndex objIndex = nodeFactory.createObjectNode(inst, callerCtx);

    if (allocInfo->returnsPointer) {
      NodeIndex ptrIndex = nodeFactory.getValueNodeFor(inst, callerCtx);
      if (ptrIndex != AndersNodeFactory::InvalidIndex) {
        constraints.emplace_back(AndersConstraint::ADDR_OF, ptrIndex, objIndex);
        handled = true;
      }
    } else if (allocInfo->ptrOutArgIndex >= 0 &&
               allocInfo->ptrOutArgIndex < static_cast<int>(cs->arg_size())) {
      const Value *outArg = cs->getArgOperand(allocInfo->ptrOutArgIndex);
      if (outArg->getType()->isPointerTy()) {
        NodeIndex outIndex = nodeFactory.getValueNodeFor(outArg, callerCtx);
        if (outIndex != AndersNodeFactory::InvalidIndex) {
          // Create a temporary value node to represent the pointer to the new
          // obj.
          NodeIndex tmpPtr = nodeFactory.createValueNode(nullptr, callerCtx);
          constraints.emplace_back(AndersConstraint::ADDR_OF, tmpPtr, objIndex);
          constraints.emplace_back(AndersConstraint::STORE, outIndex, tmpPtr);
          handled = true;
        }
      }
    }
  } else if (cs->getType()->isPointerTy()) {
    bool isReallocLike = false;
    if (isKnownFallbackAllocator(f->getName(), isReallocLike)) {
      NodeIndex objIndex = nodeFactory.createObjectNode(cs, callerCtx);
      NodeIndex ptrIndex = nodeFactory.getValueNodeFor(cs, callerCtx);
      if (ptrIndex != AndersNodeFactory::InvalidIndex) {
        constraints.emplace_back(AndersConstraint::ADDR_OF, ptrIndex, objIndex);
        handled = true;
      }
      if (isReallocLike && cs->arg_size() >= 1 &&
          cs->getArgOperand(0)->getType()->isPointerTy()) {
        NodeIndex oldIndex =
            nodeFactory.getValueNodeFor(cs->getArgOperand(0), callerCtx);
        if (ptrIndex != AndersNodeFactory::InvalidIndex &&
            oldIndex != AndersNodeFactory::InvalidIndex) {
          constraints.emplace_back(AndersConstraint::COPY, ptrIndex, oldIndex);
        }
      }
    }
  }

  // Memory set (memset / llvm.memset.* / bzero): only writes *dst bytes without
  // polluting dst itself into UniversalObj.
  if (cat == lotus::alias::FunctionCategory::MemorySet ||
      f->getIntrinsicID() == Intrinsic::memset || f->getName() == "memset" ||
      f->getName() == "__memset_chk" || f->getName() == "bzero") {
    if (cs->arg_size() >= 1 && cs->getArgOperand(0)->getType()->isPointerTy()) {
      NodeIndex dstIndex =
          nodeFactory.getValueNodeFor(cs->getArgOperand(0), callerCtx);
      if (dstIndex != AndersNodeFactory::InvalidIndex) {
        bool isConstZero = (f->getName() == "bzero");
        if (!isConstZero && cs->arg_size() >= 2) {
          if (const auto *CI = dyn_cast<ConstantInt>(cs->getArgOperand(1)))
            isConstZero = CI->isZero();
        }
        NodeIndex fillPtr = isConstZero ? nodeFactory.getNullPtrNode()
                                        : nodeFactory.getUniversalPtrNode();
        constraints.emplace_back(AndersConstraint::STORE, dstIndex, fillPtr);
        if (cs->getType()->isPointerTy()) {
          NodeIndex retIndex = nodeFactory.getValueNodeFor(cs, callerCtx);
          if (retIndex != AndersNodeFactory::InvalidIndex)
            constraints.emplace_back(AndersConstraint::COPY, retIndex, dstIndex);
        }
        handled = true;
      }
    }
  }

  // Memory copy-style effects (memcpy/memmove/bcopy/llvm.memcpy/...)
  auto copyEffects = specMgr.getCopyEffects(f);
  for (const auto &copy : copyEffects) {
    if (copy.dstArgIndex >= 0 && copy.srcArgIndex >= 0 &&
        copy.dstArgIndex < static_cast<int>(cs->arg_size()) &&
        copy.srcArgIndex < static_cast<int>(cs->arg_size()) &&
        copy.dstIsRegion && copy.srcIsRegion) {
      const Value *dstArg = cs->getArgOperand(copy.dstArgIndex);
      const Value *srcArg = cs->getArgOperand(copy.srcArgIndex);
      if (!dstArg->getType()->isPointerTy() ||
          !srcArg->getType()->isPointerTy()) {
        continue;
      }
      NodeIndex dstIndex = nodeFactory.getValueNodeFor(dstArg, callerCtx);
      NodeIndex srcIndex = nodeFactory.getValueNodeFor(srcArg, callerCtx);
      if (dstIndex == AndersNodeFactory::InvalidIndex ||
          srcIndex == AndersNodeFactory::InvalidIndex) {
        continue;
      }

      NodeIndex tempIndex = nodeFactory.createValueNode(nullptr, callerCtx);
      constraints.emplace_back(AndersConstraint::LOAD, tempIndex, srcIndex);
      constraints.emplace_back(AndersConstraint::STORE, dstIndex, tempIndex);
      handled = true;

      if (copy.returnsAlias) {
        NodeIndex retIndex = nodeFactory.getValueNodeFor(cs, callerCtx);
        if (retIndex != AndersNodeFactory::InvalidIndex) {
          NodeIndex aliased = dstIndex;
          if (copy.retArgIndex >= 0 &&
              copy.retArgIndex < static_cast<int>(cs->arg_size())) {
            const Value *retArg = cs->getArgOperand(copy.retArgIndex);
            aliased = retArg->getType()->isPointerTy()
                          ? nodeFactory.getValueNodeFor(retArg, callerCtx)
                          : AndersNodeFactory::InvalidIndex;
          }
          if (aliased != AndersNodeFactory::InvalidIndex)
            constraints.emplace_back(AndersConstraint::COPY, retIndex, aliased);
        }
      }
    }
  }

  // Return value aliasing (Ret aliases ArgN / STATIC / NULL)
  auto retAliases = specMgr.getReturnAliasInfo(f);
  if (!retAliases.empty()) {
    NodeIndex retIndex = nodeFactory.getValueNodeFor(cs, callerCtx);
    if (retIndex != AndersNodeFactory::InvalidIndex) {
      for (const auto &ra : retAliases) {
        if (ra.isStatic) {
          NodeIndex staticObj =
              nodeFactory.createObjectNode(nullptr, callerCtx);
          constraints.emplace_back(AndersConstraint::ADDR_OF, retIndex,
                                   staticObj);
          handled = true;
        } else if (ra.isNull) {
          constraints.emplace_back(AndersConstraint::COPY, retIndex,
                                   nodeFactory.getNullPtrNode());
          handled = true;
        } else if (ra.argIndex >= 0 &&
                   ra.argIndex < static_cast<int>(cs->arg_size())) {
          const Value *srcArg = cs->getArgOperand(ra.argIndex);
          if (srcArg->getType()->isPointerTy()) {
            NodeIndex argIndex = nodeFactory.getValueNodeFor(srcArg, callerCtx);
            if (argIndex != AndersNodeFactory::InvalidIndex) {
              constraints.emplace_back(AndersConstraint::COPY, retIndex,
                                       argIndex);
              handled = true;
            }
          }
        }
      }
    }
  }

  if (f->getName() == "llvm.va_start" && cs->arg_size() >= 1) {
    const Instruction *inst = cs;
    const Function *parentF = inst->getParent()->getParent();
    const Value *arg0 = cs->getArgOperand(0);
    if (parentF->getFunctionType()->isVarArg() &&
        arg0->getType()->isPointerTy()) {
      NodeIndex arg0Index = nodeFactory.getValueNodeFor(arg0, callerCtx);
      NodeIndex vaIndex = nodeFactory.getVarargNodeFor(parentF, callerCtx);
      if (arg0Index != AndersNodeFactory::InvalidIndex &&
          vaIndex != AndersNodeFactory::InvalidIndex) {
        constraints.emplace_back(AndersConstraint::ADDR_OF, arg0Index, vaIndex);
        return true;
      }
    }
    return true;
  }

  // If the function is marked as no-effect, comparison-only, or read-only with
  // non-pointer return and no function-pointer callbacks, it does not inject
  // unknown pointer targets into its arguments.
  if (!handled && !cs->getType()->isPointerTy() && !hasFunctionPointerArg(cs)) {
    if (cat == lotus::alias::FunctionCategory::NoEffect ||
        cat == lotus::alias::FunctionCategory::MemoryCompare ||
        isKnownReadOnlyNonPtrFunction(f->getName())) {
      return true;
    }
    auto mr = specMgr.getModRefInfo(f);
    if (!isEmptyModRef(mr) && mr.modifiedArgs.empty() && !mr.modifiesReturn &&
        !mr.referencesReturn) {
      return true;
    }
  }

  return handled;
}
