//===-- Verification/Sifa/PropertyChecker.cpp -----------------------------===//
//
// Route-B assertion and runtime/memory-safety property checker for Sifa.
//
//===----------------------------------------------------------------------===//

#include "Verification/Sifa/PropertyChecker.h"

#include "Verification/Sifa/CallGraph.h"
#include "Verification/Sifa/Cfg/Transition.h"
#include "Verification/Sifa/Domain/CompoundDomain.h"
#include "Verification/Sifa/Domain/EqDomain.h"
#include "Verification/Sifa/Domain/ExplicitValueDomain.h"
#include "Verification/Sifa/Domain/IntervalDomain.h"
#include "Verification/Sifa/Domain/NonZeroDomain.h"
#include "Verification/Sifa/Domain/OctagonDomain.h"
#include "Verification/Sifa/Fluid/NeverFluid.h"
#include "Verification/Sifa/Interpreter/DagInterpreter.h"
#include "Verification/Sifa/Interpreter/IcfgInterpreter.h"
#include "Verification/Sifa/Interpreter/NoOpEnterCallRegistrar.h"
#include "Verification/Sifa/Procedure/ProcedureResources.h"
#include "Verification/Sifa/Statistics/SifaStats.h"
#include "Verification/Sifa/Storage/MapBasedStorage.h"
#include "Verification/Sifa/Summarizers/FixpointLoopSummarizer.h"
#include "Verification/Sifa/Summarizers/ICallSummarizer.h"
#include "Verification/Sifa/SymAbs/SifaSymAbsDomain.h"
#include "Verification/SymAbsAI/Core/Engine/Analyzer.h"
#include "Verification/SymAbsAI/Core/Foundation/DomainConstructor.h"
#include "Verification/SymAbsAI/Core/Foundation/FragmentDecomposition.h"
#include "Verification/SymAbsAI/Core/Integration/FunctionContext.h"
#include "Verification/SymAbsAI/Core/Integration/ModuleContext.h"
#include "Verification/SymAbsAI/Utils/Config.h"

#include "llvm/ADT/SmallVector.h"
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
#include <deque>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

using namespace lotus::sifa;

