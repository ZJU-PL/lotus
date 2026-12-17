//===-- Verification/Plasma/Checker/NativeBlockChecker.cpp ------------------===//
//
// Type-erased single-block property checker (checkBlockNativeErased) and
// static object/offset interval resolver (resolveStaticTargetInterval).
// Compiled once and shared by all native Plasma abstract domains via
// INativeBlockStateStepper.
//
//===----------------------------------------------------------------------===//

#include "Verification/Plasma/Checker/NativePropertyRunner.h"

#include "Verification/Plasma/Domain/Primitives/MachineInteger.h"
#include "Verification/Plasma/Domain/Symbolic/LifetimeDomain.h"
#include "Verification/Plasma/Domain/Symbolic/UninitializedDomain.h"
#include "Verification/Plasma/Memory/ReferenceBounds.h"
#include "Verification/SymAbsAI/Core/Integration/Checks.h"
#include "Verification/SymAbsAI/Core/Integration/MemorySafetyTracker.h"
#include "Verification/SymAbsAI/Core/Integration/OverflowSites.h"

#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalValue.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Operator.h"
#include "llvm/IR/Type.h"

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <optional>
#include <string>
#include <unordered_set>
#include <utility>

using namespace lotus::plasma;

namespace {

using lotus::plasma::detail::isErrorTrapCall;
using lotus::plasma::detail::isPredicateAssertName;
using lotus::plasma::detail::wantsProp;
using symabs_ai::getDirectCalledFunction;

PropertyVerdict checkShlOverflow(const detail::INativeBlockStateStepper &stepper,
                                 const llvm::Instruction &I,
                                 unsigned noWrapKind) {
  if (!I.getType()->isIntegerTy() || I.getType()->getIntegerBitWidth() > 64)
    return PropertyVerdict::Warning;
  const unsigned bits = I.getType()->getIntegerBitWidth();
  auto operandRange = [&](unsigned index) {
    return machine_integer::toRange(stepper.queryInterval(I.getOperand(index)),
                                    bits);
  };
  const auto lhs = operandRange(0);
  const auto rhs = operandRange(1);
  if (lhs.isEmptySet() || rhs.isEmptySet())
    return PropertyVerdict::Warning;

  // LLVM excludes invalid shift counts here; ShiftOutOfBounds checks those.
  const auto safe = llvm::ConstantRange::makeGuaranteedNoWrapRegion(
      llvm::Instruction::Shl, rhs, noWrapKind);
  if (safe.contains(lhs))
    return PropertyVerdict::Safe;

  // The no-wrap region shrinks as the count increases. If even the smallest
  // count always loses significant bits, every in-range shift overflows.
  if (rhs.getUnsignedMax().ult(bits)) {
    const auto widest = llvm::ConstantRange::makeExactNoWrapRegion(
        llvm::Instruction::Shl, rhs.getUnsignedMin(), noWrapKind);
    if (widest.intersectWith(lhs).isEmptySet())
      return PropertyVerdict::Error;
  }
  return PropertyVerdict::Warning;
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
  if (const auto *Arg = llvm::dyn_cast<llvm::Argument>(V))
    return Arg->hasNonNullAttr() || Arg->getDereferenceableBytes() > 0;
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

struct Bounds128 {
  bool bottom = false;
  std::optional<__int128> lo;
  std::optional<__int128> hi;

  static Bounds128 fromInterval(const Interval &iv) {
    if (iv.isBottom())
      return Bounds128{true, std::nullopt, std::nullopt};
    Bounds128 b;
    if (iv.lo)
      b.lo = static_cast<__int128>(*iv.lo);
    if (iv.hi)
      b.hi = static_cast<__int128>(*iv.hi);
    return b;
  }

  static Bounds128 point(__int128 v) { return Bounds128{false, v, v}; }

  Bounds128 add(const Bounds128 &o) const {
    if (bottom || o.bottom)
      return Bounds128{true, std::nullopt, std::nullopt};
    Bounds128 r;
    if (lo && o.lo)
      r.lo = *lo + *o.lo;
    if (hi && o.hi)
      r.hi = *hi + *o.hi;
    return r;
  }

  Bounds128 mulNonNegConst(uint64_t c) const {
    if (bottom)
      return *this;
    if (c == 0)
      return Bounds128::point(0);
    Bounds128 r;
    if (lo)
      r.lo = *lo * static_cast<__int128>(c);
    if (hi)
      r.hi = *hi * static_cast<__int128>(c);
    return r;
  }
};

struct StaticObjectIntervalTarget {
  const llvm::Value *base = nullptr;
  bool hasExactSize = false;
  Bounds128 objSizeBytes;
  bool hasLowerSize = false;
  uint64_t lowerSizeBytes = 0;
  Bounds128 offsetBytes;
};

std::optional<StaticObjectIntervalTarget>
resolveStaticTargetInterval(const detail::INativeBlockStateStepper &stepper,
                            const llvm::Value *ptr,
                            const llvm::DataLayout &DL) {
  if (!ptr || !ptr->getType()->isPointerTy())
    return std::nullopt;
  const unsigned indexWidth = DL.getIndexSizeInBits(0);
  if (indexWidth == 0 || indexWidth > 64 ||
      ptr->getType()->getPointerAddressSpace() != 0)
    return std::nullopt;
  Bounds128 totalOffset = Bounds128::point(0);
  const llvm::Value *cur = ptr;
  std::unordered_set<const llvm::Value *> visited;

  auto querySignedIndex = [&](const llvm::Value *idxVal) -> Bounds128 {
    if (!idxVal || !idxVal->getType()->isIntegerTy() ||
        idxVal->getType()->getIntegerBitWidth() > 64) {
      return Bounds128{false, std::nullopt, std::nullopt};
    }
    const unsigned iw = idxVal->getType()->getIntegerBitWidth();
    if (const auto *CI = llvm::dyn_cast<llvm::ConstantInt>(idxVal)) {
      return Bounds128::point(
          CI->getValue().sextOrTrunc(indexWidth).getSExtValue());
    }
    Interval iv = stepper.queryInterval(idxVal);
    if (iv.isBottom())
      return Bounds128{true, std::nullopt, std::nullopt};
    // Canonicalize i1 true -> -1 if signed-extended, or 1 if ptr index (GEP
    // indices sign-extend narrower types).
    auto bits = machine_integer::toRange(iv, iw).sextOrTrunc(indexWidth);
    if (bits.isEmptySet())
      return Bounds128{};
    return Bounds128{false, bits.getSignedMin().getSExtValue(),
                     bits.getSignedMax().getSExtValue()};
  };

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
      Bounds128 gepOff = Bounds128::point(0);
      llvm::Type *curTy = GEP->getSourceElementType();
      for (unsigned idxPos = 0, idxEnd = GEP->getNumIndices(); idxPos < idxEnd;
           ++idxPos) {
        const llvm::Value *idxVal = GEP->getOperand(1 + idxPos);
        if (idxPos == 0) {
          if (!curTy || !curTy->isSized())
            return std::nullopt;
          const llvm::TypeSize ts = DL.getTypeAllocSize(curTy);
          if (ts.isScalable())
            return std::nullopt;
          gepOff = gepOff.add(
              querySignedIndex(idxVal).mulNonNegConst(ts.getFixedSize()));
          continue;
        }
        if (auto *ST = llvm::dyn_cast<llvm::StructType>(curTy)) {
          auto *CI = llvm::dyn_cast<llvm::ConstantInt>(idxVal);
          if (!CI || !ST->isSized())
            return std::nullopt;
          const unsigned fieldIdx = static_cast<unsigned>(CI->getZExtValue());
          if (fieldIdx >= ST->getNumElements())
            return std::nullopt;
          gepOff = gepOff.add(Bounds128::point(
              DL.getStructLayout(ST)->getElementOffset(fieldIdx)));
          curTy = ST->getElementType(fieldIdx);
        } else if (auto *AT = llvm::dyn_cast<llvm::ArrayType>(curTy)) {
          curTy = AT->getElementType();
          if (!curTy || !curTy->isSized())
            return std::nullopt;
          const llvm::TypeSize ts = DL.getTypeAllocSize(curTy);
          if (ts.isScalable())
            return std::nullopt;
          gepOff = gepOff.add(
              querySignedIndex(idxVal).mulNonNegConst(ts.getFixedSize()));
        } else if (auto *VT = llvm::dyn_cast<llvm::VectorType>(curTy)) {
          curTy = VT->getElementType();
          if (!curTy || !curTy->isSized())
            return std::nullopt;
          const llvm::TypeSize ts = DL.getTypeAllocSize(curTy);
          if (ts.isScalable())
            return std::nullopt;
          gepOff = gepOff.add(
              querySignedIndex(idxVal).mulNonNegConst(ts.getFixedSize()));
        } else {
          return std::nullopt;
        }
      }
      totalOffset = gepOff.add(totalOffset);
      const auto indexMin =
          llvm::APInt::getSignedMinValue(indexWidth).getSExtValue();
      const auto indexMax =
          llvm::APInt::getSignedMaxValue(indexWidth).getSExtValue();
      if (!gepOff.lo || !gepOff.hi || *gepOff.lo < indexMin ||
          *gepOff.hi > indexMax || !totalOffset.lo || !totalOffset.hi ||
          *totalOffset.lo < indexMin || *totalOffset.hi > indexMax)
        return std::nullopt;
      cur = GEP->getPointerOperand();
      continue;
    }
    break;
  }