namespace {

bool wantsProp(llvm::ArrayRef<PropertyKind> props, PropertyKind k) {
  return std::find(props.begin(), props.end(), k) != props.end();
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

bool blockContainsCheckSite(const llvm::BasicBlock &BB,
                            llvm::ArrayRef<PropertyKind> properties) {
  const bool wantAssert = wantsProp(properties, PropertyKind::Assertion);
  const bool wantDivZero = wantsProp(properties, PropertyKind::DivisionByZero);
  const bool wantShift = wantsProp(properties, PropertyKind::ShiftOutOfBounds);
  const bool wantOverflow =
      wantsProp(properties, PropertyKind::SignedIntOverflow);
  const bool wantNull = wantsProp(properties, PropertyKind::NullDereference);
  const bool wantBof = wantsProp(properties, PropertyKind::BufferOverflow);

  for (const llvm::Instruction &I : BB) {
    if (llvm::isa<llvm::PHINode>(&I))
      continue;
    if (wantAssert) {
      if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
        if (const llvm::Function *callee = CB->getCalledFunction()) {
          if ((isPredicateAssertName(callee->getName()) &&
               CB->arg_size() >= 1) ||
              isErrorTrapCall(*CB)) {
            return true;
          }
        }
      }
    }
    if (wantDivZero && (I.getOpcode() == llvm::Instruction::SDiv ||
                        I.getOpcode() == llvm::Instruction::UDiv ||
                        I.getOpcode() == llvm::Instruction::SRem ||
                        I.getOpcode() == llvm::Instruction::URem)) {
      return true;
    }
    if (wantShift && (I.getOpcode() == llvm::Instruction::Shl ||
                      I.getOpcode() == llvm::Instruction::LShr ||
                      I.getOpcode() == llvm::Instruction::AShr)) {
      return true;
    }
    if (wantOverflow) {
      if (const auto *BO = llvm::dyn_cast<llvm::BinaryOperator>(&I)) {
        const unsigned op = BO->getOpcode();
        if (((op == llvm::Instruction::Add || op == llvm::Instruction::Sub ||
              op == llvm::Instruction::Mul) &&
             BO->hasNoSignedWrap()) ||
            op == llvm::Instruction::SDiv || op == llvm::Instruction::SRem) {
          return true;
        }
      }
    }
    if ((wantNull || wantBof) &&
        (llvm::isa<llvm::LoadInst>(&I) || llvm::isa<llvm::StoreInst>(&I) ||
         llvm::isa<llvm::AtomicRMWInst>(&I) ||
         llvm::isa<llvm::AtomicCmpXchgInst>(&I) ||
         llvm::isa<llvm::AnyMemIntrinsic>(&I))) {
      return true;
    }
  }
  return false;
}

std::vector<CallGraph::LOI>
gatherCheckLoisForFunctions(llvm::ArrayRef<const llvm::Function *> funcs,
                            llvm::ArrayRef<PropertyKind> properties) {
  std::vector<CallGraph::LOI> lois;
  for (const llvm::Function *F : funcs) {
    if (!F || F->isDeclaration() || F->empty())
      continue;
    for (const llvm::BasicBlock &BB : *F) {
      if (blockContainsCheckSite(BB, properties)) {
        lois.emplace_back(F, const_cast<llvm::BasicBlock *>(&BB));
      }
    }
  }
  return lois;
}

std::vector<const llvm::Function *>
gatherReachableDefinedFunctions(llvm::ArrayRef<const llvm::Function *> entries) {
  std::vector<const llvm::Function *> result;
  std::unordered_set<const llvm::Function *> visited;
  std::deque<const llvm::Function *> queue;
  for (const llvm::Function *F : entries) {
    if (F && !F->isDeclaration() && !F->empty() && visited.insert(F).second) {
      queue.push_back(F);
      result.push_back(F);
    }
  }
  while (!queue.empty()) {
    const llvm::Function *cur = queue.front();
    queue.pop_front();
    for (const llvm::BasicBlock &BB : *cur) {
      for (const llvm::Instruction &I : BB) {
        const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I);
        if (!CB)
          continue;
        const llvm::Function *callee = CB->getCalledFunction();
        if (callee && !callee->isDeclaration() && !callee->empty() &&
            visited.insert(callee).second) {
          queue.push_back(callee);
          result.push_back(callee);
        }
      }
    }
  }
  return result;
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

template <typename BaseDomainT> struct NativeQueryTraits;

template <> struct NativeQueryTraits<IntervalDomain> {
  using State = IntervalState;
  static Interval queryInterval(const State &s, const llvm::Value *v) {
    return IntervalDomain::queryInterval(s, v);
  }
};

template <> struct NativeQueryTraits<OctagonDomain> {
  using State = OctagonState;
  static Interval queryInterval(const State &s, const llvm::Value *v) {
    return OctagonDomain::queryInterval(s, v);
  }
};

template <> struct NativeQueryTraits<EqDomain> {
  using State = EqState;
  static Interval queryInterval(const State &s, const llvm::Value *v) {
    if (s.isBottom())
      return Interval::bottom();
    if (const auto c = EqDomain::queryConstant(s, v))
      return Interval::point(*c);
    return Interval::top();
  }
};

template <> struct NativeQueryTraits<ExplicitValueDomain> {
  using State = ExplicitValueState;
  static Interval queryInterval(const State &s, const llvm::Value *v) {
    if (s.isBottom())
      return Interval::bottom();
    if (const auto c = ExplicitValueDomain::queryConstant(s, v))
      return Interval::point(*c);
    return Interval::top();
  }
};

template <typename BaseDomainT>
struct CombinedQuery {
  using BaseState = typename BaseDomainT::State;
  using ProductState = std::pair<BaseState, NonZeroState>;

  static Interval queryInterval(const ProductState &state,
                                const llvm::Value *v) {
    Interval iv = NativeQueryTraits<BaseDomainT>::queryInterval(state.first, v);
    if (iv.isBottom() || state.second.isBottom())
      return Interval::bottom();
    const NonZeroFact nzf = NonZeroDomain::queryFact(state.second, v);
    if (nzf == NonZeroFact::Zero)
      iv = iv.intersect(Interval::point(0));
    return iv;
  }

  static NonZeroFact queryZeroFact(const ProductState &state,
                                   const llvm::Value *v) {
    const NonZeroFact nzf = NonZeroDomain::queryFact(state.second, v);
    if (nzf != NonZeroFact::Top)
      return nzf;
    const Interval iv =
        NativeQueryTraits<BaseDomainT>::queryInterval(state.first, v);
    if (iv.isBottom())
      return NonZeroFact::Top;
    if (iv.isPoint() && iv.lo && *iv.lo == 0)
      return NonZeroFact::Zero;
    if (!iv.containsZero() && (iv.lo || iv.hi))
      return NonZeroFact::NonZero;
    return NonZeroFact::Top;
  }

  static bool isDefinitelyNonZeroInt(const ProductState &state,
                                     const llvm::Value *v, unsigned bw) {
    if (NonZeroDomain::queryFact(state.second, v) == NonZeroFact::NonZero)
      return true;
    const Interval iv = queryInterval(state, v);
    if (iv.isBottom() || iv.containsZero())
      return false;
    if (!iv.lo && !iv.hi)
      return false;
    if (bw == 0 || bw >= 64)
      return true;
    const __int128 minS = -(static_cast<__int128>(1) << (bw - 1));
    const __int128 maxU = (static_cast<__int128>(1) << bw) - 1;
    if (iv.lo && *iv.lo >= 1 && (!iv.hi || *iv.hi <= maxU))
      return true;
    if (iv.hi && *iv.hi <= -1 && (!iv.lo || *iv.lo >= minS))
      return true;
    return false;
  }

  static bool isDefinitelyZeroInt(const ProductState &state,
                                  const llvm::Value *v) {
    if (NonZeroDomain::queryFact(state.second, v) == NonZeroFact::Zero)
      return true;
    const Interval iv = queryInterval(state, v);
    return !iv.isBottom() && iv.isPoint() && iv.lo && *iv.lo == 0;
  }
};

template <typename BaseDomainT>
std::optional<StaticObjectIntervalTarget>
resolveStaticTargetInterval(const typename CombinedQuery<BaseDomainT>::ProductState &state,
                            const llvm::Value *ptr,
                            const llvm::DataLayout &DL) {
  if (!ptr || !ptr->getType()->isPointerTy())
    return std::nullopt;
  const unsigned ptrBits = std::max(1u, DL.getPointerSizeInBits(0));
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
      return Bounds128::point(static_cast<__int128>(CI->getSExtValue()));
    }
    Interval iv = CombinedQuery<BaseDomainT>::queryInterval(state, idxVal);
    if (iv.isBottom())
      return Bounds128{true, std::nullopt, std::nullopt};
    // Canonicalize i1 true -> -1 if signed-extended, or 1 if ptr index (GEP
    // indices sign-extend narrower types).
    if (iw == 1 && iv.isPoint() && iv.lo) {
      return Bounds128::point((*iv.lo & 1) ? __int128{-1} : __int128{0});
    }
    if (iw < 64) {
      const __int128 minS = -(static_cast<__int128>(1) << (iw - 1));
      const __int128 maxS = (static_cast<__int128>(1) << (iw - 1)) - 1;
      if (iv.lo && iv.hi && *iv.lo >= minS && *iv.hi <= maxS)
        return Bounds128::fromInterval(iv);
      // Could wrap in sign-extended range if unsigned; fall back to [minS, maxS]
      return Bounds128{false, minS, maxS};
    }
    (void)ptrBits;
    return Bounds128::fromInterval(iv);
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
    Interval cntIv = CombinedQuery<BaseDomainT>::queryInterval(state, cntVal);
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

  return std::nullopt;
}