  StaticObjectIntervalTarget target;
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
      target.hasExactSize = true;
      target.objSizeBytes =
          Bounds128::point(static_cast<__int128>(n) * elemBytes);
      return target;
    }
    Interval cntIv = stepper.queryInterval(cntVal);
    if (!cntIv.isBottom() && cntIv.lo && *cntIv.lo >= 0) {
      target.hasExactSize = true;
      target.objSizeBytes =
          Bounds128::fromInterval(cntIv).mulNonNegConst(elemBytes);
      return target;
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
          target.objSizeBytes = Bounds128::point(ts.getFixedSize());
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
    if (const llvm::Function *callee = symabs_ai::getDirectCalledFunction(*CB)) {
      if (callee->isDeclaration()) {
        llvm::StringRef cname = callee->getName();
        const llvm::Value *szVal = nullptr;
        if ((cname == "malloc" || cname == "xmalloc" || cname == "xzalloc") &&
            CB->arg_size() >= 1)
          szVal = CB->getArgOperand(0);
        else if ((cname == "aligned_alloc" || cname == "memalign" ||
                  cname == "realloc" || cname == "xrealloc" ||
                  cname == "reallocf") &&
                 CB->arg_size() >= 2)
          szVal = CB->getArgOperand(1);
        auto nonNegBoundsForValue =
            [&](const llvm::Value *v) -> std::optional<Bounds128> {
          if (!v || !v->getType()->isIntegerTy() ||
              v->getType()->getIntegerBitWidth() > 64) {
            return std::nullopt;
          }
          if (const auto *CI = llvm::dyn_cast<llvm::ConstantInt>(v)) {
            return Bounds128::point(static_cast<__int128>(CI->getZExtValue()));
          }
          const unsigned bw = v->getType()->getIntegerBitWidth();
          const Interval iv = stepper.queryInterval(v);
          if (iv.isBottom() || !iv.lo || *iv.lo < 0)
            return std::nullopt;
          if (bw < 64) {
            const int64_t maxS =
                static_cast<int64_t>((uint64_t{1} << (bw - 1)) - 1);
            if (!iv.hi || *iv.hi > maxS)
              return std::nullopt;
          }
          return Bounds128::fromInterval(iv);
        };
        if (szVal) {
          if (auto b = nonNegBoundsForValue(szVal)) {
            target.hasExactSize = true;
            target.objSizeBytes = *b;
            return target;
          }
        } else if ((cname == "calloc" || cname == "xcalloc") &&
                   CB->arg_size() >= 2) {
          if (const auto *CI1 =
                  llvm::dyn_cast<llvm::ConstantInt>(CB->getArgOperand(1))) {
            if (CI1->getBitWidth() <= 64 && CI1->getZExtValue() <= 65536) {
              if (auto b0 = nonNegBoundsForValue(CB->getArgOperand(0))) {
                target.hasExactSize = true;
                target.objSizeBytes = b0->mulNonNegConst(CI1->getZExtValue());
                return target;
              }
            }
          }
        } else if (cname == "reallocarray" && CB->arg_size() >= 3) {
          if (const auto *CI2 =
                  llvm::dyn_cast<llvm::ConstantInt>(CB->getArgOperand(2))) {
            if (CI2->getBitWidth() <= 64 && CI2->getZExtValue() <= 65536) {
              if (auto b1 = nonNegBoundsForValue(CB->getArgOperand(1))) {
                target.hasExactSize = true;
                target.objSizeBytes = b1->mulNonNegConst(CI2->getZExtValue());
                return target;
              }
            }
          }
        }
      }
    }
  }

  return std::nullopt;
}

} // namespace

namespace lotus {
namespace plasma {
namespace detail {

void checkBlockNativeErased(const llvm::Module &M, const llvm::Function &F,
                            llvm::BasicBlock *bb,
                            INativeBlockStateStepper &stepper,
                            llvm::ArrayRef<PropertyKind> properties,
                            bool interprocedural, PropertyCheckReport &report,
                            const NativeCheckContext &ctx,
                            const symabs_ai::HeapRegionOracle *oracle) {
  if (!bb || properties.empty())
    return;

  const llvm::DataLayout &DL = M.getDataLayout();
  const bool wantAssert = wantsProp(properties, PropertyKind::Assertion);
  const bool wantDivZero = wantsProp(properties, PropertyKind::DivisionByZero);
  const bool wantShift = wantsProp(properties, PropertyKind::ShiftOutOfBounds);
  const bool wantOverflow =
      wantsProp(properties, PropertyKind::SignedIntOverflow);
  const bool wantNull = wantsProp(properties, PropertyKind::NullDereference);
  const bool wantBof = wantsProp(properties, PropertyKind::BufferOverflow);
  const bool wantUaf = wantsProp(properties, PropertyKind::UseAfterFree);
  const bool wantDoubleFree = wantsProp(properties, PropertyKind::DoubleFree);
  const bool wantUninit =
      wantsProp(properties, PropertyKind::UninitializedRead);
  const bool wantAlign = wantsProp(properties, PropertyKind::PointerAlignment);
  const bool wantPtrCompare =
      wantsProp(properties, PropertyKind::PointerCompare);
  const bool wantUnsignedOverflow =
      wantsProp(properties, PropertyKind::UnsignedIntOverflow);

  const bool blockMustReachable = ctx.isMustReachable(bb);
  const symabs_ai::MemorySafetyState *memoryState = ctx.memoryStateFor(&F, bb);
  symabs_ai::MemorySafetyState currentMemory =
      memoryState ? *memoryState : symabs_ai::MemorySafetyState(false);

  const LifetimeDomain *lifetimeDomain = ctx.lifetimeDomain();
  const bool useLifetimeDomain = lifetimeDomain != nullptr;
  ICallSummarizer<LifetimeState> *lifetimeCallSum =
      ctx.lifetimeCallSummarizer();
  LifetimeState curLifetime = useLifetimeDomain ? ctx.lifetimeEntryStateFor(bb)
                                                : LifetimeState::top();

  const UninitializedDomain *uninitDomain = ctx.uninitDomain();
  const bool useUninitDomain = uninitDomain != nullptr;
  ICallSummarizer<UninitializedState> *uninitCallSum =
      ctx.uninitCallSummarizer();
  UninitializedState curUninit = useUninitDomain ? ctx.uninitEntryStateFor(bb)
                                                 : UninitializedState::top();

  auto emitRemainingUnreachable = [&](llvm::BasicBlock::iterator startIt) {
    for (auto it = startIt, end = bb->end(); it != end; ++it) {
      const llvm::Instruction &I = *it;
      if (llvm::isa<llvm::PHINode>(&I))
        continue;
      if (wantAssert) {
        if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
          if (const llvm::Function *callee = getDirectCalledFunction(*CB)) {
            if ((isPredicateAssertName(callee->getName()) &&
                 CB->arg_size() >= 1) ||
                isErrorTrapCall(*CB)) {
              report.addFinding({PropertyKind::Assertion,
                                 PropertyVerdict::Unreachable, &F, bb, &I,
                                 callee->getName().str()});
            }
          }
        }
      }
      if (wantDivZero && (I.getOpcode() == llvm::Instruction::SDiv ||
                          I.getOpcode() == llvm::Instruction::UDiv ||
                          I.getOpcode() == llvm::Instruction::SRem ||
                          I.getOpcode() == llvm::Instruction::URem)) {
        report.addFinding({PropertyKind::DivisionByZero,
                           PropertyVerdict::Unreachable, &F, bb, &I,
                           I.getOpcodeName()});
      }
      if (wantShift && (I.getOpcode() == llvm::Instruction::Shl ||
                        I.getOpcode() == llvm::Instruction::LShr ||
                        I.getOpcode() == llvm::Instruction::AShr)) {
        report.addFinding({PropertyKind::ShiftOutOfBounds,
                           PropertyVerdict::Unreachable, &F, bb, &I,
                           I.getOpcodeName()});
      }
      if (wantOverflow && symabs_ai::isSignedOverflowSite(I))
        report.addFinding({PropertyKind::SignedIntOverflow,
                           PropertyVerdict::Unreachable, &F, bb, &I,
                           I.getOpcodeName()});
      if (wantUnsignedOverflow && symabs_ai::isUnsignedOverflowSite(I))
        report.addFinding({PropertyKind::UnsignedIntOverflow,
                           PropertyVerdict::Unreachable, &F, bb, &I,
                           I.getOpcodeName()});
      if (wantPtrCompare) {
        if (const auto *IC = llvm::dyn_cast<llvm::ICmpInst>(&I)) {
          if (IC->getOperand(0)->getType()->isPointerTy() && IC->isRelational())
            report.addFinding({PropertyKind::PointerCompare,
                               PropertyVerdict::Unreachable, &F, bb, &I,
                               "ordered pointer comparison"});
        } else if (const auto *BO = llvm::dyn_cast<llvm::BinaryOperator>(&I)) {
          if (BO->getOpcode() == llvm::Instruction::Sub &&
              llvm::isa<llvm::PtrToIntInst>(BO->getOperand(0)) &&
              llvm::isa<llvm::PtrToIntInst>(BO->getOperand(1)))
            report.addFinding({PropertyKind::PointerCompare,
                               PropertyVerdict::Unreachable, &F, bb, &I,
                               "pointer subtraction"});
        }
      }
      if (wantUaf || wantUninit || wantAlign) {
        const bool readSite = llvm::isa<llvm::LoadInst>(&I) ||
                              llvm::isa<llvm::AtomicRMWInst>(&I) ||
                              llvm::isa<llvm::AtomicCmpXchgInst>(&I) ||
                              llvm::isa<llvm::MemTransferInst>(&I);
        const bool writeSite = llvm::isa<llvm::StoreInst>(&I) ||
                               llvm::isa<llvm::MemSetInst>(&I);
        const bool uafSite = readSite || writeSite;
        if (uafSite) {
          if (wantUaf)
            report.addFinding({PropertyKind::UseAfterFree,
                               PropertyVerdict::Unreachable, &F, bb, &I,
                               "memory access"});
          if (wantUninit && readSite)
            report.addFinding({PropertyKind::UninitializedRead,
                               PropertyVerdict::Unreachable, &F, bb, &I,
                               "memory access"});
          if (wantAlign)
            report.addFinding({PropertyKind::PointerAlignment,
                               PropertyVerdict::Unreachable, &F, bb, &I,
                               "memory access"});
        }
      }
      auto emitMem = [&](const char *role) {
        if (wantNull)
          report.addFinding({PropertyKind::NullDereference,
                             PropertyVerdict::Unreachable, &F, bb, &I, role});
        if (wantBof)
          report.addFinding({PropertyKind::BufferOverflow,
                             PropertyVerdict::Unreachable, &F, bb, &I, role});
      };
      if (llvm::isa<llvm::LoadInst>(&I))
        emitMem("load");
      else if (llvm::isa<llvm::StoreInst>(&I))
        emitMem("store");
      else if (llvm::isa<llvm::AtomicRMWInst>(&I))
        emitMem("atomicrmw");
      else if (llvm::isa<llvm::AtomicCmpXchgInst>(&I))
        emitMem("cmpxchg");
      else if (const auto *MI = llvm::dyn_cast<llvm::AnyMemIntrinsic>(&I)) {
        emitMem("mem-dest");
        if (llvm::isa<llvm::MemTransferInst>(MI))
          emitMem("mem-src");
      } else if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
        switch (symabs_ai::classifyLibcMemoryOp(*CB)) {
        case symabs_ai::LibcMemoryOpKind::MemcpyLike:
          emitMem("mem-dest");
          emitMem("mem-src");
          break;
        case symabs_ai::LibcMemoryOpKind::Memset:
          emitMem("memset-dest");
          break;
        case symabs_ai::LibcMemoryOpKind::Strcpy:
        case symabs_ai::LibcMemoryOpKind::Strncpy:
        case symabs_ai::LibcMemoryOpKind::Strcat:
        case symabs_ai::LibcMemoryOpKind::Strncat:
        case symabs_ai::LibcMemoryOpKind::Strcmp:
        case symabs_ai::LibcMemoryOpKind::Strncmp:
          emitMem("str-arg0");
          emitMem("str-arg1");
          break;
        case symabs_ai::LibcMemoryOpKind::Strlen:
        case symabs_ai::LibcMemoryOpKind::Strnlen:
          emitMem("strlen");
          break;
        case symabs_ai::LibcMemoryOpKind::Strchr:
          emitMem("strchr");
          break;
        case symabs_ai::LibcMemoryOpKind::Memchr:
          emitMem("memchr");
          break;
        case symabs_ai::LibcMemoryOpKind::Strstr:
          emitMem("strstr-haystack");
          emitMem("strstr-needle");
          break;
        case symabs_ai::LibcMemoryOpKind::Fgets:
          emitMem("fgets-buf");
          if (wantNull)
            report.addFinding({PropertyKind::NullDereference,
                               PropertyVerdict::Unreachable, &F, bb, &I,
                               "fgets-stream"});
          break;
        case symabs_ai::LibcMemoryOpKind::Fread:
          emitMem("fread-buf");
          if (wantNull)
            report.addFinding({PropertyKind::NullDereference,
                               PropertyVerdict::Unreachable, &F, bb, &I,
                               "fread-stream"});
          break;
        case symabs_ai::LibcMemoryOpKind::ReadFd:
          emitMem("read-buf");
          break;
        case symabs_ai::LibcMemoryOpKind::Snprintf:
          emitMem("snprintf-dst");
          break;
        case symabs_ai::LibcMemoryOpKind::Atoi:
          emitMem("atoi");
          break;
        case symabs_ai::LibcMemoryOpKind::Free:
          if (wantBof)
            report.addFinding({PropertyKind::BufferOverflow,
                               PropertyVerdict::Unreachable, &F, bb, &I,
                               "free"});
          if (wantDoubleFree)
            report.addFinding({PropertyKind::DoubleFree,
                               PropertyVerdict::Unreachable, &F, bb, &I,
                               "free"});
          break;
        case symabs_ai::LibcMemoryOpKind::Realloc:
          break;
        case symabs_ai::LibcMemoryOpKind::None:
          if (wantNull && !CB->isInlineAsm() && CB->getCalledOperand() &&
              !getDirectCalledFunction(*CB)) {
            report.addFinding({PropertyKind::NullDereference,
                               PropertyVerdict::Unreachable, &F, bb, &I,
                               "indirect-call"});
          }
          break;
        }
      }
    }
  };

  if (stepper.isBottom()) {
    emitRemainingUnreachable(bb->begin());
    return;
  }

  bool stillMustReachable = blockMustReachable;
  auto finalizeVerdict = [&](PropertyVerdict v) -> PropertyVerdict {
    if (v == PropertyVerdict::Error && !stillMustReachable)
      return PropertyVerdict::Warning;
    return v;
  };
  auto recordFinding = [&](PropertyKind kind, PropertyVerdict rawVerdict,
                           const llvm::Instruction &I, std::string detail) {
    report.addFinding({kind, finalizeVerdict(rawVerdict), &F, bb, &I,
                       std::move(detail)});
  };

  auto memoryLifetimeVerdict = [&](const llvm::Instruction &I,
                                   const llvm::Value *ptr) {
    // Like is_unfreed_or_null, this property asks only whether storage was
    // released. NullDereference remains a separate check on the same access.
    if (llvm::isa<llvm::ConstantPointerNull>(ptr) ||
        stepper.queryZeroFact(ptr) == NonZeroFact::Zero)
      return PropertyVerdict::Safe;
    if (useLifetimeDomain) {
      if (curLifetime.isBottom())
        return PropertyVerdict::Unreachable;
      const LifetimeValue lv =
          LifetimeDomain::queryPointerLifetime(curLifetime, ptr, oracle);
      if (lv.isDefinitelyDeallocated())
        return PropertyVerdict::Error;
      if (lv.isDefinitelyAllocated())
        return PropertyVerdict::Safe;
      if (memoryState) {
        const auto life =
            currentMemory.queryPointerLifetime(F, &I, ptr, oracle);
        if (life == symabs_ai::RegionLifetime::Freed ||
            life == symabs_ai::RegionLifetime::DeadStack)
          return PropertyVerdict::Error;
      }
      return PropertyVerdict::Warning;
    }
    const auto life = currentMemory.queryPointerLifetime(F, &I, ptr, oracle);
    if (life == symabs_ai::RegionLifetime::Freed ||
        life == symabs_ai::RegionLifetime::DeadStack)
      return PropertyVerdict::Error;
    if (life == symabs_ai::RegionLifetime::MayInvalid ||
        life == symabs_ai::RegionLifetime::Unknown)
      return PropertyVerdict::Warning;
    return PropertyVerdict::Safe;
  };
  auto memoryInitVerdict = [&](const llvm::Instruction &I,
                               const llvm::Value *ptr, uint64_t bytes,
                               llvm::Type *ty) {
    if (useUninitDomain) {
      if (curUninit.isBottom())
        return PropertyVerdict::Unreachable;
      const UninitializedValue ptrVal =
          UninitializedDomain::queryValue(curUninit, ptr);
      if (ptrVal.isDefinitelyUninitialized())
        return PropertyVerdict::Error;

      UninitializedValue uv = UninitializedValue::top();
      if (const auto *LI = llvm::dyn_cast<llvm::LoadInst>(&I)) {
        uv = UninitializedDomain::queryLoadInit(curUninit, *LI, oracle, DL);
      } else if (oracle && ptr) {
        const symabs_ai::ResolvedAccess ra =
            oracle->resolveAccess(F, &I, ptr, bytes, ty);
        if (ra.kind == symabs_ai::AccessResolutionKind::ExactTargets &&
            !ra.targets.empty()) {
          bool first = true;
          for (const symabs_ai::RegionKey &rk : ra.targets) {
            UninitializedValue rv =
                (rk.offset >= 0 && bytes > 0)
                    ? curUninit.memory().queryRange(rk.regionId, rk.offset,
                                                    bytes)
                    : curUninit.memory().queryWholeRegion(rk.regionId);
            if (rv.isTop()) {
              if (const symabs_ai::RegionMeta *meta =
                      oracle->getRegionMeta(rk.regionId)) {
                const auto *GV = llvm::dyn_cast_or_null<llvm::GlobalVariable>(
                    meta->canonicalAlloc);
                if (meta->isGlobal && GV && GV->isConstant() &&
                    GV->hasInitializer() &&
                    !llvm::isa<llvm::UndefValue>(GV->getInitializer()) &&
                    !llvm::isa<llvm::PoisonValue>(GV->getInitializer())) {
                  rv = UninitializedValue::initialized();
                }
              }
            }
            uv = first ? rv : uv.join(rv);
            first = false;
            if (uv.isTop())
              break;
          }
        }
      }
      if (uv.isDefinitelyUninitialized())
        return PropertyVerdict::Error;
      if (uv.isDefinitelyInitialized())
        return PropertyVerdict::Safe;
      if (memoryState) {
        const auto init =
            currentMemory.queryPointerInit(F, &I, ptr, bytes, ty, oracle, DL);
        if (init == symabs_ai::InitState::MustUninit)
          return PropertyVerdict::Error;
      }
      return PropertyVerdict::Warning;
    }
    const auto init =
        currentMemory.queryPointerInit(F, &I, ptr, bytes, ty, oracle, DL);
    if (init == symabs_ai::InitState::MustUninit)
      return PropertyVerdict::Error;
    if (init == symabs_ai::InitState::MayUninit ||
        init == symabs_ai::InitState::Unknown)
      return PropertyVerdict::Warning;
    return PropertyVerdict::Safe;
  };
  auto nativePointerRoot = [&](const llvm::Value *ptr) {
    const llvm::Value *curPtr = ptr;
    std::unordered_set<const llvm::Value *> seen;
    while (curPtr && seen.insert(curPtr).second) {
      if (const auto *BC = llvm::dyn_cast<llvm::BitCastOperator>(curPtr)) {
        curPtr = BC->getOperand(0);
        continue;
      }
      if (const auto *ASC =
              llvm::dyn_cast<llvm::AddrSpaceCastOperator>(curPtr)) {
        curPtr = ASC->getOperand(0);
        continue;
      }
      if (const auto *GEP = llvm::dyn_cast<llvm::GEPOperator>(curPtr)) {
        curPtr = GEP->getPointerOperand();
        continue;
      }
      return curPtr;
    }
    return static_cast<const llvm::Value *>(nullptr);
  };
  auto nativeSameBacking = [&](const llvm::Value *a,
                               const llvm::Value *b) -> std::optional<bool> {
    const llvm::Value *ra = nativePointerRoot(a);
    const llvm::Value *rb = nativePointerRoot(b);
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
    return knownA && knownB ? std::optional<bool>(false) : std::nullopt;
  };
  auto memoryRecord = [&](PropertyKind kind, PropertyVerdict verdict,
                          const llvm::Instruction &I, llvm::StringRef role) {
    recordFinding(kind, verdict, I, role.str());
  };