template <typename BaseDomainT>
void checkBlockNative(
    const llvm::Module &M, const llvm::Function &F, llvm::BasicBlock *bb,
    const BaseDomainT &baseDom, const NonZeroDomain &nzDom,
    const typename CombinedQuery<BaseDomainT>::ProductState &entryState,
    llvm::ArrayRef<PropertyKind> properties,
    ICallSummarizer<typename CombinedQuery<BaseDomainT>::ProductState> *callSum,
    bool interprocedural, PropertyCheckReport &report) {
  using BaseState = typename BaseDomainT::State;
  using ProductState = std::pair<BaseState, NonZeroState>;

  if (!bb || properties.empty())
    return;

  CompoundDomain<Transition, BaseState, NonZeroState> compoundDomain(baseDom,
                                                                      nzDom);
  const llvm::DataLayout &DL = M.getDataLayout();
  const bool wantAssert = wantsProp(properties, PropertyKind::Assertion);
  const bool wantDivZero = wantsProp(properties, PropertyKind::DivisionByZero);
  const bool wantShift = wantsProp(properties, PropertyKind::ShiftOutOfBounds);
  const bool wantOverflow =
      wantsProp(properties, PropertyKind::SignedIntOverflow);
  const bool wantNull = wantsProp(properties, PropertyKind::NullDereference);
  const bool wantBof = wantsProp(properties, PropertyKind::BufferOverflow);
  const bool isEntryBlock = (bb == &F.getEntryBlock());

  auto emitRemainingUnreachable = [&](llvm::BasicBlock::iterator startIt) {
    for (auto it = startIt, end = bb->end(); it != end; ++it) {
      const llvm::Instruction &I = *it;
      if (llvm::isa<llvm::PHINode>(&I))
        continue;
      if (wantAssert) {
        if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
          if (const llvm::Function *callee = CB->getCalledFunction()) {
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
      if (wantOverflow) {
        if (const auto *BO = llvm::dyn_cast<llvm::BinaryOperator>(&I)) {
          const unsigned op = BO->getOpcode();
          if (((op == llvm::Instruction::Add || op == llvm::Instruction::Sub ||
                op == llvm::Instruction::Mul) &&
               BO->hasNoSignedWrap()) ||
              op == llvm::Instruction::SDiv || op == llvm::Instruction::SRem) {
            report.addFinding({PropertyKind::SignedIntOverflow,
                               PropertyVerdict::Unreachable, &F, bb, &I,
                               I.getOpcodeName()});
          }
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
      }
    }
  };

  if (compoundDomain.isBottom(entryState)) {
    emitRemainingUnreachable(bb->begin());
    return;
  }

  ProductState cur = entryState;

  auto isPointerDerivedFromNull = [&](const llvm::Value *ptr) -> bool {
    const llvm::Value *p = ptr;
    std::unordered_set<const llvm::Value *> seen;
    while (p && seen.insert(p).second) {
      if (CombinedQuery<BaseDomainT>::queryZeroFact(cur, p) ==
          NonZeroFact::Zero) {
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
      report.addFinding({PropertyKind::NullDereference, PropertyVerdict::Error,
                         &F, bb, &I, role});
      return;
    }
    if (hasGuaranteedNonNullBase(ptr) ||
        CombinedQuery<BaseDomainT>::queryZeroFact(cur, ptr) ==
            NonZeroFact::NonZero) {
      report.addFinding({PropertyKind::NullDereference, PropertyVerdict::Safe,
                         &F, bb, &I, role});
      return;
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
        const Interval lenIv =
            CombinedQuery<BaseDomainT>::queryInterval(cur, dynLenVal);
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

    auto targetOpt = resolveStaticTargetInterval<BaseDomainT>(cur, ptr, DL);
    if (!targetOpt) {
      report.addFinding({PropertyKind::BufferOverflow, PropertyVerdict::Warning,
                         &F, bb, &I,
                         std::string(role) + " (unknown object size)"});
      return;
    }

    const Bounds128 &off = targetOpt->offsetBytes;
    const bool nonEmptyAccess = !accessBytes.lo || *accessBytes.lo > 0;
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
        report.addFinding({PropertyKind::BufferOverflow, PropertyVerdict::Error,
                           &F, bb, &I, role});
        return;
      }
      report.addFinding({PropertyKind::BufferOverflow, PropertyVerdict::Warning,
                         &F, bb, &I, role});
      return;
    }

    if (targetOpt->hasLowerSize) {
      if (off.lo && *off.lo >= 0 && accessEnd.hi &&
          *accessEnd.hi <= static_cast<__int128>(targetOpt->lowerSizeBytes)) {
        report.addFinding({PropertyKind::BufferOverflow, PropertyVerdict::Safe,
                           &F, bb, &I, role});
        return;
      }
      report.addFinding({PropertyKind::BufferOverflow, PropertyVerdict::Warning,
                         &F, bb, &I, role});
      return;
    }

    report.addFinding({PropertyKind::BufferOverflow, PropertyVerdict::Warning,
                       &F, bb, &I, role});
  };

  for (auto it = bb->begin(), end = bb->end(); it != end; ++it) {
    llvm::Instruction &I = *it;
    if (llvm::isa<llvm::PHINode>(&I))
      continue;

    if (compoundDomain.isBottom(cur)) {
      emitRemainingUnreachable(it);
      return;
    }

    bool forceRemainingUnreachable = false;

    // 1. Assertion checking & assumption calls
    if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
      if (const llvm::Function *callee = CB->getCalledFunction()) {
        llvm::StringRef cname = callee->getName();
        if (isPredicateAssertName(cname) && CB->arg_size() >= 1) {
          const llvm::Value *cond = CB->getArgOperand(0);
          if (wantAssert) {
            PropertyVerdict v = PropertyVerdict::Warning;
            if (!cond->getType()->isIntegerTy() ||
                cond->getType()->getIntegerBitWidth() > 64) {
              v = PropertyVerdict::Warning;
            } else if (CombinedQuery<BaseDomainT>::isDefinitelyNonZeroInt(
                           cur, cond, cond->getType()->getIntegerBitWidth())) {
              v = PropertyVerdict::Safe;
            } else if (CombinedQuery<BaseDomainT>::isDefinitelyZeroInt(cur,
                                                                        cond)) {
              v = PropertyVerdict::Error;
            }
            report.addFinding(
                {PropertyKind::Assertion, v, &F, bb, &I, cname.str()});
            if (v == PropertyVerdict::Error)
              forceRemainingUnreachable = true;
          }
          if (!forceRemainingUnreachable) {
            cur.first = baseDom.assumeCondition(cur.first, cond, true);
            cur.second = nzDom.assumeCondition(cur.second, cond, true);
          }
        } else if (isErrorTrapCall(*CB)) {
          if (wantAssert) {
            const PropertyVerdict v =
                isEntryBlock ? PropertyVerdict::Error : PropertyVerdict::Warning;
            report.addFinding(
                {PropertyKind::Assertion, v, &F, bb, &I, cname.str()});
          }
          forceRemainingUnreachable = true;
        } else if (cname == "llvm.assume" && CB->arg_size() >= 1) {
          const llvm::Value *cond = CB->getArgOperand(0);
          cur.first = baseDom.assumeCondition(cur.first, cond, true);
          cur.second = nzDom.assumeCondition(cur.second, cond, true);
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
      if (divisor->getType()->isIntegerTy() &&
          divisor->getType()->getIntegerBitWidth() <= 64) {
        const unsigned bw = divisor->getType()->getIntegerBitWidth();
        if (CombinedQuery<BaseDomainT>::isDefinitelyNonZeroInt(cur, divisor,
                                                              bw)) {
          v = PropertyVerdict::Safe;
        } else if (CombinedQuery<BaseDomainT>::isDefinitelyZeroInt(cur,
                                                                   divisor)) {
          v = PropertyVerdict::Error;
        }
      }
      report.addFinding(
          {PropertyKind::DivisionByZero, v, &F, bb, &I, I.getOpcodeName()});
    }

    // 3. ShiftOutOfBounds
    if (wantShift && (I.getOpcode() == llvm::Instruction::Shl ||
                      I.getOpcode() == llvm::Instruction::LShr ||
                      I.getOpcode() == llvm::Instruction::AShr)) {
      const llvm::Value *amt = I.getOperand(1);
      PropertyVerdict v = PropertyVerdict::Warning;
      if (amt->getType()->isIntegerTy() &&
          amt->getType()->getIntegerBitWidth() >= 1 &&
          amt->getType()->getIntegerBitWidth() <= 64) {
        const unsigned bw = amt->getType()->getIntegerBitWidth();
        Interval iv = CombinedQuery<BaseDomainT>::queryInterval(cur, amt);
        if (iv.isTop() &&
            NonZeroDomain::queryFact(cur.second, amt) == NonZeroFact::NonZero &&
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
      report.addFinding(
          {PropertyKind::ShiftOutOfBounds, v, &F, bb, &I, I.getOpcodeName()});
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
          PropertyVerdict v = PropertyVerdict::Warning;
          if (BO->getType()->isIntegerTy() &&
              BO->getType()->getIntegerBitWidth() >= 1 &&
              BO->getType()->getIntegerBitWidth() <= 64) {
            const unsigned bw = BO->getType()->getIntegerBitWidth();
            const __int128 minS = -(static_cast<__int128>(1) << (bw - 1));
            const __int128 maxS = (static_cast<__int128>(1) << (bw - 1)) - 1;
            auto signedInterval = [&](const llvm::Value *val) -> Bounds128 {
              Interval iv =
                  CombinedQuery<BaseDomainT>::queryInterval(cur, val);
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
                  CombinedQuery<BaseDomainT>::isDefinitelyZeroInt(
                      cur, BO->getOperand(1));
              if (lhsGtMin || rhsNotNegOne) {
                v = PropertyVerdict::Safe;
              } else if (L.lo && L.hi && *L.lo == minS && *L.hi == minS &&
                         R.lo && R.hi && *R.lo == -1 && *R.hi == -1) {
                v = PropertyVerdict::Error;
              }
            }
          }
          report.addFinding({PropertyKind::SignedIntOverflow, v, &F, bb, &I,
                             I.getOpcodeName()});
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
                             PropertyVerdict::Warning, &F, bb, &I, "atomicrmw"});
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
    }

    if (forceRemainingUnreachable) {
      emitRemainingUnreachable(std::next(it));
      return;
    }

    if (I.isTerminator())
      break;

    // Step state across instruction I
    const llvm::Instruction *nextInst = &*std::next(it);
    if (const auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
      llvm::Function *callee = CB->getCalledFunction();
      if (interprocedural && callSum && callee && !callee->isDeclaration() &&
          !callee->empty() && !llvm::isa<llvm::InvokeInst>(CB)) {
        const Transition callT = Transition::makeReturnSummary(
            0, bb, bb, 0, 1, callee, CB);
        const ProductState stateAfterCall =
            compoundDomain.postCall(callT, cur);
        const ProductState summary =
            callSum->summarize(callee->getName().str(), stateAfterCall);
        cur = compoundDomain.postReturn(callT, cur, summary);
      } else {
        const Transition stepT =
            Transition::makeEdge(0, bb, bb, 0, 1, &I, nextInst);
        cur = compoundDomain.post(stepT, cur);
      }
      if (!compoundDomain.isBottom(cur) && I.getType()->isPointerTy() &&
          isGuaranteedNonNullValue(&I)) {
        cur.second.set(&I, NonZeroFact::NonZero);
      }
    } else {
      const Transition stepT =
          Transition::makeEdge(0, bb, bb, 0, 1, &I, nextInst);
      cur = compoundDomain.post(stepT, cur);
    }
  }
}

template <typename BaseDomainT>
PropertyCheckReport runNativePropertyChecks(
    const llvm::Module &M,
    llvm::ArrayRef<const llvm::Function *> entryFunctions,
    const llvm::Function *filterFunction, const BaseDomainT &baseDom,
    llvm::ArrayRef<PropertyKind> properties, bool interprocedural) {
  using BaseState = typename BaseDomainT::State;
  using ProductState = std::pair<BaseState, NonZeroState>;

  PropertyCheckReport report;
  report.properties.assign(properties.begin(), properties.end());
  if (properties.empty() || entryFunctions.empty())
    return report;

  std::vector<const llvm::Function *> targetFuncs;
  if (filterFunction) {
    targetFuncs.push_back(filterFunction);
  } else if (interprocedural) {
    targetFuncs = gatherReachableDefinedFunctions(entryFunctions);
  } else {
    targetFuncs.assign(entryFunctions.begin(), entryFunctions.end());
  }

  std::vector<CallGraph::LOI> lois =
      gatherCheckLoisForFunctions(targetFuncs, properties);
  if (lois.empty())
    return report;

  NonZeroDomain nzDom;
  CompoundDomain<Transition, BaseState, NonZeroState> compoundDomain(baseDom,
                                                                      nzDom);
  NeverFluid<ProductState> fluid;
  SifaStats stats;

  if (!interprocedural) {
    const llvm::Function &F = *entryFunctions.front();
    std::vector<llvm::BasicBlock *> loiBlocks;
    loiBlocks.reserve(lois.size());
    for (const auto &loi : lois)
      loiBlocks.push_back(const_cast<llvm::BasicBlock *>(loi.second));

    ProcedureResources res(stats, F, loiBlocks);
    DagInterpreter<Transition, ProductState> ipr(stats, compoundDomain, fluid);
    FixpointLoopSummarizer<Transition, ProductState> loopSum(
        stats, compoundDomain, fluid, ipr);
    ipr.setLoopSummarizer(loopSum);

    MapBasedStorage<const llvm::BasicBlock *, ProductState> storage;
    NoOpEnterCallRegistrar<ProductState> noop;
    ipr.interpretWithCalls(res.getRegexDag(), res.getDagOverlayPathToLois(),
                           compoundDomain.top(), storage, noop);
    storage.addDefaultsAndGetMap(loiBlocks, compoundDomain.bottom());

    for (const auto &loi : lois) {
      auto it = storage.getMap().find(loi.second);
      const ProductState st = (it != storage.getMap().end())
                                  ? it->second
                                  : compoundDomain.bottom();
      checkBlockNative(M, *loi.first, const_cast<llvm::BasicBlock *>(loi.second),
                       baseDom, nzDom, st, properties, /*callSum=*/nullptr,
                       false, report);
    }
    return report;
  }

  IcfgInterpreter<ProductState> icfg(M, entryFunctions, lois, stats,
                                     compoundDomain, fluid,
                                     compoundDomain.top());
  MapBasedStorage<const llvm::BasicBlock *, ProductState> storage;
  icfg.interpret(
      storage,
      [&](const ProcedureResourceCache &,
          DagInterpreter<Transition, ProductState> &,
          ICallSummarizer<ProductState> *callSum,
          const MapBasedStorage<const llvm::BasicBlock *, ProductState> &stMap) {
        for (const auto &loi : lois) {
          auto it = stMap.getMap().find(loi.second);
          const ProductState st = (it != stMap.getMap().end())
                                      ? it->second
                                      : compoundDomain.bottom();
          checkBlockNative(M, *loi.first,
                           const_cast<llvm::BasicBlock *>(loi.second), baseDom,
                           nzDom, st, properties, callSum, true, report);
        }
      });
  return report;
}

class PassthroughSymAbsCallSummarizer final
    : public ICallSummarizer<SymAbsState> {
public:
  SymAbsState summarize(const std::string &,
                        const SymAbsState &stateAfterCall) override {
    return stateAfterCall;
  }
};

bool domainNeedsBlockModel(llvm::StringRef spec) {
  llvm::SmallVector<llvm::StringRef, 8> parts;
  spec.split(parts, ',');
  for (llvm::StringRef part : parts) {
    llvm::StringRef trimmed = part.trim();
    if (trimmed == "ValidRegion" || trimmed == "ConstRegion" ||
        trimmed == "VarRegion" || trimmed == "MemRegion" ||
        trimmed == "NoAlias") {
      return true;
    }
  }
  return false;
}

PropertyCheckReport runSymAbsPropertyChecks(
    const llvm::Module &M,
    llvm::ArrayRef<const llvm::Function *> entryFunctions,
    const llvm::Function *filterFunction,
    llvm::ArrayRef<PropertyKind> properties, const SifaPropertyOptions &options) {
  PropertyCheckReport report;
  report.properties.assign(properties.begin(), properties.end());
  if (properties.empty() || entryFunctions.empty())
    return report;

  std::vector<const llvm::Function *> targetFuncs;
  if (filterFunction) {
    targetFuncs.push_back(filterFunction);
  } else if (options.interprocedural) {
    targetFuncs = gatherReachableDefinedFunctions(entryFunctions);
  } else {
    targetFuncs.assign(entryFunctions.begin(), entryFunctions.end());
  }

  std::vector<CallGraph::LOI> lois =
      gatherCheckLoisForFunctions(targetFuncs, properties);
  if (lois.empty())
    return report;

  const SifaSymAbsOptions &symOpt = options.symAbsOptions;
  symabs_ai::configparser::Config cfg;
  cfg.set("ModuleContext", "Recursive", symOpt.recursive);
  cfg.set("Analyzer", "Variant", symOpt.analyzerVariant);
  cfg.set("AbstractDomain", "Variant", symOpt.abstractDomain);
  // Route-B SMT block checking correlates instructions by SSA Value*, so enable
  // full SSA value representation consistently across FunctionContext & ValueMapping.
  cfg.set("FunctionContext", "RepresentAllInstructions",
          symOpt.representAllInstructions);
  if (domainNeedsBlockModel(symOpt.abstractDomain))
    cfg.set("MemoryModel", "Variant", llvm::StringRef("BlockModel"));
  const int wDelay =
      symOpt.wideningDelay >= 0 ? symOpt.wideningDelay : 20;
  cfg.set("Analyzer", "WideningDelay", wDelay);
  if (symOpt.wideningFrequency >= 1)
    cfg.set("Analyzer", "WideningFrequency", symOpt.wideningFrequency);
  cfg.set("Analyzer", "SolverTimeoutMs", symOpt.solverTimeoutMs);
  cfg.set("Analyzer", "TransfCacheSize", symOpt.transfCacheSize);

  auto *mod = const_cast<llvm::Module *>(&M);
  auto *rootFn = const_cast<llvm::Function *>(entryFunctions.front());
  symabs_ai::ModuleContext mctx(mod, cfg);
  auto rootFctx = mctx.createFunctionContext(rootFn);
  auto fragDecomp = symabs_ai::FragmentDecomposition::For(*rootFctx);
  symabs_ai::DomainConstructor domCtor(rootFctx->getConfig());
  auto analyzer = symabs_ai::Analyzer::New(*rootFctx, fragDecomp, domCtor);

  SifaSymAbsDomain symDom(*rootFctx, domCtor, *analyzer);
  NeverFluid<SymAbsState> fluid;
  SifaStats stats;

  if (!options.interprocedural) {
    std::vector<llvm::BasicBlock *> loiBlocks;
    loiBlocks.reserve(lois.size());
    for (const auto &loi : lois)
      loiBlocks.push_back(const_cast<llvm::BasicBlock *>(loi.second));

    ProcedureResources res(stats, *rootFn, loiBlocks);
    DagInterpreter<Transition, SymAbsState> ipr(stats, symDom, fluid);
    FixpointLoopSummarizer<Transition, SymAbsState> loopSum(stats, symDom,
                                                            fluid, ipr);
    ipr.setLoopSummarizer(loopSum);

    MapBasedStorage<const llvm::BasicBlock *, SymAbsState> storage;
    NoOpEnterCallRegistrar<SymAbsState> noop;
    SymAbsState initial =
        symDom.makeTopAt(&rootFn->getEntryBlock(), /*after=*/false);
    ipr.interpretWithCalls(res.getRegexDag(), res.getDagOverlayPathToLois(),
                           initial, storage, noop);
    storage.addDefaultsAndGetMap(loiBlocks, symDom.bottom());

    for (const auto &loi : lois) {
      auto it = storage.getMap().find(loi.second);
      SymAbsState st =
          (it != storage.getMap().end()) ? it->second : symDom.bottom();
      symabs_ai::checkBlockWithSymAbsState(
          symDom.functionContextFor(loi.first),
          const_cast<llvm::BasicBlock *>(loi.second), st.get(), properties,
          report);
    }
    return report;
  }

  IcfgInterpreter<SymAbsState> icfg(M, entryFunctions, lois, stats, symDom,
                                    fluid, symDom.top());
  icfg.setCallSummarizerFactory([](DagInterpreter<Transition, SymAbsState> &) {
    return std::unique_ptr<ICallSummarizer<SymAbsState>>(
        new PassthroughSymAbsCallSummarizer());
  });
  MapBasedStorage<const llvm::BasicBlock *, SymAbsState> storage;
  icfg.interpret(storage);

  for (const auto &loi : lois) {
    auto it = storage.getMap().find(loi.second);
    SymAbsState st =
        (it != storage.getMap().end()) ? it->second : symDom.bottom();
    symabs_ai::checkBlockWithSymAbsState(
        symDom.functionContextFor(loi.first),
        const_cast<llvm::BasicBlock *>(loi.second), st.get(), properties,
        report);
  }
  return report;
}

} // namespace

PropertyCheckReport
lotus::sifa::analyzeFunctionProperties(const llvm::Module &M,
                                       const llvm::Function &F,
                                       llvm::ArrayRef<PropertyKind> properties,
                                       const SifaPropertyOptions &options) {
  if (F.isDeclaration() || F.empty() || properties.empty()) {
    PropertyCheckReport empty;
    empty.properties.assign(properties.begin(), properties.end());
    return empty;
  }
  if (options.interprocedural) {
    const llvm::Function *entry = &F;
    return analyzeInterproceduralProperties(M, entry, properties, options,
                                            /*filterFunction=*/nullptr);
  }
  if (options.logLevel != SifaLogLevel::None)
    SifaLogger::setLevel(options.logLevel);

  const llvm::Function *entry = &F;
  if (options.useSymAbs) {
    return runSymAbsPropertyChecks(M, entry, &F, properties, options);
  }

  llvm::StringRef domSpec = llvm::StringRef(options.abstractDomain).trim();
  if (domSpec.empty() || domSpec.equals_insensitive("Interval")) {
    IntervalDomain dom(nullptr, nullptr);
    return runNativePropertyChecks(M, entry, &F, dom, properties, false);
  }
  if (domSpec.equals_insensitive("Octagon")) {
    OctagonDomain dom(nullptr, nullptr);
    return runNativePropertyChecks(M, entry, &F, dom, properties, false);
  }
  if (domSpec.equals_insensitive("Eq")) {
    EqDomain dom(nullptr, nullptr);
    return runNativePropertyChecks(M, entry, &F, dom, properties, false);
  }
  if (domSpec.equals_insensitive("ExplicitValue")) {
    ExplicitValueDomain dom(nullptr, nullptr);
    return runNativePropertyChecks(M, entry, &F, dom, properties, false);
  }
  throw std::invalid_argument("Unsupported native domain for property checking: '" +
                              domSpec.str() +
                              "'. Supported: Interval, Octagon, Eq, ExplicitValue.");
}

PropertyCheckReport lotus::sifa::analyzeInterproceduralProperties(
    const llvm::Module &M,
    llvm::ArrayRef<const llvm::Function *> entryFunctions,
    llvm::ArrayRef<PropertyKind> properties, const SifaPropertyOptions &options,
    const llvm::Function *filterFunction) {
  if (properties.empty() || entryFunctions.empty()) {
    PropertyCheckReport empty;
    empty.properties.assign(properties.begin(), properties.end());
    return empty;
  }
  if (options.logLevel != SifaLogLevel::None)
    SifaLogger::setLevel(options.logLevel);

  SifaPropertyOptions ipOpts = options;
  ipOpts.interprocedural = true;

  if (ipOpts.useSymAbs) {
    return runSymAbsPropertyChecks(M, entryFunctions, filterFunction, properties,
                                   ipOpts);
  }

  llvm::StringRef domSpec = llvm::StringRef(ipOpts.abstractDomain).trim();
  if (domSpec.empty() || domSpec.equals_insensitive("Interval")) {
    IntervalDomain dom(nullptr, nullptr);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, true);
  }
  if (domSpec.equals_insensitive("Octagon")) {
    OctagonDomain dom(nullptr, nullptr);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, true);
  }
  if (domSpec.equals_insensitive("Eq")) {
    EqDomain dom(nullptr, nullptr);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, true);
  }
  if (domSpec.equals_insensitive("ExplicitValue")) {
    ExplicitValueDomain dom(nullptr, nullptr);
    return runNativePropertyChecks(M, entryFunctions, filterFunction, dom,
                                   properties, true);
  }
  throw std::invalid_argument("Unsupported native domain for property checking: '" +
                              domSpec.str() +
                              "'. Supported: Interval, Octagon, Eq, ExplicitValue.");
}