  auto isPointerDerivedFromNull = [&](const llvm::Value *ptr) -> bool {
    const llvm::Value *p = ptr;
    std::unordered_set<const llvm::Value *> seen;
    while (p && seen.insert(p).second) {
      if (stepper.queryZeroFact(p) == NonZeroFact::Zero ||
          stepper.queryPointer(p, oracle).isDefinitelyNull()) {
        return true;
      }
      if (const auto *BC = llvm::dyn_cast<llvm::BitCastOperator>(p)) {
        p = BC->getOperand(0);
        continue;
      }
      if (const auto *ASC = llvm::dyn_cast<llvm::AddrSpaceCastOperator>(p)) {
        if (ASC->getSrcAddressSpace() == 0 && ASC->getDestAddressSpace() == 0) {
          p = ASC->getOperand(0);
          continue;
        }
        break;
      }
      if (const auto *GEP = llvm::dyn_cast<llvm::GEPOperator>(p)) {
        p = GEP->getPointerOperand();
        continue;
      }
      break;
    }
    return false;
  };

  auto checkDerefNull = [&](const llvm::Instruction &I, const llvm::Value *ptr,
                            const char *role, const llvm::Value *memLenVal) {
    if (!wantNull || !ptr)
      return;
    if (memLenVal) {
      if (const auto *CI = llvm::dyn_cast<llvm::ConstantInt>(memLenVal)) {
        if (CI->isZero()) {
          report.addFinding({PropertyKind::NullDereference,
                             PropertyVerdict::Safe, &F, bb, &I,
                             std::string(role) + " (0 bytes)"});
          return;
        }
      }
    }
    if (const auto *PT = llvm::dyn_cast<llvm::PointerType>(ptr->getType())) {
      if (PT->getAddressSpace() != 0) {
        report.addFinding({PropertyKind::NullDereference,
                           PropertyVerdict::Warning, &F, bb, &I,
                           std::string(role) + " (non-zero addrspace)"});
        return;
      }
    }
    if (isPointerDerivedFromNull(ptr)) {
      recordFinding(PropertyKind::NullDereference, PropertyVerdict::Error, I,
                    role);
      return;
    }
    const PointerAbstractValue pv = stepper.queryPointer(ptr, oracle);
    if (hasGuaranteedNonNullBase(ptr) ||
        stepper.queryZeroFact(ptr) == NonZeroFact::NonZero ||
        pv.isDefinitelyNonNull()) {
      report.addFinding({PropertyKind::NullDereference, PropertyVerdict::Safe,
                         &F, bb, &I, role});
      return;
    }
    if (oracle) {
      const symabs_ai::PointerObjectFacts facts =
          oracle->getPointerObjectFacts(F, ptr);
      if (facts.knownValidObject && !facts.mayBeNull) {
        report.addFinding({PropertyKind::NullDereference, PropertyVerdict::Safe,
                           &F, bb, &I,
                           std::string(role) + " (oracle non-null)"});
        return;
      }
    }
    report.addFinding({PropertyKind::NullDereference, PropertyVerdict::Warning,
                       &F, bb, &I, role});
  };

  auto checkDerefBounds = [&](const llvm::Instruction &I,
                              const llvm::Value *ptr, uint64_t fixedBytes,
                              const llvm::Value *dynLenVal, const char *role) {
    if (!wantBof || !ptr)
      return;
    Bounds128 accessBytes = Bounds128::point(fixedBytes);
    if (dynLenVal) {
      if (const auto *CI = llvm::dyn_cast<llvm::ConstantInt>(dynLenVal)) {
        if (CI->isZero()) {
          report.addFinding({PropertyKind::BufferOverflow,
                             PropertyVerdict::Safe, &F, bb, &I,
                             std::string(role) + " (0 bytes)"});
          return;
        }
        if (CI->getBitWidth() <= 64) {
          accessBytes = Bounds128::point(CI->getZExtValue());
        } else {
          accessBytes = Bounds128{false, std::nullopt, std::nullopt};
        }
      } else {
        const Interval lenIv = stepper.queryInterval(dynLenVal);
        if (lenIv.isBottom()) {
          report.addFinding({PropertyKind::BufferOverflow,
                             PropertyVerdict::Unreachable, &F, bb, &I, role});
          return;
        }
        if (lenIv.isPoint() && lenIv.lo && *lenIv.lo == 0) {
          report.addFinding({PropertyKind::BufferOverflow,
                             PropertyVerdict::Safe, &F, bb, &I,
                             std::string(role) + " (0 bytes)"});
          return;
        }
        if (lenIv.lo && *lenIv.lo >= 0) {
          accessBytes = Bounds128::fromInterval(lenIv);
        } else {
          accessBytes = Bounds128{false, 0, std::nullopt};
        }
      }
    } else if (fixedBytes == 0) {
      report.addFinding({PropertyKind::BufferOverflow, PropertyVerdict::Safe,
                         &F, bb, &I, role});
      return;
    }

    auto targetOpt = resolveStaticTargetInterval(stepper, ptr, DL);
    const PointerAbstractValue ptrPv = stepper.queryPointer(ptr, oracle);
    const Interval ptrRem = stepper.queryPtrRemainingBytes(ptr, oracle);
    const bool nonEmptyAccess = !accessBytes.lo || *accessBytes.lo > 0;
    // Do not overwrite definite failures. Only refine a check whose
    // independent size and offset intervals did not suffice.
    auto unresolved = [&](const char *reason = "") {
      const bool proved = ctx.impl && !ptrPv.isDefinitelyNull() &&
                          ctx.referenceBounds().provesInBounds(
                              I, ptr, fixedBytes, dynLenVal, stepper,
                              ctx.icfgEntries);
      recordFinding(PropertyKind::BufferOverflow,
                    proved ? PropertyVerdict::Safe : PropertyVerdict::Warning,
                    I, std::string(role) +
                           (proved ? " (relational reference bounds)" : reason));
    };
    auto tryPointerDomainBounds = [&]() -> std::optional<PropertyVerdict> {
      if (ptrPv.isBottom() || ptrPv.isDefinitelyNull())
        return std::nullopt;
      if (ptrPv.offset.lo && *ptrPv.offset.lo >= 0 && !ptrRem.isBottom() &&
          ptrRem.lo && accessBytes.hi &&
          *accessBytes.hi <= static_cast<__int128>(*ptrRem.lo)) {
        return PropertyVerdict::Safe;
      }
      if (nonEmptyAccess && (!ptrPv.regionIds.empty() || !ptrPv.mayBeNull) &&
          ((ptrPv.offset.hi && *ptrPv.offset.hi < 0) ||
           (!ptrRem.isBottom() && ptrRem.hi && accessBytes.lo &&
            static_cast<__int128>(*ptrRem.hi) < *accessBytes.lo))) {
        return PropertyVerdict::Error;
      }
      return std::nullopt;
    };

    if (!targetOpt) {
      if (auto domVerdict = tryPointerDomainBounds()) {
        if (*domVerdict == PropertyVerdict::Error) {
          recordFinding(PropertyKind::BufferOverflow, PropertyVerdict::Error, I,
                        role);
        } else {
          report.addFinding({PropertyKind::BufferOverflow, *domVerdict, &F, bb,
                             &I, std::string(role) + " (ptr-domain bounds)"});
        }
        return;
      }
      if (oracle) {
        const symabs_ai::PointerObjectFacts facts =
            oracle->getPointerObjectFacts(F, ptr);
        const Bounds128 &accessEnd = accessBytes;
        if (facts.exactRemainingBytes.has_value()) {
          const __int128 rem =
              static_cast<__int128>(*facts.exactRemainingBytes);
          if (accessEnd.hi && *accessEnd.hi <= rem) {
            report.addFinding(
                {PropertyKind::BufferOverflow, PropertyVerdict::Safe, &F, bb,
                 &I, std::string(role) + " (oracle bounds)"});
            return;
          }
          if (nonEmptyAccess && accessEnd.lo && *accessEnd.lo > rem) {
            recordFinding(PropertyKind::BufferOverflow, PropertyVerdict::Error,
                          I, role);
            return;
          }
          unresolved();
          return;
        }
        if (facts.minRemainingBytes.has_value()) {
          const __int128 rem = static_cast<__int128>(*facts.minRemainingBytes);
          if (accessEnd.hi && *accessEnd.hi <= rem) {
            report.addFinding(
                {PropertyKind::BufferOverflow, PropertyVerdict::Safe, &F, bb,
                 &I, std::string(role) + " (oracle min-bounds)"});
            return;
          }
          unresolved();
          return;
        }
      }
      unresolved(" (unknown object size)");
      return;
    }

    const Bounds128 &off = targetOpt->offsetBytes;
    const Bounds128 accessEnd = off.add(accessBytes);

    if (targetOpt->hasExactSize) {
      const Bounds128 &sz = targetOpt->objSizeBytes;
      if (off.lo && *off.lo >= 0 && accessEnd.hi && sz.lo &&
          *accessEnd.hi <= *sz.lo) {
        report.addFinding({PropertyKind::BufferOverflow, PropertyVerdict::Safe,
                           &F, bb, &I, role});
        return;
      }
      if (nonEmptyAccess &&
          ((off.hi && *off.hi < 0) ||
           (accessEnd.lo && sz.hi && *accessEnd.lo > *sz.hi))) {
        recordFinding(PropertyKind::BufferOverflow, PropertyVerdict::Error, I,
                      role);
        return;
      }
      if (auto domVerdict = tryPointerDomainBounds()) {
        if (*domVerdict == PropertyVerdict::Error) {
          recordFinding(PropertyKind::BufferOverflow, PropertyVerdict::Error, I,
                        role);
        } else {
          report.addFinding({PropertyKind::BufferOverflow, *domVerdict, &F, bb,
                             &I, std::string(role) + " (ptr-domain bounds)"});
        }
        return;
      }
      unresolved();
      return;
    }

    if (targetOpt->hasLowerSize) {
      if (off.lo && *off.lo >= 0 && accessEnd.hi &&
          *accessEnd.hi <= static_cast<__int128>(targetOpt->lowerSizeBytes)) {
        report.addFinding({PropertyKind::BufferOverflow, PropertyVerdict::Safe,
                           &F, bb, &I, role});
        return;
      }
      if (auto domVerdict = tryPointerDomainBounds()) {
        if (*domVerdict == PropertyVerdict::Error) {
          recordFinding(PropertyKind::BufferOverflow, PropertyVerdict::Error, I,
                        role);
        } else {
          report.addFinding({PropertyKind::BufferOverflow, *domVerdict, &F, bb,
                             &I, std::string(role) + " (ptr-domain bounds)"});
        }
        return;
      }
      unresolved();
      return;
    }

    if (auto domVerdict = tryPointerDomainBounds()) {
      if (*domVerdict == PropertyVerdict::Error) {
        recordFinding(PropertyKind::BufferOverflow, PropertyVerdict::Error, I,
                      role);
      } else {
        report.addFinding({PropertyKind::BufferOverflow, *domVerdict, &F, bb,
                           &I, std::string(role) + " (ptr-domain bounds)"});
      }
      return;
    }
    unresolved();
  };

  for (auto it = bb->begin(), end = bb->end(); it != end; ++it) {
    llvm::Instruction &I = *it;
    if (llvm::isa<llvm::PHINode>(&I))
      continue;

    if (stepper.isBottom()) {
      emitRemainingUnreachable(it);
      return;
    }

    bool forceRemainingUnreachable = false;

    // 1. Assertion checking & assumption calls
    if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
      if (const llvm::Function *callee = getDirectCalledFunction(*CB)) {
        llvm::StringRef cname = callee->getName();
        if (isPredicateAssertName(cname) && CB->arg_size() >= 1) {
          const llvm::Value *cond = CB->getArgOperand(0);
          if (wantAssert) {
            PropertyVerdict v = PropertyVerdict::Warning;
            std::string detail = cname.str();
            if (!cond->getType()->isIntegerTy() ||
                cond->getType()->getIntegerBitWidth() > 64) {
              v = PropertyVerdict::Warning;
            } else if (stepper.isDefinitelyNonZeroInt(
                           cond, cond->getType()->getIntegerBitWidth())) {
              v = PropertyVerdict::Safe;
            } else if (stepper.isDefinitelyZeroInt(cond)) {
              v = PropertyVerdict::Error;
            }
            if (v == PropertyVerdict::Warning &&
                stepper.tryRefuteBackward(F, bb, I, PropertyKind::Assertion)) {
              v = PropertyVerdict::Safe;
              detail += " (refuted by backward refinement)";
            }
            recordFinding(PropertyKind::Assertion, v, I, std::move(detail));
            if (v == PropertyVerdict::Error)
              forceRemainingUnreachable = true;
          }
          if (!forceRemainingUnreachable) {
            stepper.assumeCondition(cond, true);
            if (useLifetimeDomain)
              curLifetime =
                  lifetimeDomain->assumeCondition(curLifetime, cond, true);
          }
        } else if (isErrorTrapCall(*CB)) {
          if (wantAssert) {
            recordFinding(PropertyKind::Assertion, PropertyVerdict::Error, I,
                          cname.str());
          }
          forceRemainingUnreachable = true;
        } else if ((cname == "llvm.assume" || cname == "__VERIFIER_assume" ||
                    cname == "__CPROVER_assume") &&
                   CB->arg_size() >= 1) {
          const llvm::Value *cond = CB->getArgOperand(0);
          stepper.assumeCondition(cond, true);
          if (useLifetimeDomain)
            curLifetime =
                lifetimeDomain->assumeCondition(curLifetime, cond, true);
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
      const llvm::Value *divisor = I.getOperand(1);
      PropertyVerdict v = PropertyVerdict::Warning;
      std::string detail = I.getOpcodeName();
      if (divisor->getType()->isIntegerTy() &&
          divisor->getType()->getIntegerBitWidth() <= 64) {
        const unsigned bw = divisor->getType()->getIntegerBitWidth();
        if (stepper.isDefinitelyNonZeroInt(divisor, bw)) {
          v = PropertyVerdict::Safe;
        } else if (stepper.isDefinitelyZeroInt(divisor)) {
          v = PropertyVerdict::Error;
        }
      }
      if (v == PropertyVerdict::Warning &&
          stepper.tryRefuteBackward(F, bb, I, PropertyKind::DivisionByZero)) {
        v = PropertyVerdict::Safe;
        detail += " (refuted by backward refinement)";
      }
      recordFinding(PropertyKind::DivisionByZero, v, I, std::move(detail));
    }

    // 3. ShiftOutOfBounds
    if (wantShift && (I.getOpcode() == llvm::Instruction::Shl ||
                      I.getOpcode() == llvm::Instruction::LShr ||
                      I.getOpcode() == llvm::Instruction::AShr)) {
      const llvm::Value *amt = I.getOperand(1);
      PropertyVerdict v = PropertyVerdict::Warning;
      std::string detail = I.getOpcodeName();
      if (amt->getType()->isIntegerTy() &&
          amt->getType()->getIntegerBitWidth() >= 1 &&
          amt->getType()->getIntegerBitWidth() <= 64) {
        const unsigned bw = amt->getType()->getIntegerBitWidth();
        Interval iv = stepper.queryInterval(amt);
        if (iv.isTop() &&
            stepper.queryNonZeroDomainFact(amt) == NonZeroFact::NonZero &&
            bw == 1) {
          iv = Interval::point(1);
        }
        if (!iv.isBottom()) {
          if (iv.lo && iv.hi && *iv.lo >= 0 &&
              *iv.hi < static_cast<int64_t>(bw)) {
            v = PropertyVerdict::Safe;
          } else if ((iv.hi && *iv.hi < 0) ||
                     (iv.lo && *iv.lo >= static_cast<int64_t>(bw))) {
            v = PropertyVerdict::Error;
          }
        }
      }
      if (v == PropertyVerdict::Warning &&
          stepper.tryRefuteBackward(F, bb, I, PropertyKind::ShiftOutOfBounds)) {
        v = PropertyVerdict::Safe;
        detail += " (refuted by backward refinement)";
      }
      recordFinding(PropertyKind::ShiftOutOfBounds, v, I, std::move(detail));
    }

    // 4. SignedIntOverflow
    if (wantOverflow) {
      if (const auto *BO = llvm::dyn_cast<llvm::BinaryOperator>(&I)) {
        const unsigned op = BO->getOpcode();
        if (symabs_ai::isSignedOverflowSite(I)) {
          PropertyVerdict v = PropertyVerdict::Warning;
          if (op == llvm::Instruction::Shl) {
            v = checkShlOverflow(stepper, I,
                                 llvm::OverflowingBinaryOperator::NoSignedWrap);
          } else if (BO->getType()->isIntegerTy() &&
                     BO->getType()->getIntegerBitWidth() <= 64) {
            const unsigned bw = BO->getType()->getIntegerBitWidth();
            const __int128 minS = -(static_cast<__int128>(1) << (bw - 1));
            const __int128 maxS = (static_cast<__int128>(1) << (bw - 1)) - 1;
            auto signedInterval = [&](const llvm::Value *val) -> Bounds128 {
              Interval iv = stepper.queryInterval(val);
              if (bw == 1 && iv.isPoint() && iv.lo) {
                return Bounds128::point((*iv.lo & 1) ? __int128{-1}
                                                     : __int128{0});
              }
              return Bounds128::fromInterval(iv);
            };
            const Bounds128 L = signedInterval(BO->getOperand(0));
            const Bounds128 R = signedInterval(BO->getOperand(1));
            auto isZero = [](const Bounds128 &b) {
              return b.lo && b.hi && *b.lo == 0 && *b.hi == 0;
            };
            auto isOne = [](const Bounds128 &b) {
              return b.lo && b.hi && *b.lo == 1 && *b.hi == 1;
            };

            if (op == llvm::Instruction::Add) {
              if (isZero(L) || isZero(R)) {
                v = PropertyVerdict::Safe;
              } else if (L.lo && L.hi && R.lo && R.hi) {
                const __int128 sLo = *L.lo + *R.lo;
                const __int128 sHi = *L.hi + *R.hi;
                if (sLo >= minS && sHi <= maxS)
                  v = PropertyVerdict::Safe;
                else if (sHi < minS || sLo > maxS)
                  v = PropertyVerdict::Error;
              }
            } else if (op == llvm::Instruction::Sub) {
              if (isZero(R) || BO->getOperand(0) == BO->getOperand(1)) {
                v = PropertyVerdict::Safe;
              } else if (L.lo && L.hi && R.lo && R.hi) {
                const __int128 dLo = *L.lo - *R.hi;
                const __int128 dHi = *L.hi - *R.lo;
                if (dLo >= minS && dHi <= maxS)
                  v = PropertyVerdict::Safe;
                else if (dHi < minS || dLo > maxS)
                  v = PropertyVerdict::Error;
              }
            } else if (op == llvm::Instruction::Mul) {
              if (isZero(L) || isZero(R) || isOne(L) || isOne(R)) {
                v = PropertyVerdict::Safe;
              } else if (L.lo && L.hi && R.lo && R.hi) {
                const __int128 p00 = (*L.lo) * (*R.lo);
                const __int128 p01 = (*L.lo) * (*R.hi);
                const __int128 p10 = (*L.hi) * (*R.lo);
                const __int128 p11 = (*L.hi) * (*R.hi);
                const __int128 pLo = std::min({p00, p01, p10, p11});
                const __int128 pHi = std::max({p00, p01, p10, p11});
                if (pLo >= minS && pHi <= maxS)
                  v = PropertyVerdict::Safe;
                else if (pHi < minS || pLo > maxS)
                  v = PropertyVerdict::Error;
              }
            } else {
              // SDiv / SRem: UB iff lhs == minS && rhs == -1.
              const bool lhsGtMin = L.lo && *L.lo > minS;
              const bool rhsNotNegOne =
                  (R.hi && *R.hi < -1) || (R.lo && *R.lo > -1) ||
                  stepper.isDefinitelyZeroInt(BO->getOperand(1));
              if (lhsGtMin || rhsNotNegOne) {
                v = PropertyVerdict::Safe;
              } else if (L.lo && L.hi && *L.lo == minS && *L.hi == minS &&
                         R.lo && R.hi && *R.lo == -1 && *R.hi == -1) {
                v = PropertyVerdict::Error;
              }
            }
          }
          recordFinding(PropertyKind::SignedIntOverflow, v, I,
                        I.getOpcodeName());
        }
      }
    }

    if (wantUnsignedOverflow) {
      if (const auto *BO = llvm::dyn_cast<llvm::BinaryOperator>(&I)) {
        const unsigned op = BO->getOpcode();
        if (symabs_ai::isUnsignedOverflowSite(I)) {
          PropertyVerdict v = PropertyVerdict::Warning;
          if (op == llvm::Instruction::Shl) {
            v = checkShlOverflow(
                stepper, I, llvm::OverflowingBinaryOperator::NoUnsignedWrap);
          } else if (BO->getType()->isIntegerTy() &&
                     BO->getType()->getIntegerBitWidth() <= 64) {
            const unsigned bw = BO->getType()->getIntegerBitWidth();
            const __int128 maxU = (static_cast<__int128>(1) << bw) - 1;
            auto unsignedInterval = [&](const llvm::Value *val) {
              Interval iv = stepper.queryInterval(val);
              // Native Interval is signed. A negative endpoint may denote a
              // high unsigned bit-pattern, so it cannot be clamped to zero
              // without a wrapped-domain fact.
              if ((iv.lo && *iv.lo < 0) || (iv.hi && *iv.hi < 0))
                return Bounds128{};
              Bounds128 b = Bounds128::fromInterval(iv);
              if (b.hi && *b.hi > maxU)
                b.hi = maxU;
              return b;
            };
            const Bounds128 L = unsignedInterval(BO->getOperand(0));
            const Bounds128 R = unsignedInterval(BO->getOperand(1));
            if (L.lo && L.hi && R.lo && R.hi) {
              if (op == llvm::Instruction::Add) {
                const __int128 lo = *L.lo + *R.lo;
                const __int128 hi = *L.hi + *R.hi;
                if (hi <= maxU)
                  v = PropertyVerdict::Safe;
                else if (lo > maxU)
                  v = PropertyVerdict::Error;
              } else if (op == llvm::Instruction::Sub) {
                if (*L.lo >= *R.hi)
                  v = PropertyVerdict::Safe;
                else if (*L.hi < *R.lo)
                  v = PropertyVerdict::Error;
              } else {
                const __int128 lo = *L.lo * *R.lo;
                const __int128 hi = *L.hi * *R.hi;
                if (hi <= maxU)
                  v = PropertyVerdict::Safe;
                else if (lo > maxU)
                  v = PropertyVerdict::Error;
              }
            }
          }
          recordFinding(PropertyKind::UnsignedIntOverflow, v, I,
                        I.getOpcodeName());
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
                             PropertyVerdict::Warning, &F, bb, &I,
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
                             PropertyVerdict::Warning, &F, bb, &I,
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
                             PropertyVerdict::Warning, &F, bb, &I,
                             "atomicrmw"});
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
                             PropertyVerdict::Warning, &F, bb, &I, "cmpxchg"});
      }
    } else if (const auto *MI = llvm::dyn_cast<llvm::AnyMemIntrinsic>(&I)) {
      const llvm::Value *len = MI->getLength();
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
      const auto libKind = symabs_ai::classifyLibcMemoryOp(*CB);
      auto checkUnboundedCStringPtr = [&](const llvm::Value *ptr,
                                          const char *role) {
        if (!wantBof)
          return;
        auto targetOpt = resolveStaticTargetInterval(stepper, ptr, DL);
        if (targetOpt && targetOpt->hasExactSize) {
          const Bounds128 &off = targetOpt->offsetBytes;
          const Bounds128 &sz = targetOpt->objSizeBytes;
          const Bounds128 end1 = off.add(Bounds128::point(1));
          if ((off.hi && *off.hi < 0) ||
              (end1.lo && sz.hi && *end1.lo > *sz.hi)) {
            recordFinding(PropertyKind::BufferOverflow, PropertyVerdict::Error,
                          I, role);
            return;
          }
        }
        report.addFinding({PropertyKind::BufferOverflow,
                           PropertyVerdict::Warning, &F, bb, &I,
                           std::string(role) + " (unbounded c-string)"});
      };

      switch (libKind) {
      case symabs_ai::LibcMemoryOpKind::MemcpyLike: {
        const llvm::Value *dst = CB->getArgOperand(0);
        const llvm::Value *src = CB->getArgOperand(1);
        const llvm::Value *len = CB->getArgOperand(2);
        checkDerefNull(I, dst, "memcpy-dest", len);
        if (wantBof)
          checkDerefBounds(I, dst, 0, len, "memcpy-dest");
        checkDerefNull(I, src, "memcpy-src", len);
        if (wantBof)
          checkDerefBounds(I, src, 0, len, "memcpy-src");
        break;
      }
      case symabs_ai::LibcMemoryOpKind::Memset: {
        const llvm::Value *dst = CB->getArgOperand(0);
        const llvm::Value *len = CB->getArgOperand(2);
        checkDerefNull(I, dst, "memset-dest", len);
        if (wantBof)
          checkDerefBounds(I, dst, 0, len, "memset-dest");
        break;
      }
      case symabs_ai::LibcMemoryOpKind::Strcpy: {
        const llvm::Value *dst = CB->getArgOperand(0);
        const llvm::Value *src = CB->getArgOperand(1);
        checkDerefNull(I, dst, "strcpy-dest", nullptr);
        checkDerefNull(I, src, "strcpy-src", nullptr);
        if (wantBof) {
          if (auto srcBytes = symabs_ai::getConstantCStringBytes(src)) {
            checkDerefBounds(I, dst, *srcBytes, nullptr, "strcpy-dest");
            checkDerefBounds(I, src, *srcBytes, nullptr, "strcpy-src");
          } else {
            checkUnboundedCStringPtr(dst, "strcpy-dest");
            checkUnboundedCStringPtr(src, "strcpy-src");
          }
        }
        break;
      }
      case symabs_ai::LibcMemoryOpKind::Strncpy: {
        const llvm::Value *dst = CB->getArgOperand(0);
        const llvm::Value *src = CB->getArgOperand(1);
        const llvm::Value *len = CB->getArgOperand(2);
        checkDerefNull(I, dst, "strncpy-dest", len);
        checkDerefNull(I, src, "strncpy-src", len);
        if (wantBof) {
          checkDerefBounds(I, dst, 0, len, "strncpy-dest");
          if (auto srcBytes = symabs_ai::getConstantCStringBytes(src)) {
            checkDerefBounds(I, src, *srcBytes, nullptr, "strncpy-src");
          } else {
            checkUnboundedCStringPtr(src, "strncpy-src");
          }
        }
        break;
      }
      case symabs_ai::LibcMemoryOpKind::Strcat: {
        const llvm::Value *dst = CB->getArgOperand(0);
        const llvm::Value *src = CB->getArgOperand(1);
        checkDerefNull(I, dst, "strcat-dest", nullptr);
        checkDerefNull(I, src, "strcat-src", nullptr);
        if (wantBof) {
          checkUnboundedCStringPtr(dst, "strcat-dest");
          if (auto srcBytes = symabs_ai::getConstantCStringBytes(src))
            checkDerefBounds(I, src, *srcBytes, nullptr, "strcat-src");
          else
            checkUnboundedCStringPtr(src, "strcat-src");
        }
        break;
      }
      case symabs_ai::LibcMemoryOpKind::Strncat: {
        const llvm::Value *dst = CB->getArgOperand(0);
        const llvm::Value *src = CB->getArgOperand(1);
        const llvm::Value *len = CB->getArgOperand(2);
        checkDerefNull(I, dst, "strncat-dest", nullptr);
        checkDerefNull(I, src, "strncat-src", len);
        if (wantBof) {
          checkUnboundedCStringPtr(dst, "strncat-dest");
          if (auto srcBytes = symabs_ai::getConstantCStringBytes(src))
            checkDerefBounds(I, src, *srcBytes, nullptr, "strncat-src");
          else
            checkUnboundedCStringPtr(src, "strncat-src");
        }
        break;
      }
      case symabs_ai::LibcMemoryOpKind::Strlen: {
        const llvm::Value *s = CB->getArgOperand(0);
        checkDerefNull(I, s, "strlen", nullptr);
        if (wantBof) {
          if (auto sBytes = symabs_ai::getConstantCStringBytes(s))
            checkDerefBounds(I, s, *sBytes, nullptr, "strlen");
          else
            checkUnboundedCStringPtr(s, "strlen");
        }
        break;
      }
      case symabs_ai::LibcMemoryOpKind::Strnlen: {
        const llvm::Value *s = CB->getArgOperand(0);
        const llvm::Value *maxlen = CB->getArgOperand(1);
        checkDerefNull(I, s, "strnlen", maxlen);
        if (wantBof) {
          if (auto sBytes = symabs_ai::getConstantCStringBytes(s)) {
            if (const auto *CI = llvm::dyn_cast<llvm::ConstantInt>(maxlen);
                CI && CI->getBitWidth() <= 64) {
              checkDerefBounds(
                  I, s, std::min<uint64_t>(*sBytes, CI->getZExtValue()),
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
      case symabs_ai::LibcMemoryOpKind::Strchr: {
        const llvm::Value *s = CB->getArgOperand(0);
        checkDerefNull(I, s, "strchr", nullptr);
        if (wantBof) {
          if (auto sBytes = symabs_ai::getConstantCStringBytes(s))
            checkDerefBounds(I, s, *sBytes, nullptr, "strchr");
          else
            checkUnboundedCStringPtr(s, "strchr");
        }
        break;
      }
      case symabs_ai::LibcMemoryOpKind::Memchr: {
        const llvm::Value *s = CB->getArgOperand(0);
        const llvm::Value *len = CB->getArgOperand(2);
        checkDerefNull(I, s, "memchr", len);
        if (wantBof)
          checkDerefBounds(I, s, 0, len, "memchr");
        break;
      }
      case symabs_ai::LibcMemoryOpKind::Strstr: {
        const llvm::Value *h = CB->getArgOperand(0);
        const llvm::Value *n = CB->getArgOperand(1);
        checkDerefNull(I, h, "strstr-haystack", nullptr);
        checkDerefNull(I, n, "strstr-needle", nullptr);
        if (wantBof) {
          if (auto hb = symabs_ai::getConstantCStringBytes(h))
            checkDerefBounds(I, h, *hb, nullptr, "strstr-haystack");
          else
            checkUnboundedCStringPtr(h, "strstr-haystack");
          if (auto nb = symabs_ai::getConstantCStringBytes(n))
            checkDerefBounds(I, n, *nb, nullptr, "strstr-needle");
          else
            checkUnboundedCStringPtr(n, "strstr-needle");
        }
        break;
      }
      case symabs_ai::LibcMemoryOpKind::Fgets: {
        const llvm::Value *buf = CB->getArgOperand(0);
        const llvm::Value *sz = CB->getArgOperand(1);
        const llvm::Value *stream = CB->getArgOperand(2);
        checkDerefNull(I, buf, "fgets-buf", sz);
        checkDerefNull(I, stream, "fgets-stream", nullptr);
        if (wantBof)
          checkDerefBounds(I, buf, 0, sz, "fgets-buf");
        break;
      }
      case symabs_ai::LibcMemoryOpKind::Fread: {
        const llvm::Value *buf = CB->getArgOperand(0);
        const llvm::Value *es = CB->getArgOperand(1);
        const llvm::Value *nm = CB->getArgOperand(2);
        const llvm::Value *stream = CB->getArgOperand(3);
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
                               PropertyVerdict::Warning, &F, bb, &I,
                               "fread-buf (symbolic element*count)"});
          }
        }
        break;
      }
      case symabs_ai::LibcMemoryOpKind::ReadFd: {
        const llvm::Value *buf = CB->getArgOperand(1);
        const llvm::Value *cnt = CB->getArgOperand(2);
        checkDerefNull(I, buf, "read-buf", cnt);
        if (wantBof)
          checkDerefBounds(I, buf, 0, cnt, "read-buf");
        break;
      }
      case symabs_ai::LibcMemoryOpKind::Snprintf: {
        const llvm::Value *dst = CB->getArgOperand(0);
        const llvm::Value *sz = CB->getArgOperand(1);
        checkDerefNull(I, dst, "snprintf-dst", sz);
        if (wantBof)
          checkDerefBounds(I, dst, 0, sz, "snprintf-dst");
        break;
      }
      case symabs_ai::LibcMemoryOpKind::Atoi: {
        const llvm::Value *s = CB->getArgOperand(0);
        checkDerefNull(I, s, "atoi", nullptr);
        if (wantBof) {
          if (auto sb = symabs_ai::getConstantCStringBytes(s))
            checkDerefBounds(I, s, *sb, nullptr, "atoi");
          else
            checkUnboundedCStringPtr(s, "atoi");
        }
        break;
      }
      case symabs_ai::LibcMemoryOpKind::Realloc:
        break;
      case symabs_ai::LibcMemoryOpKind::Strcmp: {
        const llvm::Value *s1 = CB->getArgOperand(0);
        const llvm::Value *s2 = CB->getArgOperand(1);
        checkDerefNull(I, s1, "strcmp-s1", nullptr);
        checkDerefNull(I, s2, "strcmp-s2", nullptr);
        if (wantBof) {
          if (auto b1 = symabs_ai::getConstantCStringBytes(s1))
            checkDerefBounds(I, s1, *b1, nullptr, "strcmp-s1");
          else
            checkUnboundedCStringPtr(s1, "strcmp-s1");
          if (auto b2 = symabs_ai::getConstantCStringBytes(s2))
            checkDerefBounds(I, s2, *b2, nullptr, "strcmp-s2");
          else
            checkUnboundedCStringPtr(s2, "strcmp-s2");
        }
        break;
      }
      case symabs_ai::LibcMemoryOpKind::Strncmp: {
        const llvm::Value *s1 = CB->getArgOperand(0);
        const llvm::Value *s2 = CB->getArgOperand(1);
        const llvm::Value *len = CB->getArgOperand(2);
        checkDerefNull(I, s1, "strncmp-s1", len);
        checkDerefNull(I, s2, "strncmp-s2", len);
        if (wantBof) {
          if (auto b1 = symabs_ai::getConstantCStringBytes(s1))
            checkDerefBounds(I, s1, *b1, nullptr, "strncmp-s1");
          else
            checkUnboundedCStringPtr(s1, "strncmp-s1");
          if (auto b2 = symabs_ai::getConstantCStringBytes(s2))
            checkDerefBounds(I, s2, *b2, nullptr, "strncmp-s2");
          else
            checkUnboundedCStringPtr(s2, "strncmp-s2");
        }
        break;
      }
      case symabs_ai::LibcMemoryOpKind::Free: {
        if (!wantBof)
          break;
        const llvm::Value *ptr = CB->getArgOperand(0);
        if (isPointerDerivedFromNull(ptr) &&
            stepper.queryZeroFact(ptr) == NonZeroFact::Zero) {
          report.addFinding({PropertyKind::BufferOverflow,
                             PropertyVerdict::Safe, &F, bb, &I, "free (null)"});
          break;
        }
        const symabs_ai::FreeArgAnalysis fa =
            symabs_ai::inspectFreeArgument(ptr);
        if (fa.onlyNonHeap && !fa.mayBeNull) {
          recordFinding(PropertyKind::BufferOverflow, PropertyVerdict::Error, I,
                        "free (non-heap object)");
        } else if (fa.mayBeNonHeap) {
          report.addFinding({PropertyKind::BufferOverflow,
                             PropertyVerdict::Warning, &F, bb, &I,
                             "free (possible non-heap object)"});
        } else {
          bool resolvedByOracle = false;
          if (oracle && fa.hasUnknownSource) {
            const symabs_ai::ResolvedAccess ra =
                oracle->resolveAccess(F, &I, ptr, 0);
            if (ra.kind == symabs_ai::AccessResolutionKind::ExactTargets &&
                !ra.targets.empty()) {
              bool allNonHeap = true;
              bool anyNonHeap = false;
              for (const symabs_ai::RegionKey &rk : ra.targets) {
                const symabs_ai::RegionMeta *meta =
                    oracle->getRegionMeta(rk.regionId);
                if (!meta || meta->isHeap) {
                  allNonHeap = false;
                } else {
                  anyNonHeap = true;
                }
              }
              if (allNonHeap && !fa.mayBeNull) {
                const symabs_ai::PointerObjectFacts pof =
                    oracle->getPointerObjectFacts(F, ptr);
                if (!pof.mayBeNull && pof.knownValidObject) {
                  recordFinding(PropertyKind::BufferOverflow,
                                PropertyVerdict::Error, I,
                                "free (non-heap object)");
                  resolvedByOracle = true;
                } else {
                  report.addFinding({PropertyKind::BufferOverflow,
                                     PropertyVerdict::Warning, &F, bb, &I,
                                     "free (possible non-heap object)"});
                  resolvedByOracle = true;
                }
              } else if (anyNonHeap) {
                report.addFinding({PropertyKind::BufferOverflow,
                                   PropertyVerdict::Warning, &F, bb, &I,
                                   "free (possible non-heap object)"});
                resolvedByOracle = true;
              }
            }
          }
          if (!resolvedByOracle) {
            report.addFinding({PropertyKind::BufferOverflow,
                               PropertyVerdict::Warning, &F, bb, &I,
                               "free (heap lifetime/ownership unverified)"});
          }
        }
        break;
      }
      case symabs_ai::LibcMemoryOpKind::None:
        break;
      }
    }

    auto trackRead = [&](const llvm::Value *ptr, uint64_t bytes, llvm::Type *ty,
                         llvm::StringRef role) {
      if (!ptr)
        return;
      if (wantUaf)
        memoryRecord(PropertyKind::UseAfterFree, memoryLifetimeVerdict(I, ptr),
                     I, role);
      if (wantUninit)
        memoryRecord(PropertyKind::UninitializedRead,
                     memoryInitVerdict(I, ptr, bytes, ty), I, role);
    };
    auto trackWrite = [&](const llvm::Value *ptr, llvm::StringRef role) {
      if (wantUaf && ptr)
        memoryRecord(PropertyKind::UseAfterFree, memoryLifetimeVerdict(I, ptr),
                     I, role);
    };
    auto trackAlignment = [&](const llvm::Value *ptr, llvm::StringRef role) {
      if (!wantAlign || !ptr)
        return;
      llvm::Type *ty = nullptr;
      llvm::MaybeAlign requested;
      if (const auto *LI = llvm::dyn_cast<llvm::LoadInst>(&I)) {
        ty = LI->getType();
        requested = LI->getAlign();
      } else if (const auto *SI = llvm::dyn_cast<llvm::StoreInst>(&I)) {
        ty = SI->getValueOperand()->getType();
        requested = SI->getAlign();
      } else if (const auto *AI = llvm::dyn_cast<llvm::AllocaInst>(&I)) {
        ty = AI->getAllocatedType();
        requested = AI->getAlign();
      }
      if (!ty || !ty->isSized()) {
        memoryRecord(PropertyKind::PointerAlignment, PropertyVerdict::Warning,
                     I, role);
        return;
      }
      const uint64_t req =
          requested ? requested->value() : DL.getABITypeAlign(ty).value();
      const llvm::Value *root = nativePointerRoot(ptr);
      bool known = false;
      bool aligned = false;
      if (const auto *AI = llvm::dyn_cast_or_null<llvm::AllocaInst>(root)) {
        const uint64_t base = AI->getAlign().value();
        aligned = base % std::max<uint64_t>(1, req) == 0;
        known = true;
      } else if (const auto *GV =
                     llvm::dyn_cast_or_null<llvm::GlobalVariable>(root)) {
        const llvm::MaybeAlign ga = GV->getAlign();
        const uint64_t base =
            ga ? ga->value() : DL.getPreferredAlign(GV).value();
        aligned = base % std::max<uint64_t>(1, req) == 0;
        known = true;
      }
      memoryRecord(PropertyKind::PointerAlignment,
                   req <= 1 ? PropertyVerdict::Safe
                            : (known ? (aligned ? PropertyVerdict::Safe
                                                : PropertyVerdict::Error)
                                     : PropertyVerdict::Warning),
                   I, role);
    };

    if (const auto *LI = llvm::dyn_cast<llvm::LoadInst>(&I)) {
      const uint64_t bytes =
          LI->getType()->isSized()
              ? DL.getTypeStoreSize(LI->getType()).getFixedSize()
              : 0;
      trackRead(LI->getPointerOperand(), bytes, LI->getType(), "load");
      trackAlignment(LI->getPointerOperand(), "load");
    } else if (const auto *SI = llvm::dyn_cast<llvm::StoreInst>(&I)) {
      trackWrite(SI->getPointerOperand(), "store");
      trackAlignment(SI->getPointerOperand(), "store");
    } else if (const auto *RMW = llvm::dyn_cast<llvm::AtomicRMWInst>(&I)) {
      const uint64_t bytes =
          RMW->getValOperand()->getType()->isSized()
              ? DL.getTypeStoreSize(RMW->getValOperand()->getType())
                    .getFixedSize()
              : 0;
      trackRead(RMW->getPointerOperand(), bytes,
                RMW->getValOperand()->getType(), "atomicrmw");
      trackAlignment(RMW->getPointerOperand(), "atomicrmw");
    } else if (const auto *CX = llvm::dyn_cast<llvm::AtomicCmpXchgInst>(&I)) {
      const uint64_t bytes =
          CX->getCompareOperand()->getType()->isSized()
              ? DL.getTypeStoreSize(CX->getCompareOperand()->getType())
                    .getFixedSize()
              : 0;
      trackRead(CX->getPointerOperand(), bytes,
                CX->getCompareOperand()->getType(), "cmpxchg");
      trackAlignment(CX->getPointerOperand(), "cmpxchg");
    } else if (const auto *AI = llvm::dyn_cast<llvm::AllocaInst>(&I)) {
      trackAlignment(AI, "alloca");
    } else if (const auto *MI = llvm::dyn_cast<llvm::AnyMemIntrinsic>(&I)) {
      if (const auto *MT = llvm::dyn_cast<llvm::MemTransferInst>(MI)) {
        uint64_t bytes = 0;
        if (const auto *CI = llvm::dyn_cast<llvm::ConstantInt>(MT->getLength()))
          bytes = CI->getLimitedValue();
        trackRead(MT->getRawSource(), bytes, nullptr, "mem-src");
      }
      trackWrite(MI->getRawDest(), "mem-dest");
    } else if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
      const auto kind = symabs_ai::classifyLibcMemoryOp(*CB);
      auto readArg = [&](unsigned idx, llvm::StringRef role) {
        if (idx < CB->arg_size())
          trackRead(CB->getArgOperand(idx), 0, nullptr, role);
      };
      auto writeArg = [&](unsigned idx, llvm::StringRef role) {
        if (idx < CB->arg_size())
          trackWrite(CB->getArgOperand(idx), role);
      };
      switch (kind) {
      case symabs_ai::LibcMemoryOpKind::MemcpyLike:
        readArg(1, "memcpy-src");
        writeArg(0, "memcpy-dest");
        break;
      case symabs_ai::LibcMemoryOpKind::Memset:
        writeArg(0, "memset-dest");
        break;
      case symabs_ai::LibcMemoryOpKind::Strcpy:
      case symabs_ai::LibcMemoryOpKind::Strncpy:
      case symabs_ai::LibcMemoryOpKind::Strcat:
      case symabs_ai::LibcMemoryOpKind::Strncat:
      case symabs_ai::LibcMemoryOpKind::Strcmp:
      case symabs_ai::LibcMemoryOpKind::Strncmp:
        readArg(0, "str-arg0");
        readArg(1, "str-arg1");
        if (kind == symabs_ai::LibcMemoryOpKind::Strcpy ||
            kind == symabs_ai::LibcMemoryOpKind::Strncpy ||
            kind == symabs_ai::LibcMemoryOpKind::Strcat ||
            kind == symabs_ai::LibcMemoryOpKind::Strncat)
          writeArg(0, "str-dest");
        break;
      case symabs_ai::LibcMemoryOpKind::Strlen:
      case symabs_ai::LibcMemoryOpKind::Strnlen:
      case symabs_ai::LibcMemoryOpKind::Strchr:
      case symabs_ai::LibcMemoryOpKind::Memchr:
      case symabs_ai::LibcMemoryOpKind::Strstr:
      case symabs_ai::LibcMemoryOpKind::Atoi:
        readArg(0, "string-arg");
        if (kind == symabs_ai::LibcMemoryOpKind::Strstr)
          readArg(1, "string-needle");
        break;
      case symabs_ai::LibcMemoryOpKind::Fgets:
      case symabs_ai::LibcMemoryOpKind::Fread:
      case symabs_ai::LibcMemoryOpKind::ReadFd:
      case symabs_ai::LibcMemoryOpKind::Snprintf:
        writeArg(0, "call-dest");
        break;
      case symabs_ai::LibcMemoryOpKind::Free:
        if (wantDoubleFree && CB->arg_size() > 0) {
          const llvm::Value *freePtr = CB->getArgOperand(0);
          PropertyVerdict dfVerdict = PropertyVerdict::Warning;
          if (llvm::isa<llvm::ConstantPointerNull>(freePtr) ||
              stepper.queryZeroFact(freePtr) == NonZeroFact::Zero) {
            dfVerdict = PropertyVerdict::Safe;
          } else {
            dfVerdict = memoryLifetimeVerdict(I, freePtr);
          }
          memoryRecord(PropertyKind::DoubleFree, dfVerdict, I, "free");
        }
        break;
      case symabs_ai::LibcMemoryOpKind::Realloc:
      case symabs_ai::LibcMemoryOpKind::None:
        break;
      }
    }

    if (wantPtrCompare) {
      if (const auto *IC = llvm::dyn_cast<llvm::ICmpInst>(&I)) {
        if (IC->getOperand(0)->getType()->isPointerTy() && IC->isRelational()) {
          const auto same =
              nativeSameBacking(IC->getOperand(0), IC->getOperand(1));
          memoryRecord(PropertyKind::PointerCompare,
                       same ? (*same ? PropertyVerdict::Safe
                                     : PropertyVerdict::Error)
                            : PropertyVerdict::Warning,
                       I, "ordered pointer comparison");
        }
      } else if (const auto *BO = llvm::dyn_cast<llvm::BinaryOperator>(&I);
                 BO && BO->getOpcode() == llvm::Instruction::Sub) {
        const auto *P0 = llvm::dyn_cast<llvm::PtrToIntInst>(BO->getOperand(0));
        const auto *P1 = llvm::dyn_cast<llvm::PtrToIntInst>(BO->getOperand(1));
        if (P0 && P1) {
          const auto same = nativeSameBacking(P0->getPointerOperand(),
                                              P1->getPointerOperand());
          memoryRecord(PropertyKind::PointerCompare,
                       same ? (*same ? PropertyVerdict::Safe
                                     : PropertyVerdict::Error)
                            : PropertyVerdict::Warning,
                       I, "pointer subtraction");
        }
      }
    }

    if (forceRemainingUnreachable) {
      emitRemainingUnreachable(std::next(it));
      return;
    }

    if (stillMustReachable) {
      if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
        if (CB->isInlineAsm() ||
            symabs_ai::isCallBarriersMustReachability(*CB)) {
          stillMustReachable = false;
        }
      }
    }

    if (I.isTerminator())
      break;

    // Step state across instruction I
    const llvm::Instruction *nextInst = &*std::next(it);
    if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
      llvm::Function *callee = CB->getCalledFunction();
      const bool hasDefinedCallee = interprocedural && callee &&
                                    !callee->isDeclaration() &&
                                    !callee->empty() &&
                                    !llvm::isa<llvm::InvokeInst>(CB);
      const Transition stepT =
          Transition::makeEdge(0, bb, bb, 0, 1, &I, nextInst);
      const bool markReturnNonNull =
          I.getType()->isPointerTy() && isGuaranteedNonNullValue(&I);
      stepper.stepDirectCall(bb, *CB, hasDefinedCallee ? callee : nullptr,
                             stepT, markReturnNonNull);
      if (useLifetimeDomain) {
        if (hasDefinedCallee && lifetimeCallSum) {
          const Transition callT =
              Transition::makeReturnSummary(0, bb, bb, 0, 1, callee, CB);
          const LifetimeState afterCall =
              lifetimeDomain->postCall(callT, curLifetime);
          const LifetimeState summary = lifetimeCallSum->summarizeCall(
              callT, callee->getName().str(), afterCall);
          curLifetime = lifetimeDomain->postReturn(callT, curLifetime, summary);
        } else {
          curLifetime = lifetimeDomain->post(stepT, curLifetime);
        }
      }
      if (useUninitDomain) {
        if (hasDefinedCallee && uninitCallSum) {
          const Transition callT =
              Transition::makeReturnSummary(0, bb, bb, 0, 1, callee, CB);
          const UninitializedState afterCall =
              uninitDomain->postCall(callT, curUninit);
          const UninitializedState summary = uninitCallSum->summarizeCall(
              callT, callee->getName().str(), afterCall);
          curUninit = uninitDomain->postReturn(callT, curUninit, summary);
        } else {
          curUninit = uninitDomain->post(stepT, curUninit);
        }
      }
    } else {
      const Transition stepT =
          Transition::makeEdge(0, bb, bb, 0, 1, &I, nextInst);
      stepper.stepInstruction(stepT);
      if (useLifetimeDomain)
        curLifetime = lifetimeDomain->post(stepT, curLifetime);
      if (useUninitDomain)
        curUninit = uninitDomain->post(stepT, curUninit);
    }
    if (oracle)
      currentMemory.applyInstruction(F, I, oracle, DL);
  }
}

} // namespace detail
} // namespace plasma
} // namespace lotus
